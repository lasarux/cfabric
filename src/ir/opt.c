/* ============================================================================
 * CFabric — 3-Pass FPGA Logic Synthesis Optimizer (Zero Malloc)
 * Passes per IP Core:
 *   1. Copy Bypass, Constant Prop, Strength Reduction, Immediate ALU,
 *      Fused Compare-Branch / Compare-MUX, Base+Offset Memory Folding
 *   2. Integer & Floating-Point DSP Slice Fusion (MADD, MSUB, ADD_SHL, FMADD, FMSUB)
 *   3. Backwards Liveness Dead-Wire Pruning (DCE)
 * ============================================================================ */
#include "cfabric_ir.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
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
            bool bad = (op == OP_MEM_LD || op == OP_MEM_ST || op == OP_VLOAD || cf_op_is_inline_asm(op) ||
                        op == OP_VSTORE || op == OP_CORE_CALL || op == OP_CORE_TAIL ||
                        op == OP_EXTERN_CALL || op == OP_CALL_IND || op == OP_ARG || op == OP_ALLOCA ||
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
                bool bad = cf_op_is_inline_asm(n->op) || cf_mem_is_volatile(n);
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
            if (cf_op_is_inline_asm(n->op))
                cf_die(0, "--parallel: loop '%s' contains inline assembly", core->name);
            if (cf_mem_is_volatile(n))
                cf_die(0, "--parallel: loop '%s' accesses volatile memory", core->name);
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

static bool fp_bits_is_nan_f32(uint32_t bits) {
    uint32_t exp = bits & 0x7F800000u;
    return exp == 0x7F800000u && (bits & 0x007FFFFFu) != 0;
}

static bool fp_bits_is_nan_f64(uint64_t bits) {
    uint64_t exp = bits & 0x7FF0000000000000ULL;
    return exp == 0x7FF0000000000000ULL && (bits & 0x000FFFFFFFFFFFFFULL) != 0;
}

/* Fold an f32 binary op in float precision. Returns false for NaN inputs
 * (payload/quieting is host-libm dependent, so leave it to the backend). */
static bool fold_f32_binop(uint8_t op, uint32_t ab, uint32_t bb, uint32_t *out) {
    if (fp_bits_is_nan_f32(ab) || fp_bits_is_nan_f32(bb)) return false;
    float a = 0.0f, b = 0.0f;
    memcpy(&a, &ab, 4);
    memcpy(&b, &bb, 4);
    float r = 0.0f;
    switch (op) {
    case OP_FADD: r = a + b; break;
    case OP_FSUB: r = a - b; break;
    case OP_FMUL: r = a * b; break;
    case OP_FDIV: r = a / b; break;
    case OP_FMIN:
        r = a < b ? a : b;
        if (r == 0.0f) {
            /* fmin(-0,+0) == -0: OR the sign bits. */
            uint32_t as = 0, bs = 0;
            memcpy(&as, &a, 4);
            memcpy(&bs, &b, 4);
            uint32_t rs = as | bs;
            memcpy(&r, &rs, 4);
        }
        break;
    case OP_FMAX:
        r = a > b ? a : b;
        if (r == 0.0f) {
            /* fmax(-0,+0) == +0: AND the sign bits. */
            uint32_t as = 0, bs = 0;
            memcpy(&as, &a, 4);
            memcpy(&bs, &b, 4);
            uint32_t rs = as & bs;
            memcpy(&r, &rs, 4);
        }
        break;
    default: return false;
    }
    memcpy(out, &r, 4);
    return true;
}

/* Fold an f64 binary op in double precision. Same NaN guard as f32. */
static bool fold_f64_binop(uint8_t op, uint64_t ab, uint64_t bb, uint64_t *out) {
    if (fp_bits_is_nan_f64(ab) || fp_bits_is_nan_f64(bb)) return false;
    double a = 0.0, b = 0.0;
    memcpy(&a, &ab, 8);
    memcpy(&b, &bb, 8);
    double r = 0.0;
    switch (op) {
    case OP_FADD: r = a + b; break;
    case OP_FSUB: r = a - b; break;
    case OP_FMUL: r = a * b; break;
    case OP_FDIV: r = a / b; break;
    case OP_FMIN:
        r = a < b ? a : b;
        if (r == 0.0) {
            uint64_t as = 0, bs = 0;
            memcpy(&as, &a, 8);
            memcpy(&bs, &b, 8);
            uint64_t rs = as | bs;
            memcpy(&r, &rs, 8);
        }
        break;
    case OP_FMAX:
        r = a > b ? a : b;
        if (r == 0.0) {
            uint64_t as = 0, bs = 0;
            memcpy(&as, &a, 8);
            memcpy(&bs, &b, 8);
            uint64_t rs = as & bs;
            memcpy(&r, &rs, 8);
        }
        break;
    default: return false;
    }
    memcpy(out, &r, 8);
    return true;
}

/* Build a folded FP constant preserving the node's f32/f64 domain. */
static void fold_to_fp_const(Node *n, uint64_t bits, bool is_f32) {
    n->op    = OP_CONST;
    n->flags = FLAG_PURE | FLAG_FLOAT | (is_f32 ? FLAG_F32 : 0);
    n->in0   = WIRE_NONE;
    n->in1   = WIRE_NONE;
    n->in2   = WIRE_NONE;
    n->imm   = (int32_t)cf_add_const((int64_t)bits);
    g_cf.stat_const_fold++;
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
    return op == OP_LABEL || op == OP_JMP || op == OP_JMP_IND || op == OP_SWITCH_TBL || op == OP_BRZ || op == OP_BRNZ ||
           op == OP_BR_CMP || op == OP_BR_CMP_IMM || op == OP_BR_FCMP ||
           op == OP_CORE_CALL || op == OP_CORE_TAIL || op == OP_EXTERN_CALL ||
           op == OP_CALL_IND || op == OP_RET || op == OP_ALLOCA ||
           op == OP_TLS_ADDR || op == OP_MEM_BLOCK || op == OP_X87 ||
           cf_op_is_atomic(op) || cf_op_is_inline_asm(op);
}

static bool is_vn_eligible(const Node *n) {
    switch (n->op) {
    case OP_FFLOP_RD:
    case OP_GLOB_ADDR: case OP_STACK_ADDR: case OP_STR_ADDR: case OP_VA_BASE: case OP_LABEL_ADDR:
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_AND: case OP_OR: case OP_XOR:
    case OP_SHL: case OP_ASR: case OP_LSR: case OP_NEG: case OP_BITNOT: case OP_LNOT: case OP_ABS:
    case OP_POPCNT: case OP_CTZ: case OP_CLZ:
    case OP_ADD_IMM: case OP_SUB_IMM: case OP_SHL_IMM: case OP_ASR_IMM: case OP_LSR_IMM: case OP_AND_IMM:
    case OP_SXTB: case OP_SXTH: case OP_SXTW: case OP_UXTB: case OP_UXTH: case OP_UXTW:
    case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: case OP_FNEG: case OP_FABS:
    case OP_FSQRT: case OP_FFLOOR: case OP_FMIN: case OP_FMAX:
    case OP_ITOF: case OP_UTOF: case OP_FTOI: case OP_FTOU: case OP_F32_TO_F64: case OP_F64_TO_F32:
    case OP_DSP_ADD_SHL: case OP_DSP_ADD_ASR: case OP_DSP_MADD: case OP_DSP_MSUB:
    case OP_DSP_FMADD: case OP_DSP_FMSUB:
        return true;
    case OP_CONST:
        if (n->flags & FLAG_FLOAT) return true; /* deduplicate FP literals in same BB */
        return g_cf.consts[n->imm] < -65536LL || g_cf.consts[n->imm] > 65535LL;
    default:
        return false;
    }
}

static inline bool opt_addsub_imm_ok(int64_t v) {
    if (v >= 0 && v <= 4095) return true;
    return g_cf.target_arch == ARCH_ARM64 && v >= 0 && v <= 0xfff000LL && (v & 0xfffLL) == 0;
}

static bool is_comm_op(uint8_t op) {
    return op == OP_ADD || op == OP_MUL || op == OP_AND || op == OP_OR || op == OP_XOR ||
           op == OP_FADD || op == OP_FMUL;
}

static CF_SCRATCH(uint32_t, s_opt_lbl_pos, MAX_LABELS);
static CF_SCRATCH(uint32_t, s_opt_lbl_uses, MAX_LABELS);

/* Branch table for LICM's single-entry check: s_min_branch_pos[p] holds the
 * earliest branch position that targets node p (UINT32_MAX = none). A loop
 * [t..i] is single-entry exactly when every p in [t..i] satisfies
 * min_branch_pos[p] >= t -- one scan of the loop body instead of one scan of
 * the whole core per loop. */
static CF_SCRATCH(uint32_t, s_min_branch_pos, MAX_NODES);
static CF_SCRATCH(uint8_t, s_val_width, MAX_NODES);

enum {
    VW_U8  = 1 << 0,
    VW_I8  = 1 << 1,
    VW_U16 = 1 << 2,
    VW_I16 = 1 << 3,
    VW_U32 = 1 << 4,
    VW_I32 = 1 << 5,
    VW_ALL = 0x3F
};

static uint8_t vw_from_const(int64_t c) {
    uint8_t w = 0;
    if (c >= 0 && c <= 255)                 w |= VW_U8;
    if (c >= -128 && c <= 127)              w |= VW_I8;
    if (c >= 0 && c <= 65535)               w |= VW_U16;
    if (c >= -32768 && c <= 32767)          w |= VW_I16;
    if (c >= 0 && c <= 0xFFFFFFFFLL)        w |= VW_U32;
    if (c >= -2147483648LL && c <= 2147483647LL) w |= VW_I32;
    return w;
}

static uint8_t vw_from_mask(uint64_t m) {
    if (m <= 0x7FULL)       return VW_ALL;
    if (m <= 0xFFULL)       return VW_U8 | VW_U16 | VW_I16 | VW_U32 | VW_I32;
    if (m <= 0x7FFFULL)     return VW_U16 | VW_I16 | VW_U32 | VW_I32;
    if (m <= 0xFFFFULL)     return VW_U16 | VW_U32 | VW_I32;
    if (m <= 0x7FFFFFFFULL) return VW_U32 | VW_I32;
    if (m <= 0xFFFFFFFFULL) return VW_U32;
    return 0;
}

static uint8_t vw_from_mem_kind(uint8_t mk) {
    switch (mk) {
    case MEM_U8:  return VW_U8 | VW_U16 | VW_I16 | VW_U32 | VW_I32;
    case MEM_I8:  return VW_I8 | VW_I16 | VW_I32;
    case MEM_U16: return VW_U16 | VW_U32 | VW_I32;
    case MEM_I16: return VW_I16 | VW_I32;
    case MEM_U32: return VW_U32;
    case MEM_I32: return VW_I32;
    default:      return 0;
    }
}

static bool vw_is_ext(uint8_t op) {
    return op == OP_SXTB || op == OP_SXTH || op == OP_SXTW ||
           op == OP_UXTB || op == OP_UXTH || op == OP_UXTW;
}

static uint8_t opt_eval_width(uint32_t idx, const uint8_t *slot_width) {
    const Node *n = &g_cf.nodes[idx];
    if (n->flags & (FLAG_DEAD | FLAG_FLOAT)) return 0;
    switch (n->op) {
    case OP_COPY:
        return (n->in0 != WIRE_NONE) ? s_val_width[n->in0] : 0;
    case OP_CONST:
        return vw_from_const(g_cf.consts[n->imm]);
    case OP_MEM_LD:
        return vw_from_mem_kind(MEM_AUX_KIND(n->aux));
    case OP_UXTB: return VW_U8 | VW_U16 | VW_I16 | VW_U32 | VW_I32;
    case OP_SXTB: return VW_I8 | VW_I16 | VW_I32;
    case OP_UXTH: return VW_U16 | VW_U32 | VW_I32;
    case OP_SXTH: return VW_I16 | VW_I32;
    case OP_UXTW: return VW_U32;
    case OP_SXTW: return VW_I32;
    case OP_AND_IMM:
        return vw_from_mask((uint64_t)g_cf.consts[n->imm]);
    case OP_AND: {
        uint8_t w0 = (n->in0 != WIRE_NONE) ? s_val_width[n->in0] : 0;
        uint8_t w1 = (n->in1 != WIRE_NONE) ? s_val_width[n->in1] : 0;
        uint8_t u = (w0 | w1) & (VW_U8 | VW_U16 | VW_U32);
        uint8_t r = u;
        if (u & VW_U8)  r |= VW_U16 | VW_I16 | VW_U32 | VW_I32;
        if (u & VW_U16) r |= VW_U32 | VW_I32;
        return r;
    }
    case OP_OR: case OP_XOR: case OP_MUX: case OP_MUX_CMP_IMM: case OP_MUX_TST1: {
        uint8_t w0 = (n->in0 != WIRE_NONE) ? s_val_width[n->in0] : 0;
        uint8_t w1 = (n->in1 != WIRE_NONE) ? s_val_width[n->in1] : 0;
        return w0 & w1;
    }
    case OP_LSR_IMM: {
        uint8_t k = n->aux & 63u;
        if (k >= 56) return vw_from_mask(0xFFULL);
        if (k >= 48) return vw_from_mask(0xFFFFULL);
        if (k >= 33) return vw_from_mask(0x7FFFFFFFULL);
        if (k >= 32) return vw_from_mask(0xFFFFFFFFULL);
        return 0;
    }
    case OP_CMP: case OP_CMP_IMM: case OP_FCMP: case OP_LNOT:
    case OP_POPCNT: case OP_CTZ: case OP_CLZ:
        return VW_ALL;
    case OP_FFLOP_RD:
        return (n->imm >= 0 && n->imm < MAX_LOCALS) ? slot_width[n->imm] : 0;
    default:
        return 0;
    }
}

static bool s_globals_hoisted = false;

static int32_t cf_opt_glob_id(uint32_t offset) {
    uint32_t lo = 0, hi = g_cf.global_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (g_cf.globals[mid].data_off <= offset) lo = mid + 1;
        else hi = mid;
    }
    if (!lo) return -1;
    uint32_t idx = lo - 1;
    while (idx > 0 && g_cf.globals[idx].data_off == g_cf.globals[lo - 1].data_off &&
           (g_cf.globals[idx].replacement || g_cf.globals[idx].byte_size == 0)) {
        idx--;
    }
    uint32_t def = cf_global_definition(idx);
    const GlobalVar *gv = &g_cf.globals[def];
    if (gv->byte_size == 0 || offset < gv->data_off || offset >= gv->data_off + gv->byte_size)
        return -1;
    return (int32_t)def;
}

