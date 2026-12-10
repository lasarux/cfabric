/* ============================================================================
 * CFabric — Intel 8086 (MS-DOS real mode) Bitstream Emitter
 *
 * Data model: 16-bit values, 16-bit offsets.  The compiler targets a single
 * 64 KiB .COM segment where CS = DS = ES = SS, so code, string pool, globals
 * and stack all live in one segment and every pointer is a 16-bit offset.
 *
 * Frame layout (BP):
 *   +4 + 2*k(BP) : incoming stack argument k (caller pushes right-to-left)
 *   +2(BP)       : return address (the call pushed IP)
 *    0(BP)       : saved caller BP
 *   -2*(slot+1)(BP) : spilled local / expression slot
 *   -frame_bytes(BP) .. : OP_STACK_ADDR local memory (arrays & structs)
 *
 * Register use:
 *   AX : primary accumulator / return value
 *   BX : secondary operand / effective-address scratch
 *   CX : shift counts
 *   DX : multiply & divide extension, DOS call parameters
 *   BP : frame pointer, SP : stack pointer
 * ============================================================================ */
#include "cfabric_ir.h"
#include "i8086_enc.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t off;
    uint32_t target;
    uint8_t  kind;
} I8086Fixup;

enum {
    IFIX_LABEL     = 0, /* rel16 to a local label */
    IFIX_CORE_CALL = 1, /* rel16 to a compiled core */
    IFIX_CORE_ADDR = 2, /* abs16 address of a compiled core */
    IFIX_STR       = 3, /* abs16 string-pool address (patched by the writer) */
    IFIX_GLOB      = 4  /* abs16 global-data address (patched by the writer) */
};

static I8086Buf  s_b;
static uint16_t  s_code_base = I8086_COM_CODE_ORG;
static uint32_t  s_lbl[MAX_LABELS];
static I8086Fixup s_fix[MAX_FIXUPS];
static uint32_t  s_fix_cnt;
static uint32_t  s_args[MAX_CALL_ARGS];
static uint32_t  s_argc;
static uint32_t  s_frame_bytes;

static void add_fixup(uint8_t kind, uint32_t off, uint32_t target) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "8086: too many fixups");
    s_fix[s_fix_cnt++] = (I8086Fixup){off, target, kind};
}

static int16_t slot_disp(uint16_t slot) {
    int32_t d = -2 * ((int32_t)slot + 1);
    if (d < -32768 || d > 32767) cf_die(0, "8086: frame slot offset out of range");
    return (int16_t)d;
}

static uint16_t expr_slot(const IPCore *core, uint16_t node_id) {
    return (uint16_t)(core->num_extra_flops + g_cf.nodes[node_id].next);
}

static void load_slot(uint8_t reg, uint16_t slot) {
    i8086_mov_rm(&s_b, reg, I86_RM_BP, slot_disp(slot));
}

static void store_slot(uint16_t slot, uint8_t reg) {
    i8086_mov_mr(&s_b, I86_RM_BP, slot_disp(slot), reg);
}

static uint8_t map_cc(uint8_t cc) {
    switch (cc) {
        case CC_EQ: return I86_CC_E;
        case CC_NE: return I86_CC_NE;
        case CC_LT: return I86_CC_L;
        case CC_LE: return I86_CC_LE;
        case CC_GT: return I86_CC_G;
        case CC_GE: return I86_CC_GE;
        case CC_LO: return I86_CC_B;
        case CC_LS: return I86_CC_BE;
        case CC_HI: return I86_CC_A;
        case CC_HS: return I86_CC_AE;
        default:    return I86_CC_E;
    }
}

/* AX = 1 when the flags satisfy cc, otherwise 0.  MOV does not touch flags. */
static void materialize_cc(uint8_t cc) {
    i8086_mov_ri(&s_b, I86_AX, 1u);
    i8086_jcc8(&s_b, map_cc(cc), 3);
    i8086_mov_ri(&s_b, I86_AX, 0u);
}

