/* ============================================================================
 * CFabric — ISA-Parameterized Dual-Bank Place & Route (Linear-Scan PnR)
 * Supports:
 *   - ARM64 (AAPCS64):
 *       Int Flip-Flops: x19..x28 (10) | Int Comb: x9..x15 (7)
 *       FP  Flip-Flops: d8..d15  (8)  | FP  Comb: d16..d31 (16)
 *   - x86-64 (SysV AMD64) with Per-Slot Call-Crossing Analysis:
 *       Callee-saved Int Flip-Flops: rbx, r12..r15 (5)
 *       Call-free Int Flip-Flops:    r8, r9, r10 (+3 even if core calls printf later!)
 *       Int Comb:                    rsi, rdi, r11 (+ unused r8..r10)
 *       Call-free FP Flip-Flops:     xmm4..xmm11 (8)
 *       FP Comb:                     xmm12..xmm15 (+ unused xmm4..xmm11)
 * ============================================================================ */
#include "cfabric_ir.h"

#include <string.h>
#include <stdlib.h>

#ifdef CF_EMBED
CF_SCRATCH(uint8_t, g_cf_remat, MAX_NODES);
#else
/* A tentative definition lets Mach-O infer common-symbol alignment from the array size. */
uint8_t g_cf_remat[MAX_NODES] = {0};
#endif

static CF_SCRATCH(uint32_t, s_last_use, MAX_NODES);
static CF_SCRATCH(uint32_t, s_first_use, MAX_NODES);
static CF_SCRATCH(uint32_t, s_first_flop_write, MAX_NODES);
static CF_SCRATCH(uint8_t, s_arm_other_use, MAX_NODES);
static CF_SCRATCH(uint32_t, s_last_hot_branch, MAX_LABELS);

static CF_SCRATCH(uint32_t, s_call_pref, MAX_NODES);
static CF_SCRATCH(uint8_t, s_in_call_loop, MAX_NODES);
static CF_SCRATCH(uint8_t, s_loop_depth, MAX_NODES);
static CF_SCRATCH(uint32_t, s_cold_origin, MAX_NODES);
static CF_SCRATCH(uint32_t, s_lbl_node, MAX_LABELS);

/* Exact CFG Backwards Dataflow Liveness tables (zero malloc, PNR_WORDS*64 Flip-Flops) */
#define MAX_PNR_BBS 2048
enum { PNR_INDIRECT = -2 };
static uint32_t s_bb_start[MAX_PNR_BBS];
static uint32_t s_bb_end[MAX_PNR_BBS];
static int32_t  s_bb_succ0[MAX_PNR_BBS];
static int32_t  s_bb_succ1[MAX_PNR_BBS];
static CF_SCRATCH2(uint64_t, s_bb_use, MAX_PNR_BBS, PNR_WORDS);
static CF_SCRATCH2(uint64_t, s_bb_def, MAX_PNR_BBS, PNR_WORDS);
static CF_SCRATCH2(uint64_t, s_bb_cold, MAX_PNR_BBS, PNR_WORDS);
static CF_SCRATCH2(uint64_t, s_bb_in, MAX_PNR_BBS, PNR_WORDS);
static CF_SCRATCH2(uint64_t, s_bb_out, MAX_PNR_BBS, PNR_WORDS);
static CF_SCRATCH(int32_t, s_node_bb, MAX_NODES);

static inline void pnr_ext_iv(uint32_t *s_first, uint32_t *s_last, uint8_t *s_has,
                              uint16_t s, uint32_t pos) {
    if (!s_has[s]) {
        s_has[s]   = 1;
        s_first[s] = pos;
        s_last[s]  = pos;
    } else {
        if (pos < s_first[s]) s_first[s] = pos;
        if (pos > s_last[s])  s_last[s]  = pos;
    }
}

static inline void pnr_ext_mask(uint32_t *s_first, uint32_t *s_last, uint8_t *s_has,
                                const uint64_t *m, uint32_t pos) {
    for (int w = 0; w < PNR_WORDS; w++) {
        uint64_t bits = m[w];
        while (bits) {
            uint16_t s = (uint16_t)((uint32_t)w * 64u + (uint32_t)__builtin_ctzll(bits));
            pnr_ext_iv(s_first, s_last, s_has, s, pos);
            bits &= bits - 1;
        }
    }
}

/* ---- ARM64 FP register ownership -------------------------------------------
 * Four consumers share the 32 FP registers.  They are listed here as tiers so
 * that widening one cannot silently starve another (pool tuning is otherwise
 * non-monotonic: handing slots d24..d30 cost the raytracer 2.10 -> 5.25 ms
 * because the combinational pass lost those registers).
 *
 *   d0..d2    emitter scratch for spilled operands/results -- never allocated
 *   d3..d7    AAPCS64 arguments/results; pure-leaf slots only (ARM_LEAF_FP)
 *   d8..d15   callee-saved: call-crossing slots            (ARM_FP_PIN)
 *   d16..d23  caller-saved: call-free slot overflow        (ARM_CALLER_FP)
 *   d16..d31  combinational wires, short-lived             (ARM_FP_COMB)
 *   d31       reserved as the argument-move cycle breaker
 *
 * The lists overlap on purpose: slots are coloured first and pass 4c filters
 * its candidates through the slot pin mask, so a combinational wire can only
 * take what no slot claimed.  Because of that, moving a register from one tier
 * to another is not neutral -- it is a trade -- and CF_PNR_CHECK=1 prints the
 * resulting partition per core so the trade can be read off rather than
 * guessed.  Measured example (raytracer `shade`): 43 coloured slots over
 * d8..d23, 25 combinational registers, nothing idle.
 * ------------------------------------------------------------------------- */
static const uint8_t ARM_INT_PIN[10]    = { 19, 20, 21, 22, 23, 24, 25, 26, 27, 28 };
static const uint8_t ARM_CALLER_INT[4]  = { 15, 14, 13, 12 }; /* leaves x9..x11 combinational */
static const uint8_t ARM_LEAF_INT[5]    = { 5, 4, 3, 2, 1 };  /* pure-leaf only (x0 ret, x6/x7/x8/x16/x17 scratch) */
static const uint8_t ARM_INT_COMB[7]    = { 9, 10, 11, 12, 13, 14, 15 };
static const uint8_t ARM_FP_PIN[8]      = { 32+8, 32+9, 32+10, 32+11, 32+12, 32+13, 32+14, 32+15 };
static const uint8_t ARM_CALLER_FP[12]  = { 32+16, 32+17, 32+18, 32+19, 32+20, 32+21, 32+22, 32+23,
                                            32+24, 32+25, 32+26, 32+27 };
static const uint8_t ARM_LEAF_FP[5]     = { 32+7, 32+6, 32+5, 32+4, 32+3 }; /* pure-leaf non-vec only */
/* Vector slots.  q4..q7 is all the corpus needs: with CF_PNR_CHECK's `vec=`/
 * `vec_hi=` columns, 15_simd_autovec creates SEVEN vector slots in one core and
 * still colours every one of them inside q4..q7, because their live ranges do
 * not overlap; no program in the suite or the test corpus ever spills a vector
 * slot past q7.  A wider pool (q4..q7 + d24..d30) was tried and stayed
 * byte-identical everywhere, i.e. it was capacity with no consumer, so it is not
 * carried.  Vector slots DO pin what they take (`pinned_fp_mask`): that is a
 * correctness invariant, not tuning - once the pool grows, an unpinned vector
 * slot and a combinational wire can be handed the same register. */
static const uint8_t ARM_VEC_ORDER[4]   = { 32+4, 32+5, 32+6, 32+7 };
/* 128-bit values need a 16-byte spill slot so the upper lane survives. */
static bool pnr_op_is_vec(uint8_t op) {
    return op == OP_VLOAD || op == OP_VSPLAT || op == OP_VADD || op == OP_VSUB ||
           op == OP_VMUL || op == OP_VFMA || op == OP_VBIT || op == OP_VMIN ||
           op == OP_VMAX || op == OP_VCMPEQZ || op == OP_VPADAL;
}
static const uint8_t ARM_FP_COMB[16]    = { 32+16, 32+17, 32+18, 32+19, 32+20, 32+21, 32+22, 32+23,
                                            32+24, 32+25, 32+26, 32+27, 32+28, 32+29, 32+30, 32+31 };

/* RISC-V 64 (LP64D) physical reg IDs: x0..x31, f0..f31 (encoded 32+f)
 * Callee-saved Int Flip-Flops: s1(x9), s2..s11(x18..x27) (11 regs!)
 * Int Comb:                    t3..t6(x28..x31), a4..a7(x14..x17) (8 regs)
 * Callee-saved FP Flip-Flops:  fs0..fs1(f8..f9), fs2..fs11(f18..f27) (12 regs!)
 * FP Comb:                     ft3..ft7(f3..f7), ft8..ft11(f28..f31) (9 regs) */
static const uint8_t RV64_INT_PIN[11]   = { 9, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27 };
static const uint8_t RV64_CALLER_INT[4] = { 28, 29, 30, 31 }; /* t3..t6 for pure leaf */
static const uint8_t RV64_INT_COMB[8]   = { 28, 29, 30, 31, 14, 15, 16, 17 };
static const uint8_t RV64_FP_PIN[12]    = { 32+8, 32+9, 32+18, 32+19, 32+20, 32+21,
                                            32+22, 32+23, 32+24, 32+25, 32+26, 32+27 };
static const uint8_t RV64_CALLER_FP[5]  = { 32+3, 32+4, 32+5, 32+6, 32+7 }; /* ft3..ft7 for pure leaf */
static const uint8_t RV64_FP_COMB[9]    = { 32+3, 32+4, 32+5, 32+6, 32+7, 32+28, 32+29, 32+30, 32+31 };

/* Xtensa ESP32 (call0) physical reg IDs: a0..a15 = 0..15.
 * Callee-saved Flip-Flops: a12..a15 (4).
 * Caller-saved Comb:       a8..a11 (4).
 * a0 = return address and a1 = stack pointer are reserved; a2..a7 are the
 * argument registers and double as emitter scratch.  There is no FP register
 * file on ESP32/S2/S3, so FP slots spill until soft-float is implemented. */
static const uint8_t XTENSA_INT_PIN[4]  = { 12, 13, 14, 15 };
static const uint8_t XTENSA_INT_COMB[4] = { 8, 9, 10, 11 };

/* IA-32 physical reg IDs: 0=eax,1=ecx,2=edx,3=ebx,4=esp,5=ebp,6=esi,7=edi.
 * ebx/esi/edi are callee-saved; eax is the only combinational wire.  ecx and
 * edx are emitter scratch and are deliberately never allocated. */
static const uint8_t X86_INT_PIN[3] = { 3, 6, 7 };


/* x86-64 physical reg IDs: 0=rax,1=rcx,2=rdx,3=rbx,4=rsp,5=rbp,6=rsi,7=rdi,8..15=r8..r15 */
static const uint8_t X64_CALLEE_INT[5] = { 3, 12, 13, 14, 15 };
static const uint8_t X64_CALLER_INT[3] = { 8, 9, 10 };
static const uint8_t X64_INT_COMB[6]   = { 6, 7, 11, 10, 9, 8 };
static const uint8_t X64_ARG_GPR[6]    = { 7, 6, 2, 1, 8, 9 }; /* rdi, rsi, rdx, rcx, r8, r9 */
static const uint8_t X64_CALLER_FP[8]  = { 32+4, 32+5, 32+6, 32+7, 32+8, 32+9, 32+10, 32+11 };
static const uint8_t X64_FP_COMB[13]   = { 32+12, 32+13, 32+14, 32+15, 32+3, 32+4, 32+5,
                                           32+6, 32+7, 32+8, 32+9, 32+10, 32+11 };

