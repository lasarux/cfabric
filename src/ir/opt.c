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
        if (a == 0.0f && b == 0.0f) {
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
        if (a == 0.0f && b == 0.0f) {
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
        if (a == 0.0 && b == 0.0) {
            uint64_t as = 0, bs = 0;
            memcpy(&as, &a, 8);
            memcpy(&bs, &b, 8);
            uint64_t rs = as | bs;
            memcpy(&r, &rs, 8);
        }
        break;
    case OP_FMAX:
        r = a > b ? a : b;
        if (a == 0.0 && b == 0.0) {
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

static void pass_const_and_sr(uint32_t start, uint32_t end, uint8_t num_params, uint16_t num_locals) {
    uint32_t bb_start = start;
    uint16_t nloc = num_locals < MAX_LOCALS ? num_locals : MAX_LOCALS;

    /* Pre-count label uses & positions for Cross-BB Dominating Load-CSE */
    bool has_label = false;
    bool has_fflop_wr = false;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        s_val_width[i] = 0;
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_LABEL) {
            s_opt_lbl_uses[n->imm] = n->aux ? 2 : 0;
            has_label = true;
        } else if (n->op == OP_FFLOP_WR) {
            has_fflop_wr = true;
        }
    }
    if (has_label) {
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            if (n->op == OP_JMP || n->op == OP_BRZ || n->op == OP_BRNZ ||
                n->op == OP_BR_CMP || n->op == OP_BR_CMP_IMM || n->op == OP_BR_FCMP) {
                s_opt_lbl_uses[n->imm]++;
            } else if (n->op == OP_SWITCH_TBL) {
                uint32_t tid = (uint32_t)n->imm;
                s_opt_lbl_uses[g_cf.switch_tables[tid].default_lbl]++;
                uint32_t off = g_cf.switch_tables[tid].entry_offset;
                uint32_t cnt = g_cf.switch_tables[tid].count;
                for (uint32_t k = 0; k < cnt; k++) s_opt_lbl_uses[g_cf.switch_labels[off + k]]++;
            }
        }
    }

    /* Infer guaranteed value widths of non-parameter Flip-Flop slots from all writers */
    uint8_t slot_width[MAX_LOCALS];
    uint8_t slot_saw_wr[MAX_LOCALS];
    if (nloc > 0) {
        memset(slot_saw_wr, 0, nloc);
        for (uint16_t s = 0; s < nloc; s++) {
            slot_width[s] = (s >= num_params) ? VW_ALL : 0;
        }
    }
    if (has_fflop_wr && nloc > num_params) {
        for (int pass = 0; pass < 2; pass++) {
            uint8_t prev_slot_width[MAX_LOCALS];
            bool saw_rd_wr = false;
            if (pass > 0) {
                memcpy(prev_slot_width, slot_width, nloc);
                for (uint16_t s = num_params; s < nloc; s++) {
                    slot_width[s] = slot_saw_wr[s] ? VW_ALL : 0;
                }
            }
            for (uint32_t i = start; i < end; i++) {
                const Node *n = &g_cf.nodes[i];
                if ((n->flags & FLAG_DEAD) || n->op != OP_FFLOP_WR) continue;
                int32_t s = n->imm;
                if (s < (int32_t)num_params || s >= (int32_t)nloc) continue;
                slot_saw_wr[s] = 1;
                uint16_t w = resolve_copy(n->in0);
                uint8_t ww = 0;
                if (w != WIRE_NONE) {
                    const Node *wn = &g_cf.nodes[w];
                    if (!(wn->flags & FLAG_FLOAT)) {
                        if (wn->op == OP_FFLOP_RD && wn->imm >= 0 && wn->imm < (int32_t)nloc) {
                            saw_rd_wr = true;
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
            if (pass == 0 && !saw_rd_wr) break;
        }
    }
    for (uint16_t s = num_params; s < nloc; s++) {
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
    if (nloc > 0) memset(flop_epoch, 0, nloc * sizeof(*flop_epoch));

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
            case OP_NEG:    r = (int64_t)(UINT64_C(0) - (uint64_t)c0); break;
            case OP_BITNOT: r = ~c0; break;
            case OP_LNOT:   r = (c0 == 0) ? 1 : 0; break;
            case OP_ABS:    r = (c0 < 0) ? (int64_t)(UINT64_C(0) - (uint64_t)c0) : c0; break;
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

#include "opt_inline.inc"
#include "opt_ifconv.inc"
#include "opt_licm.inc"
#include "opt_unroll.inc"
#include "opt_sroa.inc"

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

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (core->state != CF_CORE_PRUNED && cf_core_has_body(core) &&
            core->state == CF_CORE_DECLARED) {
            core->state = CF_CORE_SYNTHESIZED;
        }
    }

#define RUN_CAS_IF_DIRTY(cptr) do {                                           \
    if ((cptr)->state != CF_CORE_LOCAL_CLEAN) {                               \
        OPT_PASS(P_CAS, pass_const_and_sr((cptr)->start_node,                 \
                                          (cptr)->end_node,                   \
                                          (cptr)->num_params,                 \
                                          (cptr)->num_locals));               \
        (cptr)->state = CF_CORE_LOCAL_CLEAN;                                  \
    }                                                                         \
} while (0)

    /* Round 1: Optimize every core so leaf sizes & dead writes are accurate before inlining */
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (core->state == CF_CORE_PRUNED || !cf_core_has_body(core)) continue;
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
        RUN_CAS_IF_DIRTY(core);
        if (!core->label_addresses) {
            bool sroa_ch = false;
            OPT_PASS(P_SROA, sroa_ch = pass_sroa(core));
            if (sroa_ch) {
                cf_core_mark_dirty(core);
                RUN_CAS_IF_DIRTY(core);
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
            cf_core_mark_dirty(core);
            RUN_CAS_IF_DIRTY(core);
        }
        for (int it = 0; it < 4; it++) {
            bool conv = false;
            OPT_PASS(P_CFG, pass_cfg_peephole(core));
            OPT_PASS(P_SWT, pass_switch_tail_dup(core));
            OPT_PASS(P_IFC, conv = pass_if_convert(core));
            if (!conv) break;
            cf_core_mark_dirty(core);
            RUN_CAS_IF_DIRTY(core);
        }
        bool _idiom = false;
        OPT_PASS(P_IDIOM, _idiom = pass_recognize_bit_idioms(core));
        if (_idiom) {
            cf_core_mark_dirty(core);
            RUN_CAS_IF_DIRTY(core);
        }
        bool _div = false;
        OPT_PASS(P_DIV, _div = pass_expand_const_div(core));
        if (_div) {
            cf_core_mark_dirty(core);
            RUN_CAS_IF_DIRTY(core);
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
                cf_core_mark_dirty(core);
                if (core->has_checked_memory) {
                    OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
                    continue;
                }
                RUN_CAS_IF_DIRTY(core);
                bool sroa_ch = false;
                OPT_PASS(P_SROA, sroa_ch = pass_sroa(core));
                if (sroa_ch) {
                    cf_core_mark_dirty(core);
                    RUN_CAS_IF_DIRTY(core);
                }
                OPT_PASS(P_RANGE, pass_contract_ranges(core));
                for (int it = 0; it < 4; it++) {
                    bool conv = false;
                    OPT_PASS(P_CFG, pass_cfg_peephole(core));
                    OPT_PASS(P_SWT, pass_switch_tail_dup(core));
                    OPT_PASS(P_IFC, conv = pass_if_convert(core));
                    if (!conv) break;
                    cf_core_mark_dirty(core);
                    RUN_CAS_IF_DIRTY(core);
                }
                bool _idiom = false;
                OPT_PASS(P_IDIOM, _idiom = pass_recognize_bit_idioms(core));
                if (_idiom) {
                    cf_core_mark_dirty(core);
                    RUN_CAS_IF_DIRTY(core);
                }
                bool _div = false;
                OPT_PASS(P_DIV, _div = pass_expand_const_div(core));
                if (_div) {
                    cf_core_mark_dirty(core);
                    RUN_CAS_IF_DIRTY(core);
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
                core->is_defined = 0;
                core->state = CF_CORE_PRUNED;
            }
        }
    }

    /* Round 3: General LICM, global base hoisting & cold loop-exit outlining */
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (core->state == CF_CORE_PRUNED || !cf_core_has_body(core) ||
            core->label_addresses || core->has_checked_memory ||
            core->has_volatile_memory) continue;
        bool _bsink = false;
        OPT_PASS(P_BSINK, _bsink = pass_branch_sink(core));
        if (_bsink) {
            cf_core_mark_dirty(core);
            RUN_CAS_IF_DIRTY(core);
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
        }
        bool _lsfwd = false;
        OPT_PASS(P_LSFWD, _lsfwd = pass_loop_store_forward(core));
        if (_lsfwd) {
            cf_core_mark_dirty(core);
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
        }
        bool licm = false;
        OPT_PASS(P_LICM, licm = pass_licm(core));
        if (licm) {
            cf_core_mark_dirty(core);
            RUN_CAS_IF_DIRTY(core);
            OPT_PASS(P_DSP, pass_dsp_fusion(core));
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
        }
        bool _unroll = false;
        OPT_PASS(P_UNROLL, _unroll = pass_loop_unroll(core));
        if (_unroll) {
            cf_core_mark_dirty(core);
            RUN_CAS_IF_DIRTY(core);
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
        }
        bool peeled = false;
        OPT_PASS(P_PEEL, peeled = pass_loop_entry_peel(core));
        if (peeled) {
            cf_core_mark_dirty(core);
            RUN_CAS_IF_DIRTY(core);
            OPT_PASS(P_DCE, pass_dce(core->start_node, core->end_node));
        }
        OPT_PASS(P_HOIST, pass_hoist_global_addrs(core));
        OPT_PASS(P_OUTLINE, pass_outline_cold_exits(core));
        OPT_PASS(P_CFG, pass_cfg_peephole(core));
        OPT_PASS(P_SWT, pass_switch_tail_dup(core));
        OPT_PASS(P_TAILCALL, pass_sibling_tail_calls(core, c));
    }

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (core->state != CF_CORE_PRUNED && cf_core_has_body(core)) {
            core->state = CF_CORE_OPTIMIZED;
        }
    }
    cf_unit_transition(CF_UNIT_OPTIMIZED);
#undef RUN_CAS_IF_DIRTY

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