/* Two-instruction far conditional branch.  Jcc rel8 can only reach +/-127
 * bytes, so invert the condition and skip an unconditional near JMP: when the
 * condition is true the inverted Jcc falls through into the JMP. */
static uint8_t invert_cc(uint8_t cc) {
    switch (cc) {
        case I86_CC_E:  return I86_CC_NE;
        case I86_CC_NE: return I86_CC_E;
        case I86_CC_L:  return I86_CC_GE;
        case I86_CC_GE: return I86_CC_L;
        case I86_CC_LE: return I86_CC_G;
        case I86_CC_G:  return I86_CC_LE;
        case I86_CC_B:  return I86_CC_AE;
        case I86_CC_AE: return I86_CC_B;
        case I86_CC_BE: return I86_CC_A;
        case I86_CC_A:  return I86_CC_BE;
        case I86_CC_S:  return I86_CC_NS;
        case I86_CC_NS: return I86_CC_S;
        case I86_CC_O:  return I86_CC_NO;
        case I86_CC_NO: return I86_CC_O;
        case I86_CC_P:  return I86_CC_NP;
        case I86_CC_NP: return I86_CC_P;
        default:        return I86_CC_E;
    }
}

static void emit_jcc_label(uint8_t cc, uint32_t label) {
    i8086_jcc8(&s_b, invert_cc(map_cc(cc)), 3);
    i8086_jmp_rel16(&s_b, 0u);
    add_fixup(IFIX_LABEL, s_b.off - 2u, label);
}

static void patch_rel8(uint32_t instr_off, uint32_t target) {
    int32_t d = (int32_t)target - (int32_t)(instr_off + 2u);
    if (d < -128 || d > 127) cf_die(0, "8086: short jump out of range");
    s_b.buf[instr_off + 1u] = (uint8_t)(int8_t)d;
}

static void emit_shift_imm(uint8_t op, uint8_t aux) {
    uint8_t cnt = (uint8_t)(aux & 0x1Fu);
    if (cnt == 0u) return;
    i8086_mov_ri8(&s_b, I86_CL, cnt);
    if (op == OP_SHL_IMM)      i8086_shl_cl(&s_b, I86_AX);
    else if (op == OP_LSR_IMM) i8086_shr_cl(&s_b, I86_AX);
    else                       i8086_sar_cl(&s_b, I86_AX);
}

/* Effective address of OP_MEM_LD/ST into BX.  AX is scratch. */
static void emit_mem_addr(const IPCore *core, const Node *n) {
    load_slot(I86_AX, expr_slot(core, n->in0));
    i8086_mov_rr(&s_b, I86_BX, I86_AX);
    if (n->in1 != WIRE_NONE) {
        load_slot(I86_AX, expr_slot(core, n->in1));
        uint8_t sc = (uint8_t)((n->aux >> 4) & 3u);
        if (sc) {
            i8086_mov_ri8(&s_b, I86_CL, sc);
            i8086_shl_cl(&s_b, I86_AX);
        }
        i8086_alu_rr(&s_b, I86_ALU_ADD, I86_BX, I86_AX);
    }
    if (n->imm != 0) i8086_alu_ri(&s_b, I86_ALU_ADD, I86_BX, (uint16_t)n->imm);
}

