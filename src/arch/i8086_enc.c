/* ============================================================================
 * CFabric — Intel 8086 (MS-DOS real-mode) instruction encoder
 * ============================================================================ */
#include "i8086_enc.h"

void i8086_emit8(I8086Buf *b, uint8_t v) {
    if (b->off < b->cap) b->buf[b->off] = v;
    b->off++;
}

void i8086_emit16(I8086Buf *b, uint16_t v) {
    i8086_emit8(b, (uint8_t)(v & 0xFFu));
    i8086_emit8(b, (uint8_t)((v >> 8) & 0xFFu));
}

/* mod=10 (disp16) for every memory operand: it covers BP/BX/SI/DI and the
 * BX+SI / BX+DI pairs with one unambiguous encoding. */
static void modrm_mem(I8086Buf *b, uint8_t reg, uint8_t rm, int16_t disp) {
    i8086_emit8(b, (uint8_t)(0x80u | ((reg & 7u) << 3) | (rm & 7u)));
    i8086_emit16(b, (uint16_t)disp);
}

static void modrm_rr(I8086Buf *b, uint8_t reg, uint8_t rm) {
    i8086_emit8(b, (uint8_t)(0xC0u | ((reg & 7u) << 3) | (rm & 7u)));
}

void i8086_mov_rr(I8086Buf *b, uint8_t dst, uint8_t src) {
    i8086_emit8(b, 0x89u);
    modrm_rr(b, src, dst);
}

void i8086_mov_ri(I8086Buf *b, uint8_t reg, uint16_t imm) {
    i8086_emit8(b, (uint8_t)(0xB8u | (reg & 7u)));
    i8086_emit16(b, imm);
}

void i8086_mov_rm(I8086Buf *b, uint8_t dst, uint8_t rm, int16_t disp) {
    i8086_emit8(b, 0x8Bu);
    modrm_mem(b, dst, rm, disp);
}

void i8086_mov_mr(I8086Buf *b, uint8_t rm, int16_t disp, uint8_t src) {
    i8086_emit8(b, 0x89u);
    modrm_mem(b, src, rm, disp);
}

void i8086_mov_rr8(I8086Buf *b, uint8_t dst, uint8_t src) {
    i8086_emit8(b, 0x88u);
    modrm_rr(b, src, dst);
}

void i8086_mov_ri8(I8086Buf *b, uint8_t reg8, uint8_t imm) {
    i8086_emit8(b, (uint8_t)(0xB0u | (reg8 & 7u)));
    i8086_emit8(b, imm);
}

void i8086_mov_rm8(I8086Buf *b, uint8_t dst8, uint8_t rm, int16_t disp) {
    i8086_emit8(b, 0x8Au);
    modrm_mem(b, dst8, rm, disp);
}

void i8086_mov_mr8(I8086Buf *b, uint8_t rm, int16_t disp, uint8_t src8) {
    i8086_emit8(b, 0x88u);
    modrm_mem(b, src8, rm, disp);
}

void i8086_lea(I8086Buf *b, uint8_t dst, uint8_t rm, int16_t disp) {
    i8086_emit8(b, 0x8Du);
    modrm_mem(b, dst, rm, disp);
}

void i8086_xchg_ax(I8086Buf *b, uint8_t reg) {
    i8086_emit8(b, (uint8_t)(0x90u | (reg & 7u)));
}

void i8086_alu_rr(I8086Buf *b, uint8_t idx, uint8_t dst, uint8_t src) {
    i8086_emit8(b, (uint8_t)(((idx & 7u) << 3) | 1u));
    modrm_rr(b, src, dst);
}

void i8086_alu_ri(I8086Buf *b, uint8_t idx, uint8_t reg, uint16_t imm) {
    i8086_emit8(b, 0x81u);
    modrm_rr(b, (uint8_t)(idx & 7u), reg);
    i8086_emit16(b, imm);
}

void i8086_alu_mr(I8086Buf *b, uint8_t idx, uint8_t rm, int16_t disp, uint8_t src) {
    i8086_emit8(b, (uint8_t)(((idx & 7u) << 3) | 1u));
    modrm_mem(b, src, rm, disp);
}

void i8086_alu_mi(I8086Buf *b, uint8_t idx, uint8_t rm, int16_t disp, uint16_t imm) {
    i8086_emit8(b, 0x81u);
    modrm_mem(b, (uint8_t)(idx & 7u), rm, disp);
    i8086_emit16(b, imm);
}

void i8086_inc(I8086Buf *b, uint8_t reg) { i8086_emit8(b, (uint8_t)(0x40u | (reg & 7u))); }
void i8086_dec(I8086Buf *b, uint8_t reg) { i8086_emit8(b, (uint8_t)(0x48u | (reg & 7u))); }

void i8086_neg(I8086Buf *b, uint8_t reg) {
    i8086_emit8(b, 0xF7u);
    modrm_rr(b, 3u, reg);
}

