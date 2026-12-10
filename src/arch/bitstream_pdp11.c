/* ============================================================================
 * CFabric — Digital PDP-11 Bitstream Emitter
 *
 * Data model: 16-bit ints and offsets in a flat 64 KiB address space.  The
 * image is loaded at 01000 by the runner (or SIMH's `load`), so absolute
 * addresses can be baked in after the code size is known.
 *
 * Frame layout (R4 is the frame pointer):
 *    0(R4)       : saved return address (a copy of R5, so nested calls are
 *                  safe: JSR overwrites R5)
 *    2(R4)       : caller's R4
 *    4(R4)       : caller's R5, pushed by JSR
 *    6 + 2*k(R4) : incoming stack argument k (caller pushes right-to-left)
 *   -2*(slot+1)(R4) : spilled local / expression slot
 *   -frame_bytes(R4) .. : OP_STACK_ADDR local memory (arrays & structs)
 *
 * Register use:
 *   R0 : accumulator / return value / effective address
 *   R1 : secondary operand, shift counts, multiply low half
 *   R2 : tertiary operand; high half of the ASHC pair, divisor scratch
 *   R3 : low half of the ASHC pair, absolute-value scratch
 *   R4 : frame pointer (saved and restored by every callee)
 *   R5 : link register (JSR return address), SP : R6, PC : R7
 *
 * Almost every IR operation is a single instruction with a memory operand:
 * `ADD -6(R4), R0` replaces the 8086's load/op/store triple.  Everything is
 * still spilled between operations; the assembler-level tricks the IR relies
 * on (dense tests, flags) are not attempted.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "pdp11_enc.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t off;
    uint32_t target;
    uint8_t  kind;
} Pdp11Fixup;

enum {
    P11F_LABEL     = 0, /* absolute 16-bit code address of a local label */
    P11F_CORE_CALL = 1, /* absolute 16-bit address of a compiled core */
    P11F_CORE_ADDR = 2, /* same, materialized as a value (function pointers) */
    P11F_STR       = 3, /* absolute address in the string pool (writer) */
    P11F_GLOB      = 4, /* absolute address in the global arena (writer) */
    P11F_HELPER    = 5  /* absolute address of an emitted runtime helper */
};

enum { P11_HELPER_SDIVMOD = 0, P11_HELPER_COUNT = 1 };

static Pdp11Buf  s_b;
static uint32_t  s_code_base = PDP11_CODE_ORG;
static uint32_t  s_lbl[MAX_LABELS];
static Pdp11Fixup s_fix[MAX_FIXUPS];
static uint32_t  s_fix_cnt;
static uint32_t  s_args[MAX_CALL_ARGS];
static uint32_t  s_argc;
static uint32_t  s_frame_bytes;
static bool      s_need_sdivmod;
static uint32_t  s_helper_off[P11_HELPER_COUNT];

static void add_fixup(uint8_t kind, uint32_t off, uint32_t target) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "pdp11: too many fixups");
    s_fix[s_fix_cnt++] = (Pdp11Fixup){off, target, kind};
}

static int16_t slot_disp(uint16_t slot) {
    int32_t d = -2 * ((int32_t)slot + 1);
    if (d < -32768 || d > 32767) cf_die(0, "pdp11: frame slot offset out of range");
    return (int16_t)d;
}

static uint16_t expr_slot(const IPCore *core, uint16_t node_id) {
    return (uint16_t)(core->num_extra_flops + g_cf.nodes[node_id].next);
}

static Pdp11Op slot_op(uint16_t slot) { return pdp11_idx(PDP11_R4, slot_disp(slot)); }

static void load_slot(uint8_t reg, uint16_t slot) {
    pdp11_mov(&s_b, slot_op(slot), pdp11_r(reg));
}

static void store_slot(uint16_t slot, uint8_t reg) {
    pdp11_mov(&s_b, pdp11_r(reg), slot_op(slot));
}

/* Argument k of the current frame. */
static Pdp11Op arg_op(uint32_t k) {
    return pdp11_idx(PDP11_R4, (int16_t)(6 + 2 * (int32_t)k));
}

static uint16_t cc_base(uint8_t cc) {
    switch (cc) {
        case CC_EQ: return PDP11_BEQ;
        case CC_NE: return PDP11_BNE;
        case CC_LT: return PDP11_BLT;
        case CC_LE: return PDP11_BLE;
        case CC_GT: return PDP11_BGT;
        case CC_GE: return PDP11_BGE;
        case CC_LO: return PDP11_BLO;
        case CC_LS: return PDP11_BLOS;
        case CC_HI: return PDP11_BHI;
        case CC_HS: return PDP11_BHIS;
        default:    return PDP11_BEQ;
    }
}