static void emit_epilogue(void) {
    i8086_mov_rr(&s_b, I86_SP, I86_BP);
    i8086_pop(&s_b, I86_BP);
    i8086_ret(&s_b);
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
    if (s_frame_bytes > 32000u) cf_die(0, "8086: stack frame is too large (%u bytes)", s_frame_bytes);

    /* Prologue */
    i8086_push(&s_b, I86_BP);
    i8086_mov_rr(&s_b, I86_BP, I86_SP);
    if (s_frame_bytes) i8086_sub_sp(&s_b, (uint16_t)s_frame_bytes);

    for (uint16_t p = 0; p < core->num_params; p++) {
        int16_t arg_disp = (int16_t)(4 + 2 * (int32_t)p);
        i8086_mov_rm(&s_b, I86_AX, I86_RM_BP, arg_disp);
        store_slot(core->slots[p].spill_idx, I86_AX);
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
            i8086_mov_ri(&s_b, I86_AX, (uint16_t)g_cf.consts[n->imm]);
            store_slot(dst, I86_AX);
            break;
        case OP_FFLOP_RD:
            load_slot(I86_AX, core->slots[n->imm].spill_idx);
            store_slot(dst, I86_AX);
            break;
        case OP_FFLOP_WR:
            load_slot(I86_AX, expr_slot(core, n->in0));
            store_slot(core->slots[n->imm].spill_idx, I86_AX);
            break;
        case OP_COPY:
        case OP_SXTW:
        case OP_UXTW:
        case OP_SXTH:
        case OP_UXTH:
            load_slot(I86_AX, expr_slot(core, n->in0));
            store_slot(dst, I86_AX);
            break;
        case OP_SXTB:
            load_slot(I86_AX, expr_slot(core, n->in0));
            i8086_cbw(&s_b);
            store_slot(dst, I86_AX);
            break;
        case OP_UXTB:
            load_slot(I86_AX, expr_slot(core, n->in0));
            i8086_mov_ri8(&s_b, I86_AH, 0u);
            store_slot(dst, I86_AX);
            break;
        case OP_ADD:
            load_slot(I86_AX, expr_slot(core, n->in0));
            load_slot(I86_BX, expr_slot(core, n->in1));
            i8086_alu_rr(&s_b, I86_ALU_ADD, I86_AX, I86_BX);
            store_slot(dst, I86_AX);
            break;
        case OP_ADD_IMM:
            load_slot(I86_AX, expr_slot(core, n->in0));
            i8086_alu_ri(&s_b, I86_ALU_ADD, I86_AX, (uint16_t)n->imm);
            store_slot(dst, I86_AX);
            break;
        case OP_SUB:
            load_slot(I86_AX, expr_slot(core, n->in0));
            load_slot(I86_BX, expr_slot(core, n->in1));
            i8086_alu_rr(&s_b, I86_ALU_SUB, I86_AX, I86_BX);
            store_slot(dst, I86_AX);
            break;
        case OP_SUB_IMM:
            load_slot(I86_AX, expr_slot(core, n->in0));
            i8086_alu_ri(&s_b, I86_ALU_SUB, I86_AX, (uint16_t)n->imm);
            store_slot(dst, I86_AX);
            break;
        case OP_NEG:
            load_slot(I86_AX, expr_slot(core, n->in0));
            i8086_neg(&s_b, I86_AX);
            store_slot(dst, I86_AX);
            break;
        case OP_ABS:
            load_slot(I86_AX, expr_slot(core, n->in0));
            i8086_test_rr(&s_b, I86_AX, I86_AX);
            uint32_t abs_skip = s_b.off;
            i8086_jcc8(&s_b, I86_CC_NS, 0);
            i8086_neg(&s_b, I86_AX);
            patch_rel8(abs_skip, s_b.off);
            store_slot(dst, I86_AX);
            break;
        case OP_BITNOT:
            load_slot(I86_AX, expr_slot(core, n->in0));
            i8086_not(&s_b, I86_AX);
            store_slot(dst, I86_AX);
            break;
        case OP_LNOT:
            load_slot(I86_AX, expr_slot(core, n->in0));
            i8086_test_rr(&s_b, I86_AX, I86_AX);
            materialize_cc(CC_EQ);
            store_slot(dst, I86_AX);
            break;
        case OP_MUL:
            load_slot(I86_AX, expr_slot(core, n->in0));
            load_slot(I86_BX, expr_slot(core, n->in1));
            i8086_imul(&s_b, I86_BX);
            store_slot(dst, I86_AX);
            break;
        case OP_SMULH:
            load_slot(I86_AX, expr_slot(core, n->in0));
            load_slot(I86_BX, expr_slot(core, n->in1));
            i8086_imul(&s_b, I86_BX);
            i8086_mov_rr(&s_b, I86_AX, I86_DX);
            store_slot(dst, I86_AX);
            break;
        case OP_MULHI32:
            load_slot(I86_AX, expr_slot(core, n->in0));
            load_slot(I86_BX, expr_slot(core, n->in1));
            i8086_mul(&s_b, I86_BX);
            i8086_mov_rr(&s_b, I86_AX, I86_DX);
            store_slot(dst, I86_AX);
            break;
        case OP_UDIV:
        case OP_UMOD:
            load_slot(I86_AX, expr_slot(core, n->in0));
            load_slot(I86_BX, expr_slot(core, n->in1));
            i8086_alu_rr(&s_b, I86_ALU_XOR, I86_DX, I86_DX);
            i8086_div(&s_b, I86_BX);
            if (n->op == OP_UMOD) i8086_mov_rr(&s_b, I86_AX, I86_DX);
            store_slot(dst, I86_AX);
            break;
        case OP_SDIV:
        case OP_SMOD:
            load_slot(I86_AX, expr_slot(core, n->in0));
            load_slot(I86_BX, expr_slot(core, n->in1));
            i8086_cwd(&s_b);
            i8086_idiv(&s_b, I86_BX);
            if (n->op == OP_SMOD) i8086_mov_rr(&s_b, I86_AX, I86_DX);
            store_slot(dst, I86_AX);
            break;
        case OP_AND:
            load_slot(I86_AX, expr_slot(core, n->in0));
            load_slot(I86_BX, expr_slot(core, n->in1));
            i8086_alu_rr(&s_b, I86_ALU_AND, I86_AX, I86_BX);
            store_slot(dst, I86_AX);
            break;
        case OP_AND_IMM:
            load_slot(I86_AX, expr_slot(core, n->in0));
            i8086_alu_ri(&s_b, I86_ALU_AND, I86_AX, (uint16_t)g_cf.consts[n->imm]);
            store_slot(dst, I86_AX);
            break;
        case OP_OR:
            load_slot(I86_AX, expr_slot(core, n->in0));
            load_slot(I86_BX, expr_slot(core, n->in1));
            i8086_alu_rr(&s_b, I86_ALU_OR, I86_AX, I86_BX);
            store_slot(dst, I86_AX);
            break;
        case OP_XOR:
            load_slot(I86_AX, expr_slot(core, n->in0));
            load_slot(I86_BX, expr_slot(core, n->in1));
            i8086_alu_rr(&s_b, I86_ALU_XOR, I86_AX, I86_BX);
            store_slot(dst, I86_AX);
            break;
        case OP_SHL_IMM:
        case OP_LSR_IMM:
        case OP_ASR_IMM:
            load_slot(I86_AX, expr_slot(core, n->in0));
            emit_shift_imm(n->op, n->aux);
            store_slot(dst, I86_AX);
            break;
        case OP_SHL:
        case OP_LSR:
        case OP_ASR:
            load_slot(I86_AX, expr_slot(core, n->in0));
            load_slot(I86_BX, expr_slot(core, n->in1));
            i8086_mov_rr(&s_b, I86_CX, I86_BX);
            if (n->op == OP_SHL)      i8086_shl_cl(&s_b, I86_AX);
            else if (n->op == OP_LSR) i8086_shr_cl(&s_b, I86_AX);
            else                      i8086_sar_cl(&s_b, I86_AX);
            store_slot(dst, I86_AX);
            break;
        case OP_DSP_ADD_SHL:
        case OP_DSP_ADD_ASR:
            load_slot(I86_AX, expr_slot(core, n->in1));
            emit_shift_imm(n->op == OP_DSP_ADD_SHL ? OP_SHL_IMM : OP_ASR_IMM, n->aux);
            load_slot(I86_BX, expr_slot(core, n->in0));
            i8086_alu_rr(&s_b, I86_ALU_ADD, I86_AX, I86_BX);
            store_slot(dst, I86_AX);
            break;
        case OP_DSP_MADD:
            load_slot(I86_AX, expr_slot(core, n->in0));
            load_slot(I86_BX, expr_slot(core, n->in1));
            i8086_imul(&s_b, I86_BX);
            load_slot(I86_BX, expr_slot(core, n->in2));
            i8086_alu_rr(&s_b, I86_ALU_ADD, I86_AX, I86_BX);
            store_slot(dst, I86_AX);
            break;
        case OP_DSP_MSUB:
            load_slot(I86_AX, expr_slot(core, n->in0));
            load_slot(I86_BX, expr_slot(core, n->in1));
            i8086_imul(&s_b, I86_BX);
            load_slot(I86_BX, expr_slot(core, n->in2));
            i8086_alu_rr(&s_b, I86_ALU_SUB, I86_BX, I86_AX);
            store_slot(dst, I86_BX);
            break;
        case OP_CMP:
            load_slot(I86_AX, expr_slot(core, n->in0));
            load_slot(I86_BX, expr_slot(core, n->in1));
            i8086_alu_rr(&s_b, I86_ALU_CMP, I86_AX, I86_BX);
            materialize_cc(n->aux);
            store_slot(dst, I86_AX);
            break;
        case OP_CMP_IMM:
            load_slot(I86_AX, expr_slot(core, n->in0));
            i8086_alu_ri(&s_b, I86_ALU_CMP, I86_AX, (uint16_t)n->imm);
            materialize_cc(n->aux);
            store_slot(dst, I86_AX);
            break;
        case OP_MUX: {
            load_slot(I86_AX, expr_slot(core, n->in2));
            i8086_test_rr(&s_b, I86_AX, I86_AX);
            uint32_t jz = s_b.off;
            i8086_jcc8(&s_b, I86_CC_E, 0);
            load_slot(I86_AX, expr_slot(core, n->in0));
            uint32_t jend = s_b.off;
            i8086_jmp8(&s_b, 0);
            uint32_t lfalse = s_b.off;
            patch_rel8(jz, lfalse);
            load_slot(I86_AX, expr_slot(core, n->in1));
            uint32_t lend = s_b.off;
            patch_rel8(jend, lend);
            store_slot(dst, I86_AX);
            break;
        }
        case OP_MUX_CMP_IMM: {
            load_slot(I86_AX, expr_slot(core, n->in2));
            i8086_alu_ri(&s_b, I86_ALU_CMP, I86_AX, (uint16_t)n->imm);
            uint32_t jtrue = s_b.off;
            i8086_jcc8(&s_b, map_cc(n->aux), 0);
            load_slot(I86_AX, expr_slot(core, n->in1));
            uint32_t jend = s_b.off;
            i8086_jmp8(&s_b, 0);
            uint32_t ltrue = s_b.off;
            patch_rel8(jtrue, ltrue);
            load_slot(I86_AX, expr_slot(core, n->in0));
            uint32_t lend = s_b.off;
            patch_rel8(jend, lend);
            store_slot(dst, I86_AX);
            break;
        }
        case OP_MUX_TST1: {
            load_slot(I86_AX, expr_slot(core, n->in2));
            i8086_test_ri(&s_b, I86_AX, 1u);
            uint32_t jz = s_b.off;
            i8086_jcc8(&s_b, I86_CC_E, 0);
            load_slot(I86_AX, expr_slot(core, n->in1));
            if (n->aux) i8086_alu_ri(&s_b, I86_ALU_ADD, I86_AX, n->aux);
            uint32_t jend = s_b.off;
            i8086_jmp8(&s_b, 0);
            uint32_t lfalse = s_b.off;
            patch_rel8(jz, lfalse);
            load_slot(I86_AX, expr_slot(core, n->in0));
            uint32_t lend = s_b.off;
            patch_rel8(jend, lend);
            store_slot(dst, I86_AX);
            break;
        }
        case OP_STACK_ADDR:
            i8086_lea(&s_b, I86_AX, I86_RM_BP,
                      (int16_t)((int32_t)n->imm - (int32_t)s_frame_bytes));
            store_slot(dst, I86_AX);
            break;
        case OP_STR_ADDR:
            i8086_mov_ri(&s_b, I86_AX, 0u);
            add_fixup(IFIX_STR, s_b.off - 2u, (uint32_t)n->imm);
            store_slot(dst, I86_AX);
            break;
        case OP_GLOB_ADDR:
            i8086_mov_ri(&s_b, I86_AX, 0u);
            add_fixup(IFIX_GLOB, s_b.off - 2u, (uint32_t)n->imm);
            store_slot(dst, I86_AX);
            break;
        case OP_CORE_ADDR:
            if (n->aux == 1u)
                cf_die(0, "8086: external function addresses are not supported");
            i8086_mov_ri(&s_b, I86_AX, 0u);
            add_fixup(IFIX_CORE_ADDR, s_b.off - 2u, (uint32_t)n->imm);
            store_slot(dst, I86_AX);
            break;
        case OP_MEM_LD: {
            emit_mem_addr(core, n);
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            if (mk == MEM_I8) {
                i8086_mov_rm8(&s_b, I86_AL, I86_RM_BX, 0);
                i8086_cbw(&s_b);
            } else if (mk == MEM_U8) {
                i8086_mov_rm8(&s_b, I86_AL, I86_RM_BX, 0);
                i8086_mov_ri8(&s_b, I86_AH, 0u);
            } else {
                i8086_mov_rm(&s_b, I86_AX, I86_RM_BX, 0);
            }
            store_slot(dst, I86_AX);
            break;
        }
        case OP_MEM_ST: {
            emit_mem_addr(core, n);
            load_slot(I86_AX, expr_slot(core, n->in2));
            uint8_t mk = (uint8_t)(n->aux & 0x0Fu);
            if (mk == MEM_I8 || mk == MEM_U8)
                i8086_mov_mr8(&s_b, I86_RM_BX, 0, I86_AL);
            else
                i8086_mov_mr(&s_b, I86_RM_BX, 0, I86_AX);
            break;
        }
        case OP_ARG:
            if (s_argc < MAX_CALL_ARGS)
                s_args[s_argc++] = expr_slot(core, n->in0);
            break;
        case OP_CORE_CALL:
        case OP_CORE_TAIL: {
            uint32_t argc = s_argc;
            for (int32_t k = (int32_t)argc - 1; k >= 0; k--) {
                load_slot(I86_AX, (uint16_t)s_args[k]);
                i8086_push(&s_b, I86_AX);
            }
            s_argc = 0;
            i8086_call_rel16(&s_b, 0u);
            add_fixup(IFIX_CORE_CALL, s_b.off - 2u, (uint32_t)n->imm);
            if (argc > 0u) i8086_add_sp(&s_b, (uint16_t)(argc * 2u));
            if (n->op == OP_CORE_TAIL) {
                emit_epilogue();
            } else {
                store_slot(dst, I86_AX);
            }
            break;
        }
        case OP_CALL_IND: {
            uint32_t argc = s_argc;
            for (int32_t k = (int32_t)argc - 1; k >= 0; k--) {
                load_slot(I86_AX, (uint16_t)s_args[k]);
                i8086_push(&s_b, I86_AX);
            }
            s_argc = 0;
            load_slot(I86_AX, expr_slot(core, n->in0));
            i8086_call_ind(&s_b, I86_AX);
            if (argc > 0u) i8086_add_sp(&s_b, (uint16_t)(argc * 2u));
            store_slot(dst, I86_AX);
            break;
        }
        case OP_EXTERN_CALL: {
            uint32_t argc = s_argc;
            const char *fn = g_cf.externs[n->imm].name;
            if (strcmp(fn, "putchar") == 0 && argc >= 1u) {
                load_slot(I86_AX, (uint16_t)s_args[0]);
                i8086_mov_rr8(&s_b, I86_DL, I86_AL);
                i8086_mov_ri8(&s_b, I86_AH, 0x02u); /* DOS: write char in DL */
                i8086_int(&s_b, 0x21u);
                i8086_mov_ri8(&s_b, I86_AH, 0u);
            } else if (strcmp(fn, "getchar") == 0 ||
                       strcmp(fn, "getch") == 0 || strcmp(fn, "_getch") == 0) {
                i8086_mov_ri8(&s_b, I86_AH, 0x01u); /* DOS: read char with echo */
                i8086_int(&s_b, 0x21u);
                i8086_mov_ri8(&s_b, I86_AH, 0u);
            } else if (strcmp(fn, "exit") == 0 || strcmp(fn, "_exit") == 0 ||
                       strcmp(fn, "_Exit") == 0 || strcmp(fn, "dos_exit") == 0) {
                if (argc >= 1u) load_slot(I86_AX, (uint16_t)s_args[0]);
                i8086_mov_ri8(&s_b, I86_AH, 0x4Cu); /* DOS: terminate with AL */
                i8086_int(&s_b, 0x21u);
                i8086_hlt(&s_b);
            } else if (strcmp(fn, "putch") == 0 || strcmp(fn, "_putch") == 0 ||
                       strcmp(fn, "fputc") == 0) {
                /* The tiny DOS runtime only reaches the console. */
                if (argc >= 2u) load_slot(I86_AX, (uint16_t)s_args[1]);
                else            load_slot(I86_AX, (uint16_t)s_args[0]);
                i8086_mov_rr8(&s_b, I86_DL, I86_AL);
                i8086_mov_ri8(&s_b, I86_AH, 0x02u);
                i8086_int(&s_b, 0x21u);
                i8086_mov_ri8(&s_b, I86_AH, 0u);
            } else {
                i8086_mov_ri(&s_b, I86_AX, 0u);
            }
            s_argc = 0;
            store_slot(dst, I86_AX);
            break;
        }
        case OP_JMP:
            i8086_jmp_rel16(&s_b, 0u);
            add_fixup(IFIX_LABEL, s_b.off - 2u, (uint32_t)n->imm);
            break;
        case OP_BRZ:
        case OP_BRNZ:
            load_slot(I86_AX, expr_slot(core, n->in0));
            i8086_test_rr(&s_b, I86_AX, I86_AX);
            emit_jcc_label(n->op == OP_BRZ ? CC_EQ : CC_NE, (uint32_t)n->imm);
            break;
        case OP_BR_CMP:
            load_slot(I86_AX, expr_slot(core, n->in0));
            load_slot(I86_BX, expr_slot(core, n->in1));
            i8086_alu_rr(&s_b, I86_ALU_CMP, I86_AX, I86_BX);
            emit_jcc_label(n->aux, (uint32_t)n->imm);
            break;
        case OP_BR_CMP_IMM:
            load_slot(I86_AX, expr_slot(core, n->in0));
            i8086_alu_ri(&s_b, I86_ALU_CMP, I86_AX, (uint16_t)n->next);
            emit_jcc_label(n->aux, (uint32_t)n->imm);
            break;
        case OP_RET:
            if (n->in0 != WIRE_NONE) {
                load_slot(I86_AX, expr_slot(core, n->in0));
            } else {
                i8086_alu_rr(&s_b, I86_ALU_XOR, I86_AX, I86_AX);
            }
            emit_epilogue();
            break;
        default:
            cf_die(0, "8086: unsupported IR op %u (%s)", (unsigned)n->op, cf_op_name(n->op));
        }
    }

    emit_epilogue();

    /* Resolve per-core branch fixups while s_lbl still holds this core. */
    for (uint32_t f = core_fix_start; f < s_fix_cnt; f++) {
        if (s_fix[f].kind != IFIX_LABEL) continue;
        uint32_t target = s_lbl[s_fix[f].target];
        uint16_t rel = (uint16_t)((int32_t)target - (int32_t)(s_fix[f].off + 2u));
        s_b.buf[s_fix[f].off]     = (uint8_t)(rel & 0xFFu);
        s_b.buf[s_fix[f].off + 1] = (uint8_t)((rel >> 8) & 0xFFu);
    }
}