static void cf_layout_static_bss(void) {
    static uint8_t s_glob_has_init[MAX_GLOBALS];
    g_cf.static_bss_size = 0;
    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        g_cf.globals[i].in_static_bss  = 0;
        g_cf.globals[i].static_bss_off = 0;
    }
    if (!((g_cf.cli_flags & CLI_HOSTED_OBJ) && g_cf.target_arch == ARCH_ARM64 &&
          !cf_arm64_object_pipeline_active()) || g_cf.global_count == 0) {
        return;
    }
    memset(s_glob_has_init, 0, g_cf.global_count);
    uint32_t init_count = 0;
    const GlobalInit *inits = cf_global_initializers(&init_count);
    for (uint32_t i = 0; i < init_count; i++) {
        int32_t gid = cf_opt_glob_id(inits[i].data_off);
        if (gid >= 0) s_glob_has_init[gid] = 1;
    }
    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        GlobalVar *var = &g_cf.globals[i];
        if (var->replacement || !var->is_static || var->thread_local ||
            var->has_init || s_glob_has_init[i] ||
            var->byte_size == 0 || var->byte_size > 256u) {
            continue;
        }
        uint32_t align = var->alignment ? (uint32_t)var->alignment : cf_type_align(var->type);
        if (align < 1u) align = 1u;
        if (align > 16u) continue;
        uint32_t off = (g_cf.static_bss_size + align - 1u) & ~(align - 1u);
        var->static_bss_off = off;
        var->in_static_bss  = 1;
        g_cf.static_bss_size = off + var->byte_size;
    }
}

static void cf_compute_global_addr_taken(void) {
    if (cf_arm64_object_pipeline_active() || !cf_object_batch_is_whole_tu()) {
        for (uint32_t i = 0; i < g_cf.global_count; i++) g_cf.globals[i].addr_taken = 1;
        return;
    }
    for (uint32_t i = 0; i < g_cf.global_count; i++) g_cf.globals[i].addr_taken = 0;
    uint32_t init_count = 0;
    const GlobalInit *inits = cf_global_initializers(&init_count);
    for (uint32_t i = 0; i < init_count; i++) {
        if (inits[i].sym_kind == INIT_GLOBAL) {
            uint32_t def = cf_global_definition(inits[i].sym_id);
            if (def < g_cf.global_count) g_cf.globals[def].addr_taken = 1;
        }
    }
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (!cf_core_has_body(core)) continue;
        uint32_t start = core->start_node, end = core->end_node;
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            uint16_t ops[3] = { n->in0, n->in1, n->in2 };
            for (int k = 0; k < 3; k++) {
                uint16_t w = ops[k];
                if (w == WIRE_NONE || w < start || w >= end) continue;
                const Node *wn = &g_cf.nodes[w];
                if ((wn->flags & FLAG_DEAD) || wn->op != OP_GLOB_ADDR) continue;
                bool direct_mem = (n->op == OP_MEM_LD || n->op == OP_MEM_ST) &&
                                  k == 0 && w != n->in1 && w != n->in2;
                if (!direct_mem) {
                    int32_t gid = cf_opt_glob_id((uint32_t)wn->imm);
                    if (gid >= 0) g_cf.globals[gid].addr_taken = 1;
                }
            }
        }
    }
}

/* True when two memory base wires denote the same address.  The synthesizer
 * re-materialises a stack base per access instead of threading one wire, so
 * two OP_STACK_ADDR nodes with the same frame offset are the same slot even
 * though their wire ids differ; without this, load-CSE and store-to-load
 * forwarding miss every access after the first re-materialisation. */
static bool mem_base_same(uint16_t a, uint16_t b) {
    if (a == b) return true;
    if (a == WIRE_NONE || b == WIRE_NONE) return false;
    const Node *na = &g_cf.nodes[a], *nb = &g_cf.nodes[b];
    return na->op == OP_STACK_ADDR && nb->op == OP_STACK_ADDR && na->imm == nb->imm;
}