static uint16_t invert_cc(uint16_t base) {
    switch (base) {
        case PDP11_BEQ:  return PDP11_BNE;
        case PDP11_BNE:  return PDP11_BEQ;
        case PDP11_BLT:  return PDP11_BGE;
        case PDP11_BGE:  return PDP11_BLT;
        case PDP11_BLE:  return PDP11_BGT;
        case PDP11_BGT:  return PDP11_BLE;
        case PDP11_BLO:  return PDP11_BHIS;
        case PDP11_BHIS: return PDP11_BLO;
        case PDP11_BLOS: return PDP11_BHI;
        case PDP11_BHI:  return PDP11_BLOS;
        default:         return PDP11_BEQ;
    }
}

/* R0 = 1 when the flags satisfy cc, else 0.  Unlike x86, the PDP-11 MOV sets
 * N and Z (and clears V), so the boolean must be built after the branch: a
 * MOV between the comparison and the Bcc would destroy the condition. */
static void materialize_cc(uint8_t cc) {
    pdp11_branch(&s_b, invert_cc(cc_base(cc)), 3);   /* false: skip to CLR */
    pdp11_mov(&s_b, pdp11_imm(1), pdp11_r(PDP11_R0));
    pdp11_branch(&s_b, PDP11_BR, 1);
    pdp11_clr(&s_b, pdp11_r(PDP11_R0));
}

/* Far conditional branch: an inverted Bcc skips over a 2-word absolute JMP. */
static void emit_jcc_label(uint8_t cc, uint32_t label) {
    pdp11_branch(&s_b, invert_cc(cc_base(cc)), 2);
    uint32_t jmp = s_b.off;
    pdp11_jmp(&s_b, pdp11_abs(0));
    add_fixup(P11F_LABEL, jmp + 2u, label);
}

/* Wait for the DL11 transmitter to drain before stopping.  Without this the
 * last character can still be in flight when HALT executes (SIMH models the
 * write as a scheduled event and drops it once the CPU stops). */
void cf_pdp11_emit_console_drain(Pdp11Buf *b) {
    pdp11_tstb(b, pdp11_abs(0177564u));
    pdp11_branch(b, PDP11_BPL, -3);
}

static void emit_epilogue(void) {
    pdp11_mov(&s_b, pdp11_at(PDP11_R4), pdp11_r(PDP11_R5));      /* MOV (R4),R5  */
    pdp11_mov(&s_b, pdp11_r(PDP11_R4), pdp11_r(PDP11_SP));       /* MOV R4,SP    */
    /* RTS restores R5 from (SP) and pops it, so leave SP on the word JSR
     * pushed: [ret][oldR4][oldR5][arg0] -> SP must be R4+4. */
    pdp11_add(&s_b, pdp11_imm(4), pdp11_r(PDP11_SP));            /* ADD #4,SP    */
    pdp11_mov(&s_b, pdp11_idx(PDP11_R4, 2), pdp11_r(PDP11_R4));  /* MOV 2(R4),R4 */
    pdp11_rts(&s_b, PDP11_R5);
}

/* Set the flags for (a <cc> b).  PDP-11 CMP is one of the few instructions
 * that subtracts the *destination* from the source, so `CMP a, b` compares
 * a against b directly and no scratch register is needed. */
static void emit_compare(Pdp11Op a, Pdp11Op b) {
    pdp11_cmp(&s_b, a, b);                   /* CMP src,dst computes src - dst */
}

/* OP_MEM_LD/ST effective address into R0.  R1/R2 are scratch. */
static void emit_mem_addr(const IPCore *core, const Node *n) {
    load_slot(PDP11_R0, expr_slot(core, n->in0));
    if (n->in1 != WIRE_NONE) {
        load_slot(PDP11_R1, expr_slot(core, n->in1));
        uint8_t sc = (uint8_t)((n->aux >> 4) & 3u);
        if (sc) {
            pdp11_mov(&s_b, pdp11_imm(sc), pdp11_r(PDP11_R2));
            pdp11_ash(&s_b, PDP11_R1, PDP11_R2);   /* R1 <<= sc */
        }
        pdp11_add(&s_b, pdp11_r(PDP11_R1), pdp11_r(PDP11_R0));
    }
    if (n->imm != 0)
        pdp11_add(&s_b, pdp11_imm((uint16_t)n->imm), pdp11_r(PDP11_R0));
}

/* R0 = R0 shifted; count is an immediate.  Positive ASH counts shift left and
 * negative ones shift right.  ASH is arithmetic only, so a logical right shift
 * goes through ASHC on a zero-extended R2:R3 pair. */