/* Windows x64 (Microsoft ABI).  rdi/rsi and xmm6..xmm15 are non-volatile, so
 * the generic pools above would clobber them.  Keep rdi/rsi out of the
 * scratch pool, and pin FP slots only in the volatile xmm registers.  This
 * trades a few spills for not having to save/restore XMM state in every
 * generated function. */
static const uint8_t X64_WIN_INT_COMB[3]    = { 8, 9, 10 };
static const uint8_t X64_WIN_CALLER_FP[3]   = { 32+3, 32+4, 32+5 };
static const uint8_t X64_WIN_FP_COMB[3]     = { 32+3, 32+4, 32+5 };

/* x86-64 destination tying: the candidate input wire may hand its register
 * to the op's destination only when it is a plain combinational wire (not a
 * pinned Flip-Flop read) that dies exactly at this node. */
static bool x64_tie_ok(const IPCore *core, uint16_t w, uint32_t i) {
    (void)core;
    if (w == WIRE_NONE) return false;
    const Node *m = &g_cf.nodes[w];
    if (m->flags & FLAG_DEAD) return false;
    if (m->reg == REG_NONE || m->reg == REG_SPILLED || m->reg >= 64) return false;
    if (m->op == OP_FFLOP_RD && (m->flags & FLAG_PINNED)) return false;
    return s_last_use[w] == i;
}

static bool op_produces_value(uint8_t op) {
    switch (op) {
    case OP_NOP:
    case OP_FFLOP_WR:
    case OP_MEM_ST:
    case OP_MEM_BLOCK:
    case OP_ATOMIC_ST:
    case OP_VSTORE:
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
    case OP_CORE_TAIL:
    case OP_RET:
    case OP_POKE8: case OP_POKE32: case OP_POKE64:
    case OP_OUTB:  case OP_OUTW:
    case OP_WFI:   case OP_POWEROFF:
    case OP_ATOMIC_FENCE: case OP_COMPILER_BARRIER: case OP_BREAKPOINT: case OP_ASM_FIXED:
        return false;
    default:
        return true;
    }
}

static bool is_branch_op(uint8_t op) {
    return op == OP_JMP || op == OP_BRZ || op == OP_BRNZ ||
           op == OP_BR_CMP || op == OP_BR_CMP_IMM || op == OP_BR_FCMP;
}

/* A spilled single-use stack-relative load can be recomputed at its consumer
 * instead of round-tripping through a frame slot.  The base must be a live
 * OP_STACK_ADDR in a register: its value stays valid through the one use. */
static void pnr_mark_remat(uint32_t i) {
    if (getenv("CF_NO_REMAT")) return;
    const Node *n = &g_cf.nodes[i];
    /* x86-64 currently only re-materialises integer constants: the emitter has
     * no stack-load remat path, so a marked MEM_LD would read a stale slot. */
    if (g_cf.target_arch == ARCH_X64 && n->op != OP_CONST) return;
    /* A constant has no liveness: re-materialising it at each use is never
     * stale and always cheaper than a spill round-trip.  FP constants are left
     * alone because their materialisation goes through the literal pool. */
    if (n->op == OP_CONST) {
        if (!(n->flags & FLAG_FLOAT)) g_cf_remat[i] = 1;
        return;
    }
    uint8_t mk = MEM_AUX_KIND(n->aux);
    if (mk != MEM_I32 && mk != MEM_U32 && mk != MEM_I64) return;
    if (n->op != OP_MEM_LD || n->in1 != WIRE_NONE || n->in0 == WIRE_NONE || n->in0 >= i) return;
    const Node *b = &g_cf.nodes[n->in0];
    if ((b->flags & FLAG_DEAD) || b->op != OP_STACK_ADDR ||
        b->reg == REG_SPILLED || b->reg == REG_NONE) return;
    g_cf_remat[i] = 1;
    if (getenv("CF_PNR_CHECK")) {
        fprintf(stderr, "[pnr] remat wire %u: MEM_LD aux=%u imm=%d base=%u off=%d use=%u\n",
                i, (unsigned)n->aux, n->imm, n->in0, b->imm, s_last_use[i]);
    }
}

static bool pnr_reg_free_for_slot(const IPCore *core, uint8_t reg,
                                  uint32_t s_first, uint32_t s_last,
                                  const uint32_t *slot_first, const uint32_t *slot_last,
                                  const uint8_t *slot_used) {
    for (uint16_t o = 0; o < core->num_locals; o++) {
        if (!slot_used[o] || core->slots[o].phys != reg) continue;
        if (slot_first[o] <= s_last && s_first <= slot_last[o]) return false;
    }
    return true;
}

static inline void pnr_reserve_comb_reg(uint8_t cand, uint32_t end_use,
                                        const uint8_t *active_comb, int n_active,
                                        int32_t *free_at) {
    for (int r = 0; r < n_active; r++) {
        if (active_comb[r] == cand && (int32_t)end_use > free_at[r]) {
            free_at[r] = (int32_t)end_use;
        }
    }
}

static inline bool pnr_comb_reg_free(uint8_t cand, uint32_t i,
                                     const uint8_t *active_comb, int n_active,
                                     const int32_t *free_at) {
    for (int r = 0; r < n_active; r++) {
        if (active_comb[r] == cand && free_at[r] > (int32_t)i) return false;
    }
    return true;
}

static bool pnr_abi_interval_safe(const IPCore *core, int target_arch, uint32_t i,
                                  uint32_t end_use, uint8_t cand, bool is_fp,
                                  const uint32_t *slot_first, const uint32_t *slot_last,
                                  const uint8_t *slot_used) {
    if (!pnr_reg_free_for_slot(core, cand, i, end_use, slot_first, slot_last, slot_used))
        return false;
    bool is_call = (g_cf.nodes[i].op == OP_CORE_CALL ||
                    g_cf.nodes[i].op == OP_EXTERN_CALL ||
                    g_cf.nodes[i].op == OP_CALL_IND);
    if (!is_call && g_cf.nodes[end_use].op == OP_ARG) {
        uint32_t cp = end_use + 1u;
        while (cp < core->end_node &&
               ((g_cf.nodes[cp].flags & FLAG_DEAD) || g_cf.nodes[cp].op == OP_ARG ||
                g_cf.nodes[cp].op == OP_NOP)) {
            cp++;
        }
        if (cp >= core->end_node) return false;
        uint8_t cop = g_cf.nodes[cp].op;
        if (cop != OP_CORE_CALL && cop != OP_EXTERN_CALL && cop != OP_CALL_IND && cop != OP_CORE_TAIL)
            return false;
    }
    for (uint32_t k = i + 1u; k <= end_use; k++) {
        const Node *kn = &g_cf.nodes[k];
        if ((kn->flags & FLAG_DEAD) || kn->op == OP_NOP) continue;
        uint8_t kop = kn->op;
        if (k < end_use) {
            if (kop == OP_LABEL || kop == OP_JMP_IND || kop == OP_SWITCH_TBL || is_branch_op(kop) ||
                kop == OP_CORE_CALL || kop == OP_EXTERN_CALL || kop == OP_CALL_IND ||
                kop == OP_CORE_TAIL || kop == OP_TLS_ADDR || kop == OP_MEM_BLOCK ||
                cf_op_is_inline_asm(kop) || cf_op_is_atomic(kop)) {
                return false;
            }
            if (kop == OP_ARG) {
                if (target_arch == ARCH_ARM64) {
                    if (kn->aux & ARG_QUAD) return false;
                    uint8_t reg_idx = (uint8_t)(kn->aux & ~ARG_QUAD);
                    bool afp = (kn->flags & FLAG_FLOAT) != 0 && !(cf_target_windows() && kn->next != 0xffffu);
                    uint8_t acand = afp ? (uint8_t)(32u + reg_idx) : reg_idx;
                    if (acand == cand) return false;
                } else if (target_arch == ARCH_X64) {
                    return false;
                }
            }
        }
        if (target_arch == ARCH_ARM64) {
            if (is_fp && (cand == 32u || cand == 33u)) {
                if ((kn->in0 != WIRE_NONE && g_cf.nodes[kn->in0].reg == REG_SPILLED &&
                     (g_cf.nodes[kn->in0].flags & FLAG_FLOAT)) ||
                    (kn->in1 != WIRE_NONE && g_cf.nodes[kn->in1].reg == REG_SPILLED &&
                     (g_cf.nodes[kn->in1].flags & FLAG_FLOAT)) ||
                    (kn->in2 != WIRE_NONE && g_cf.nodes[kn->in2].reg == REG_SPILLED &&
                     (g_cf.nodes[kn->in2].flags & FLAG_FLOAT))) {
                    return false;
                }
            }
        } else if (target_arch == ARCH_X64) {
            if (!is_fp && (cand == 0u || cand == 1u || cand == 2u)) {
                if (k < end_use) return false;
                if (kop != OP_RET && kop != OP_ARG && kop != OP_FFLOP_WR) {
                    if (cand == 1u || cand == 2u) return false;
                    if (kn->in0 != i) return false;
                    if ((kn->in1 != WIRE_NONE && g_cf.nodes[kn->in1].reg == REG_SPILLED) ||
                        (kn->in2 != WIRE_NONE && g_cf.nodes[kn->in2].reg == REG_SPILLED))
                        return false;
                    if (kop == OP_SDIV || kop == OP_SMOD || kop == OP_UDIV || kop == OP_UMOD ||
                        kop == OP_SHL || kop == OP_ASR || kop == OP_LSR)
                        return false;
                }
            } else if (is_fp && (cand == 32u || cand == 33u)) {
                if (k < end_use) return false;
                if (kop != OP_RET && kop != OP_ARG && kop != OP_FFLOP_WR && kn->in0 != i)
                    return false;
            }
        }
    }
    return true;
}

static inline void pnr_note_use(uint16_t wire, uint32_t user) {
    if (s_first_use[wire] == wire) s_first_use[wire] = user;
    s_last_use[wire] = user;
}

static inline void pnr_note_loop_use(uint16_t wire, uint32_t start,
                                     uint32_t header, uint32_t back_edge) {
    if (wire != WIRE_NONE && wire >= start && wire < header && s_last_use[wire] < back_edge)
        s_last_use[wire] = back_edge;
}

