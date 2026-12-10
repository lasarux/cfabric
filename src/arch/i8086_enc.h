/* ============================================================================
 * CFabric — Intel 8086 (MS-DOS real-mode) instruction encoder
 *
 * 16-bit real mode only: no 0x66/0x67 prefixes, no SIB, no SETcc.  Addresses
 * are always encoded as [reg+disp16] (mod=10) which covers BP/BX/SI/DI and
 * the BX+SI / BX+DI pairs without needing the shorter displacement forms.
 * ============================================================================ */
#ifndef CF_I8086_ENC_H
#define CF_I8086_ENC_H

#include <stdint.h>
#include <stddef.h>

typedef struct {
    uint8_t *buf;
    uint32_t off;
    uint32_t cap;
} I8086Buf;

/* Load address of a MS-DOS .COM image, and the size of the startup stub the
 * writer prepends.  Compiled code therefore starts at CODE_ORG + STUB_LEN. */
#define I8086_COM_ORG       0x0100u
#define I8086_COM_STUB_LEN  14u
#define I8086_COM_CODE_ORG  (I8086_COM_ORG + I8086_COM_STUB_LEN)

/* MZ .EXE images use the small model: code in one segment, data and stack in
 * a second segment (DS = SS), so code and data no longer compete for the same
 * 64 KiB.  The startup stub derives DS/ES from CS. */
#define I8086_EXE_STUB_LEN  20u
#define I8086_EXE_CODE_ORG  I8086_EXE_STUB_LEN
#define I8086_EXE_STACK_BYTES 0x2000u

/* 16-bit general registers */
enum {
    I86_AX = 0, I86_CX = 1, I86_DX = 2, I86_BX = 3,
    I86_SP = 4, I86_BP = 5, I86_SI = 6, I86_DI = 7
};

/* 8-bit registers (modrm reg field encoding) */
enum {
    I86_AL = 0, I86_CL = 1, I86_DL = 2, I86_BL = 3,
    I86_AH = 4, I86_CH = 5, I86_DH = 6, I86_BH = 7
};

/* modrm r/m values for 16-bit memory addressing */
enum {
    I86_RM_BX_SI = 0, I86_RM_BX_DI = 1, I86_RM_BP_SI = 2, I86_RM_BP_DI = 3,
    I86_RM_SI    = 4, I86_RM_DI    = 5, I86_RM_BP    = 6, I86_RM_BX    = 7
};

/* ALU operation indices: opcode low bits are ALU_OP | 1 (r/m,reg form). */
enum {
    I86_ALU_ADD = 0, I86_ALU_OR  = 1, I86_ALU_ADC = 2, I86_ALU_SBB = 3,
    I86_ALU_AND = 4, I86_ALU_SUB = 5, I86_ALU_XOR = 6, I86_ALU_CMP = 7
};

/* Condition codes (low nibble of 0x70) */
enum {
    I86_CC_O  = 0x0, I86_CC_NO = 0x1, I86_CC_B  = 0x2, I86_CC_AE = 0x3,
    I86_CC_E  = 0x4, I86_CC_NE = 0x5, I86_CC_BE = 0x6, I86_CC_A  = 0x7,
    I86_CC_S  = 0x8, I86_CC_NS = 0x9, I86_CC_P  = 0xA, I86_CC_NP = 0xB,
    I86_CC_L  = 0xC, I86_CC_GE = 0xD, I86_CC_LE = 0xE, I86_CC_G  = 0xF
};

void i8086_emit8(I8086Buf *b, uint8_t v);
void i8086_emit16(I8086Buf *b, uint16_t v);

/* Data movement */
void i8086_mov_rr(I8086Buf *b, uint8_t dst, uint8_t src);
void i8086_mov_ri(I8086Buf *b, uint8_t reg, uint16_t imm);
void i8086_mov_rm(I8086Buf *b, uint8_t dst, uint8_t rm, int16_t disp);
void i8086_mov_mr(I8086Buf *b, uint8_t rm, int16_t disp, uint8_t src);
void i8086_mov_rr8(I8086Buf *b, uint8_t dst, uint8_t src);
void i8086_mov_ri8(I8086Buf *b, uint8_t reg8, uint8_t imm);
void i8086_mov_rm8(I8086Buf *b, uint8_t dst8, uint8_t rm, int16_t disp);
void i8086_mov_mr8(I8086Buf *b, uint8_t rm, int16_t disp, uint8_t src8);
void i8086_lea(I8086Buf *b, uint8_t dst, uint8_t rm, int16_t disp);
void i8086_xchg_ax(I8086Buf *b, uint8_t reg);

/* Arithmetic & logic (word) */
void i8086_alu_rr(I8086Buf *b, uint8_t idx, uint8_t dst, uint8_t src);
void i8086_alu_ri(I8086Buf *b, uint8_t idx, uint8_t reg, uint16_t imm);
void i8086_alu_mr(I8086Buf *b, uint8_t idx, uint8_t rm, int16_t disp, uint8_t src);
void i8086_alu_mi(I8086Buf *b, uint8_t idx, uint8_t rm, int16_t disp, uint16_t imm);
void i8086_inc(I8086Buf *b, uint8_t reg);
void i8086_dec(I8086Buf *b, uint8_t reg);
void i8086_neg(I8086Buf *b, uint8_t reg);
void i8086_not(I8086Buf *b, uint8_t reg);
void i8086_test_rr(I8086Buf *b, uint8_t a, uint8_t c);
void i8086_test_ri(I8086Buf *b, uint8_t reg, uint16_t imm);
void i8086_cbw(I8086Buf *b);
void i8086_cwd(I8086Buf *b);

/* Multiply / divide (DX:AX forms) */
void i8086_mul(I8086Buf *b, uint8_t reg);
void i8086_imul(I8086Buf *b, uint8_t reg);
void i8086_div(I8086Buf *b, uint8_t reg);
void i8086_idiv(I8086Buf *b, uint8_t reg);

/* Shifts (count 1 or CL) */
void i8086_shl_1(I8086Buf *b, uint8_t reg);
void i8086_shr_1(I8086Buf *b, uint8_t reg);
void i8086_sar_1(I8086Buf *b, uint8_t reg);
void i8086_shl_cl(I8086Buf *b, uint8_t reg);
void i8086_shr_cl(I8086Buf *b, uint8_t reg);
void i8086_sar_cl(I8086Buf *b, uint8_t reg);

/* Stack */
void i8086_push(I8086Buf *b, uint8_t reg);
void i8086_pop(I8086Buf *b, uint8_t reg);
void i8086_sub_sp(I8086Buf *b, uint16_t imm);
void i8086_add_sp(I8086Buf *b, uint16_t imm);

/* Control flow */
void i8086_call_rel16(I8086Buf *b, uint16_t rel);
void i8086_jmp_rel16(I8086Buf *b, uint16_t rel);
void i8086_jcc8(I8086Buf *b, uint8_t cc, int8_t disp);
void i8086_jmp8(I8086Buf *b, int8_t disp);
void i8086_call_ind(I8086Buf *b, uint8_t reg);
void i8086_ret(I8086Buf *b);
void i8086_int(I8086Buf *b, uint8_t vec);
void i8086_nop(I8086Buf *b);
void i8086_hlt(I8086Buf *b);
void i8086_cli(I8086Buf *b);
void i8086_sti(I8086Buf *b);
void i8086_cld(I8086Buf *b);

#endif /* CF_I8086_ENC_H */