static void emit_shift_imm(uint8_t op, uint8_t aux) {
    uint8_t cnt = (uint8_t)(aux & 0x1Fu);
    if (cnt == 0u) return;
    if (op == OP_SHL_IMM) {
        pdp11_mov(&s_b, pdp11_imm(cnt), pdp11_r(PDP11_R1));
        pdp11_ash(&s_b, PDP11_R0, PDP11_R1);
    } else if (op == OP_ASR_IMM) {
        pdp11_mov(&s_b, pdp11_imm((uint16_t)-(int)cnt), pdp11_r(PDP11_R1));
        pdp11_ash(&s_b, PDP11_R0, PDP11_R1);
    } else {
        /* LSR: R2:R3 = 0:value, then ASHC by -cnt. */
        pdp11_mov(&s_b, pdp11_r(PDP11_R0), pdp11_r(PDP11_R3));
        pdp11_clr(&s_b, pdp11_r(PDP11_R2));
        pdp11_mov(&s_b, pdp11_imm((uint16_t)-(int)cnt), pdp11_r(PDP11_R1));
        pdp11_ashc(&s_b, PDP11_R2, PDP11_R1);
        pdp11_mov(&s_b, pdp11_r(PDP11_R3), pdp11_r(PDP11_R0));
    }
}

/* Signed division and remainder helper.  Called with the standard convention
 * (args at 6(R4)/8(R4)); returns the quotient in R0 and the remainder in R1.
 * Hardware DIV is unsigned, so the signs are split off, the magnitudes are
 * divided, and the results are negated as needed.  Every BPL below skips
 * exactly one NEG. */
static void emit_sdivmod_helper(void) {
    s_helper_off[P11_HELPER_SDIVMOD] = s_b.off;

    pdp11_push(&s_b, PDP11_R4);
    pdp11_push(&s_b, PDP11_R5);
    pdp11_mov(&s_b, pdp11_r(PDP11_SP), pdp11_r(PDP11_R4));

    pdp11_mov(&s_b, arg_op(0), pdp11_r(PDP11_R0));   /* R0 = a */
    pdp11_mov(&s_b, arg_op(1), pdp11_r(PDP11_R2));   /* R2 = b */
    pdp11_push(&s_b, PDP11_R0);                      /* [a] remainder sign */
    pdp11_push(&s_b, PDP11_R2);                      /* [b][a] quotient sign */

    pdp11_tst(&s_b, pdp11_r(PDP11_R0));
    pdp11_branch(&s_b, PDP11_BPL, 1);
    pdp11_neg(&s_b, pdp11_r(PDP11_R0));              /* R0 = |a| */

    pdp11_tst(&s_b, pdp11_r(PDP11_R2));
    pdp11_branch(&s_b, PDP11_BPL, 1);
    pdp11_neg(&s_b, pdp11_r(PDP11_R2));              /* R2 = |b| */

    pdp11_mov(&s_b, pdp11_r(PDP11_R0), pdp11_r(PDP11_R1));  /* dividend low */
    pdp11_clr(&s_b, pdp11_r(PDP11_R0));                     /* dividend high */
    pdp11_div(&s_b, pdp11_r(PDP11_R2), PDP11_R0);           /* quotient / remainder */

    pdp11_pop(&s_b, PDP11_R2);                       /* b */
    pdp11_pop(&s_b, PDP11_R3);                       /* a */

    pdp11_xor(&s_b, pdp11_r(PDP11_R3), PDP11_R2);    /* N = sign(a ^ b) */
    pdp11_branch(&s_b, PDP11_BPL, 1);
    pdp11_neg(&s_b, pdp11_r(PDP11_R0));

    pdp11_tst(&s_b, pdp11_r(PDP11_R3));              /* remainder follows a */
    pdp11_branch(&s_b, PDP11_BPL, 1);
    pdp11_neg(&s_b, pdp11_r(PDP11_R1));

    pdp11_mov(&s_b, pdp11_at(PDP11_R4), pdp11_r(PDP11_R5));
    pdp11_mov(&s_b, pdp11_r(PDP11_R4), pdp11_r(PDP11_SP));
    pdp11_add(&s_b, pdp11_imm(4), pdp11_r(PDP11_SP));
    pdp11_mov(&s_b, pdp11_idx(PDP11_R4, 2), pdp11_r(PDP11_R4));
    pdp11_rts(&s_b, PDP11_R5);
}