void i8086_not(I8086Buf *b, uint8_t reg) {
    i8086_emit8(b, 0xF7u);
    modrm_rr(b, 2u, reg);
}

void i8086_test_rr(I8086Buf *b, uint8_t a, uint8_t c) {
    i8086_emit8(b, 0x85u);
    modrm_rr(b, c, a);
}

void i8086_test_ri(I8086Buf *b, uint8_t reg, uint16_t imm) {
    i8086_emit8(b, 0xF7u);
    modrm_rr(b, 0u, reg);
    i8086_emit16(b, imm);
}

void i8086_cbw(I8086Buf *b) { i8086_emit8(b, 0x98u); }
void i8086_cwd(I8086Buf *b) { i8086_emit8(b, 0x99u); }

void i8086_mul(I8086Buf *b, uint8_t reg) {
    i8086_emit8(b, 0xF7u);
    modrm_rr(b, 4u, reg);
}

void i8086_imul(I8086Buf *b, uint8_t reg) {
    i8086_emit8(b, 0xF7u);
    modrm_rr(b, 5u, reg);
}

void i8086_div(I8086Buf *b, uint8_t reg) {
    i8086_emit8(b, 0xF7u);
    modrm_rr(b, 6u, reg);
}

void i8086_idiv(I8086Buf *b, uint8_t reg) {
    i8086_emit8(b, 0xF7u);
    modrm_rr(b, 7u, reg);
}

void i8086_shl_1(I8086Buf *b, uint8_t reg) {
    i8086_emit8(b, 0xD1u);
    modrm_rr(b, 4u, reg);
}
void i8086_shr_1(I8086Buf *b, uint8_t reg) {
    i8086_emit8(b, 0xD1u);
    modrm_rr(b, 5u, reg);
}
void i8086_sar_1(I8086Buf *b, uint8_t reg) {
    i8086_emit8(b, 0xD1u);
    modrm_rr(b, 7u, reg);
}
void i8086_shl_cl(I8086Buf *b, uint8_t reg) {
    i8086_emit8(b, 0xD3u);
    modrm_rr(b, 4u, reg);
}
void i8086_shr_cl(I8086Buf *b, uint8_t reg) {
    i8086_emit8(b, 0xD3u);
    modrm_rr(b, 5u, reg);
}
void i8086_sar_cl(I8086Buf *b, uint8_t reg) {
    i8086_emit8(b, 0xD3u);
    modrm_rr(b, 7u, reg);
}

void i8086_push(I8086Buf *b, uint8_t reg) { i8086_emit8(b, (uint8_t)(0x50u | (reg & 7u))); }
void i8086_pop(I8086Buf *b, uint8_t reg)  { i8086_emit8(b, (uint8_t)(0x58u | (reg & 7u))); }

void i8086_sub_sp(I8086Buf *b, uint16_t imm) {
    i8086_emit8(b, 0x81u);
    modrm_rr(b, 5u, I86_SP);
    i8086_emit16(b, imm);
}

void i8086_add_sp(I8086Buf *b, uint16_t imm) {
    i8086_emit8(b, 0x81u);
    modrm_rr(b, 0u, I86_SP);
    i8086_emit16(b, imm);
}

void i8086_call_rel16(I8086Buf *b, uint16_t rel) {
    i8086_emit8(b, 0xE8u);
    i8086_emit16(b, rel);
}

void i8086_jmp_rel16(I8086Buf *b, uint16_t rel) {
    i8086_emit8(b, 0xE9u);
    i8086_emit16(b, rel);
}

void i8086_jcc8(I8086Buf *b, uint8_t cc, int8_t disp) {
    i8086_emit8(b, (uint8_t)(0x70u | (cc & 0x0Fu)));
    i8086_emit8(b, (uint8_t)disp);
}

void i8086_jmp8(I8086Buf *b, int8_t disp) {
    i8086_emit8(b, 0xEBu);
    i8086_emit8(b, (uint8_t)disp);
}

void i8086_call_ind(I8086Buf *b, uint8_t reg) {
    i8086_emit8(b, 0xFFu);
    modrm_rr(b, 2u, reg);
}

void i8086_ret(I8086Buf *b) { i8086_emit8(b, 0xC3u); }

void i8086_int(I8086Buf *b, uint8_t vec) {
    i8086_emit8(b, 0xCDu);
    i8086_emit8(b, vec);
}

void i8086_nop(I8086Buf *b) { i8086_emit8(b, 0x90u); }
void i8086_hlt(I8086Buf *b) { i8086_emit8(b, 0xF4u); }
void i8086_cli(I8086Buf *b) { i8086_emit8(b, 0xFAu); }
void i8086_sti(I8086Buf *b) { i8086_emit8(b, 0xFBu); }
void i8086_cld(I8086Buf *b) { i8086_emit8(b, 0xFCu); }
