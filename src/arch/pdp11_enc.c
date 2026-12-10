/* ============================================================================
 * CFabric — Digital PDP-11 instruction encoder
 * ============================================================================ */
#include "pdp11_enc.h"

void pdp11_put16(Pdp11Buf *b, uint16_t v) {
    if (b->off < b->cap)     b->buf[b->off] = (uint8_t)(v & 0xFFu);
    if (b->off + 1u < b->cap) b->buf[b->off + 1u] = (uint8_t)((v >> 8) & 0xFFu);
    b->off += 2u;
}

uint32_t pdp11_op_bits(Pdp11Op op) {
    return ((uint32_t)(op.mode & 7u) << 3) | (uint32_t)(op.reg & 7u);
}

/* An operand owns an extension word for the index and index-deferred modes,
 * and for the two PC forms (#imm and @#abs). */
static bool op_has_ext(Pdp11Op op) {
    if (op.mode >= PDP11_M_IDX) return true;
    if (op.reg == PDP11_PC && (op.mode == PDP11_M_INC || op.mode == PDP11_M_INCD))
        return true;
    return false;
}

static void put_ext(Pdp11Buf *b, Pdp11Op op) {
    if (op_has_ext(op)) pdp11_put16(b, (uint16_t)op.disp);
}

static void put2(Pdp11Buf *b, uint16_t base, Pdp11Op src, Pdp11Op dst) {
    pdp11_put16(b, (uint16_t)(base | (pdp11_op_bits(src) << 6) | pdp11_op_bits(dst)));
    put_ext(b, src);
    put_ext(b, dst);
}

static void put1(Pdp11Buf *b, uint16_t base, Pdp11Op dst) {
    pdp11_put16(b, (uint16_t)(base | pdp11_op_bits(dst)));
    put_ext(b, dst);
}

Pdp11Op pdp11_r(uint8_t reg)    { return (Pdp11Op){ PDP11_M_REG,  (uint8_t)(reg & 7u), 0 }; }
Pdp11Op pdp11_at(uint8_t reg)   { return (Pdp11Op){ PDP11_M_IND,  (uint8_t)(reg & 7u), 0 }; }
Pdp11Op pdp11_post(uint8_t reg) { return (Pdp11Op){ PDP11_M_INC,  (uint8_t)(reg & 7u), 0 }; }
Pdp11Op pdp11_ind_post(uint8_t reg) { return (Pdp11Op){ PDP11_M_INCD, (uint8_t)(reg & 7u), 0 }; }
Pdp11Op pdp11_pre(uint8_t reg)  { return (Pdp11Op){ PDP11_M_DEC,  (uint8_t)(reg & 7u), 0 }; }
Pdp11Op pdp11_ind_pre(uint8_t reg) { return (Pdp11Op){ PDP11_M_DECD, (uint8_t)(reg & 7u), 0 }; }

Pdp11Op pdp11_idx(uint8_t reg, int16_t disp) {
    return (Pdp11Op){ PDP11_M_IDX, (uint8_t)(reg & 7u), disp };
}
Pdp11Op pdp11_idxd(uint8_t reg, int16_t disp) {
    return (Pdp11Op){ PDP11_M_IDXD, (uint8_t)(reg & 7u), disp };
}
Pdp11Op pdp11_abs(uint16_t addr) {
    return (Pdp11Op){ PDP11_M_INCD, PDP11_PC, (int16_t)addr };
}
Pdp11Op pdp11_imm(uint16_t value) {
    return (Pdp11Op){ PDP11_M_INC, PDP11_PC, (int16_t)value };
}

/* --- Two-operand instructions --------------------------------------------- */
void pdp11_mov(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst)  { put2(b, 0010000, src, dst); }
void pdp11_movb(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst) { put2(b, 0110000, src, dst); }
void pdp11_cmp(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst)  { put2(b, 0020000, src, dst); }
void pdp11_cmpb(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst) { put2(b, 0120000, src, dst); }
void pdp11_bit(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst)  { put2(b, 0030000, src, dst); }
void pdp11_bitb(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst) { put2(b, 0130000, src, dst); }
void pdp11_bic(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst)  { put2(b, 0040000, src, dst); }
void pdp11_bicb(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst) { put2(b, 0140000, src, dst); }
void pdp11_bis(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst)  { put2(b, 0050000, src, dst); }
void pdp11_bisb(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst) { put2(b, 0150000, src, dst); }
void pdp11_add(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst)  { put2(b, 0060000, src, dst); }
void pdp11_sub(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst)  { put2(b, 0160000, src, dst); }