static void emit_core(IPCore *core) {
    core->jit_offset = s_b.off;
    s_argc = 0;
    uint32_t core_fix_start = s_fix_cnt;
    memset(s_lbl, 0, sizeof(s_lbl));

    uint16_t max_slots = core->num_extra_flops;
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op != OP_NOP && n->op != OP_LABEL && n->op != OP_JMP &&
            n->op != OP_BRZ && n->op != OP_BRNZ && n->op != OP_BR_CMP &&
            n->op != OP_BR_CMP_IMM && n->op != OP_RET && n->op != OP_MEM_ST &&
            n->op != OP_FFLOP_WR && n->op != OP_ARG) {
            uint16_t s = (uint16_t)(core->num_extra_flops + n->next + 1u);
            if (s > max_slots) max_slots = s;
        }
    }
    uint32_t local_mem = (core->local_mem_bytes + 1u) & ~1u;
    s_frame_bytes = (uint32_t)max_slots * 2u + local_mem;
    if (s_frame_bytes > 32000u)
        cf_die(0, "pdp11: stack frame is too large (%u bytes)", s_frame_bytes);

    /* Prologue */
    pdp11_push(&s_b, PDP11_R4);
    pdp11_push(&s_b, PDP11_R5);
    pdp11_mov(&s_b, pdp11_r(PDP11_SP), pdp11_r(PDP11_R4));
    if (s_frame_bytes)
        pdp11_sub(&s_b, pdp11_imm((uint16_t)s_frame_bytes), pdp11_r(PDP11_SP));

    for (uint16_t p = 0; p < core->num_params; p++) {
        pdp11_mov(&s_b, arg_op(p), pdp11_r(PDP11_R0));
        store_slot(core->slots[p].spill_idx, PDP11_R0);
    }

    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        uint16_t dst = (uint16_t)(core->num_extra_flops + n->next);

        switch (n->op) {
        case OP_NOP:
            break;
        case OP_LABEL:
            if ((uint32_t)n->imm < MAX_LABELS) s_lbl[n->imm] = s_b.off;
            break;
        case OP_CONST:
            /* CLR is one word shorter than MOV #0. */
            if (g_cf.consts[n->imm] == 0)
                pdp11_clr(&s_b, slot_op(dst));
            else
                pdp11_mov(&s_b, pdp11_imm((uint16_t)g_cf.consts[n->imm]), slot_op(dst));
            break;
        case OP_FFLOP_RD:
            load_slot(PDP11_R0, core->slots[n->imm].spill_idx);
            store_slot(dst, PDP11_R0);
            break;
        case OP_FFLOP_WR:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            store_slot(core->slots[n->imm].spill_idx, PDP11_R0);
            break;
        case OP_COPY:
        case OP_SXTW:
        case OP_UXTW:
        case OP_SXTH:
        case OP_UXTH:
            pdp11_mov(&s_b, slot_op(expr_slot(core, n->in0)), slot_op(dst));
            break;
        case OP_SXTB:
            pdp11_movb(&s_b, slot_op(expr_slot(core, n->in0)), pdp11_r(PDP11_R0));
            store_slot(dst, PDP11_R0);
            break;
        case OP_UXTB:
            pdp11_movb(&s_b, slot_op(expr_slot(core, n->in0)), pdp11_r(PDP11_R0));
            pdp11_bic(&s_b, pdp11_imm(0xFF00u), pdp11_r(PDP11_R0));
            store_slot(dst, PDP11_R0);
            break;
        case OP_ADD:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            pdp11_add(&s_b, slot_op(expr_slot(core, n->in1)), pdp11_r(PDP11_R0));
            store_slot(dst, PDP11_R0);
            break;
        case OP_ADD_IMM:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            if (n->imm == 1)       pdp11_inc(&s_b, pdp11_r(PDP11_R0));
            else if (n->imm == -1) pdp11_dec(&s_b, pdp11_r(PDP11_R0));
            else                   pdp11_add(&s_b, pdp11_imm((uint16_t)n->imm), pdp11_r(PDP11_R0));
            store_slot(dst, PDP11_R0);
            break;
        case OP_SUB:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            pdp11_sub(&s_b, slot_op(expr_slot(core, n->in1)), pdp11_r(PDP11_R0));
            store_slot(dst, PDP11_R0);
            break;
        case OP_SUB_IMM:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            if (n->imm == 1)       pdp11_dec(&s_b, pdp11_r(PDP11_R0));
            else if (n->imm == -1) pdp11_inc(&s_b, pdp11_r(PDP11_R0));
            else                   pdp11_sub(&s_b, pdp11_imm((uint16_t)n->imm), pdp11_r(PDP11_R0));
            store_slot(dst, PDP11_R0);
            break;
        case OP_NEG:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            pdp11_neg(&s_b, pdp11_r(PDP11_R0));
            store_slot(dst, PDP11_R0);
            break;
        case OP_ABS:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            pdp11_tst(&s_b, pdp11_r(PDP11_R0));
            pdp11_branch(&s_b, PDP11_BPL, 1);      /* skip the NEG */
            pdp11_neg(&s_b, pdp11_r(PDP11_R0));
            store_slot(dst, PDP11_R0);
            break;
        case OP_BITNOT:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            pdp11_com(&s_b, pdp11_r(PDP11_R0));
            store_slot(dst, PDP11_R0);
            break;
        case OP_LNOT:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            pdp11_tst(&s_b, pdp11_r(PDP11_R0));
            materialize_cc(CC_EQ);
            store_slot(dst, PDP11_R0);
            break;
        case OP_MUL:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            pdp11_mul(&s_b, slot_op(expr_slot(core, n->in1)), PDP11_R0);
            store_slot(dst, PDP11_R1);            /* low half of R0:R1 */
            break;
        case OP_SMULH:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            pdp11_mul(&s_b, slot_op(expr_slot(core, n->in1)), PDP11_R0);
            store_slot(dst, PDP11_R0);            /* high half */
            break;
        case OP_MULHI32:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            pdp11_mul(&s_b, slot_op(expr_slot(core, n->in1)), PDP11_R0);
            store_slot(dst, PDP11_R0);
            break;
        case OP_UDIV:
        case OP_UMOD:
            load_slot(PDP11_R1, expr_slot(core, n->in0));   /* dividend low */
            pdp11_clr(&s_b, pdp11_r(PDP11_R0));              /* high word = 0 */
            pdp11_div(&s_b, slot_op(expr_slot(core, n->in1)), PDP11_R0);
            store_slot(dst, n->op == OP_UDIV ? PDP11_R0 : PDP11_R1);
            break;
        case OP_SDIV:
        case OP_SMOD: {
            s_need_sdivmod = true;
            /* Push b then a, call the helper, and read the half we want. */
            pdp11_mov(&s_b, slot_op(expr_slot(core, n->in1)), pdp11_pre(PDP11_SP));
            pdp11_mov(&s_b, slot_op(expr_slot(core, n->in0)), pdp11_pre(PDP11_SP));
            uint32_t call = s_b.off;
            pdp11_jsr(&s_b, PDP11_R5, pdp11_abs(0));
            add_fixup(P11F_HELPER, call + 2u, P11_HELPER_SDIVMOD);
            pdp11_add(&s_b, pdp11_imm(4), pdp11_r(PDP11_SP));
            store_slot(dst, n->op == OP_SDIV ? PDP11_R0 : PDP11_R1);
            break;
        }
        case OP_AND:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            load_slot(PDP11_R1, expr_slot(core, n->in1));
            pdp11_com(&s_b, pdp11_r(PDP11_R1));
            pdp11_bic(&s_b, pdp11_r(PDP11_R1), pdp11_r(PDP11_R0));
            store_slot(dst, PDP11_R0);
            break;
        case OP_AND_IMM:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            pdp11_bic(&s_b, pdp11_imm((uint16_t)~g_cf.consts[n->imm]), pdp11_r(PDP11_R0));
            store_slot(dst, PDP11_R0);
            break;
        case OP_OR:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            pdp11_bis(&s_b, slot_op(expr_slot(core, n->in1)), pdp11_r(PDP11_R0));
            store_slot(dst, PDP11_R0);
            break;
        case OP_XOR:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            pdp11_xor(&s_b, slot_op(expr_slot(core, n->in1)), PDP11_R0);
            store_slot(dst, PDP11_R0);
            break;
        case OP_SHL_IMM:
        case OP_LSR_IMM:
        case OP_ASR_IMM:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            emit_shift_imm(n->op, n->aux);
            store_slot(dst, PDP11_R0);
            break;
        case OP_SHL:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            load_slot(PDP11_R1, expr_slot(core, n->in1));
            pdp11_ash(&s_b, PDP11_R0, PDP11_R1);
            store_slot(dst, PDP11_R0);
            break;
        case OP_ASR:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            load_slot(PDP11_R1, expr_slot(core, n->in1));
            pdp11_neg(&s_b, pdp11_r(PDP11_R1));
            pdp11_ash(&s_b, PDP11_R0, PDP11_R1);
            store_slot(dst, PDP11_R0);
            break;
        case OP_LSR:
            load_slot(PDP11_R3, expr_slot(core, n->in0));
            pdp11_clr(&s_b, pdp11_r(PDP11_R2));
            load_slot(PDP11_R1, expr_slot(core, n->in1));
            pdp11_neg(&s_b, pdp11_r(PDP11_R1));
            pdp11_ashc(&s_b, PDP11_R2, PDP11_R1);
            store_slot(dst, PDP11_R3);
            break;
        case OP_DSP_ADD_SHL:
        case OP_DSP_ADD_ASR:
            load_slot(PDP11_R0, expr_slot(core, n->in1));
            emit_shift_imm(n->op == OP_DSP_ADD_SHL ? OP_SHL_IMM : OP_ASR_IMM, n->aux);
            pdp11_add(&s_b, slot_op(expr_slot(core, n->in0)), pdp11_r(PDP11_R0));
            store_slot(dst, PDP11_R0);
            break;
        case OP_DSP_MADD:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            pdp11_mul(&s_b, slot_op(expr_slot(core, n->in1)), PDP11_R0);
            pdp11_add(&s_b, slot_op(expr_slot(core, n->in2)), pdp11_r(PDP11_R1));
            store_slot(dst, PDP11_R1);
            break;
        case OP_DSP_MSUB:
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            pdp11_mul(&s_b, slot_op(expr_slot(core, n->in1)), PDP11_R0);
            load_slot(PDP11_R0, expr_slot(core, n->in2));
            pdp11_sub(&s_b, pdp11_r(PDP11_R1), pdp11_r(PDP11_R0));
            store_slot(dst, PDP11_R0);
            break;
        case OP_CMP:
            emit_compare(slot_op(expr_slot(core, n->in0)),
                         slot_op(expr_slot(core, n->in1)));
            materialize_cc(n->aux);
            store_slot(dst, PDP11_R0);
            break;
        case OP_CMP_IMM:
            emit_compare(slot_op(expr_slot(core, n->in0)), pdp11_imm((uint16_t)n->imm));
            materialize_cc(n->aux);
            store_slot(dst, PDP11_R0);
            break;
        case OP_MUX:
            /* in2 ? in0 : in1.  Every value operand is a frame slot, so each
             * MOV below is exactly two words. */
            pdp11_tst(&s_b, slot_op(expr_slot(core, n->in2)));
            pdp11_branch(&s_b, PDP11_BEQ, 3);       /* skip true-branch + BR */
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            pdp11_branch(&s_b, PDP11_BR, 2);        /* skip the false value */
            load_slot(PDP11_R0, expr_slot(core, n->in1));
            store_slot(dst, PDP11_R0);
            break;
        case OP_MUX_CMP_IMM:
            emit_compare(slot_op(expr_slot(core, n->in2)), pdp11_imm((uint16_t)n->imm));
            pdp11_branch(&s_b, cc_base(n->aux), 3); /* skip false-branch + BR */
            load_slot(PDP11_R0, expr_slot(core, n->in1));
            pdp11_branch(&s_b, PDP11_BR, 2);
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            store_slot(dst, PDP11_R0);
            break;
        case OP_MUX_TST1:
            load_slot(PDP11_R0, expr_slot(core, n->in2));
            pdp11_bit(&s_b, pdp11_imm(1), pdp11_r(PDP11_R0));
            pdp11_branch(&s_b, PDP11_BEQ, 5);       /* bit clear: false value */
            load_slot(PDP11_R0, expr_slot(core, n->in1));
            pdp11_add(&s_b, pdp11_imm(n->aux), pdp11_r(PDP11_R0));
            pdp11_branch(&s_b, PDP11_BR, 2);
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            store_slot(dst, PDP11_R0);
            break;
        case OP_STACK_ADDR:
            pdp11_mov(&s_b, pdp11_r(PDP11_R4), pdp11_r(PDP11_R0));
            if ((uint32_t)n->imm != s_frame_bytes)
                pdp11_sub(&s_b, pdp11_imm((uint16_t)(s_frame_bytes - (uint32_t)n->imm)),
                          pdp11_r(PDP11_R0));
            store_slot(dst, PDP11_R0);
            break;
        case OP_STR_ADDR:
            pdp11_mov(&s_b, pdp11_imm(0), pdp11_r(PDP11_R0));
            add_fixup(P11F_STR, s_b.off - 2u, (uint32_t)n->imm);
            store_slot(dst, PDP11_R0);
            break;
        case OP_GLOB_ADDR:
            pdp11_mov(&s_b, pdp11_imm(0), pdp11_r(PDP11_R0));
            add_fixup(P11F_GLOB, s_b.off - 2u, (uint32_t)n->imm);
            store_slot(dst, PDP11_R0);
            break;
        case OP_CORE_ADDR:
            if (n->aux == 1u)
                cf_die(0, "pdp11: external function addresses are not supported");
            pdp11_mov(&s_b, pdp11_imm(0), pdp11_r(PDP11_R0));
            add_fixup(P11F_CORE_ADDR, s_b.off - 2u, (uint32_t)n->imm);
            store_slot(dst, PDP11_R0);
            break;
        case OP_MEM_LD: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            if (n->in1 == WIRE_NONE && n->imm == 0) {
                Pdp11Op ptr = pdp11_idxd(PDP11_R4, slot_disp(expr_slot(core, n->in0)));
                if (mk == MEM_I8) {
                    pdp11_movb(&s_b, ptr, pdp11_r(PDP11_R0));
                } else if (mk == MEM_U8) {
                    pdp11_movb(&s_b, ptr, pdp11_r(PDP11_R0));
                    pdp11_bic(&s_b, pdp11_imm(0xFF00u), pdp11_r(PDP11_R0));
                } else {
                    pdp11_mov(&s_b, ptr, pdp11_r(PDP11_R0));
                }
            } else {
                emit_mem_addr(core, n);
                if (mk == MEM_I8) {
                    pdp11_movb(&s_b, pdp11_at(PDP11_R0), pdp11_r(PDP11_R0));
                } else if (mk == MEM_U8) {
                    pdp11_movb(&s_b, pdp11_at(PDP11_R0), pdp11_r(PDP11_R0));
                    pdp11_bic(&s_b, pdp11_imm(0xFF00u), pdp11_r(PDP11_R0));
                } else {
                    pdp11_mov(&s_b, pdp11_at(PDP11_R0), pdp11_r(PDP11_R0));
                }
            }
            store_slot(dst, PDP11_R0);
            break;
        }
        case OP_MEM_ST: {
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            if (n->in1 == WIRE_NONE && n->imm == 0) {
                Pdp11Op ptr = pdp11_idxd(PDP11_R4, slot_disp(expr_slot(core, n->in0)));
                load_slot(PDP11_R1, expr_slot(core, n->in2));
                if (mk == MEM_I8 || mk == MEM_U8)
                    pdp11_movb(&s_b, pdp11_r(PDP11_R1), ptr);
                else
                    pdp11_mov(&s_b, pdp11_r(PDP11_R1), ptr);
            } else {
                /* emit_mem_addr uses R0/R1 as scratch, so the value must be
                 * loaded afterwards. */
                emit_mem_addr(core, n);
                load_slot(PDP11_R1, expr_slot(core, n->in2));
                if (mk == MEM_I8 || mk == MEM_U8)
                    pdp11_movb(&s_b, pdp11_r(PDP11_R1), pdp11_at(PDP11_R0));
                else
                    pdp11_mov(&s_b, pdp11_r(PDP11_R1), pdp11_at(PDP11_R0));
            }
            break;
        }
        case OP_ARG:
            if (s_argc < MAX_CALL_ARGS)
                s_args[s_argc++] = expr_slot(core, n->in0);
            break;
        case OP_CORE_CALL:
        case OP_CORE_TAIL: {
            uint32_t argc = s_argc;
            for (int32_t k = (int32_t)argc - 1; k >= 0; k--)
                pdp11_mov(&s_b, slot_op((uint16_t)s_args[k]), pdp11_pre(PDP11_SP));
            s_argc = 0;
            uint32_t call = s_b.off;
            pdp11_jsr(&s_b, PDP11_R5, pdp11_abs(0));
            add_fixup(P11F_CORE_CALL, call + 2u, (uint32_t)n->imm);
            if (argc > 0u)
                pdp11_add(&s_b, pdp11_imm((uint16_t)(argc * 2u)), pdp11_r(PDP11_SP));
            if (n->op == OP_CORE_TAIL) emit_epilogue();
            else                       store_slot(dst, PDP11_R0);
            break;
        }
        case OP_CALL_IND: {
            uint32_t argc = s_argc;
            for (int32_t k = (int32_t)argc - 1; k >= 0; k--)
                pdp11_mov(&s_b, slot_op((uint16_t)s_args[k]), pdp11_pre(PDP11_SP));
            s_argc = 0;
            load_slot(PDP11_R0, expr_slot(core, n->in0));
            pdp11_jsr(&s_b, PDP11_R5, pdp11_at(PDP11_R0));
            if (argc > 0u)
                pdp11_add(&s_b, pdp11_imm((uint16_t)(argc * 2u)), pdp11_r(PDP11_SP));
            store_slot(dst, PDP11_R0);
            break;
        }
        case OP_EXTERN_CALL: {
            uint32_t argc = s_argc;
            const char *fn = g_cf.externs[n->imm].name;
            bool rt11 = g_cf.pdp11_rt11 != 0;
            if (strcmp(fn, "putchar") == 0 && argc >= 1u) {
                load_slot(PDP11_R0, (uint16_t)s_args[0]);
                if (rt11) {
                    pdp11_emt(&s_b, 0341u);         /* RT-11 .TTYOUT */
                } else {
                    /* Poll the console transmitter's DONE bit, then write XBUF. */
                    pdp11_tstb(&s_b, pdp11_abs(0177564u));
                    pdp11_branch(&s_b, PDP11_BPL, -3);
                    pdp11_movb(&s_b, pdp11_r(PDP11_R0), pdp11_abs(0177566u));
                }
            } else if (strcmp(fn, "getchar") == 0 ||
                       strcmp(fn, "getch") == 0 || strcmp(fn, "_getch") == 0) {
                if (rt11) {
                    pdp11_emt(&s_b, 0340u);         /* RT-11 .TTYIN */
                } else {
                    pdp11_tstb(&s_b, pdp11_abs(0177560u));
                    pdp11_branch(&s_b, PDP11_BPL, -3);
                    pdp11_movb(&s_b, pdp11_abs(0177562u), pdp11_r(PDP11_R0));
                }
            } else if (strcmp(fn, "exit") == 0 || strcmp(fn, "_exit") == 0 ||
                       strcmp(fn, "_Exit") == 0 || strcmp(fn, "dos_exit") == 0) {
                if (argc >= 1u) load_slot(PDP11_R0, (uint16_t)s_args[0]);
                if (rt11) {
                    pdp11_emt(&s_b, 0350u);         /* RT-11 .EXIT */
                    pdp11_halt(&s_b);               /* not reached under RT-11 */
                } else {
                    cf_pdp11_emit_console_drain(&s_b);
                    pdp11_halt(&s_b);
                }
            } else if (strcmp(fn, "putch") == 0 || strcmp(fn, "_putch") == 0 ||
                       strcmp(fn, "fputc") == 0) {
                if (argc >= 2u) load_slot(PDP11_R0, (uint16_t)s_args[1]);
                else            load_slot(PDP11_R0, (uint16_t)s_args[0]);
                if (rt11) {
                    pdp11_emt(&s_b, 0341u);
                } else {
                    pdp11_tstb(&s_b, pdp11_abs(0177564u));
                    pdp11_branch(&s_b, PDP11_BPL, -3);
                    pdp11_movb(&s_b, pdp11_r(PDP11_R0), pdp11_abs(0177566u));
                }
            } else {
                pdp11_clr(&s_b, pdp11_r(PDP11_R0));
            }
            s_argc = 0;
            store_slot(dst, PDP11_R0);
            break;
        }
        case OP_JMP: {
            uint32_t jmp = s_b.off;
            pdp11_jmp(&s_b, pdp11_abs(0));
            add_fixup(P11F_LABEL, jmp + 2u, (uint32_t)n->imm);
            break;
        }
        case OP_BRZ:
        case OP_BRNZ:
            pdp11_tst(&s_b, slot_op(expr_slot(core, n->in0)));
            emit_jcc_label(n->op == OP_BRZ ? CC_EQ : CC_NE, (uint32_t)n->imm);
            break;
        case OP_BR_CMP:
            emit_compare(slot_op(expr_slot(core, n->in0)),
                         slot_op(expr_slot(core, n->in1)));
            emit_jcc_label(n->aux, (uint32_t)n->imm);
            break;
        case OP_BR_CMP_IMM:
            emit_compare(slot_op(expr_slot(core, n->in0)),
                         pdp11_imm((uint16_t)n->next));
            emit_jcc_label(n->aux, (uint32_t)n->imm);
            break;
        case OP_RET:
            if (n->in0 != WIRE_NONE) load_slot(PDP11_R0, expr_slot(core, n->in0));
            else                     pdp11_clr(&s_b, pdp11_r(PDP11_R0));
            emit_epilogue();
            break;
        default:
            cf_die(0, "pdp11: unsupported IR op %u (%s)", (unsigned)n->op,
                   cf_op_name(n->op));
        }
    }

    emit_epilogue();

    for (uint32_t f = core_fix_start; f < s_fix_cnt; f++) {
        if (s_fix[f].kind != P11F_LABEL) continue;
        uint16_t addr = (uint16_t)(s_code_base + s_lbl[s_fix[f].target]);
        s_b.buf[s_fix[f].off]     = (uint8_t)(addr & 0xFFu);
        s_b.buf[s_fix[f].off + 1] = (uint8_t)((addr >> 8) & 0xFFu);
    }
}