/* Exact non-aliasing check for two memory accesses */
static bool mem_bases_disjoint(uint16_t b1, uint16_t idx1, int32_t off1, uint8_t aux1,
                               uint16_t b2, uint16_t idx2, int32_t off2, uint8_t aux2) {
    if (b1 == WIRE_NONE || b2 == WIRE_NONE) return false;
    const Node *n1 = &g_cf.nodes[b1], *n2 = &g_cf.nodes[b2];
    if (n1->op == OP_STACK_ADDR && n2->op == OP_GLOB_ADDR) return true;
    if (n1->op == OP_GLOB_ADDR  && n2->op == OP_STACK_ADDR) return true;
    uint32_t w1 = cf_mem_width(MEM_AUX_KIND(aux1));
    uint32_t w2 = cf_mem_width(MEM_AUX_KIND(aux2));
    if (n1->op == OP_STACK_ADDR && n2->op == OP_STACK_ADDR &&
        idx1 == WIRE_NONE && idx2 == WIRE_NONE) {
        int64_t a1 = (int64_t)n1->imm + (int64_t)off1;
        int64_t a2 = (int64_t)n2->imm + (int64_t)off2;
        if (a1 + (int64_t)w1 <= a2 || a2 + (int64_t)w2 <= a1) return true;
    }
    if (n1->op == OP_GLOB_ADDR && n2->op == OP_GLOB_ADDR) {
        int32_t g1 = cf_opt_glob_id((uint32_t)n1->imm);
        int32_t g2 = cf_opt_glob_id((uint32_t)n2->imm);
        if (g1 >= 0 && g2 >= 0) {
            if (g1 != g2) return true;
            if (idx1 == WIRE_NONE && idx2 == WIRE_NONE) {
                int64_t a1 = (int64_t)(uint32_t)n1->imm + (int64_t)off1;
                int64_t a2 = (int64_t)(uint32_t)n2->imm + (int64_t)off2;
                if (a1 + (int64_t)w1 <= a2 || a2 + (int64_t)w2 <= a1) return true;
            }
        }
    }
    if (!s_globals_hoisted && cf_object_batch_is_whole_tu() && !cf_arm64_object_pipeline_active()) {
        if (n1->op == OP_GLOB_ADDR && n2->op != OP_GLOB_ADDR) {
            int32_t g1 = cf_opt_glob_id((uint32_t)n1->imm);
            if (g1 >= 0 && g_cf.globals[g1].is_static && !g_cf.globals[g1].addr_taken)
                return true;
        }
        if (n2->op == OP_GLOB_ADDR && n1->op != OP_GLOB_ADDR) {
            int32_t g2 = cf_opt_glob_id((uint32_t)n2->imm);
            if (g2 >= 0 && g_cf.globals[g2].is_static && !g_cf.globals[g2].addr_taken)
                return true;
        }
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

static CF_SCRATCH(uint32_t, s_flop_epoch, MAX_LOCALS);

static void pass_const_and_sr(uint32_t start, uint32_t end, uint8_t num_params) {
    uint32_t bb_start = start;

    /* Pre-count label uses & positions for Cross-BB Dominating Load-CSE */
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        s_val_width[i] = 0;
        if (!(n->flags & FLAG_DEAD) && n->op == OP_LABEL) {
            s_opt_lbl_uses[n->imm] = n->aux ? 2 : 0;
        }
    }
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) &&
            (n->op == OP_JMP || n->op == OP_BRZ || n->op == OP_BRNZ ||
             n->op == OP_BR_CMP || n->op == OP_BR_CMP_IMM || n->op == OP_BR_FCMP)) {
            s_opt_lbl_uses[n->imm]++;
        } else if (!(n->flags & FLAG_DEAD) && n->op == OP_SWITCH_TBL) {
            uint32_t tid = (uint32_t)n->imm;
            s_opt_lbl_uses[g_cf.switch_tables[tid].default_lbl]++;
            uint32_t off = g_cf.switch_tables[tid].entry_offset;
            uint32_t cnt = g_cf.switch_tables[tid].count;
            for (uint32_t k = 0; k < cnt; k++) s_opt_lbl_uses[g_cf.switch_labels[off + k]]++;
        }
    }

    /* Infer guaranteed value widths of non-parameter Flip-Flop slots from all writers */
    uint8_t slot_width[MAX_LOCALS];
    uint8_t slot_saw_wr[MAX_LOCALS];
    memset(slot_saw_wr, 0, sizeof(slot_saw_wr));
    for (uint16_t s = 0; s < MAX_LOCALS; s++) {
        slot_width[s] = (s >= num_params) ? VW_ALL : 0;
    }
    for (int pass = 0; pass < 2; pass++) {
        uint8_t prev_slot_width[MAX_LOCALS];
        if (pass > 0) {
            memcpy(prev_slot_width, slot_width, sizeof(slot_width));
            for (uint16_t s = num_params; s < MAX_LOCALS; s++) {
                slot_width[s] = slot_saw_wr[s] ? VW_ALL : 0;
            }
        }
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            if ((n->flags & FLAG_DEAD) || n->op != OP_FFLOP_WR) continue;
            int32_t s = n->imm;
            if (s < (int32_t)num_params || s >= MAX_LOCALS) continue;
            slot_saw_wr[s] = 1;
            uint16_t w = resolve_copy(n->in0);
            uint8_t ww = 0;
            if (w != WIRE_NONE) {
                const Node *wn = &g_cf.nodes[w];
                if (!(wn->flags & FLAG_FLOAT)) {
                    if (wn->op == OP_FFLOP_RD && wn->imm >= 0 && wn->imm < MAX_LOCALS) {
                        ww = (pass == 0) ? VW_ALL : prev_slot_width[wn->imm];
                    } else {
                        ww = opt_eval_width(w, slot_width);
                        if (ww == 0) {
                            /* Before main pass, s_val_width is empty; derive from node op directly */
                            switch (wn->op) {
                            case OP_CONST:   ww = vw_from_const(g_cf.consts[wn->imm]); break;
                            case OP_MEM_LD:  ww = vw_from_mem_kind(MEM_AUX_KIND(wn->aux)); break;
                            case OP_UXTB:    ww = VW_U8 | VW_U16 | VW_I16 | VW_U32 | VW_I32; break;
                            case OP_SXTB:    ww = VW_I8 | VW_I16 | VW_I32; break;
                            case OP_UXTH:    ww = VW_U16 | VW_U32 | VW_I32; break;
                            case OP_SXTH:    ww = VW_I16 | VW_I32; break;
                            case OP_UXTW:    ww = VW_U32; break;
                            case OP_SXTW:    ww = VW_I32; break;
                            case OP_AND_IMM: ww = vw_from_mask((uint64_t)g_cf.consts[wn->imm]); break;
                            case OP_LSR_IMM: ww = opt_eval_width(w, slot_width); break;
                            case OP_CMP: case OP_CMP_IMM: case OP_FCMP: case OP_LNOT:
                            case OP_POPCNT: case OP_CTZ: case OP_CLZ:
                                ww = VW_ALL; break;
                            case OP_AND: {
                                int64_t mc = 0;
                                if (is_int_const(wn->in1, &mc)) ww = vw_from_mask((uint64_t)mc);
                                else if (is_int_const(wn->in0, &mc)) ww = vw_from_mask((uint64_t)mc);
                                break;
                            }
                            default: break;
                            }
                        }
                    }
                }
            }
            slot_width[s] &= ww;
        }
    }
    for (uint16_t s = num_params; s < MAX_LOCALS; s++) {
        if (!slot_saw_wr[s]) slot_width[s] = 0;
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
    uint16_t flop_const[MAX_LOCALS];
    uint16_t flop_val[MAX_LOCALS];   /* value last written to a slot in this BB */
    uint32_t flop_val_pos[MAX_LOCALS]; /* node index of that write */
    /* Epoch tag instead of clearing all 512 slots at every label: a slot whose
     * epoch does not match cur_epoch is empty.  The old per-label 512-entry
     * clear was O(labels * MAX_LOCALS) and dominated this pass on programs
     * with many basic blocks. */
    uint32_t *flop_epoch = s_flop_epoch;
    uint32_t cur_epoch = 1;
    memset(flop_epoch, 0, MAX_LOCALS * sizeof(*flop_epoch));

    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;

        /* Bypass OP_COPY on all inputs */
        n->in0 = resolve_copy(n->in0);
        n->in1 = resolve_copy(n->in1);
        n->in2 = resolve_copy(n->in2);

        uint8_t op = n->op;

        if (op == OP_LABEL) {
            cur_epoch++;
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
        if (op == OP_JMP || op == OP_JMP_IND || op == OP_SWITCH_TBL || op == OP_RET) {
            cur_epoch++;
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

        if (op == OP_COMPILER_BARRIER) {
            /* A memory clobber invalidates cached loads and forwarded stores. */
            lc_cnt = 0;
            for (int s = 0; s < n_snaps; s++) snaps[s].lc_cnt = 0;
        } else if (op == OP_POKE8 || op == OP_POKE32 || op == OP_POKE64 || op == OP_VSTORE ||
                   cf_op_is_atomic(op) || op == OP_TLS_ADDR || op == OP_MEM_BLOCK) {
            lc_cnt = 0;
        } else if (op == OP_MEM_ST) {
            /* Only evict load-cache entries that might alias this store! */
            int out_lc = 0;
            for (int c = 0; c < lc_cnt; c++) {
                if (mem_bases_disjoint(n->in0, n->in1, n->imm, n->aux,
                                       lc_base[c], lc_idx[c], lc_imm[c], lc_aux[c])) {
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
            uint8_t  vw  = (v_w != WIRE_NONE && !(g_cf.nodes[v_w].flags & FLAG_FLOAT)) ? s_val_width[v_w] : 0;
            bool exact_w = (mk == MEM_I64 || mk == MEM_F64 || mk == MEM_F32) ||
                           (mk == MEM_I32 && (vw & VW_I32)) ||
                           (mk == MEM_U32 && (vw & VW_U32)) ||
                           (mk == MEM_U16 && (vw & VW_U16)) ||
                           (mk == MEM_I16 && (vw & VW_I16)) ||
                           (mk == MEM_U8  && (vw & VW_U8))  ||
                           (mk == MEM_I8  && (vw & VW_I8));
            if (b_w != WIRE_NONE && v_w != WIRE_NONE && lc_cnt < 16 && exact_w) {
                lc_wire[lc_cnt] = v_w;
                lc_base[lc_cnt] = b_w;
                lc_idx[lc_cnt]  = i_w;
                lc_imm[lc_cnt]  = n->imm;
                lc_aux[lc_cnt]  = n->aux;
                lc_cnt++;
            }
            /* Demanded-bits sink bypass: strip trailing extensions wider/equal to store width */
            if (v_w != WIRE_NONE && v_w >= bb_start) {
                if (mk == MEM_I8 || mk == MEM_U8) {
                    while (n->in2 >= bb_start && vw_is_ext(g_cf.nodes[n->in2].op) &&
                           g_cf.nodes[n->in2].in0 != WIRE_NONE) {
                        n->in2 = resolve_copy(g_cf.nodes[n->in2].in0);
                    }
                } else if (mk == MEM_I16 || mk == MEM_U16) {
                    while (n->in2 >= bb_start &&
                           (g_cf.nodes[n->in2].op == OP_SXTH || g_cf.nodes[n->in2].op == OP_UXTH ||
                            g_cf.nodes[n->in2].op == OP_SXTW || g_cf.nodes[n->in2].op == OP_UXTW) &&
                           g_cf.nodes[n->in2].in0 != WIRE_NONE) {
                        n->in2 = resolve_copy(g_cf.nodes[n->in2].in0);
                    }
                } else if (mk == MEM_I32 || mk == MEM_U32) {
                    while (n->in2 >= bb_start &&
                           (g_cf.nodes[n->in2].op == OP_SXTW || g_cf.nodes[n->in2].op == OP_UXTW) &&
                           g_cf.nodes[n->in2].in0 != WIRE_NONE) {
                        n->in2 = resolve_copy(g_cf.nodes[n->in2].in0);
                    }
                }
            }
        }
        if (op == OP_FFLOP_WR) {
            int32_t ws = n->imm;
            if (ws >= 0 && ws < MAX_LOCALS) {
                /* Track both int and FP constants so FFLOP_RD of a
                 * constant-written slot folds (enables binary-FP folds). */
                const Node *wn = (n->in0 != WIRE_NONE) ? &g_cf.nodes[n->in0] : NULL;
                flop_epoch[ws] = cur_epoch;
                flop_const[ws] = (wn && wn->op == OP_CONST) ? n->in0 : WIRE_NONE;
                flop_val[ws]   = n->in0;
                flop_val_pos[ws] = i;
            }
            /* Evict cached FFLOP_RD(ws) from VN so subsequent reads get a fresh wire ID */
            for (int v = 0; v < vn_cnt; ) {
                const Node *vn = &g_cf.nodes[vn_wire[v]];
                if (vn->op == OP_FFLOP_RD && vn->imm == ws) {
                    /* Order-preserving removal: vn_wire must stay ascending by
                     * node index so the CSE scan can stop at the window edge. */
                    memmove(vn_wire + v, vn_wire + v + 1,
                            (size_t)(vn_cnt - v - 1) * sizeof(vn_wire[0]));
                    vn_cnt--;
                } else {
                    v++;
                }
            }
        }
        if (op == OP_FFLOP_RD &&
            n->imm >= 0 && n->imm < MAX_LOCALS &&
            flop_epoch[n->imm] == cur_epoch && flop_const[n->imm] != WIRE_NONE) {
            const Node *cn = &g_cf.nodes[flop_const[n->imm]];
            /* flop_const only holds OP_CONST wires (int or FP). */
            n->op    = OP_CONST;
            n->in0   = n->in1 = n->in2 = WIRE_NONE;
            n->imm   = cn->imm;
            n->flags = FLAG_PURE | (cn->flags & (FLAG_FLOAT | FLAG_F32 | FLAG_NONNEG));
            g_cf.stat_const_fold++;
            continue;
        }
        int64_t c0 = 0, c1 = 0;
        bool k0 = is_int_const(n->in0, &c0);
        bool k1 = is_int_const(n->in1, &c1);

        /* --- Constant Folding (Binary FP: FADD/FSUB/FMUL/FDIV/FMIN/FMAX) --- */
        /* Both inputs must be FP consts in the SAME f32/f64 domain. NaN inputs
         * are left to the backend (host payload/quieting may differ).
         * inf/+-0 fold per IEEE-754 RTN, matching all backends (no fenv.h). */
        if ((op == OP_FADD || op == OP_FSUB || op == OP_FMUL || op == OP_FDIV ||
             op == OP_FMIN || op == OP_FMAX) &&
            n->in0 != WIRE_NONE && n->in1 != WIRE_NONE) {
            const Node *a0 = &g_cf.nodes[n->in0];
            const Node *a1 = &g_cf.nodes[n->in1];
            if (a0->op == OP_CONST && a1->op == OP_CONST &&
                (a0->flags & FLAG_FLOAT) && (a1->flags & FLAG_FLOAT) &&
                ((a0->flags ^ a1->flags) & FLAG_F32) == 0 &&
                ((n->flags ^ a0->flags) & FLAG_F32) == 0) {
                bool is_f32 = (n->flags & FLAG_F32) != 0;
                if (is_f32) {
                    uint32_t rb = 0;
                    if (fold_f32_binop(op, (uint32_t)g_cf.consts[a0->imm],
                                       (uint32_t)g_cf.consts[a1->imm], &rb)) {
                        fold_to_fp_const(n, (uint64_t)rb, true);
                        op = OP_CONST;
                    }
                } else {
                    uint64_t rb = 0;
                    if (fold_f64_binop(op, (uint64_t)g_cf.consts[a0->imm],
                                       (uint64_t)g_cf.consts[a1->imm], &rb)) {
                        fold_to_fp_const(n, rb, false);
                        op = OP_CONST;
                    }
                }
            }
        }

        /* --- Exact IEEE-754 Power-of-Two FP Division -> Multiplication --- */
        /* Dividing by +/-2^k (mantissa == 0, normal reciprocal) is bit-exact
         * as multiplying by +/-2^-k, turning a 10-14 cycle fdiv into a 3-cycle fmul. */
        if (op == OP_FDIV && n->in0 != WIRE_NONE && n->in1 != WIRE_NONE &&
            n->in1 >= start && n->in1 < i) {
            Node *a1 = &g_cf.nodes[n->in1];
            if (a1->op == OP_CONST && (a1->flags & FLAG_FLOAT) &&
                ((n->flags ^ a1->flags) & FLAG_F32) == 0) {
                bool is_f32 = (n->flags & FLAG_F32) != 0;
                uint64_t recip_bits = 0;
                bool is_pow2 = false;
                if (is_f32) {
                    uint32_t b = (uint32_t)g_cf.consts[a1->imm];
                    uint32_t exp = (b >> 23) & 0xFFu;
                    if ((b & 0x7FFFFFu) == 0 && exp >= 2u && exp <= 253u) {
                        recip_bits = (uint64_t)((b & 0x80000000u) | ((254u - exp) << 23));
                        is_pow2 = true;
                    }
                } else {
                    uint64_t b = (uint64_t)g_cf.consts[a1->imm];
                    uint64_t exp = (b >> 52) & 0x7FFu;
                    if ((b & 0x000FFFFFFFFFFFFFULL) == 0 && exp >= 2u && exp <= 2045u) {
                        recip_bits = (b & (1ULL << 63)) | ((2046ULL - exp) << 52);
                        is_pow2 = true;
                    }
                }
                if (is_pow2) {
                    /* Safe to rewrite a1 in place if n is its sole user in this core */
                    bool sole = true;
                    for (uint32_t u = n->in1 + 1; u < end; u++) {
                        if (u == i) continue;
                        const Node *un = &g_cf.nodes[u];
                        if (un->flags & FLAG_DEAD) continue;
                        if (un->in0 == n->in1 || un->in1 == n->in1 || un->in2 == n->in1) {
                            sole = false; break;
                        }
                    }
                    if (sole) {
                        a1->imm = (int32_t)cf_add_const((int64_t)recip_bits);
                        n->op   = OP_FMUL;
                        op      = OP_FMUL;
                    }
                }
            }
        }

        /* --- Constant Folding (FP conversions: F32/F64, ITOF/UTOF) --- */
        /* FTOI/FTOU handled separately below (range-checked). */
        if ((op == OP_F32_TO_F64 || op == OP_F64_TO_F32 ||
             op == OP_ITOF || op == OP_UTOF) && n->in0 != WIRE_NONE) {
            const Node *a0 = &g_cf.nodes[n->in0];
            if (a0->op == OP_CONST) {
                if (op == OP_F32_TO_F64 && (a0->flags & (FLAG_FLOAT | FLAG_F32)) ==
                        (FLAG_FLOAT | FLAG_F32)) {
                    uint32_t bits = (uint32_t)g_cf.consts[a0->imm];
                    if (!fp_bits_is_nan_f32(bits)) {
                        float f = 0.0f;
                        memcpy(&f, &bits, 4);
                        double d = (double)f;
                        uint64_t rb = 0;
                        memcpy(&rb, &d, 8);
                        fold_to_fp_const(n, rb, false);
                        op = OP_CONST;
                    }
                } else if (op == OP_F64_TO_F32 && (a0->flags & FLAG_FLOAT) &&
                           !(a0->flags & FLAG_F32)) {
                    uint64_t bits = (uint64_t)g_cf.consts[a0->imm];
                    if (!fp_bits_is_nan_f64(bits)) {
                        double d = 0.0;
                        memcpy(&d, &bits, 8);
                        float f = (float)d;
                        uint32_t rb = 0;
                        memcpy(&rb, &f, 4);
                        fold_to_fp_const(n, (uint64_t)rb, true);
                        op = OP_CONST;
                    }
                } else if ((op == OP_ITOF || op == OP_UTOF) &&
                           !(a0->flags & FLAG_FLOAT)) {
                    bool is_f32 = (n->flags & FLAG_F32) != 0;
                    if (is_f32) {
                        float f = (op == OP_ITOF)
                            ? (float)g_cf.consts[a0->imm]
                            : (float)(uint64_t)g_cf.consts[a0->imm];
                        uint32_t rb = 0;
                        memcpy(&rb, &f, 4);
                        fold_to_fp_const(n, (uint64_t)rb, true);
                        op = OP_CONST;
                    } else {
                        double d = (op == OP_ITOF)
                            ? (double)g_cf.consts[a0->imm]
                            : (double)(uint64_t)g_cf.consts[a0->imm];
                        uint64_t rb = 0;
                        memcpy(&rb, &d, 8);
                        fold_to_fp_const(n, rb, false);
                        op = OP_CONST;
                    }
                }
            }
        }

        /* --- Constant Folding (FTOI/FTOU on finite in-range constants) --- */
        /* C UB on out-of-range/NaN/inf; each backend's fcvt traps/wraps
         * differently, so only fold provably in-range values. */
        if ((op == OP_FTOI || op == OP_FTOU) && n->in0 != WIRE_NONE) {
            double v = 0.0;
            if (is_fp_const_val(n->in0, &v) && v == v &&
                !isinf(v)) {
                double t = v < 0.0 ? -floor(-v) : floor(v);
                int64_t r = 0;
                bool ok = false;
                if (op == OP_FTOI && t >= -9223372036854775808.0 &&
                    t < 9223372036854775808.0) {
                    r = (int64_t)t;
                    ok = true;
                } else if (op == OP_FTOU && t >= 0.0 &&
                           t < 18446744073709551616.0) {
                    uint64_t u = (uint64_t)t;
                    memcpy(&r, &u, 8);
                    ok = true;
                }
                if (ok) {
                    n->op    = OP_CONST;
                    n->flags = FLAG_PURE | (r >= 0 ? FLAG_NONNEG : 0);
                    n->in0   = WIRE_NONE;
                    n->imm   = (int32_t)cf_add_const(r);
                    g_cf.stat_const_fold++;
                    goto node_done;
                }
            }
        }

        /* --- Constant Folding (FCMP on non-NaN FP constants) --- */
        if (op == OP_FCMP && n->in0 != WIRE_NONE && n->in1 != WIRE_NONE) {
            const Node *a0 = &g_cf.nodes[n->in0];
            const Node *a1 = &g_cf.nodes[n->in1];
            if (a0->op == OP_CONST && a1->op == OP_CONST &&
                (a0->flags & FLAG_FLOAT) && (a1->flags & FLAG_FLOAT) &&
                ((a0->flags ^ a1->flags) & FLAG_F32) == 0 &&
                n->aux <= CC_GE) {
                double d0 = 0.0, d1 = 0.0;
                if (is_fp_const_val(n->in0, &d0) && is_fp_const_val(n->in1, &d1) &&
                    d0 == d0 && d1 == d1) {
                    int64_t r = 0;
                    switch (n->aux) {
                    case CC_EQ: r = (d0 == d1); break;
                    case CC_NE: r = (d0 != d1); break;
                    case CC_LT: r = (d0 <  d1); break;
                    case CC_LE: r = (d0 <= d1); break;
                    case CC_GT: r = (d0 >  d1); break;
                    case CC_GE: r = (d0 >= d1); break;
                    default: break;
                    }
                    /* NaN inputs: ordered compares are false, NE is true.
                     * Matches backend fcmp semantics (ARM64/X64/RV64/wasm). */
                    n->op    = OP_CONST;
                    n->flags = FLAG_PURE | FLAG_BOOL | (r ? FLAG_NONNEG : 0);
                    n->in0   = WIRE_NONE;
                    n->in1   = WIRE_NONE;
                    n->imm   = (int32_t)cf_add_const(r);
                    g_cf.stat_const_fold++;
                    goto node_done;
                } else if (((a0->flags & FLAG_F32)
                                ? fp_bits_is_nan_f32((uint32_t)g_cf.consts[a0->imm])
                                : fp_bits_is_nan_f64((uint64_t)g_cf.consts[a0->imm])) ||
                           ((a1->flags & FLAG_F32)
                                ? fp_bits_is_nan_f32((uint32_t)g_cf.consts[a1->imm])
                                : fp_bits_is_nan_f64((uint64_t)g_cf.consts[a1->imm]))) {
                    int64_t r = (n->aux == CC_NE) ? 1 : 0;
                    n->op    = OP_CONST;
                    n->flags = FLAG_PURE | FLAG_BOOL | (r ? FLAG_NONNEG : 0);
                    n->in0   = WIRE_NONE;
                    n->in1   = WIRE_NONE;
                    n->imm   = (int32_t)cf_add_const(r);
                    g_cf.stat_const_fold++;
                    goto node_done;
                }
            }
        }

        /* --- Constant Folding (FSQRT/FFLOOR on constants) --- */
        /* FMIN/FMAX on two constants are handled by the binary-FP fold above. */
        if ((op == OP_FSQRT || op == OP_FFLOOR) && n->in0 != WIRE_NONE) {
            const Node *a0 = &g_cf.nodes[n->in0];
            if (a0->op == OP_CONST && (a0->flags & FLAG_FLOAT) &&
                ((n->flags ^ a0->flags) & FLAG_F32) == 0) {
                bool is_f32 = (n->flags & FLAG_F32) != 0;
                if (is_f32) {
                    uint32_t ab = (uint32_t)g_cf.consts[a0->imm];
                    float a = 0.0f;
                    memcpy(&a, &ab, 4);
                    if (op == OP_FSQRT && !(a < 0.0f) && a == a) {
                        float r = (float)sqrt((double)a);
                        uint32_t rb = 0;
                        memcpy(&rb, &r, 4);
                        fold_to_fp_const(n, (uint64_t)rb, true);
                        op = OP_CONST;
                    } else if (op == OP_FFLOOR && a == a &&
                               !isinf(a)) {
                        float r = floorf(a);
                        uint32_t rb = 0;
                        memcpy(&rb, &r, 4);
                        fold_to_fp_const(n, (uint64_t)rb, true);
                        op = OP_CONST;
                    }
                } else {
                    uint64_t ab = (uint64_t)g_cf.consts[a0->imm];
                    double a = 0.0;
                    memcpy(&a, &ab, 8);
                    if (op == OP_FSQRT && !(a < 0.0) && a == a) {
                        double r = sqrt(a);
                        uint64_t rb = 0;
                        memcpy(&rb, &r, 8);
                        fold_to_fp_const(n, rb, false);
                        op = OP_CONST;
                    } else if (op == OP_FFLOOR && a == a &&
                               !isinf(a)) {
                        double r = floor(a);
                        uint64_t rb = 0;
                        memcpy(&rb, &r, 8);
                        fold_to_fp_const(n, rb, false);
                        op = OP_CONST;
                    }
                }
            }
        }

        /* --- Constant Folding (Unary FP FNEG / FABS) --- */
        if ((op == OP_FNEG || op == OP_FABS) && n->in0 != WIRE_NONE &&
            g_cf.nodes[n->in0].op == OP_CONST && (g_cf.nodes[n->in0].flags & FLAG_FLOAT)) {
            uint64_t bits = (uint64_t)g_cf.consts[g_cf.nodes[n->in0].imm];
            uint64_t sbit = (n->flags & FLAG_F32) ? 0x80000000ULL : 0x8000000000000000ULL;
            bits = (op == OP_FNEG) ? (bits ^ sbit) : (bits & ~sbit);
            n->op  = OP_CONST;
            n->in0 = WIRE_NONE;
            n->imm = (int32_t)cf_add_const((int64_t)bits);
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
            n->imm   = (int32_t)cf_add_const(r);
            g_cf.stat_const_fold++;
            goto node_done;
        }

        /* Width-extension elimination via known value range & narrowing-over-wider bypass */
        if (vw_is_ext(op) && n->in0 != WIRE_NONE) {
            if (op == OP_UXTB || op == OP_SXTB) {
                while (n->in0 >= bb_start) {
                    uint8_t iop = g_cf.nodes[n->in0].op;
                    if ((iop == OP_UXTH || iop == OP_SXTH || iop == OP_UXTW || iop == OP_SXTW) &&
                        g_cf.nodes[n->in0].in0 != WIRE_NONE) {
                        n->in0 = resolve_copy(g_cf.nodes[n->in0].in0);
                    } else break;
                }
            } else if (op == OP_UXTH || op == OP_SXTH) {
                while (n->in0 >= bb_start) {
                    uint8_t iop = g_cf.nodes[n->in0].op;
                    if ((iop == OP_UXTW || iop == OP_SXTW) && g_cf.nodes[n->in0].in0 != WIRE_NONE) {
                        n->in0 = resolve_copy(g_cf.nodes[n->in0].in0);
                    } else break;
                }
            }
            uint8_t iw = s_val_width[n->in0];
            bool red = g_cf.nodes[n->in0].op == op ||
                       (op == OP_UXTB && (iw & VW_U8))  || (op == OP_SXTB && (iw & VW_I8))  ||
                       (op == OP_UXTH && (iw & VW_U16)) || (op == OP_SXTH && (iw & VW_I16)) ||
                       (op == OP_UXTW && (iw & VW_U32)) || (op == OP_SXTW && (iw & VW_I32));
            if (red) {
                n->op = OP_COPY;
                g_cf.stat_const_fold++;
                goto node_done;
            }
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
                n->imm   = (int32_t)cf_add_const(r);
                g_cf.stat_const_fold++;
                goto node_done;
            }
        }

        /* --- Algebraic Identities & Strength Reduction --- */
        if (op == OP_ADD) {
            if (k1 && c1 == 0) { n->op = OP_COPY; n->in1 = WIRE_NONE; goto node_done; }
            if (k0 && c0 == 0) { n->op = OP_COPY; n->in0 = n->in1; n->in1 = WIRE_NONE; goto node_done; }
            /* Canonicalize constant to right operand */
            if (k0 && !k1) { uint16_t t = n->in0; n->in0 = n->in1; n->in1 = t; c1 = c0; k1 = true; }
            if (k1 && opt_addsub_imm_ok(c1)) {
                n->op  = OP_ADD_IMM;
                n->in1 = WIRE_NONE;
                n->imm = (int32_t)c1;
                goto vn_check;
            }
            if (k1 && c1 < 0 && c1 != INT64_MIN && opt_addsub_imm_ok(-c1)) {
                n->op  = OP_SUB_IMM;
                n->in1 = WIRE_NONE;
                n->imm = (int32_t)(-c1);
                goto vn_check;
            }
        } else if (op == OP_SUB) {
            if (k1 && c1 == 0) { n->op = OP_COPY; n->in1 = WIRE_NONE; goto node_done; }
            if (k1 && opt_addsub_imm_ok(c1)) {
                n->op  = OP_SUB_IMM;
                n->in1 = WIRE_NONE;
                n->imm = (int32_t)c1;
                goto vn_check;
            }
            if (k1 && c1 < 0 && c1 != INT64_MIN && opt_addsub_imm_ok(-c1)) {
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
                    n->imm = (int32_t)cf_add_const(0); n->flags = FLAG_PURE | FLAG_NONNEG;
                    g_cf.stat_const_fold++; goto node_done;
                }
                if (c1 == 1) { n->op = OP_COPY; n->in1 = WIRE_NONE; goto node_done; }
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
            if (c1 == 1) { n->op = OP_COPY; n->in1 = WIRE_NONE; goto node_done; }
            int p2 = is_pow2(c1);
            if (p2 > 0) { n->op = OP_LSR_IMM; n->aux = (uint8_t)p2; n->in1 = WIRE_NONE; goto vn_check; }
        } else if (op == OP_UMOD && k1) {
            int p2 = is_pow2(c1);
            if (p2 >= 0) {
                n->op = OP_AND_IMM; n->in1 = WIRE_NONE;
                n->imm = (int32_t)cf_add_const(c1 - 1);
                n->flags |= FLAG_NONNEG;
                op = OP_AND_IMM;
                goto and_imm_fold;
            }
        } else if (op == OP_SHL && k1) {
            if ((c1 & 63) == 0) { n->op = OP_COPY; n->in1 = WIRE_NONE; goto node_done; }
            n->op = OP_SHL_IMM; n->aux = (uint8_t)(c1 & 63); n->in1 = WIRE_NONE; goto node_done;
        } else if (op == OP_ASR && k1) {
            if ((c1 & 63) == 0) { n->op = OP_COPY; n->in1 = WIRE_NONE; goto node_done; }
            n->op = OP_ASR_IMM; n->aux = (uint8_t)(c1 & 63); n->in1 = WIRE_NONE; goto node_done;
        } else if (op == OP_LSR && k1) {
            if ((c1 & 63) == 0) { n->op = OP_COPY; n->in1 = WIRE_NONE; goto node_done; }
            n->op = OP_LSR_IMM; n->aux = (uint8_t)(c1 & 63); n->in1 = WIRE_NONE; goto node_done;
        } else if (op == OP_AND) {
            if (k0 && !k1) { uint16_t t = n->in0; n->in0 = n->in1; n->in1 = t; c1 = c0; k1 = true; }
            if (k1 && (is_pow2(c1 + 1) >= 1 ||
                       (g_cf.target_arch == ARCH_ARM64 &&
                        cf_arm64_encode_logical_imm((uint64_t)c1, true, NULL, NULL, NULL)))) {
                n->op = OP_AND_IMM; n->in1 = WIRE_NONE; n->imm = (int32_t)cf_add_const(c1);
                if (c1 >= 0) n->flags |= FLAG_NONNEG;
                op = OP_AND_IMM;
            }
        } else if (op == OP_CMP && k1 &&
                   (c1 >= 0 && (c1 <= 4095 || ((c1 & 4095) == 0 && c1 <= 61440)))) {
            n->op  = OP_CMP_IMM;
            n->in1 = WIRE_NONE;
            n->imm = (int32_t)c1;
            goto node_done;
        }

    and_imm_fold:
        if (op == OP_AND_IMM && n->in0 != WIRE_NONE) {
            uint64_t mask = (uint64_t)g_cf.consts[n->imm];
            while (n->in0 >= bb_start) {
                uint8_t iop = g_cf.nodes[n->in0].op;
                bool ok = (mask <= 0xFFULL && vw_is_ext(iop)) ||
                          (mask <= 0xFFFFULL && (iop == OP_SXTH || iop == OP_UXTH || iop == OP_SXTW || iop == OP_UXTW)) ||
                          (mask <= 0xFFFFFFFFULL && (iop == OP_SXTW || iop == OP_UXTW));
                if (ok && g_cf.nodes[n->in0].in0 != WIRE_NONE) {
                    n->in0 = resolve_copy(g_cf.nodes[n->in0].in0);
                } else break;
            }
            uint8_t iw = s_val_width[n->in0];
            if ((mask == 0xFFULL && (iw & VW_U8)) ||
                (mask == 0xFFFFULL && (iw & VW_U16)) ||
                (mask == 0xFFFFFFFFULL && (iw & VW_U32))) {
                n->op = OP_COPY;
                g_cf.stat_const_fold++;
                goto node_done;
            }
            goto vn_check;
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
        if (op == OP_BR_CMP && k0 && !k1 && c0 == 0 && (n->aux == CC_EQ || n->aux == CC_NE)) {
            n->op  = (n->aux == CC_EQ) ? OP_BRZ : OP_BRNZ;
            n->aux = 0;
            n->in0 = n->in1;
            n->in1 = WIRE_NONE;
            op = n->op;
        }
        if (op == OP_BR_CMP && k1 && c1 >= 0 && (c1 <= 4095 || ((c1 & 4095) == 0 && c1 <= 61440))) {
            n->op   = OP_BR_CMP_IMM;
            n->in1  = WIRE_NONE;
            n->next = (uint16_t)c1;
            op = n->op;
        }
        if (op == OP_BR_CMP_IMM && k0) {
            bool taken = eval_cmp(n->aux, c0, (int64_t)(uint16_t)n->next) != 0;
            n->op  = taken ? OP_JMP : OP_NOP;
            n->in0 = WIRE_NONE;
            g_cf.stat_const_fold++;
            continue;
        }

        /* --- Fused Compare-and-Branch (BRZ / BRNZ of CMP / CMP_IMM / FCMP in same BB) --- */
        if ((op == OP_BRZ || op == OP_BRNZ) && n->in0 != WIRE_NONE) {
            uint16_t cw = n->in0;
            bool invert = false;
            /* Look through a slot written earlier in this BB: `t = cmp; ... if (t)`
             * is the shape a boolean function's inlined return value takes. */
            const Node *rd = &g_cf.nodes[cw];
            /* Only a write from *before* this read may be forwarded: the read
             * happened earlier in linear order and observed the old slot. */
            if (rd->op == OP_FFLOP_RD && rd->imm >= 0 && rd->imm < MAX_LOCALS &&
                flop_epoch[rd->imm] == cur_epoch &&
                flop_val[rd->imm] != WIRE_NONE && flop_val_pos[rd->imm] < cw)
                cw = flop_val[rd->imm];
            /* Strip boolean normalisation: (x != 0) is x, (x == 0) inverts. */
            for (;;) {
                const Node *bn = &g_cf.nodes[cw];
                if (bn->op != OP_CMP_IMM || bn->imm != 0 ||
                    (bn->aux != CC_NE && bn->aux != CC_EQ)) break;
                if (bn->aux == CC_EQ) invert = !invert;
                cw = bn->in0;
            }
            if (cw >= bb_start && cw != n->in0) {
                n->in0 = cw;
                if (invert) n->op = (n->op == OP_BRZ) ? OP_BRNZ : OP_BRZ;
            }
            op = n->op;
            Node *cn = &g_cf.nodes[n->in0];
            if (n->in0 >= bb_start) {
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
        }
        /* Canonicalize (x == 0) / (x != 0) branch-compare-imm into OP_BRZ / OP_BRNZ (cbz / tbz) */
        if (op == OP_BR_CMP_IMM && n->next == 0 && (n->aux == CC_EQ || n->aux == CC_NE)) {
            n->op  = (n->aux == CC_EQ) ? OP_BRZ : OP_BRNZ;
            n->aux = 0;
            n->in1 = WIRE_NONE;
            op = n->op;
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
                goto node_done;
            }
            Node *cn = &g_cf.nodes[n->in2];
            if (cn->op == OP_FCMP && (n->flags & FLAG_FLOAT) &&
                !(g_cf.cli_flags & CLI_VERILOG)) {
                uint16_t a = cn->in0, b = cn->in1, t = n->in0, f = n->in1;
                uint8_t cc = cn->aux;
                if (cc == CC_LT || cc == CC_LE) {
                    if (same_fp_val(t, a, bb_start) && same_fp_val(f, b, bb_start)) {
                        n->op = OP_FMIN; n->in0 = a; n->in1 = b; n->in2 = WIRE_NONE;
                        g_cf.stat_const_fold++; goto node_done;
                    }
                    if (same_fp_val(t, b, bb_start) && same_fp_val(f, a, bb_start)) {
                        n->op = OP_FMAX; n->in0 = b; n->in1 = a; n->in2 = WIRE_NONE;
                        g_cf.stat_const_fold++; goto node_done;
                    }
                    /* Chained clamp: (v < lo) ? lo : fmin(hi, v) -> fmax(lo, fmin(hi, v)) when lo <= hi */
                    double lo = 0.0, hi = 0.0;
                    if (same_fp_val(t, b, bb_start) && f >= bb_start &&
                        g_cf.nodes[f].op == OP_FMIN && same_fp_val(g_cf.nodes[f].in1, a, bb_start) &&
                        is_fp_const_val(b, &lo) && is_fp_const_val(g_cf.nodes[f].in0, &hi) && lo <= hi) {
                        n->op = OP_FMAX; n->in0 = t; n->in1 = f; n->in2 = WIRE_NONE;
                        g_cf.stat_const_fold++; goto node_done;
                    }
                } else if (cc == CC_GT || cc == CC_GE) {
                    if (same_fp_val(t, a, bb_start) && same_fp_val(f, b, bb_start)) {
                        n->op = OP_FMAX; n->in0 = a; n->in1 = b; n->in2 = WIRE_NONE;
                        g_cf.stat_const_fold++; goto node_done;
                    }
                    if (same_fp_val(t, b, bb_start) && same_fp_val(f, a, bb_start)) {
                        n->op = OP_FMIN; n->in0 = b; n->in1 = a; n->in2 = WIRE_NONE;
                        g_cf.stat_const_fold++; goto node_done;
                    }
                    double lo = 0.0, hi = 0.0;
                    if (same_fp_val(t, b, bb_start) && f >= bb_start &&
                        g_cf.nodes[f].op == OP_FMAX && same_fp_val(g_cf.nodes[f].in1, a, bb_start) &&
                        is_fp_const_val(b, &hi) && is_fp_const_val(g_cf.nodes[f].in0, &lo) && lo <= hi) {
                        n->op = OP_FMIN; n->in0 = t; n->in1 = f; n->in2 = WIRE_NONE;
                        g_cf.stat_const_fold++; goto node_done;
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
                    goto node_done;
                }
                n->op  = OP_MUX_CMP_IMM;
                n->aux = cn->aux;
                n->in2 = cn->in0;
                n->imm = cn->imm;
                goto node_done;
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
            uint8_t hit_ext = 0;
            for (int c = 0; c < lc_cnt; c++) {
                if (!mem_base_same(lc_base[c], n->in0) || lc_idx[c] != n->in1 ||
                    lc_imm[c] != n->imm) continue;
                if (lc_aux[c] == n->aux) { hit = c; break; }
                /* Sub-width forward: a narrower integer load that starts at the
                 * same address reads the low bytes of the wider stored value
                 * (little-endian targets).  Re-extend so the load keeps its own
                 * signedness instead of inheriting the store's. */
                uint8_t lk = MEM_AUX_KIND(n->aux), sk = MEM_AUX_KIND(lc_aux[c]);
                if (lk > MEM_I64 || sk > MEM_I64) continue; /* integer accesses only */
                if (cf_mem_width(lk) > cf_mem_width(sk)) continue;
                switch (lk) {
                case MEM_I8:  hit_ext = OP_SXTB; break;
                case MEM_U8:  hit_ext = OP_UXTB; break;
                case MEM_I16: hit_ext = OP_SXTH; break;
                case MEM_U16: hit_ext = OP_UXTH; break;
                case MEM_I32: hit_ext = OP_SXTW; break;
                case MEM_U32: hit_ext = OP_UXTW; break;
                default: continue;
                }
                hit = c; break;
            }
            if (hit >= 0) {
                if (hit_ext) {
                    n->op    = hit_ext;
                    n->flags = FLAG_PURE | ((hit_ext == OP_UXTB || hit_ext == OP_UXTH ||
                                            hit_ext == OP_UXTW) ? FLAG_NONNEG : 0);
                    n->aux   = 0;
                    n->imm   = 0;
                } else {
                    n->op  = OP_COPY;
                }
                n->in0 = lc_wire[hit];
                n->in1 = WIRE_NONE;
                n->in2 = WIRE_NONE;
                g_cf.stat_const_fold++;
                goto node_done;
            }
            if (lc_cnt < 16) {
                lc_wire[lc_cnt] = (uint16_t)i;
                lc_base[lc_cnt] = n->in0;
                lc_idx[lc_cnt]  = n->in1;
                lc_imm[lc_cnt]  = n->imm;
                lc_aux[lc_cnt]  = n->aux;
                lc_cnt++;
            }
            goto node_done;
        }

    vn_check:
        /* --- Per-BB Local Value Numbering (Pure Expression CSE) --- */
        op = n->op;
        if (is_vn_eligible(n)) {
            uint32_t max_dist = (op == OP_CONST || op == OP_GLOB_ADDR || op == OP_STACK_ADDR ||
                                 op == OP_VA_BASE) ? 18u : 36u;
            uint8_t fmask = n->flags & (FLAG_FLOAT | FLAG_F32);
            int hit = -1;
            for (int v = vn_cnt - 1; v >= 0; v--) {
                uint16_t ew = vn_wire[v];
                /* vn_wire is only ever appended in increasing node order (and
                 * snapshots copy such a prefix), so the oldest entries are at
                 * the front: once one is out of range, all earlier are too. */
                if (i - ew > max_dist) break;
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
                goto node_done;
            }
            if (vn_cnt < 48) {
                vn_wire[vn_cnt++] = (uint16_t)i;
            } else {
                memmove(vn_wire, vn_wire + 1, 47 * sizeof(uint16_t));
                vn_wire[47] = (uint16_t)i;
            }
        }
    node_done:
        s_val_width[i] = opt_eval_width(i, slot_width);
    }
}

static CF_SCRATCH(uint16_t, s_dsp_uses, MAX_NODES);

static void pass_dsp_fusion(const IPCore *core) {
    uint32_t start = core->start_node, end = core->end_node;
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
        } else if (!core->no_fp_contract && n->op == OP_FADD) {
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
        } else if (!core->no_fp_contract && n->op == OP_FSUB) {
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
    if (cf_op_is_atomic(op)) return true;
    /* Inline assembly emits raw bytes (OP_ASM_BYTES) and physical-register
     * staging (OP_X86_ASM_STAGE/STORE) with no data-flow consumers: the
     * ordering is positional.  Without this they are pruned as unused and the
     * asm statement silently disappears. */
    if (cf_op_is_inline_asm(op)) return true;
    switch (op) {
    case OP_MEM_ST:
    case OP_MEM_BLOCK:
    case OP_VSTORE:
    case OP_X87:
    case OP_LABEL:
    case OP_JMP:
    case OP_JMP_IND:
    case OP_SWITCH_TBL:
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
    case OP_TLS_ADDR: case OP_COMPILER_BARRIER: case OP_BREAKPOINT: case OP_ASM_FIXED:
        return true;
    default:
        return false;
    }
}

/* Worklist state for pass_dce().  The old implementation recomputed the whole
 * core (two full scans) once per fixed-point round: a loop back-edge can carry
 * a value from a later node to an earlier one, so a single backward sweep is
 * not enough, and the number of rounds is unbounded.  The worklist computes
 * the identical least fixed point in O(nodes + edges): when a node becomes
 * live its inputs are pushed, and when a Flip-Flop slot becomes live every
 * OP_FFLOP_WR writing it is pushed.  `wr_next` links the writes of one slot,
 * built in the same pass that clears the flags. */
static uint32_t s_dce_wr_head[MAX_LOCALS];
static CF_SCRATCH(uint32_t, s_dce_wr_next, MAX_NODES);
static CF_SCRATCH(uint32_t, s_dce_stack, MAX_NODES);

static void pass_dce(uint32_t start, uint32_t end) {
    /* Exact fixed-point DCE including dead Flip-Flop store elimination:
     * OP_FFLOP_WR(slot) is only live if at least one live OP_FFLOP_RD(slot) exists! */
    uint8_t flop_live[MAX_LOCALS];
    memset(flop_live, 0, sizeof(flop_live));
    for (int k = 0; k < MAX_LOCALS; k++) s_dce_wr_head[k] = WIRE_NONE;

    uint32_t sp = 0;
    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        n->flags &= (uint8_t)~(FLAG_LIVE | FLAG_DEAD);
        s_dce_wr_next[i] = WIRE_NONE;
        if (n->op == OP_FFLOP_WR && n->imm >= 0 && n->imm < MAX_LOCALS) {
            s_dce_wr_next[i]  = s_dce_wr_head[n->imm];
            s_dce_wr_head[n->imm] = i;
        }
        if (is_side_effect_root(n->op) || cf_mem_is_volatile(n)) {
            n->flags |= FLAG_LIVE;
            s_dce_stack[sp++] = i;
        }
    }

    while (sp > 0) {
        uint32_t i = s_dce_stack[--sp];
        Node *n = &g_cf.nodes[i];

        if (n->op == OP_FFLOP_RD && n->imm >= 0 && n->imm < MAX_LOCALS && !flop_live[n->imm]) {
            flop_live[n->imm] = 1;
            for (uint32_t w = s_dce_wr_head[n->imm]; w != WIRE_NONE; w = s_dce_wr_next[w]) {
                if (!(g_cf.nodes[w].flags & FLAG_LIVE)) {
                    g_cf.nodes[w].flags |= FLAG_LIVE;
                    s_dce_stack[sp++] = w;
                }
            }
        }
        if (n->in0 != WIRE_NONE && !(g_cf.nodes[n->in0].flags & FLAG_LIVE)) {
            g_cf.nodes[n->in0].flags |= FLAG_LIVE;
            s_dce_stack[sp++] = n->in0;
        }
        if (n->in1 != WIRE_NONE && !(g_cf.nodes[n->in1].flags & FLAG_LIVE)) {
            g_cf.nodes[n->in1].flags |= FLAG_LIVE;
            s_dce_stack[sp++] = n->in1;
        }
        if (n->in2 != WIRE_NONE && !(g_cf.nodes[n->in2].flags & FLAG_LIVE)) {
            g_cf.nodes[n->in2].flags |= FLAG_LIVE;
            s_dce_stack[sp++] = n->in2;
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
    uint8_t caller_live_int[MAX_LOCALS];
    memset(caller_live_int, 0, sizeof(caller_live_int));
    uint32_t caller_int_cnt = 0;
    for (uint32_t ci = start; ci < end; ci++) {
        const Node *cn = &g_cf.nodes[ci];
        if (!(cn->flags & FLAG_DEAD) && (cn->op == OP_FFLOP_RD || cn->op == OP_FFLOP_WR) &&
            !caller->slots[cn->imm].is_fp && !caller_live_int[cn->imm]) {
            caller_live_int[cn->imm] = 1;
            caller_int_cnt++;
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
            uint32_t new_int_slots = 0, new_slots_total = 0;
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
                if (caller_int_cnt + new_int_slots > limit) reg_ok = false;
            } else if ((g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_RV64) &&
                       cal_span > 96 && new_int_slots > 4 &&
                       caller_int_cnt + new_int_slots > ((g_cf.target_arch == ARCH_ARM64) ? 16u : 12u)) {
                reg_ok = false;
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

    if (g_cf.target_arch == ARCH_X64 && !(g_cf.cli_flags & CLI_PIC)) {
        /* x86-64: Check which OP_GLOB_ADDR nodes are used EXCLUSIVELY as in0 of MEM_LD/MEM_ST.
         * Disabled for PIC: one hoisted base plus constant offsets is invalid once
         * a global can be interposed (or copied into the executable). */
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

static void pass_sibling_tail_calls(IPCore *core, uint32_t cid) {
    if ((g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) ||
        (g_cf.cli_flags & (CLI_VERILOG | CLI_GPU_RUN | CLI_GPU_DUMP))) {
        return;
    }
    if (core->local_mem_bytes != 0 || core->dynamic_stack || core->uses_va_start ||
        core->label_addresses || cf_core_has_quad_abi(core)) {
        return;
    }
    uint32_t start = core->start_node, end = core->end_node;
    if (end <= start) return;

    uint32_t pending_args[MAX_CALL_ARGS];
    uint32_t n_pending = 0;
    bool changed = false;
    bool caller_void = (core->ret_type.base == TY_VOID && core->ret_type.ptr_depth == 0);
    bool caller_fp   = ty_is_float(core->ret_type);
    bool caller_f32  = ty_is_f32(core->ret_type);
    uint32_t caller_sz = caller_void ? 0u : cf_type_size(core->ret_type);
    bool caller_uns  = caller_void ? false : ty_is_unsigned(core->ret_type);
    uint32_t max_int_reg = (g_cf.target_arch == ARCH_X64) ? 6u : 8u;

    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
        uint8_t op = n->op;
        if (op == OP_LABEL || op == OP_JMP || op == OP_JMP_IND || op == OP_SWITCH_TBL || is_opt_branch(op)) {
            n_pending = 0;
            continue;
        }
        if (op == OP_ARG) {
            if (n_pending < MAX_CALL_ARGS) pending_args[n_pending++] = i;
            continue;
        }
        if (op == OP_EXTERN_CALL || op == OP_CALL_IND || op == OP_CORE_TAIL) {
            n_pending = 0;
            continue;
        }
        if (op != OP_CORE_CALL) continue;

        uint32_t cur_pending = n_pending;
        n_pending = 0;

        uint32_t callee_id = (uint32_t)n->imm;
        if (callee_id == cid || callee_id >= g_cf.core_count) continue;
        const IPCore *callee = &g_cf.cores[callee_id];
        if (!callee->is_defined || callee->is_variadic ||
            cf_preemptible_function(callee) || cf_core_has_quad_abi(callee)) {
            continue;
        }
        if (n->in2 != WIRE_NONE || n->next != 0) continue;

        bool callee_void = (callee->ret_type.base == TY_VOID && callee->ret_type.ptr_depth == 0);
        if (caller_void != callee_void) continue;
        if (!caller_void) {
            if (caller_fp != ty_is_float(callee->ret_type) ||
                caller_f32 != ty_is_f32(callee->ret_type) ||
                caller_sz != cf_type_size(callee->ret_type) ||
                caller_uns != ty_is_unsigned(callee->ret_type)) {
                continue;
            }
        }

        uint32_t ret_idx = i + 1u;
        while (ret_idx < end &&
               ((g_cf.nodes[ret_idx].flags & FLAG_DEAD) || g_cf.nodes[ret_idx].op == OP_NOP)) {
            ret_idx++;
        }
        if (ret_idx >= end || g_cf.nodes[ret_idx].op != OP_RET) continue;
        Node *rn = &g_cf.nodes[ret_idx];
        if (caller_void) {
            if (rn->in0 != WIRE_NONE) continue;
        } else {
            if (rn->in0 != (uint16_t)i) continue;
        }

        if (cur_pending != (uint32_t)n->aux) continue;
        bool regs_ok = true;
        for (uint32_t a = 0; a < cur_pending; a++) {
            const Node *an = &g_cf.nodes[pending_args[a]];
            if (an->next != 0xFFFFu || (an->aux & ARG_QUAD)) { regs_ok = false; break; }
            uint32_t limit = (an->flags & FLAG_FLOAT) ? 8u : max_int_reg;
            if ((uint32_t)an->aux >= limit) { regs_ok = false; break; }
        }
        if (!regs_ok) continue;

        n->op = OP_CORE_TAIL;
        rn->in0 = WIRE_NONE;
        rn->flags |= FLAG_DEAD;
        changed = true;
    }

    if (changed) {
        uint8_t calls = 0;
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            if (n->op == OP_CORE_CALL || n->op == OP_EXTERN_CALL ||
                n->op == OP_CALL_IND || n->op == OP_TLS_ADDR) {
                calls = 1;
                break;
            }
        }
        core->has_calls = calls;
    }
}

static bool cf_opt_skip_pass(const char *list, const char *name) {
    if (!list || !*list || !name) return false;
    size_t nl = strlen(name);
    for (const char *p = list; *p; ) {
        const char *q = strchr(p, ',');
        size_t n = q ? (size_t)(q - p) : strlen(p);
        if (n == nl && !strncmp(p, name, n)) return true;
        p = q ? q + 1 : p + strlen(p);
    }
    return false;
}

void cf_opt_netlist(void) {
    cf_ir_validate("pre-opt");
    g_cf.stat_const_fold  = 0;
    g_cf.stat_dsp_fusions = 0;
    g_cf.stat_dead_pruned = 0;
    g_cf.stat_nodes_live  = 0;

    /* Per-pass timing, off unless CF_OPT_TRACE is set.  Kept in the compiler
     * because compile time is a first-class metric here: when a pass is made
     * faster the next one simply becomes the hot spot, and guessing which one
     * wastes more time than these four counters cost. */
    enum { P_CAS, P_SROA, P_TAIL, P_IFC, P_IDIOM, P_DIV, P_DSP, P_DCE,
           P_INLINE, P_LICM, P_PEEL, P_HOIST, P_OUTLINE, P_CFG, P_NULL, P_RANGE,
           P_SWT, P_BSINK, P_LSFWD, P_UNROLL, P_TAILCALL, P_CSCAN, P_COUNT };
    static int64_t pass_ns[P_COUNT];
    static const char *pass_names[P_COUNT];
    static int trace = -1;
    if (trace < 0) trace = getenv("CF_OPT_TRACE") != NULL;
    memset(pass_ns, 0, sizeof(pass_ns));

    /* Debug aid: CF_SKIP_PASS=name[,name] runs the pipeline with the named
     * passes disabled, so a miscompile can be bisected to one pass. */
    static const char *skip_list = NULL;
    static bool skip_init = false;
    if (!skip_init) { skip_list = getenv("CF_SKIP_PASS"); skip_init = true; }

#define OPT_PASS(slot, call) do {                                   \
        if (!cf_opt_skip_pass(skip_list, pass_names[slot])) {          \
            int64_t _t0 = trace ? cf_now_ns() : 0;                    \
            call;                                                     \
            if (trace) pass_ns[slot] += cf_now_ns() - _t0;            \
        }                                                             \
    } while (0)
#define OPT_NAME(slot, text) do { pass_names[slot] = (text); } while (0)
    OPT_NAME(P_CAS, "const_and_sr"); OPT_NAME(P_SROA, "sroa");
    OPT_NAME(P_TAIL, "tail_accum");
    OPT_NAME(P_IFC, "if_convert");   OPT_NAME(P_IDIOM, "bit_idioms");
    OPT_NAME(P_DIV, "const_div");    OPT_NAME(P_DSP, "dsp_fusion");
    OPT_NAME(P_DCE, "dce");          OPT_NAME(P_INLINE, "inline");
    OPT_NAME(P_LICM, "licm");        OPT_NAME(P_PEEL, "loop_peel");
    OPT_NAME(P_HOIST, "hoist_globals");
    OPT_NAME(P_OUTLINE, "outline_cold"); OPT_NAME(P_CFG, "cfg_peephole");
    OPT_NAME(P_NULL, "null_checks");
    OPT_NAME(P_RANGE, "contract_ranges");
    OPT_NAME(P_SWT, "switch_tail");   OPT_NAME(P_BSINK, "branch_sink");
    OPT_NAME(P_LSFWD, "loop_store_fwd"); OPT_NAME(P_UNROLL, "loop_unroll");
    OPT_NAME(P_TAILCALL, "sibling_tail"); OPT_NAME(P_CSCAN, "callsite_scan");

    cf_opt_validate_parallel();
    cf_opt_validate_unrolled();
    s_globals_hoisted = false;
    cf_layout_static_bss();
    cf_compute_global_addr_taken();

    if (g_cf.no_opt || getenv("CF_NO_OPT")) {
        cf_ir_validate("post-opt");
        return;
    }

    bool has_result_contracts = false;
    for (uint32_t i = 0; i < g_cf.core_count && !has_result_contracts; i++)
        has_result_contracts = g_cf.cores[i].nullability.returns_nonnull;
    for (uint32_t i = 0; i < g_cf.extern_count && !has_result_contracts; i++)
        has_result_contracts = g_cf.externs[i].nullability.returns_nonnull;

    /* Round 1: Optimize every core so leaf sizes & dead writes are accurate before inlining */
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (!cf_core_has_body(core)) continue;
        core->has_volatile_memory = false;
        for (uint32_t i = core->start_node; i < core->end_node; i++) {
            if (cf_mem_is_volatile(&g_cf.nodes[i])) {
                core->has_volatile_memory = true;
                break;
            }
        }
        if (core->has_checked_memory || core->has_volatile_memory) {
            /* Preserve checked and volatile accesses on their original paths. */
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
            continue;
        }
        OPT_PASS(P_NULL, pass_null_checks(core, has_result_contracts));
        OPT_PASS(P_CAS, pass_const_and_sr(core->start_node, core->end_node, core->num_params));
        if (!core->label_addresses) {
            bool sroa_ch = false;
            OPT_PASS(P_SROA, sroa_ch = pass_sroa(core));
            if (sroa_ch) {
                OPT_PASS(P_CAS, pass_const_and_sr(core->start_node, core->end_node, core->num_params));
            }
        }
        if (core->label_addresses) {
            /* Address-taken labels keep their identity and can have indirect
             * predecessors. Restrict these functions to local rewrites. */
            OPT_PASS(P_DSP, pass_dsp_fusion(core));
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
            continue;
        }
        OPT_PASS(P_RANGE, pass_contract_ranges(core));
        bool tailed = false;
        OPT_PASS(P_TAIL, tailed = pass_tail_accum_loop(c));
        if (tailed) {
            OPT_PASS(P_CAS, pass_const_and_sr(core->start_node, core->end_node, core->num_params));
        }
        for (int it = 0; it < 4; it++) {
            bool conv = false;
            OPT_PASS(P_CFG, pass_cfg_peephole(core));
        OPT_PASS(P_SWT, pass_switch_tail_dup(core));
            OPT_PASS(P_IFC, conv = pass_if_convert(core));
            if (!conv) break;
            OPT_PASS(P_CAS, pass_const_and_sr(core->start_node, core->end_node, core->num_params));
        }
        bool _idiom = false;
        OPT_PASS(P_IDIOM, _idiom = pass_recognize_bit_idioms(core));
        if (_idiom) {
            OPT_PASS(P_CAS, pass_const_and_sr(core->start_node, core->end_node, core->num_params));
        }
        bool _div = false;
        OPT_PASS(P_DIV, _div = pass_expand_const_div(core));
        if (_div) {
            OPT_PASS(P_CAS, pass_const_and_sr(core->start_node, core->end_node, core->num_params));
        }
        OPT_PASS(P_DSP, pass_dsp_fusion(core));
        OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
        OPT_PASS(P_CFG, pass_cfg_peephole(core));
        OPT_PASS(P_SWT, pass_switch_tail_dup(core));
    }

    /* Round 2: Multi-round inlining (bottom-up up to 2 rounds) & re-optimize expanded callers */
    for (int inl_round = 0; inl_round < 2; inl_round++) {
        invalidate_callsite_counts();
        bool any_inlined = false;
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            IPCore *core = &g_cf.cores[c];
            if (!cf_core_has_body(core) || core->label_addresses || core->has_volatile_memory ||
                (core->has_checked_memory && !core->checked_scalar_inline)) continue;
            bool inlined = false;
            OPT_PASS(P_INLINE, inlined = inline_into_core(c));
            if (inlined) {
                any_inlined = true;
                if (core->has_checked_memory) {
                    OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
                    continue;
                }
                OPT_PASS(P_CAS, pass_const_and_sr(core->start_node, core->end_node, core->num_params));
                bool sroa_ch = false;
                OPT_PASS(P_SROA, sroa_ch = pass_sroa(core));
                if (sroa_ch) {
                    OPT_PASS(P_CAS, pass_const_and_sr(core->start_node, core->end_node, core->num_params));
                }
                OPT_PASS(P_RANGE, pass_contract_ranges(core));
                for (int it = 0; it < 4; it++) {
                    bool conv = false;
                    OPT_PASS(P_CFG, pass_cfg_peephole(core));
        OPT_PASS(P_SWT, pass_switch_tail_dup(core));
            OPT_PASS(P_IFC, conv = pass_if_convert(core));
                    if (!conv) break;
                    OPT_PASS(P_CAS, pass_const_and_sr(core->start_node, core->end_node, core->num_params));
                }
                bool _idiom = false;
        OPT_PASS(P_IDIOM, _idiom = pass_recognize_bit_idioms(core));
        if (_idiom) {
                    OPT_PASS(P_CAS, pass_const_and_sr(core->start_node, core->end_node, core->num_params));
                }
                bool _div = false;
        OPT_PASS(P_DIV, _div = pass_expand_const_div(core));
        if (_div) {
                    OPT_PASS(P_CAS, pass_const_and_sr(core->start_node, core->end_node, core->num_params));
                }
                OPT_PASS(P_DSP, pass_dsp_fusion(core));
                OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
                OPT_PASS(P_CFG, pass_cfg_peephole(core));
        OPT_PASS(P_SWT, pass_switch_tail_dup(core));
            }
        }
        if (!any_inlined) break;
    }

    /* Prune dead static cores whose callsites were all inlined (non-batched native targets only) */
    if (!g_cf.object_ir_batched && !cf_target_gpu() &&
        !(g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL | CLI_GPU_RUN | CLI_GPU_DUMP)) &&
        g_cf.target_arch != ARCH_WASM) {
        invalidate_callsite_counts();
        OPT_PASS(P_CSCAN, rebuild_callsite_counts());
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            IPCore *core = &g_cf.cores[c];
            if (!cf_core_has_body(core) || !core->is_static || s_core_addr_taken[c]) continue;
            if ((int32_t)c == g_cf.main_core_id || (int32_t)c == g_cf.init_core_id) continue;
            if (strncmp(core->name, "__cf_par_", 9) == 0) continue;
            if (s_callsite_cnt[c] == 0 && !cf_function_gc_is_explicit_root(core->name)) {
                core->start_node = core->end_node = 0;
            }
        }
    }

    /* Round 3: General LICM, global base hoisting & cold loop-exit outlining */
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (!cf_core_has_body(core) || core->label_addresses ||
            core->has_checked_memory || core->has_volatile_memory) continue;
        bool _bsink = false;
        OPT_PASS(P_BSINK, _bsink = pass_branch_sink(core));
        if (_bsink) {
            OPT_PASS(P_CAS, pass_const_and_sr(core->start_node, core->end_node, core->num_params));
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
        }
        bool _lsfwd = false;
        OPT_PASS(P_LSFWD, _lsfwd = pass_loop_store_forward(core));
        if (_lsfwd) {
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
        }
        bool licm = false;
        OPT_PASS(P_LICM, licm = pass_licm(core));
        if (licm) {
            OPT_PASS(P_CAS, pass_const_and_sr(core->start_node, core->end_node, core->num_params));
            OPT_PASS(P_DSP, pass_dsp_fusion(core));
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
        }
        bool _unroll = false;
        OPT_PASS(P_UNROLL, _unroll = pass_loop_unroll(core));
        if (_unroll) {
            OPT_PASS(P_CAS, pass_const_and_sr(core->start_node, core->end_node, core->num_params));
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
        }
        bool peeled = false;
        OPT_PASS(P_PEEL, peeled = pass_loop_entry_peel(core));
        if (peeled) {
            OPT_PASS(P_CAS, pass_const_and_sr(core->start_node, core->end_node, core->num_params));
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
        }
        OPT_PASS(P_HOIST, pass_hoist_global_addrs(core));
        OPT_PASS(P_OUTLINE, pass_outline_cold_exits(core));
        OPT_PASS(P_CFG, pass_cfg_peephole(core));
        OPT_PASS(P_SWT, pass_switch_tail_dup(core));
        OPT_PASS(P_TAILCALL, pass_sibling_tail_calls(core, c));
    }

    if (trace) {
        fprintf(stderr, "[opt]");
        for (int i = 0; i < P_COUNT; i++) {
            if (pass_names[i] && pass_ns[i] > 0)
                fprintf(stderr, " %s=%.3f", pass_names[i], (double)pass_ns[i] / 1e6);
        }
        fprintf(stderr, " ms\n");
    }
#undef OPT_PASS
#undef OPT_NAME
}

#ifdef CF_EMBED
const CfScratch cf_scratch_opt[] = {
    CF_SCRATCH_ENTRY(s_opt_lbl_uses),
    CF_SCRATCH_ENTRY(s_opt_lbl_pos),
    CF_SCRATCH_ENTRY(s_min_branch_pos),
    CF_SCRATCH_ENTRY(s_val_width),
    CF_SCRATCH_ENTRY(s_flop_epoch),
    CF_SCRATCH_ENTRY(s_dsp_uses),
    CF_SCRATCH_ENTRY(s_dce_wr_next),
    CF_SCRATCH_ENTRY(s_dce_stack),
    CF_SCRATCH_ENTRY(g_cf_node_heat),
    CF_SCRATCH_ENTRY(s_inl_buf),
    CF_SCRATCH_ENTRY(s_caller_map),
    CF_SCRATCH_ENTRY(s_cal_map),
    CF_SCRATCH_ENTRY(s_lbl_remap),
    CF_SCRATCH_ENTRY(s_opt_loop_end),
    CF_SCRATCH_ENTRY(s_opt_skip_node),
    CF_SCRATCH_ENTRY(s_ifc_subst),
    CF_SCRATCH_ENTRY(s_ifc_arm_map),
    CF_SCRATCH_ENTRY(s_licm_var_idx),
    CF_SCRATCH_ENTRY(s_licm_imm_off),
    CF_SCRATCH_ENTRY(s_licm_node_h),
    CF_SCRATCH_ENTRY(s_glob_elig),
    CF_SCRATCH_ENTRY(s_glob_ldepth),
    CF_SCRATCH_ENTRY(s_glob_diff),
    CF_SCRATCH_ENTRY(s_cfg_lbl_jmp),
    CF_SCRATCH_ENTRY(s_cfg_lbl_ref),
    {NULL, 0}
};
#endif