static void pnr_one_core(IPCore *core, int target_arch) {
    uint32_t start    = core->start_node;
    uint32_t end      = core->end_node;
    uint32_t main_end = (core->cold_start > start && core->cold_start < end)
                        ? core->cold_start : end;

    /* Step 1: Compute last use, call prefixes, and label positions. */
    bool arm = target_arch == ARCH_ARM64;
    uint32_t call_cnt = 0;
    core->has_calls        = 0;
    core->num_extra_flops  = 0;
    core->used_callee_mask = 0;
    core->used_callee_fp_mask = 0;
    bool has_mem_block     = false;
    bool has_atomic_or_asm = false;
    uint32_t asm_first     = UINT32_MAX;
    uint32_t asm_last      = 0;
    bool has_any_tail      = core->has_tail_call != 0;

    for (uint32_t i = start; i < end; i++) {
        g_cf_remat[i] = 0;
        s_last_use[i]     = i;
        s_first_use[i]    = i;
        s_first_flop_write[i] = 0;
        if (arm) s_arm_other_use[i] = 0;
        s_in_call_loop[i] = 0;
        s_loop_depth[i]   = 0;
        s_cold_origin[i]  = i;
        Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD)) {
            if (n->in0 != WIRE_NONE) {
                pnr_note_use(n->in0, i);
                if (arm) s_arm_other_use[n->in0] = 1;
            }
            if (n->in1 != WIRE_NONE) {
                pnr_note_use(n->in1, i);
                if (arm) s_arm_other_use[n->in1] = 1;
            }
            if (n->in2 != WIRE_NONE) {
                pnr_note_use(n->in2, i);
                if (arm && (n->op != OP_MEM_ST || MEM_AUX_KIND(n->aux) == MEM_F32 ||
                                               MEM_AUX_KIND(n->aux) == MEM_F64))
                    s_arm_other_use[n->in2] = 1;
            }
            if (n->op == OP_FFLOP_WR && n->in0 < i && !s_first_flop_write[n->in0])
                s_first_flop_write[n->in0] = i;
            if (n->op == OP_LABEL) {
                s_lbl_node[n->imm] = i;
                s_last_hot_branch[n->imm] = 0;
            }
            if (n->op == OP_CORE_CALL || n->op == OP_EXTERN_CALL || n->op == OP_CALL_IND || n->op == OP_TLS_ADDR) {
                call_cnt++;
                core->has_calls = 1;
            }
            if (n->op == OP_MEM_BLOCK) has_mem_block = true;
            if (n->op == OP_CORE_TAIL) has_any_tail = true;
            if (cf_op_is_atomic(n->op) || cf_op_is_inline_asm(n->op)) has_atomic_or_asm = true;
            if (cf_op_is_inline_asm(n->op)) {
                if (i < asm_first) asm_first = i;
                asm_last = i;
            }
        }
        s_call_pref[i] = call_cnt;
    }

    /* Mark hot loops and keep live-in wires available on each iteration. */
    for (uint32_t i = start; i < main_end; i++) {
        Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) && is_branch_op(n->op)) {
            uint32_t target = s_lbl_node[n->imm];
            s_last_hot_branch[n->imm] = i;
            if (target >= start && target < i) {
                bool loop_has_call = (s_call_pref[i] > s_call_pref[target]);
                for (uint32_t k = target; k <= i; k++) {
                    if (s_loop_depth[k] < 6) s_loop_depth[k]++;
                    if (loop_has_call) s_in_call_loop[k] = 1;
                    Node *body = &g_cf.nodes[k];
                    if (body->flags & FLAG_DEAD) continue;
                    pnr_note_loop_use(body->in0, start, target, i);
                    pnr_note_loop_use(body->in1, start, target, i);
                    pnr_note_loop_use(body->in2, start, target, i);
                }
            }
        }
    }

    /* Map outlined cold blocks [main_end .. end) back to their originating branch site */
    if (main_end < end) {
        for (uint32_t i = start; i < main_end; i++) {
            Node *n = &g_cf.nodes[i];
            if (!(n->flags & FLAG_DEAD) && is_branch_op(n->op)) {
                uint32_t target = s_lbl_node[n->imm];
                if (target >= main_end && target < end) {
                    for (uint32_t k = target; k < end; k++) {
                        if (k > target && g_cf.nodes[k].op == OP_LABEL) break;
                        s_cold_origin[k]  = i;
                        s_call_pref[k]    = s_call_pref[i];
                        s_in_call_loop[k] = s_in_call_loop[i];
                    }
                }
            }
        }
    }

    /* Step 2: Per-Flip-Flop exact CFG backwards dataflow liveness, loop-depth weight & call-crossing */
    uint32_t slot_first[MAX_LOCALS];
    uint32_t slot_last[MAX_LOCALS];
    uint32_t slot_weight[MAX_LOCALS];
    uint8_t  slot_used[MAX_LOCALS];
    uint8_t  slot_cross_call[MAX_LOCALS];
    memset(slot_used, 0, sizeof(slot_used));
    memset(slot_cross_call, 0, sizeof(slot_cross_call));
    memset(slot_weight, 0, sizeof(slot_weight));

    cf_compute_core_heat(core);

    for (uint8_t p = 0; p < core->num_params; p++) {
        slot_used[p]   = 1;
        slot_first[p]  = start;
        slot_last[p]   = start;
        slot_weight[p] = 1;
    }
    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_FFLOP_RD || n->op == OP_FFLOP_WR) {
            int s = n->imm;
            uint32_t eff = s_cold_origin[i];
            uint32_t eff_end = (i < main_end && n->op == OP_FFLOP_RD && s_last_use[i] < main_end &&
                                s_last_use[i] > eff) ? s_last_use[i] : eff;
            pnr_ext_iv(slot_first, slot_last, slot_used, (uint16_t)s, eff);
            if (eff_end != eff) pnr_ext_iv(slot_first, slot_last, slot_used, (uint16_t)s, eff_end);
            if (i < main_end) {
                uint32_t w = g_cf_node_heat[i] ? g_cf_node_heat[i] : 1u;
                if (slot_weight[s] <= 0xFFFFFFFFu - w) slot_weight[s] += w;
                else slot_weight[s] = 0xFFFFFFFFu;
            } else {
                if (slot_weight[s] < 0xFFFFFFFFu) slot_weight[s] += 1;
            }
        }
    }

    /* Partition [start..main_end) into Basic Blocks for exact backwards Flip-Flop liveness */
    int32_t n_bbs = 0;
    uint16_t indirect_targets[MAX_PNR_BBS];
    unsigned n_indirect_targets = 0;
    bool cfg_ok = (main_end > start);
    bool in_bb  = false;
    for (uint32_t i = start; i < main_end && cfg_ok; i++) {
        const Node *n = &g_cf.nodes[i];
        bool live = !(n->flags & FLAG_DEAD);
        if (!in_bb || (live && n->op == OP_LABEL)) {
            if (in_bb) s_bb_end[n_bbs - 1] = i;
            if (n_bbs >= MAX_PNR_BBS) { cfg_ok = false; break; }
            int32_t b = n_bbs++;
            s_bb_start[b] = i;
            s_bb_end[b]   = main_end;
            s_bb_succ0[b] = -1;
            s_bb_succ1[b] = -1;
            for (int w = 0; w < PNR_WORDS; w++) {
                s_bb_use[b][w]  = 0;
                s_bb_def[b][w]  = 0;
                s_bb_cold[b][w] = 0;
                s_bb_in[b][w]   = 0;
                s_bb_out[b][w]  = 0;
            }
            in_bb = true;
        }
        s_node_bb[i] = n_bbs - 1;
        if (live && n->op == OP_LABEL && n->aux)
            indirect_targets[n_indirect_targets++] = n_bbs - 1;
        if (live && (is_branch_op(n->op) || n->op == OP_JMP_IND || n->op == OP_SWITCH_TBL ||
                     n->op == OP_RET || n->op == OP_CORE_TAIL)) {
            s_bb_end[n_bbs - 1] = i + 1;
            in_bb = false;
        }
    }
    if (in_bb && cfg_ok) s_bb_end[n_bbs - 1] = main_end;

    if (cfg_ok && n_bbs > 0) {
        for (int32_t b = 0; b < n_bbs; b++) {
            int32_t last_live = -1;
            for (uint32_t i = s_bb_start[b]; i < s_bb_end[b]; i++) {
                const Node *n = &g_cf.nodes[i];
                if (n->flags & FLAG_DEAD) continue;
                last_live = (int32_t)i;
                if (n->op == OP_FFLOP_RD) {
                    int s = n->imm;
                    if (s < 0 || s >= MAX_LOCALS) continue; /* defensive: bitset is PNR_WORDS*64 wide */
                    int w = s >> 6;
                    uint64_t bit = 1ULL << (s & 63);
                    if (!(s_bb_def[b][w] & bit)) s_bb_use[b][w] |= bit;
                } else if (n->op == OP_FFLOP_WR) {
                    int s = n->imm;
                    if (s < 0 || s >= MAX_LOCALS) continue;
                    s_bb_def[b][s >> 6] |= (1ULL << (s & 63));
                }
            }
            if (last_live >= 0) {
                const Node *ln = &g_cf.nodes[last_live];
                if (ln->op == OP_RET || ln->op == OP_CORE_TAIL) {
                    /* exit block */
                } else if (ln->op == OP_JMP_IND) {
                    s_bb_succ0[b] = PNR_INDIRECT;
                } else if (ln->op == OP_SWITCH_TBL) {
                    s_bb_succ0[b] = -(int32_t)((uint32_t)ln->imm + 10u);
                } else if (ln->op == OP_JMP) {
                    uint32_t t = s_lbl_node[ln->imm];
                    if (t >= start && t < main_end) s_bb_succ0[b] = s_node_bb[t];
                } else if (is_branch_op(ln->op)) {
                    if (b + 1 < n_bbs) s_bb_succ0[b] = b + 1;
                    uint32_t t = s_lbl_node[ln->imm];
                    if (t >= start && t < main_end) s_bb_succ1[b] = s_node_bb[t];
                } else {
                    if (b + 1 < n_bbs) s_bb_succ0[b] = b + 1;
                }
            } else if (b + 1 < n_bbs) {
                s_bb_succ0[b] = b + 1;
            }
        }
        /* Cold blocks [main_end..end) inject live-out reads at their originating branch BB */
        for (uint32_t k = main_end; k < end; k++) {
            const Node *kn = &g_cf.nodes[k];
            if (kn->flags & FLAG_DEAD) continue;
            if (kn->op == OP_FFLOP_RD) {
                uint32_t orig = s_cold_origin[k];
                if (orig >= start && orig < main_end) {
                    int32_t cb = s_node_bb[orig];
                    if (kn->imm >= 0 && kn->imm < MAX_LOCALS)
                        s_bb_cold[cb][kn->imm >> 6] |= (1ULL << (kn->imm & 63));
                }
            }
        }
        /* Backwards dataflow fixpoint */
        bool ch = true;
        while (ch) {
            ch = false;
            uint64_t indirect_in[PNR_WORDS] = {0};
            for (unsigned i = 0; i < n_indirect_targets; i++) {
                for (int w = 0; w < PNR_WORDS; w++)
                    indirect_in[w] |= s_bb_in[indirect_targets[i]][w];
            }
            for (int32_t b = n_bbs - 1; b >= 0; b--) {
                int32_t s0 = s_bb_succ0[b], s1 = s_bb_succ1[b];
                bool changed_bb = false;
                for (int w = 0; w < PNR_WORDS; w++) {
                    uint64_t o = s_bb_cold[b][w];
                    if (s0 >= 0) o |= s_bb_in[s0][w];
                    else if (s0 == PNR_INDIRECT) o |= indirect_in[w];
                    else if (s0 <= -10) {
                        uint32_t tid = (uint32_t)(-(s0 + 10));
                        uint32_t dt = s_lbl_node[g_cf.switch_tables[tid].default_lbl];
                        if (dt >= start && dt < main_end) o |= s_bb_in[s_node_bb[dt]][w];
                        uint32_t scnt = g_cf.switch_tables[tid].count;
                        uint32_t sfirst = g_cf.switch_tables[tid].entry_offset;
                        for (uint32_t c = 0; c < scnt; c++) {
                            uint32_t ct = s_lbl_node[g_cf.switch_labels[sfirst + c]];
                            if (ct >= start && ct < main_end) o |= s_bb_in[s_node_bb[ct]][w];
                        }
                    }
                    if (s1 >= 0) o |= s_bb_in[s1][w];
                    uint64_t in = s_bb_use[b][w] | (o & ~s_bb_def[b][w]);
                    if (o != s_bb_out[b][w] || in != s_bb_in[b][w]) {
                        s_bb_out[b][w] = o;
                        s_bb_in[b][w]  = in;
                        changed_bb = true;
                    }
                }
                if (changed_bb) ch = true;
            }
        }
        /* Rebuild exact [slot_first, slot_last] & exact call-crossing from dataflow solution */
        uint8_t has_iv[MAX_LOCALS];
        memset(has_iv, 0, sizeof(has_iv));
        for (uint8_t p = 0; p < core->num_params; p++) {
            pnr_ext_iv(slot_first, slot_last, has_iv, p, start);
        }
        for (int32_t b = 0; b < n_bbs; b++) {
            uint32_t bs = s_bb_start[b], be = s_bb_end[b];
            uint64_t cur[PNR_WORDS];
            for (int w = 0; w < PNR_WORDS; w++) cur[w] = s_bb_out[b][w];
            pnr_ext_mask(slot_first, slot_last, has_iv, cur, be - 1);
            for (int32_t i = (int32_t)be - 1; i >= (int32_t)bs; i--) {
                const Node *n = &g_cf.nodes[i];
                if (n->flags & FLAG_DEAD) continue;
                if (n->op == OP_CORE_CALL || n->op == OP_EXTERN_CALL || n->op == OP_CALL_IND || n->op == OP_TLS_ADDR) {
                    for (int w = 0; w < PNR_WORDS; w++) {
                        uint64_t bits = cur[w];
                        while (bits) {
                            uint32_t s = (uint32_t)w * 64u + (uint32_t)__builtin_ctzll(bits);
                            if (s < MAX_LOCALS) slot_cross_call[s] = 1;
                            bits &= bits - 1;
                        }
                    }
                } else if (n->op == OP_FFLOP_WR) {
                    int s = n->imm;
                    if (s < 0 || s >= MAX_LOCALS) continue;
                    pnr_ext_iv(slot_first, slot_last, has_iv, (uint16_t)s, (uint32_t)i);
                    cur[s >> 6] &= ~(1ULL << (s & 63));
                } else if (n->op == OP_FFLOP_RD) {
                    int s = n->imm;
                    if (s < 0 || s >= MAX_LOCALS) continue;
                    uint32_t eff_end = (s_last_use[i] < main_end && s_last_use[i] > (uint32_t)i)
                                       ? s_last_use[i] : (uint32_t)i;
                    pnr_ext_iv(slot_first, slot_last, has_iv, (uint16_t)s, (uint32_t)i);
                    if (eff_end != (uint32_t)i) {
                        pnr_ext_iv(slot_first, slot_last, has_iv, (uint16_t)s, eff_end);
                        if (s_call_pref[eff_end] > s_call_pref[i]) slot_cross_call[s] = 1;
                    }
                    cur[s >> 6] |= (1ULL << (s & 63));
                }
            }
            pnr_ext_mask(slot_first, slot_last, has_iv, s_bb_in[b], bs);
        }
        for (uint32_t k = main_end; k < end; k++) {
            const Node *kn = &g_cf.nodes[k];
            if (kn->flags & FLAG_DEAD) continue;
            if (kn->op == OP_FFLOP_RD || kn->op == OP_FFLOP_WR) {
                pnr_ext_iv(slot_first, slot_last, has_iv, (uint16_t)kn->imm, s_cold_origin[k]);
            }
        }
    } else if (core->label_addresses) {
        for (uint16_t s = 0; s < core->num_locals; s++) {
            if (!slot_used[s]) continue;
            slot_first[s] = start;
            slot_last[s] = end - 1;
            slot_cross_call[s] = core->has_calls;
        }
    } else {
        /* Fallback conservative loop-closure for oversized functions (>2048 BBs) */
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            if (!(n->flags & FLAG_DEAD) && (n->op == OP_FFLOP_RD || n->op == OP_FFLOP_WR) &&
                s_in_call_loop[i] && n->imm >= 0 && n->imm < MAX_LOCALS) {
                slot_cross_call[n->imm] = 1;
            }
        }
        for (int pass = 0; pass < 6; pass++) {
            bool changed = false;
            for (uint32_t i = start; i < main_end; i++) {
                Node *n = &g_cf.nodes[i];
                if ((n->flags & FLAG_DEAD) || !is_branch_op(n->op)) continue;
                uint32_t target = s_lbl_node[n->imm];
                if (target < start || target >= i) continue;
                for (uint16_t s = 0; s < core->num_locals; s++) {
                    if (!slot_used[s]) continue;
                    if (slot_first[s] <= i && slot_last[s] >= target) {
                        if (target < slot_first[s]) { slot_first[s] = target; changed = true; }
                        if (i > slot_last[s])       { slot_last[s]  = i;      changed = true; }
                    }
                }
            }
            if (!changed) break;
        }
        for (uint16_t s = 0; s < core->num_locals; s++) {
            if (!slot_used[s]) continue;
            if (s_call_pref[slot_last[s]] > s_call_pref[slot_first[s]]) slot_cross_call[s] = 1;
            if (s < core->num_params && s_call_pref[slot_last[s]] > 0) slot_cross_call[s] = 1;
        }
    }

    /* Sort Flip-Flop slots by descending loop-depth weighted frequency (stable tie-break) */
    uint16_t slot_order[MAX_LOCALS];
    for (uint16_t s = 0; s < core->num_locals; s++) slot_order[s] = s;
    for (uint16_t a = 1; a < core->num_locals; a++) {
        uint16_t key = slot_order[a];
        uint32_t kw  = slot_weight[key];
        int b = (int)a - 1;
        while (b >= 0 && slot_weight[slot_order[b]] < kw) {
            slot_order[b + 1] = slot_order[b];
            b--;
        }
        slot_order[b + 1] = key;
    }

    /* Step 3: Interval-coloring Flip-Flop physical register assignment
     * Non-overlapping Flip-Flops share hardware registers, eliminating spills in multi-phase functions! */
    uint8_t active_int_comb[14];
    int     n_active_int_comb = 0;
    int     n_arm_base_int_comb = 0;
    uint32_t arm_tail_arg_start = end;
    uint8_t active_fp_comb[16];
    int     n_active_fp_comb  = 0;

    for (uint16_t s = 0; s < core->num_locals; s++) {
        core->slots[s].phys = REG_SPILLED;
        core->slots[s].spill_idx = 0;
    }

    if (target_arch == ARCH_ARM64) {
        /* ARM64: two-phase interval coloring.
         * Pass 3a: call-crossing slots -> callee-saved x19..x28 (10) & d8..d15 (8).
         * Pass 3b: call-free slots -> caller-saved pools first (x12..x15 / d16..d23,
         *          plus x1..x5 / d3..d7 in pure leaf cores), keeping leaves frameless! */
        int max_int_used = 0, max_fp_used = 0;
        uint32_t pinned_gpr_mask = 0;
        uint32_t pinned_fp_mask  = 0;
        bool arm_pure_leaf = !core->has_calls && !core->uses_va_start && !has_any_tail &&
                             !core->dynamic_stack && !has_mem_block && !has_atomic_or_asm;
        bool has_vec_slot = false;
        uint8_t param_abi_reg[MAX_LOCALS];
        memset(param_abi_reg, 0xFF, sizeof(param_abi_reg));
        uint32_t in_gp = 0, in_fp = 0;
        for (uint16_t s = 0; s < core->num_locals; s++) {
            if (slot_used[s] && core->slots[s].is_vec) has_vec_slot = true;
        }
        for (uint8_t p = 0; p < core->num_params; p++) {
            if (ty_is_quad(g_cf.param_types[core->param_offset + p])) {
                in_fp++;
            } else if (core->slots[p].is_fp) {
                if (in_fp < 8) param_abi_reg[p] = (uint8_t)(32u + in_fp);
                in_fp++;
            } else {
                if (in_gp < 8) param_abi_reg[p] = (uint8_t)in_gp;
                in_gp++;
            }
        }

        /* Pass 3a: Call-crossing slots must use callee-saved x19..x28 / d8..d15 */
        for (uint16_t idx = 0; idx < core->num_locals; idx++) {
            uint16_t s = slot_order[idx];
            if (!slot_used[s] || !slot_cross_call[s]) continue;
            if (core->slots[s].is_vec) continue; /* vec slots never cross calls */
            if (core->slots[s].is_fp) {
                for (int k = 0; k < 8; k++) {
                    uint8_t r = ARM_FP_PIN[k];
                    if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                              slot_first, slot_last, slot_used)) {
                        core->slots[s].phys = r;
                        core->used_callee_fp_mask |= (1u << REG_FP_NUM(r));
                        if (k + 1 > max_fp_used) max_fp_used = k + 1;
                        break;
                    }
                }
            } else {
                for (int k = 0; k < 10; k++) {
                    uint8_t r = ARM_INT_PIN[k];
                    if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                              slot_first, slot_last, slot_used)) {
                        core->slots[s].phys = r;
                        core->used_callee_mask |= (1u << r);
                        if (k + 1 > max_int_used) max_int_used = k + 1;
                        break;
                    }
                }
            }
        }

        /* Pass 3b: Call-free slots
         * - Pure leaf cores: try x1..x5 (zero comb loss!) then x15,x14 (keep 5 comb regs)
         *   and d3..d7 then d16..d23 (keep 8 FP comb regs) so leaves stay frameless.
         * - Non-leaf cores: keep all 7 int comb regs & prefer callee-saved x19..x28 / d8..d15
         *   first, using caller-saved x15,x14 / d16..d23 only for call-free overflow. */
        for (uint16_t idx = 0; idx < core->num_locals; idx++) {
            uint16_t s = slot_order[idx];
            if (!slot_used[s]) continue;
            if (core->slots[s].phys != REG_SPILLED) continue; /* assigned in 3a */
            if (core->slots[s].is_vec) {
                bool assigned = false;
                /* CF_NO_VEC_PIN=1 forces every vector slot to spill, which is the
                 * only way to exercise the 128-bit spill path from a test. */
                const bool no_vec_pin = getenv("CF_NO_VEC_PIN") != NULL;
                if (!slot_cross_call[s] && !no_vec_pin) {
                    for (int k = 0; k < 4; k++) {
                        uint8_t r = ARM_VEC_ORDER[k];
                        if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                                  slot_first, slot_last, slot_used)) {
                            core->slots[s].phys = r;
                            pinned_fp_mask |= (1u << REG_FP_NUM(r));
                            assigned = true;
                            break;
                        }
                    }
                }
                if (!assigned) {
                    /* A 16-byte slot needs an EVEN 8-byte index: `str q` faults on a
                     * 16-byte-misaligned address, and a preceding scalar spill can
                     * leave num_extra_flops odd. */
                    if (core->num_extra_flops & 1u) core->num_extra_flops++;
                    core->slots[s].spill_idx = core->num_extra_flops;
                    core->num_extra_flops = (uint16_t)(core->num_extra_flops + 2); /* 16 bytes */
                }
            } else if (core->slots[s].is_fp) {
                bool assigned = false;
                if (arm_pure_leaf && !slot_cross_call[s]) {
                    if (!has_vec_slot && s < core->num_params) {
                        uint8_t pref = param_abi_reg[s];
                        if (pref != 0xFF && REG_FP_NUM(pref) >= 3 && REG_FP_NUM(pref) <= 7 &&
                            pnr_reg_free_for_slot(core, pref, slot_first[s], slot_last[s],
                                                  slot_first, slot_last, slot_used)) {
                            core->slots[s].phys = pref;
                            pinned_fp_mask |= (1u << REG_FP_NUM(pref));
                            assigned = true;
                        }
                    }
                    if (!assigned && !has_vec_slot) {
                        for (int k = 0; k < 5; k++) {
                            uint8_t r = ARM_LEAF_FP[k];
                            if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                                      slot_first, slot_last, slot_used)) {
                                core->slots[s].phys = r;
                                pinned_fp_mask |= (1u << REG_FP_NUM(r));
                                assigned = true;
                                break;
                            }
                        }
                    }
                    for (int k = 0; !assigned && k < 8; k++) {
                        uint8_t r = ARM_CALLER_FP[k];
                        if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                                  slot_first, slot_last, slot_used)) {
                            core->slots[s].phys = r;
                            pinned_fp_mask |= (1u << REG_FP_NUM(r));
                            assigned = true;
                            break;
                        }
                    }
                }
                if (!assigned) {
                    for (int k = 0; k < 8; k++) {
                        uint8_t r = ARM_FP_PIN[k];
                        if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                                  slot_first, slot_last, slot_used)) {
                            core->slots[s].phys = r;
                            core->used_callee_fp_mask |= (1u << REG_FP_NUM(r));
                            if (k + 1 > max_fp_used) max_fp_used = k + 1;
                            assigned = true;
                            break;
                        }
                    }
                }
                if (!assigned && !slot_cross_call[s]) {
                    for (int k = 0; k < 12; k++) {
                        uint8_t r = ARM_CALLER_FP[k];
                        if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                                  slot_first, slot_last, slot_used)) {
                            core->slots[s].phys = r;
                            pinned_fp_mask |= (1u << REG_FP_NUM(r));
                            assigned = true;
                            break;
                        }
                    }
                }
                if (!assigned) core->slots[s].spill_idx = core->num_extra_flops++;
            } else {
                bool assigned = false;
                if (arm_pure_leaf && !slot_cross_call[s]) {
                    if (s < core->num_params) {
                        uint8_t pref = param_abi_reg[s];
                        if (pref >= 1 && pref <= 5 &&
                            pnr_reg_free_for_slot(core, pref, slot_first[s], slot_last[s],
                                                  slot_first, slot_last, slot_used)) {
                            core->slots[s].phys = pref;
                            pinned_gpr_mask |= (1u << pref);
                            assigned = true;
                        }
                    }
                    for (int k = 0; !assigned && k < 5; k++) {
                        uint8_t r = ARM_LEAF_INT[k];
                        if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                                  slot_first, slot_last, slot_used)) {
                            core->slots[s].phys = r;
                            pinned_gpr_mask |= (1u << r);
                            assigned = true;
                            break;
                        }
                    }
                    for (int k = 0; !assigned && k < 2; k++) {
                        uint8_t r = ARM_CALLER_INT[k]; /* x15, x14: keep x9..x13 (5 comb regs) */
                        if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                                  slot_first, slot_last, slot_used)) {
                            core->slots[s].phys = r;
                            pinned_gpr_mask |= (1u << r);
                            assigned = true;
                            break;
                        }
                    }
                }
                if (!assigned) {
                    for (int k = 0; k < 10; k++) {
                        uint8_t r = ARM_INT_PIN[k];
                        if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                                  slot_first, slot_last, slot_used)) {
                            core->slots[s].phys = r;
                            core->used_callee_mask |= (1u << r);
                            if (k + 1 > max_int_used) max_int_used = k + 1;
                            assigned = true;
                            break;
                        }
                    }
                }
                if (!assigned && !slot_cross_call[s]) {
                    for (int k = 0; k < 4; k++) {
                        uint8_t r = ARM_CALLER_INT[k]; /* call-free overflow -> x15..x12 (keeps x9..x11 comb) */
                        if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                                  slot_first, slot_last, slot_used)) {
                            core->slots[s].phys = r;
                            pinned_gpr_mask |= (1u << r);
                            assigned = true;
                            break;
                        }
                    }
                }
                if (!assigned) core->slots[s].spill_idx = core->num_extra_flops++;
            }
        }
        core->num_int_flops = (uint16_t)max_int_used;
        core->num_fp_flops  = (uint16_t)max_fp_used;
        for (int k = 0; k < 7; k++) {
            uint8_t cand = ARM_INT_COMB[k];
            if (!(pinned_gpr_mask & (1u << cand))) active_int_comb[n_active_int_comb++] = cand;
        }
        n_arm_base_int_comb = n_active_int_comb;
        if (!core->has_calls && !core->uses_va_start && !core->dynamic_stack &&
            !has_mem_block && !has_atomic_or_asm) {
            for (uint32_t j = start; j < end; j++) {
                uint8_t jop = g_cf.nodes[j].op;
                if (jop == OP_ARG || jop == OP_CORE_TAIL) { arm_tail_arg_start = j; break; }
            }
            for (int k = 0; k < 5; k++) {
                uint8_t cand = ARM_LEAF_INT[k];
                if (!(pinned_gpr_mask & (1u << cand))) active_int_comb[n_active_int_comb++] = cand;
            }
        }
        for (int k = 0; k < 16; k++) {
            uint8_t cand = ARM_FP_COMB[k];
            if (!(pinned_fp_mask & (1u << REG_FP_NUM(cand)))) active_fp_comb[n_active_fp_comb++] = cand;
        }
    } else if (target_arch == ARCH_RV64) {
        /* RISC-V 64 (LP64D): caller-saved t3..t6 / ft3..ft7 in pure leaf cores,
         * callee-saved s1..s11 (11) & fs0..fs11 (12) for call-crossing or overflow */
        int max_int_used = 0, max_fp_used = 0;
        uint32_t pinned_gpr_mask = 0;
        uint32_t pinned_fp_mask  = 0;
        bool rv_pure_leaf = !core->has_calls && !core->uses_va_start && !has_any_tail;
        for (uint16_t idx = 0; idx < core->num_locals; idx++) {
            uint16_t s = slot_order[idx];
            if (!slot_used[s] || !slot_cross_call[s]) continue;
            if (core->slots[s].is_fp) {
                for (int k = 0; k < 12; k++) {
                    uint8_t r = RV64_FP_PIN[k];
                    if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                              slot_first, slot_last, slot_used)) {
                        core->slots[s].phys = r;
                        core->used_callee_fp_mask |= (1u << REG_FP_NUM(r));
                        if (k + 1 > max_fp_used) max_fp_used = k + 1;
                        break;
                    }
                }
            } else {
                for (int k = 0; k < 11; k++) {
                    uint8_t r = RV64_INT_PIN[k];
                    if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                              slot_first, slot_last, slot_used)) {
                        core->slots[s].phys = r;
                        core->used_callee_mask |= (1u << r);
                        if (k + 1 > max_int_used) max_int_used = k + 1;
                        break;
                    }
                }
            }
        }
        for (uint16_t idx = 0; idx < core->num_locals; idx++) {
            uint16_t s = slot_order[idx];
            if (!slot_used[s] || core->slots[s].phys != REG_SPILLED) continue;
            if (core->slots[s].is_fp) {
                bool assigned = false;
                if (rv_pure_leaf && !slot_cross_call[s]) {
                    for (int k = 0; k < 5; k++) {
                        uint8_t r = RV64_CALLER_FP[k];
                        if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                                  slot_first, slot_last, slot_used)) {
                            core->slots[s].phys = r;
                            pinned_fp_mask |= (1u << REG_FP_NUM(r));
                            assigned = true;
                            break;
                        }
                    }
                }
                if (!assigned) {
                    for (int k = 0; k < 12; k++) {
                        uint8_t r = RV64_FP_PIN[k];
                        if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                                  slot_first, slot_last, slot_used)) {
                            core->slots[s].phys = r;
                            core->used_callee_fp_mask |= (1u << REG_FP_NUM(r));
                            if (k + 1 > max_fp_used) max_fp_used = k + 1;
                            assigned = true;
                            break;
                        }
                    }
                }
                if (!assigned) core->slots[s].spill_idx = core->num_extra_flops++;
            } else {
                bool assigned = false;
                if (rv_pure_leaf && !slot_cross_call[s]) {
                    for (int k = 0; k < 4; k++) {
                        uint8_t r = RV64_CALLER_INT[k];
                        if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                                  slot_first, slot_last, slot_used)) {
                            core->slots[s].phys = r;
                            pinned_gpr_mask |= (1u << r);
                            assigned = true;
                            break;
                        }
                    }
                }
                if (!assigned) {
                    for (int k = 0; k < 11; k++) {
                        uint8_t r = RV64_INT_PIN[k];
                        if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                                  slot_first, slot_last, slot_used)) {
                            core->slots[s].phys = r;
                            core->used_callee_mask |= (1u << r);
                            if (k + 1 > max_int_used) max_int_used = k + 1;
                            assigned = true;
                            break;
                        }
                    }
                }
                if (!assigned) core->slots[s].spill_idx = core->num_extra_flops++;
            }
        }
        core->num_int_flops = (uint16_t)max_int_used;
        core->num_fp_flops  = (uint16_t)max_fp_used;
        for (int k = 0; k < 8; k++) {
            uint8_t cand = RV64_INT_COMB[k];
            if (!(pinned_gpr_mask & (1u << cand))) active_int_comb[n_active_int_comb++] = cand;
        }
        for (int k = 0; k < 9; k++) {
            uint8_t cand = RV64_FP_COMB[k];
            if (!(pinned_fp_mask & (1u << REG_FP_NUM(cand)))) active_fp_comb[n_active_fp_comb++] = cand;
        }
    } else if (target_arch == ARCH_XTENSA) {
        /* Xtensa ESP32 (call0): callee-saved a12..a15, caller-saved a8..a11.
         * FP and vector slots spill; the integer core is the first milestone. */
        int max_int_used = 0;
        for (uint16_t idx = 0; idx < core->num_locals; idx++) {
            uint16_t s = slot_order[idx];
            if (!slot_used[s]) continue;
            if (core->slots[s].is_fp || core->slots[s].is_vec) {
                core->slots[s].spill_idx = core->num_extra_flops++;
                continue;
            }
            bool assigned = false;
            for (int k = 0; k < 4; k++) {
                uint8_t r = XTENSA_INT_PIN[k];
                if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                          slot_first, slot_last, slot_used)) {
                    core->slots[s].phys = r;
                    core->used_callee_mask |= (1u << r);
                    if (k + 1 > max_int_used) max_int_used = k + 1;
                    assigned = true;
                    break;
                }
            }
            if (!assigned) {
                core->slots[s].spill_idx = core->num_extra_flops++;
            }
        }
        core->num_int_flops = (uint16_t)max_int_used;
        core->num_fp_flops  = 0;
        for (int k = 0; k < 4; k++) active_int_comb[n_active_int_comb++] = XTENSA_INT_COMB[k];
    } else if (target_arch == ARCH_X86) {
        /* IA-32 (cdecl): callee-saved ebx/esi/edi are the Flip-Flops.  eax,
         * ecx and edx are emitter scratch and are never allocated: the
         * two-address encoder freely overwrites them for materialised
         * constants, address temporaries and fixed-register sequences.
         * ebp/esp are reserved (frame and stack pointer).  FP slots spill
         * until x87 lowering lands. */
        int max_int_used = 0;
        for (uint16_t idx = 0; idx < core->num_locals; idx++) {
            uint16_t s = slot_order[idx];
            if (!slot_used[s]) continue;
            if (core->slots[s].is_fp || core->slots[s].is_vec) {
                core->slots[s].spill_idx = core->num_extra_flops++;
                continue;
            }
            /* An inline asm can clobber every GPR (its operands pin esi/edi/
             * ecx, and eax/ecx/edx are scratch), and the asm bytes are
             * opaque to the allocator.  A flop live across one must live in
             * memory: its register home is not preserved by the template. */
            if (asm_first != UINT32_MAX &&
                slot_first[s] <= asm_last && slot_last[s] >= asm_first) {
                core->slots[s].spill_idx = core->num_extra_flops++;
                continue;
            }
            bool assigned = false;
            for (int k = 0; k < 3; k++) {
                uint8_t r = X86_INT_PIN[k];
                if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                          slot_first, slot_last, slot_used)) {
                    core->slots[s].phys = r;
                    core->used_callee_mask |= (1u << r);
                    if (k + 1 > max_int_used) max_int_used = k + 1;
                    assigned = true;
                    break;
                }
            }
            if (!assigned) core->slots[s].spill_idx = core->num_extra_flops++;
        }
        core->num_int_flops = (uint16_t)max_int_used;
        core->num_fp_flops  = 0;
    } else if (target_arch == ARCH_Z80 || target_arch == ARCH_6502 || target_arch == ARCH_M68K ||
               target_arch == ARCH_I8086 || target_arch == ARCH_PDP11) {
        /* 8-bit targets (Z80/6502), M68K, 8086 and PDP-11: spill all locals to
         * frame slots. */
        for (uint16_t idx = 0; idx < core->num_locals; idx++) {
            uint16_t s = slot_order[idx];
            if (!slot_used[s]) continue;
            core->slots[s].spill_idx = core->num_extra_flops++;
        }
        core->num_int_flops = 0;
        core->num_fp_flops  = 0;
    } else {
        /* x86-64: interval-color call-crossing int -> rbx, r12..r15 (5);
         * call-free int -> r8..r10 (+3) or rbx, r12..r15; call-free FP -> the
         * volatile XMM pool.  Windows x64 uses a narrower scratch and XMM pool
         * because rdi/rsi and xmm6..xmm15 are non-volatile there. */
        bool win64 = cf_target_windows();
        const uint8_t *x64_int_comb = win64 ? X64_WIN_INT_COMB : X64_INT_COMB;
        int x64_int_comb_n = win64 ? 3 : 6;
        const uint8_t *x64_fp_comb = win64 ? X64_WIN_FP_COMB : X64_FP_COMB;
        int x64_fp_comb_n = win64 ? 3 : 13;
        const uint8_t *x64_caller_fp = win64 ? X64_WIN_CALLER_FP : X64_CALLER_FP;
        int x64_caller_fp_n = win64 ? 3 : 8;
        uint32_t pinned_gpr_mask = 0;
        uint32_t pinned_xmm_mask = 0;

        /* Pass 3a: Prioritize hottest call-crossing int slots for callee-saved rbx, r12..r15 */
        for (uint16_t idx = 0; idx < core->num_locals; idx++) {
            uint16_t s = slot_order[idx];
            if (!slot_used[s] || core->slots[s].is_fp || !slot_cross_call[s]) continue;
            for (int k = 0; k < 5; k++) {
                uint8_t r = X64_CALLEE_INT[k];
                if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                          slot_first, slot_last, slot_used)) {
                    core->slots[s].phys = r;
                    core->used_callee_mask |= (1u << r);
                    pinned_gpr_mask |= (1u << r);
                    break;
                }
            }
        }

        /* Pass 3b: Interval-color hottest call-free int & FP slots (and spill overflow) */
        uint32_t pinned_xmm_cnt = 0;
        uint32_t max_xmm_pins = win64 ? 3u : (core->has_calls ? 5u : 7u);
        for (uint16_t idx = 0; idx < core->num_locals; idx++) {
            uint16_t s = slot_order[idx];
            if (!slot_used[s]) continue;
            if (core->slots[s].is_fp) {
                bool assigned = false;
                if (!slot_cross_call[s] && pinned_xmm_cnt < max_xmm_pins) {
                    for (int k = 0; k < x64_caller_fp_n; k++) {
                        uint8_t xr = x64_caller_fp[k];
                        if (pnr_reg_free_for_slot(core, xr, slot_first[s], slot_last[s],
                                                  slot_first, slot_last, slot_used)) {
                            core->slots[s].phys = xr;
                            if (!(pinned_xmm_mask & (1u << REG_FP_NUM(xr)))) pinned_xmm_cnt++;
                            pinned_xmm_mask |= (1u << REG_FP_NUM(xr));
                            assigned = true;
                            break;
                        }
                    }
                }
                if (!assigned) {
                    core->slots[s].phys = REG_SPILLED;
                    core->slots[s].spill_idx = core->num_extra_flops++;
                }
            } else {
                if (core->slots[s].phys != REG_SPILLED) continue; /* already assigned in 3a */
                bool assigned = false;
                if (!slot_cross_call[s] && s >= core->num_params) {
                    for (int k = 0; k < 3; k++) {
                        uint8_t r = X64_CALLER_INT[k];
                        if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                                  slot_first, slot_last, slot_used)) {
                            core->slots[s].phys = r;
                            pinned_gpr_mask |= (1u << r);
                            assigned = true;
                            break;
                        }
                    }
                }
                if (!assigned) {
                    for (int k = 0; k < 5; k++) {
                        uint8_t r = X64_CALLEE_INT[k];
                        if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                                  slot_first, slot_last, slot_used)) {
                            core->slots[s].phys = r;
                            core->used_callee_mask |= (1u << r);
                            pinned_gpr_mask |= (1u << r);
                            assigned = true;
                            break;
                        }
                    }
                }
                if (!assigned && !slot_cross_call[s]) {
                    for (int k = 0; k < 3; k++) {
                        uint8_t r = X64_CALLER_INT[k];
                        if (pnr_reg_free_for_slot(core, r, slot_first[s], slot_last[s],
                                                  slot_first, slot_last, slot_used)) {
                            core->slots[s].phys = r;
                            pinned_gpr_mask |= (1u << r);
                            assigned = true;
                            break;
                        }
                    }
                }
                if (!assigned) {
                    core->slots[s].phys = REG_SPILLED;
                    core->slots[s].spill_idx = core->num_extra_flops++;
                }
            }
        }

        /* Build combinational register pools excluding pinned regs */
        core->num_int_flops = (uint16_t)__builtin_popcount(pinned_gpr_mask);
        core->num_fp_flops  = (uint16_t)__builtin_popcount(pinned_xmm_mask);
        for (int k = 0; k < x64_int_comb_n; k++) {
            uint8_t cand = x64_int_comb[k];
            if (!(pinned_gpr_mask & (1u << cand))) active_int_comb[n_active_int_comb++] = cand;
        }
        for (int k = 0; k < x64_fp_comb_n; k++) {
            uint8_t cand = x64_fp_comb[k];
            if (!(pinned_xmm_mask & (1u << REG_FP_NUM(cand)))) active_fp_comb[n_active_fp_comb++] = cand;
        }
    }

    int32_t int_free_at[14];
    int32_t fp_free_at[16];
    int32_t int_owner[14];
    int32_t fp_owner[16];
    for (int r = 0; r < 14; r++) { int_free_at[r] = -1; int_owner[r] = -1; }
    for (int r = 0; r < 16; r++) { fp_free_at[r]  = -1; fp_owner[r]  = -1; }

    int32_t cal_int_free_at[12];
    int32_t cal_fp_free_at[12];
    for (int k = 0; k < 12; k++) {
        cal_int_free_at[k] = -1;
        cal_fp_free_at[k]  = -1;
    }

    int32_t spill_free_at[256];
    for (int k = 0; k < 256; k++) spill_free_at[k] = -1;

    uint16_t num_spills = 0;

    /* Step 4: Linear-scan register allocation and coalescing. The latest
     * end of a previously assigned wire answers register conflicts in O(1). */
    uint32_t live_until[64] = {0};
    for (uint32_t i = start; i < end; i++) {
        if (i > start) {
            const Node *previous = &g_cf.nodes[i - 1];
            uint8_t reg = previous->reg;
            if (!(previous->flags & FLAG_DEAD) && reg < 64 && s_last_use[i - 1] > live_until[reg])
                live_until[reg] = s_last_use[i - 1];
        }
        Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || !op_produces_value(n->op)) continue;

        uint32_t end_use = s_last_use[i];
        bool is_fp = (n->flags & FLAG_FLOAT) != 0;

        /* 4a. Zero-cost Flip-Flop Pinning (with swap-safety check) */
        if (n->op == OP_FFLOP_RD) {
            int slot = n->imm;
            uint8_t preg = core->slots[slot].phys;
            /* Only pin when the flop itself dies here on 2-address targets
             * (IA-32/x64 can overwrite input registers in-place).  3-address
             * ARM64 and RV64 never clobber input operands on read. */
            if (target_arch != ARCH_ARM64 && target_arch != ARCH_RV64 &&
                slot_last[slot] > (uint32_t)end_use) preg = REG_NONE;
            if (preg != REG_SPILLED && preg != REG_NONE && live_until[preg] <= i) {
                bool clobbered = false;
                for (uint32_t k = i + 1; k < end_use; k++) {
                    Node *kn = &g_cf.nodes[k];
                    if (!(kn->flags & FLAG_DEAD) && kn->op == OP_FFLOP_WR &&
                        core->slots[kn->imm].phys == preg) {
                        clobbered = true;
                        break;
                    }
                }
                if (!clobbered) {
                    n->reg = preg;
                    n->flags |= FLAG_PINNED;
                    continue;
                }
            }
        }

        /* 4b. Direct Flip-Flop Destination Coalescing
         * Handles single-use FFLOP_WR, multi-use rotated loops (i+1 -> FFLOP_WR + BR_CMP_IMM),
         * AND 2-address unary-chain coalescing on x86-64 (e.g. MUL -> ASR_IMM -> FFLOP_WR)! */
        if (end_use > i) {
            uint32_t coal_wr_idx = s_first_flop_write[i];
            uint32_t coal_end = end_use;
            int coal_slot = coal_wr_idx ? g_cf.nodes[coal_wr_idx].imm : -1;
            if (coal_slot < 0 && target_arch == ARCH_X64 && !is_fp && s_first_use[i] == end_use) {
                /* Coalesce through a sole unary/imm user on 2-address x86-64. */
                const Node *un = &g_cf.nodes[end_use];
                uint32_t write = s_first_flop_write[end_use];
                if (write && un->in0 == i && un->in1 == WIRE_NONE &&
                    (un->op == OP_ASR_IMM || un->op == OP_LSR_IMM || un->op == OP_SHL_IMM ||
                     un->op == OP_ADD_IMM || un->op == OP_SUB_IMM || un->op == OP_AND_IMM ||
                     un->op == OP_SXTW)) {
                    coal_slot = g_cf.nodes[write].imm;
                    coal_wr_idx = write;
                    coal_end = s_last_use[end_use];
                }
            }
            if (coal_slot >= 0 && (core->slots[coal_slot].is_fp != 0) == is_fp) {
                uint8_t preg = core->slots[coal_slot].phys;
                if (preg != REG_SPILLED && preg != REG_NONE) {
                    bool safe = live_until[preg] <= i;
                    /* Never coalesce across a call into a caller-saved register! */
                    if (s_call_pref[coal_end] > s_call_pref[i]) {
                        bool is_callee_saved =
                            (!REG_IS_FP(preg) && (core->used_callee_mask & (1u << preg))) ||
                            (REG_IS_FP(preg) && (core->used_callee_fp_mask & (1u << REG_FP_NUM(preg))));
                        if (!is_callee_saved) safe = false;
                    }
                    /* Between i+1..coal_end: allow only the single FFLOP_WR at coal_wr_idx,
                     * and no other read/write of coal_slot or control flow before coal_end. */
                    for (uint32_t k = i + 1; safe && k <= coal_end; k++) {
                        if (k == coal_wr_idx) continue;
                        Node *kn = &g_cf.nodes[k];
                        if (kn->flags & FLAG_DEAD) continue;
                        if (kn->op == OP_FFLOP_WR && core->slots[kn->imm].phys == preg) {
                            safe = false;
                        } else if (kn->op == OP_FFLOP_RD && core->slots[kn->imm].phys == preg && k < coal_wr_idx) {
                            safe = false;
                        } else if (k < coal_end && (kn->op == OP_LABEL || kn->op == OP_JMP_IND || kn->op == OP_SWITCH_TBL ||
                                                   is_branch_op(kn->op))) {
                            safe = false;
                        }
                    }
                    if (safe) {
                        n->reg = preg;
                        continue;
                    }
                }
            }
        }

        /* 4b-abi. Zero-copy ABI register coalescing (OP_RET, OP_ARG, call result) */
        if ((target_arch == ARCH_ARM64 || target_arch == ARCH_X64) &&
            i < main_end && end_use > i && s_call_pref[end_use] == s_call_pref[i] &&
            n->op != OP_LABEL_ADDR) {
            bool is_vec = false;
            if (n->op == OP_VLOAD || n->op == OP_VADD || n->op == OP_VSUB ||
                n->op == OP_VMUL || n->op == OP_VFMA || n->op == OP_VSPLAT ||
                n->op == OP_VBIT || n->op == OP_VMIN || n->op == OP_VMAX ||
                n->op == OP_VCMPEQZ || n->op == OP_VPADAL)
                is_vec = true;
            if (!is_vec) {
                uint8_t abi_cand = REG_NONE;
                if (s_first_use[i] == end_use) {
                    const Node *un = &g_cf.nodes[end_use];
                    if (un->op == OP_RET && un->in0 == i && !(un->aux & ARG_QUAD)) {
                        abi_cand = is_fp ? (uint8_t)32u : 0u; /* x0/d0 or rax/xmm0 */
                    } else if (un->op == OP_ARG && un->in0 == i && !(un->aux & ARG_QUAD)) {
                        uint32_t ridx = un->aux & ~ARG_QUAD;
                        if (target_arch == ARCH_ARM64) {
                            if (un->next == 0xffffu && ridx < 8u)
                                abi_cand = is_fp ? (uint8_t)(32u + ridx) : (uint8_t)ridx;
                        } else if (!cf_target_windows()) {
                            /* Win64 assigns argument slots positionally across
                             * the integer and FP classes; aux is only the
                             * class-relative index, so coalescing must not use
                             * it directly. The call-bundle emitter handles it. */
                            if (is_fp && ridx < 8u) abi_cand = (uint8_t)(32u + ridx);
                            else if (!is_fp && ridx < 6u) abi_cand = X64_ARG_GPR[ridx];
                        }
                    }
                }
                if (abi_cand == REG_NONE &&
                    (n->op == OP_CORE_CALL || n->op == OP_EXTERN_CALL || n->op == OP_CALL_IND) &&
                    n->in2 == WIRE_NONE) {
                    abi_cand = is_fp ? (uint8_t)32u : 0u; /* x0/d0 or rax/xmm0 */
                }
                if (abi_cand != REG_NONE && live_until[abi_cand] <= i &&
                    pnr_comb_reg_free(abi_cand, i, is_fp ? active_fp_comb : active_int_comb,
                                      is_fp ? n_active_fp_comb : n_active_int_comb,
                                      is_fp ? fp_free_at : int_free_at) &&
                    pnr_abi_interval_safe(core, target_arch, i, end_use, abi_cand, is_fp,
                                          slot_first, slot_last, slot_used)) {
                    pnr_reserve_comb_reg(abi_cand, end_use,
                                         is_fp ? active_fp_comb : active_int_comb,
                                         is_fp ? n_active_fp_comb : n_active_int_comb,
                                         is_fp ? fp_free_at : int_free_at);
                    n->reg = abi_cand;
                    continue;
                }
            }
        }

        /* 4c. Cross-call combinational wires: allocate into unused callee-saved regs before spilling */
        if (s_call_pref[end_use] > s_call_pref[i]) {
            bool cal_got = false;
            bool is_vec = (n->op == OP_VLOAD || n->op == OP_VADD || n->op == OP_VSUB ||
                           n->op == OP_VMUL || n->op == OP_VFMA || n->op == OP_VSPLAT ||
                           n->op == OP_VBIT || n->op == OP_VMIN || n->op == OP_VMAX ||
                           n->op == OP_VCMPEQZ || n->op == OP_VPADAL);
            if (!is_vec && (target_arch == ARCH_ARM64 || target_arch == ARCH_RV64 ||
                            (target_arch == ARCH_X64 && !is_fp))) {
                const uint8_t *pool = NULL;
                int pool_cnt = 0;
                int32_t *cal_free = is_fp ? cal_fp_free_at : cal_int_free_at;
                if (target_arch == ARCH_ARM64) {
                    pool = is_fp ? ARM_FP_PIN : ARM_INT_PIN;
                    pool_cnt = is_fp ? 8 : 10;
                } else if (target_arch == ARCH_RV64) {
                    pool = is_fp ? RV64_FP_PIN : RV64_INT_PIN;
                    pool_cnt = is_fp ? 12 : 11;
                } else {
                    pool = X64_CALLEE_INT;
                    pool_cnt = 5;
                }
                int cur_limit = (i >= main_end && target_arch != ARCH_X64)
                                ? (is_fp ? (int)core->num_fp_flops : (int)core->num_int_flops)
                                : pool_cnt;
                if (cur_limit > pool_cnt) cur_limit = pool_cnt;
                for (int k = 0; k < cur_limit; k++) {
                    uint8_t cand = pool[k];
                    if (cal_free[k] > (int32_t)i || live_until[cand] > i) continue;
                    if (!pnr_reg_free_for_slot(core, cand, i, end_use, slot_first, slot_last, slot_used))
                        continue;
                    if (i >= main_end) {
                        uint32_t orig = s_cold_origin[i];
                        bool clash = false;
                        for (uint32_t m = start; m < orig; m++) {
                            const Node *mn = &g_cf.nodes[m];
                            if (!(mn->flags & FLAG_DEAD) && mn->reg == cand && s_last_use[m] > orig) {
                                clash = true; break;
                            }
                        }
                        if (clash) continue;
                    }
                    cal_free[k] = (int32_t)end_use;
                    n->reg = cand;
                    if (is_fp) {
                        core->used_callee_fp_mask |= (1u << REG_FP_NUM(cand));
                        if (k + 1 > (int)core->num_fp_flops) core->num_fp_flops = (uint16_t)(k + 1);
                    } else {
                        core->used_callee_mask |= (1u << cand);
                        if (target_arch != ARCH_X64 && k + 1 > (int)core->num_int_flops)
                            core->num_int_flops = (uint16_t)(k + 1);
                    }
                    cal_got = true;
                    break;
                }
            }
            if (cal_got) continue;
            const uint16_t sp_need = pnr_op_is_vec(n->op) ? 2u : 1u;
            uint16_t sp_slot = 0;
            bool reused = false;
            for (uint16_t sp = 0; sp_need == 1u && sp < num_spills && sp < 256u; sp++) {
                /* `>= i`, not `> i`: at i == free_at the previous occupant is
                 * still live inside this node's operand list, so reusing the
                 * slot would overwrite it while its last consumer still needs
                 * it (a MEM_LD feeding SXTW/ADD in the same node). */
                if (spill_free_at[sp] >= (int32_t)i) continue;
                if (i >= main_end) {
                    uint32_t orig = s_cold_origin[i];
                    bool clash = false;
                    for (uint32_t m = start; m < orig; m++) {
                        const Node *mn = &g_cf.nodes[m];
                        if (!(mn->flags & FLAG_DEAD) && mn->reg == REG_SPILLED &&
                            mn->next == sp && s_last_use[m] > orig) {
                            clash = true; break;
                        }
                    }
                    if (clash) continue;
                }
                sp_slot = sp;
                reused = true;
                break;
            }
            if (!reused) {
                /* Same rule as slot spills: a 16-byte value must start on an even
                 * 8-byte index or `str q` lands 8 bytes past a 16-byte boundary. */
                if (sp_need == 2u && (num_spills & 1u)) num_spills++;
                sp_slot = num_spills;
                num_spills = (uint16_t)(num_spills + sp_need);
            }
            if (sp_slot < 256u) {
                if ((int32_t)end_use > spill_free_at[sp_slot])
                    spill_free_at[sp_slot] = (int32_t)end_use;
                if (sp_need == 2u && sp_slot + 1u < 256u) spill_free_at[sp_slot + 1u] = (int32_t)end_use;
            }
            n->reg  = REG_SPILLED;
            n->next = sp_slot;
            if (target_arch == ARCH_ARM64 || target_arch == ARCH_X64) pnr_mark_remat(i);
            continue;
        }

        /* 4c-bis (x86-64 only): two-operand destination tying. x86-64 ALU/FP
         * ops are destructive, so the emitter emits `mov rd, rn; op rd, rm`
         * whenever the destination lands in a fresh register. When an input
         * wire dies at this node, hand its register to the destination: the
         * leading move disappears and the op becomes one instruction.
         * Both x64 pools are caller-saved, and 4c already spilled anything
         * that crosses a call, so no extra call-crossing check is needed. */
        if (target_arch == ARCH_X64 && s_last_use[i] > i && s_last_use[i] < end) {
            uint16_t tie = WIRE_NONE;
            if (!is_fp) {
                uint8_t op = n->op;
                if (op == OP_ADD || op == OP_SUB || op == OP_AND ||
                    op == OP_OR || op == OP_XOR || op == OP_MUL) {
                    tie = n->in0;
                    /* in1 is fine too for commutative ops when in0 is pinned */
                    if (!x64_tie_ok(core, tie, i) &&
                        (op == OP_ADD || op == OP_AND || op == OP_OR || op == OP_XOR || op == OP_MUL))
                        tie = n->in1;
                }
            } else {
                uint8_t op = n->op;
                if (op == OP_FADD || op == OP_FSUB || op == OP_FMUL || op == OP_FDIV ||
                    op == OP_FMIN || op == OP_FMAX || op == OP_DSP_FMADD || op == OP_DSP_FMSUB)
                    tie = n->in0;
            }
            if (tie != WIRE_NONE && x64_tie_ok(core, tie, i)) {
                uint8_t preg = g_cf.nodes[tie].reg;
                int pool = -1;
                if (is_fp) {
                    for (int r = 0; r < n_active_fp_comb; r++)
                        if (active_fp_comb[r] == preg) { pool = r; break; }
                } else {
                    for (int r = 0; r < n_active_int_comb; r++)
                        if (active_int_comb[r] == preg) { pool = r; break; }
                }
                if (pool >= 0 && (is_fp ? fp_free_at[pool] : int_free_at[pool]) <= (int32_t)i) {
                    if (i >= main_end) {
                        uint32_t orig = s_cold_origin[i];
                        bool clash = false;
                        for (uint32_t k = start; k < orig; k++) {
                            const Node *kn = &g_cf.nodes[k];
                            if (!(kn->flags & FLAG_DEAD) && kn->reg == preg && s_last_use[k] > orig) {
                                clash = true; break;
                            }
                        }
                        if (!clash) {
                            if (is_fp) fp_free_at[pool] = (int32_t)end_use;
                            else       int_free_at[pool] = (int32_t)end_use;
                            n->reg = preg;
                            continue;
                        }
                    } else {
                        if (is_fp) fp_free_at[pool] = (int32_t)end_use;
                        else       int_free_at[pool] = (int32_t)end_use;
                        n->reg = preg;
                        continue;
                    }
                }
            }
        }

        /* 4d. Allocate from appropriate combinational register pool */
        bool got = false;
        if (is_fp) {
            for (int r = 0; r < n_active_fp_comb; r++) {
                if (fp_free_at[r] <= (int32_t)i) {
                    uint8_t cand = active_fp_comb[r];
                    if (i >= main_end) {
                        uint32_t orig = s_cold_origin[i];
                        bool clash = false;
                        for (uint32_t k = start; k < orig; k++) {
                            const Node *kn = &g_cf.nodes[k];
                            if (!(kn->flags & FLAG_DEAD) && kn->reg == cand && s_last_use[k] > orig) {
                                clash = true; break;
                            }
                        }
                        if (clash) continue;
                    }
                    fp_free_at[r] = (int32_t)end_use;
                    fp_owner[r]   = (int32_t)i;
                    n->reg = cand;
                    got = true;
                    break;
                }
            }
        } else {
            for (int r = 0; r < n_active_int_comb; r++) {
                if (target_arch == ARCH_ARM64 && r >= n_arm_base_int_comb &&
                    end_use >= arm_tail_arg_start) continue;
                if (int_free_at[r] <= (int32_t)i) {
                    uint8_t cand = active_int_comb[r];
                    if (i >= main_end) {
                        uint32_t orig = s_cold_origin[i];
                        bool clash = false;
                        for (uint32_t k = start; k < orig; k++) {
                            const Node *kn = &g_cf.nodes[k];
                            if (!(kn->flags & FLAG_DEAD) && kn->reg == cand && s_last_use[k] > orig) {
                                clash = true; break;
                            }
                        }
                        if (clash) continue;
                    }
                    int_free_at[r] = (int32_t)end_use;
                    int_owner[r]   = (int32_t)i;
                    n->reg = cand;
                    got = true;
                    break;
                }
            }
        }
        /* 4e: Belady farthest-use eviction in hot loops when all combinational regs are full */
        if (!got && i < main_end && g_cf_node_heat[i] >= 10u && !pnr_op_is_vec(n->op)) {
            int32_t *f_arr = is_fp ? fp_free_at : int_free_at;
            int32_t *o_arr = is_fp ? fp_owner   : int_owner;
            const uint8_t *c_arr = is_fp ? active_fp_comb : active_int_comb;
            int n_act = is_fp ? n_active_fp_comb : n_active_int_comb;
            int victim = -1;
            int32_t best_end = (int32_t)end_use;
            for (int r = 0; r < n_act; r++) {
                if (!is_fp && target_arch == ARCH_ARM64 && r >= n_arm_base_int_comb &&
                    end_use >= arm_tail_arg_start) continue;
                int32_t ow = o_arr[r];
                if (ow < (int32_t)start || ow >= (int32_t)i) continue;
                const Node *on = &g_cf.nodes[ow];
                if ((on->flags & FLAG_DEAD) || on->reg != c_arr[r] || pnr_op_is_vec(on->op)) continue;
                if (f_arr[r] <= best_end || s_last_use[ow] >= main_end) continue;
                if (g_cf_node_heat[ow] > g_cf_node_heat[i]) continue;
                /* Ensure no other live node between ow and i shares c_arr[r] */
                bool shared = false;
                for (uint32_t m = (uint32_t)ow + 1; m < i; m++) {
                    const Node *mn = &g_cf.nodes[m];
                    if (!(mn->flags & FLAG_DEAD) && mn->reg == c_arr[r] && s_last_use[m] > (uint32_t)ow) {
                        shared = true; break;
                    }
                }
                if (shared) continue;
                best_end = f_arr[r];
                victim = r;
            }
            if (victim >= 0) {
                int32_t ow = o_arr[victim];
                uint16_t sp_slot = 0;
                bool reused = false;
                for (uint16_t sp = 0; sp < num_spills && sp < 256u; sp++) {
                    /* Same off-by-one as the fresh-slot path: at ow == free_at
                     * the slot is still holding a live value, so it may not be
                     * handed out for the spill we are about to write. */
                    if (spill_free_at[sp] >= ow) continue;
                    sp_slot = sp; reused = true; break;
                }
                if (!reused) {
                    sp_slot = num_spills++;
                }
                if (sp_slot < 256u && f_arr[victim] > spill_free_at[sp_slot]) {
                    spill_free_at[sp_slot] = f_arr[victim];
                }
                g_cf.nodes[ow].reg  = REG_SPILLED;
                g_cf.nodes[ow].next = sp_slot;
                if (target_arch == ARCH_ARM64 || target_arch == ARCH_X64) pnr_mark_remat(ow);
                f_arr[victim] = (int32_t)end_use;
                o_arr[victim] = (int32_t)i;
                n->reg = c_arr[victim];
                got = true;
            }
        }
        if (!got) {
            const uint16_t sp_need = pnr_op_is_vec(n->op) ? 2u : 1u;
            uint16_t sp_slot = 0;
            bool reused = false;
            for (uint16_t sp = 0; sp_need == 1u && sp < num_spills && sp < 256u; sp++) {
                /* `>= i`, not `> i`: at i == free_at the previous occupant is
                 * still live inside this node's operand list, so reusing the
                 * slot would overwrite it while its last consumer still needs
                 * it (a MEM_LD feeding SXTW/ADD in the same node). */
                if (spill_free_at[sp] >= (int32_t)i) continue;
                if (i >= main_end) {
                    uint32_t orig = s_cold_origin[i];
                    bool clash = false;
                    for (uint32_t m = start; m < orig; m++) {
                        const Node *mn = &g_cf.nodes[m];
                        if (!(mn->flags & FLAG_DEAD) && mn->reg == REG_SPILLED &&
                            mn->next == sp && s_last_use[m] > orig) {
                            clash = true; break;
                        }
                    }
                    if (clash) continue;
                }
                sp_slot = sp;
                reused = true;
                break;
            }
            if (!reused) {
                /* Same rule as slot spills: a 16-byte value must start on an even
                 * 8-byte index or `str q` lands 8 bytes past a 16-byte boundary. */
                if (sp_need == 2u && (num_spills & 1u)) num_spills++;
                sp_slot = num_spills;
                num_spills = (uint16_t)(num_spills + sp_need);
            }
            if (sp_slot < 256u) {
                if ((int32_t)end_use > spill_free_at[sp_slot])
                    spill_free_at[sp_slot] = (int32_t)end_use;
                if (sp_need == 2u && sp_slot + 1u < 256u) spill_free_at[sp_slot + 1u] = (int32_t)end_use;
            }
            n->reg  = REG_SPILLED;
            n->next = sp_slot;
            if (target_arch == ARCH_ARM64 || target_arch == ARCH_X64) pnr_mark_remat(i);
        }
    }

    core->num_spills = num_spills;
    if (target_arch == ARCH_ARM64 && getenv("CF_PNR_CHECK")) {
        for (uint16_t s = 0; s < core->num_locals; s++) {
            if (!slot_used[s] || core->slots[s].phys != REG_SPILLED) continue;
            uint32_t n_rd = 0, n_wr = 0, max_heat = 0;
            for (uint32_t i = start; i < end; i++) {
                const Node *n = &g_cf.nodes[i];
                if ((n->flags & FLAG_DEAD) || (n->op != OP_FFLOP_RD && n->op != OP_FFLOP_WR) || n->imm != s) continue;
                if (n->op == OP_FFLOP_RD) n_rd++; else n_wr++;
                if (g_cf_node_heat[i] > max_heat) max_heat = g_cf_node_heat[i];
            }
            fprintf(stderr, "[pnr] %-20s spilled slot %u: rd=%u wr=%u heat=%u\n",
                    core->name, (unsigned)s, n_rd, n_wr, max_heat);
        }
    }

    /* ---- ARM64 FP allocation profile (CF_PNR_CHECK=1) ---------------------
     * One line per core summarising who got which tier of the FP file.  This is
     * the view that makes pool tuning safe: when slots start consuming the
     * combinational window, `comb=` shrinks and `spilled=` grows, which is
     * exactly the trade that cost the raytracer 2.10 -> 5.25 ms.
     * Off by default so it costs nothing at compile time. */
    if (target_arch == ARCH_ARM64 && getenv("CF_PNR_CHECK")) {
        uint32_t slot_mask = 0, comb_mask = 0, islot_mask = 0, icomb_mask = 0;
        uint16_t n_slot_fp = 0, n_fp_spilled = 0, n_int_spilled = 0;
        uint16_t n_vec_slot = 0, n_vec_hi = 0;   /* vector slots, and those above q7 */
        for (uint16_t s = 0; s < core->num_locals; s++) {
            uint8_t preg = core->slots[s].phys;
            if (!slot_used[s]) continue;
            if (preg == REG_SPILLED) {
                if (core->slots[s].is_fp) n_fp_spilled++; else n_int_spilled++;
                continue;
            }
            if (preg == REG_NONE) continue;
            if (core->slots[s].is_vec) {
                n_vec_slot++;
                if (REG_IS_FP(preg) && REG_FP_NUM(preg) > 7) n_vec_hi++;
            }
            if (REG_IS_FP(preg)) { slot_mask |= (1u << REG_FP_NUM(preg)); n_slot_fp++; }
            else if (preg < 32u) islot_mask |= (1u << preg);
        }
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            if ((n->flags & FLAG_DEAD) || n->reg == REG_SPILLED || n->reg == REG_NONE) continue;
            if (n->op == OP_FFLOP_RD || n->op == OP_FFLOP_WR) continue;
            if (REG_IS_FP(n->reg)) comb_mask |= (1u << REG_FP_NUM(n->reg));
            else if (n->reg < 32u)  icomb_mask |= (1u << n->reg);
        }
        fprintf(stderr, "[pnr] %-20s fp slots=0x%08x comb=0x%08x free=0x%08x | spills=%u fp_sp=%u int_sp=%u vec=%u vec_hi=%u\n",
                core->name, slot_mask, comb_mask,
                ~(slot_mask | comb_mask) & 0x7FFFFFFFu, (unsigned)core->num_spills,
                (unsigned)n_fp_spilled, (unsigned)n_int_spilled,
                (unsigned)n_vec_slot, (unsigned)n_vec_hi);
        fprintf(stderr, "[pnr] %-20s int slots=0x%08x comb=0x%08x free=0x%08x\n", "",
                islot_mask, icomb_mask, ~(islot_mask | icomb_mask));
        {
            uint32_t n_remat = 0;
            for (uint32_t i = start; i < end; i++) if (g_cf_remat[i]) n_remat++;
            fprintf(stderr, "[pnr] %-20s rematerialised spills: %u\n", "", n_remat);
        }
        (void)n_slot_fp;
    }
}