void cf_bitstream_emit_pdp11(void) {
    s_b.buf = g_cf.jit_buf;
    s_b.off = 0;
    s_b.cap = JIT_BUF_SIZE;
    s_code_base = g_cf.pdp11_rt11 ? PDP11_SAV_CODE_ORG : PDP11_CODE_ORG;
    s_fix_cnt = 0;
    s_need_sdivmod = false;

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (g_cf.cores[c].is_defined) emit_core(&g_cf.cores[c]);
    }

    if (s_need_sdivmod) emit_sdivmod_helper();

    for (uint32_t f = 0; f < s_fix_cnt; f++) {
        uint32_t off = s_fix[f].off;
        uint16_t value;
        if (s_fix[f].kind == P11F_CORE_CALL || s_fix[f].kind == P11F_CORE_ADDR) {
            if (!g_cf.cores[s_fix[f].target].is_defined)
                cf_die(0, "pdp11: call to undefined core '%s'",
                       g_cf.cores[s_fix[f].target].name);
            value = (uint16_t)(s_code_base + g_cf.cores[s_fix[f].target].jit_offset);
        } else if (s_fix[f].kind == P11F_HELPER) {
            value = (uint16_t)(s_code_base + s_helper_off[s_fix[f].target]);
        } else {
            continue;
        }
        s_b.buf[off]     = (uint8_t)(value & 0xFFu);
        s_b.buf[off + 1] = (uint8_t)((value >> 8) & 0xFFu);
    }

    if (s_code_base + s_b.off > 0x10000u)
        cf_die(0, "pdp11: code (%u B at 0x%04x) does not fit in the 64 KiB address space",
               s_b.off, (unsigned)s_code_base);
    g_cf.jit_len = s_b.off;
}

/* --- Data/string fixups, patched by the raw-image writer ------------------- */
void cf_pdp11_patch_data(uint8_t *buf, uint16_t str_base, uint16_t data_base) {
    for (uint32_t f = 0; f < s_fix_cnt; f++) {
        uint16_t value;
        if (s_fix[f].kind == P11F_STR)       value = (uint16_t)(str_base + s_fix[f].target);
        else if (s_fix[f].kind == P11F_GLOB) value = (uint16_t)(data_base + s_fix[f].target);
        else continue;
        buf[s_fix[f].off]     = (uint8_t)(value & 0xFFu);
        buf[s_fix[f].off + 1] = (uint8_t)((value >> 8) & 0xFFu);
    }
}