/* --- EIS ------------------------------------------------------------------ */
void pdp11_mul(Pdp11Buf *b, Pdp11Op src, uint8_t reg) {
    pdp11_put16(b, (uint16_t)(0070000u | ((uint32_t)(reg & 7u) << 6) | pdp11_op_bits(src)));
    put_ext(b, src);
}
void pdp11_div(Pdp11Buf *b, Pdp11Op src, uint8_t reg) {
    pdp11_put16(b, (uint16_t)(0071000u | ((uint32_t)(reg & 7u) << 6) | pdp11_op_bits(src)));
    put_ext(b, src);
}
void pdp11_ash(Pdp11Buf *b, uint8_t reg, uint8_t cnt_reg) {
    pdp11_put16(b, (uint16_t)(0072000u | ((uint32_t)(reg & 7u) << 6) | (cnt_reg & 7u)));
}
void pdp11_ashc(Pdp11Buf *b, uint8_t reg, uint8_t cnt_reg) {
    pdp11_put16(b, (uint16_t)(0073000u | ((uint32_t)(reg & 7u) << 6) | (cnt_reg & 7u)));
}
void pdp11_xor(Pdp11Buf *b, Pdp11Op src, uint8_t reg) {
    pdp11_put16(b, (uint16_t)(0074000u | ((uint32_t)(reg & 7u) << 6) | pdp11_op_bits(src)));
    put_ext(b, src);
}

/* --- Single-operand instructions ------------------------------------------ */
void pdp11_clr(Pdp11Buf *b, Pdp11Op dst) { put1(b, 0005000, dst); }
void pdp11_com(Pdp11Buf *b, Pdp11Op dst) { put1(b, 0005100, dst); }
void pdp11_inc(Pdp11Buf *b, Pdp11Op dst) { put1(b, 0005200, dst); }
void pdp11_dec(Pdp11Buf *b, Pdp11Op dst) { put1(b, 0005300, dst); }
void pdp11_neg(Pdp11Buf *b, Pdp11Op dst) { put1(b, 0005400, dst); }
void pdp11_adc(Pdp11Buf *b, Pdp11Op dst) { put1(b, 0005500, dst); }
void pdp11_sbc(Pdp11Buf *b, Pdp11Op dst) { put1(b, 0005600, dst); }
void pdp11_tst(Pdp11Buf *b, Pdp11Op dst) { put1(b, 0005700, dst); }
void pdp11_tstb(Pdp11Buf *b, Pdp11Op dst) { put1(b, 0105700, dst); }
void pdp11_ror(Pdp11Buf *b, Pdp11Op dst) { put1(b, 0006000, dst); }
void pdp11_rol(Pdp11Buf *b, Pdp11Op dst) { put1(b, 0006100, dst); }
void pdp11_asr(Pdp11Buf *b, Pdp11Op dst) { put1(b, 0006200, dst); }
void pdp11_asl(Pdp11Buf *b, Pdp11Op dst) { put1(b, 0006300, dst); }
void pdp11_swab(Pdp11Buf *b, Pdp11Op dst) { put1(b, 0000300, dst); }
void pdp11_sxt(Pdp11Buf *b, Pdp11Op dst) { put1(b, 0006700, dst); }

/* --- Branches ------------------------------------------------------------- */
void pdp11_branch(Pdp11Buf *b, uint16_t base, int8_t words) {
    pdp11_put16(b, (uint16_t)(base | (uint16_t)(uint8_t)words));
}

void pdp11_sob(Pdp11Buf *b, uint8_t reg, uint8_t words) {
    pdp11_put16(b, (uint16_t)(0077000u | ((uint32_t)(reg & 7u) << 6) | (words & 0x3Fu)));
}

/* --- Control transfer ----------------------------------------------------- */
void pdp11_jmp(Pdp11Buf *b, Pdp11Op dst) { put1(b, 0000100, dst); }

void pdp11_jsr(Pdp11Buf *b, uint8_t reg, Pdp11Op dst) {
    pdp11_put16(b, (uint16_t)(0004000u | ((uint32_t)(reg & 7u) << 6) | pdp11_op_bits(dst)));
    put_ext(b, dst);
}

uint32_t pdp11_jsr_pc(Pdp11Buf *b, uint8_t reg) {
    pdp11_jsr(b, reg, pdp11_idx(PDP11_PC, 0));
    return b->off - 2u;
}

void pdp11_rts(Pdp11Buf *b, uint8_t reg) {
    pdp11_put16(b, (uint16_t)(0000200u | (reg & 7u)));
}

void pdp11_halt(Pdp11Buf *b) { pdp11_put16(b, 0000000u); }
void pdp11_nop(Pdp11Buf *b)  { pdp11_put16(b, 0000240u); }
void pdp11_wait(Pdp11Buf *b) { pdp11_put16(b, 0000001u); }

void pdp11_emt(Pdp11Buf *b, uint16_t code) {
    pdp11_put16(b, (uint16_t)(0104000u | (code & 0xFFu)));
}
void pdp11_trap(Pdp11Buf *b, uint16_t code) {
    pdp11_put16(b, (uint16_t)(0104400u | (code & 0xFFu)));
}

/* --- Stack helpers -------------------------------------------------------- */
void pdp11_push(Pdp11Buf *b, uint8_t reg) {
    /* MOV Rn, -(SP) */
    pdp11_put16(b, (uint16_t)(0010000u | ((uint32_t)(reg & 7u) << 6) | 0046u));
}

void pdp11_pop(Pdp11Buf *b, uint8_t reg) {
    /* MOV (SP)+, Rn */
    pdp11_put16(b, (uint16_t)(0010000u | (0026u << 6) | (reg & 7u)));
}