void cf_bitstream_emit_8086(void) {
    s_b.buf = g_cf.jit_buf;
    s_b.off = 0;
    s_b.cap = JIT_BUF_SIZE;
    s_code_base = g_cf.i8086_code_base ? g_cf.i8086_code_base : I8086_COM_CODE_ORG;
    s_fix_cnt = 0;

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (g_cf.cores[c].is_defined) emit_core(&g_cf.cores[c]);
    }

    for (uint32_t f = 0; f < s_fix_cnt; f++) {
        uint32_t off = s_fix[f].off;
        if (s_fix[f].kind == IFIX_CORE_CALL || s_fix[f].kind == IFIX_CORE_ADDR) {
            if (!g_cf.cores[s_fix[f].target].is_defined)
                cf_die(0, "8086: call to undefined core '%s'",
                       g_cf.cores[s_fix[f].target].name);
        }
        if (s_fix[f].kind == IFIX_CORE_CALL) {
            uint32_t target = g_cf.cores[s_fix[f].target].jit_offset;
            uint16_t rel = (uint16_t)((int32_t)target - (int32_t)(off + 2u));
            s_b.buf[off]     = (uint8_t)(rel & 0xFFu);
            s_b.buf[off + 1] = (uint8_t)((rel >> 8) & 0xFFu);
        } else if (s_fix[f].kind == IFIX_CORE_ADDR) {
            uint16_t addr = (uint16_t)(s_code_base + g_cf.cores[s_fix[f].target].jit_offset);
            s_b.buf[off]     = (uint8_t)(addr & 0xFFu);
            s_b.buf[off + 1] = (uint8_t)((addr >> 8) & 0xFFu);
        }
    }

    if (s_code_base + s_b.off > 0x10000u)
        cf_die(0, "8086: code (%u B at 0x%04x) does not fit in the 64 KiB DOS segment",
               s_b.off, (unsigned)s_code_base);
    g_cf.jit_len = s_b.off;
}

/* --- Data/string fixups, patched by the .COM writer ------------------------ */
uint32_t cf_i8086_fixup_count(void) {
    return s_fix_cnt;
}

void cf_i8086_fixup_get(uint32_t index, uint32_t *off, uint32_t *kind, uint32_t *target) {
    if (index >= s_fix_cnt) {
        *off = *kind = *target = 0;
        return;
    }
    *off    = s_fix[index].off;
    *kind   = s_fix[index].kind;
    *target = s_fix[index].target;
}

void cf_i8086_patch_data(uint8_t *buf, uint16_t str_base, uint16_t data_base) {
    for (uint32_t f = 0; f < s_fix_cnt; f++) {
        uint16_t value;
        if (s_fix[f].kind == IFIX_STR)       value = (uint16_t)(str_base + s_fix[f].target);
        else if (s_fix[f].kind == IFIX_GLOB) value = (uint16_t)(data_base + s_fix[f].target);
        else continue;
        buf[s_fix[f].off]     = (uint8_t)(value & 0xFFu);
        buf[s_fix[f].off + 1] = (uint8_t)((value >> 8) & 0xFFu);
    }
}

uint32_t cf_i8086_code_base(void) {
    return s_code_base;
}