void cf_pnr_allocate(int target_arch) {
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (core->state == CF_CORE_PRUNED || !cf_core_has_body(core)) continue;
        pnr_one_core(core, target_arch);
        core->state = CF_CORE_ALLOCATED;
    }
    cf_unit_transition(CF_UNIT_ALLOCATED);
}

/* The emitters use the same live operands and back-edges as PnR. */
bool cf_pnr_is_loop_header(uint32_t label, uint32_t position) {
    return s_last_hot_branch[label] > position;
}

bool cf_pnr_arm_int_store_only(uint32_t wire) {
    return s_last_use[wire] > wire && !s_arm_other_use[wire];
}

#ifdef CF_EMBED
const CfScratch cf_scratch_pnr[] = {
    CF_SCRATCH_ENTRY(g_cf_remat),
    CF_SCRATCH_ENTRY(s_last_use),
    CF_SCRATCH_ENTRY(s_first_use),
    CF_SCRATCH_ENTRY(s_first_flop_write),
    CF_SCRATCH_ENTRY(s_arm_other_use),
    CF_SCRATCH_ENTRY(s_last_hot_branch),
    CF_SCRATCH_ENTRY(s_call_pref),
    CF_SCRATCH_ENTRY(s_in_call_loop),
    CF_SCRATCH_ENTRY(s_loop_depth),
    CF_SCRATCH_ENTRY(s_cold_origin),
    CF_SCRATCH_ENTRY(s_lbl_node),
    CF_SCRATCH_ENTRY(s_bb_use),
    CF_SCRATCH_ENTRY(s_bb_def),
    CF_SCRATCH_ENTRY(s_bb_cold),
    CF_SCRATCH_ENTRY(s_bb_in),
    CF_SCRATCH_ENTRY(s_bb_out),
    CF_SCRATCH_ENTRY(s_node_bb),
    {NULL, 0}
};
#endif
