/* ============================================================================
 * CFabric — Digital PDP-11 instruction encoder
 *
 * The PDP-11 is a 16-bit word-addressed machine with eight general registers
 * and eight addressing modes applied uniformly to every operand.  An operand
 * is a 6-bit field (mode:3, register:3) in the instruction word, optionally
 * followed by one 16-bit extension word.  Extension words appear in operand
 * order (source first, then destination), which matters for anything with two
 * memory operands such as `MOV #imm, X(R4)`.
 *
 *   mode 0  Rn        register
 *   mode 1  (Rn)      register deferred
 *   mode 2  (Rn)+     autoincrement
 *   mode 3  @(Rn)+    autoincrement deferred
 *   mode 4  -(Rn)     autodecrement
 *   mode 5  @-(Rn)    autodecrement deferred
 *   mode 6  X(Rn)     index
 *   mode 7  @X(Rn)    index deferred
 *
 * R6 is the stack pointer and R7 the program counter.  Two PC forms are
 * special: `(PC)+` is an immediate (#value) and `@(PC)+` is an absolute
 * address (@#address); both consume an extension word holding the value.
 *
 * Everything here targets the 11/34-and-later instruction set, so the EIS
 * group (MUL, DIV, ASH, ASHC, XOR, SOB) is available.  The 11/04/11/05 and
 * 11/20 lack it.
 * ============================================================================ */
#ifndef CF_PDP11_ENC_H
#define CF_PDP11_ENC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *buf;
    uint32_t off;
    uint32_t cap;
} Pdp11Buf;

/* Raw images are loaded at 01000 by the test runner and by SIMH's `load`.
 * The startup stub occupies ten words, so compiled code starts at 01014. */
#define PDP11_ORG         0x1000u
#define PDP11_STUB_WORDS  10u
#define PDP11_STUB_LEN    (PDP11_STUB_WORDS * 2u)
#define PDP11_CODE_ORG    (PDP11_ORG + PDP11_STUB_LEN)
/* Under RT-11 the monitor has already set SP and the program must leave via
 * EMT 350, so the stub is just the two calls plus that EMT. */
#define PDP11_SAV_STUB_WORDS 5u
#define PDP11_SAV_STUB_LEN   (PDP11_SAV_STUB_WORDS * 2u)
#define PDP11_SAV_CODE_ORG   (PDP11_ORG + PDP11_SAV_STUB_LEN)
/* Usable RAM is 000000..157777; 160000..177777 is the I/O page, where the
 * DL11 console lives at 177560..177566.  SP starts at the top of RAM. */
#define PDP11_RAM_END     0xE000u
#define PDP11_STACK_TOP   PDP11_RAM_END

/* General registers.  R6 is SP and R7 is PC. */
enum {
    PDP11_R0 = 0, PDP11_R1 = 1, PDP11_R2 = 2, PDP11_R3 = 3,
    PDP11_R4 = 4, PDP11_R5 = 5, PDP11_SP = 6, PDP11_PC = 7
};

/* Addressing modes. */
enum {
    PDP11_M_REG  = 0, /* Rn */
    PDP11_M_IND  = 1, /* (Rn) */
    PDP11_M_INC  = 2, /* (Rn)+ | #imm when Rn = PC */
    PDP11_M_INCD = 3, /* @(Rn)+ | @#abs when Rn = PC */
    PDP11_M_DEC  = 4, /* -(Rn) */
    PDP11_M_DECD = 5, /* @-(Rn) */
    PDP11_M_IDX  = 6, /* X(Rn) */
    PDP11_M_IDXD = 7  /* @X(Rn) */
};

typedef struct {
    uint8_t  mode;
    uint8_t  reg;
    int16_t  disp;   /* extension word: index offset, immediate or address */
} Pdp11Op;

/* Operand constructors. */
Pdp11Op pdp11_r(uint8_t reg);                    /* Rn */
Pdp11Op pdp11_at(uint8_t reg);                   /* (Rn) */
Pdp11Op pdp11_post(uint8_t reg);                 /* (Rn)+ */
Pdp11Op pdp11_ind_post(uint8_t reg);             /* @(Rn)+ */
Pdp11Op pdp11_pre(uint8_t reg);                  /* -(Rn) */
Pdp11Op pdp11_ind_pre(uint8_t reg);              /* @-(Rn) */
Pdp11Op pdp11_idx(uint8_t reg, int16_t disp);    /* X(Rn) */
Pdp11Op pdp11_idxd(uint8_t reg, int16_t disp);   /* @X(Rn) */
Pdp11Op pdp11_abs(uint16_t addr);                /* @#addr */
Pdp11Op pdp11_imm(uint16_t value);               /* #value */

/* Branch condition opcodes (offset 0).  BHIS == BCC and BLO == BCS. */
enum {
    PDP11_BR   = 0000400, PDP11_BNE  = 0001000, PDP11_BEQ  = 0001400,
    PDP11_BGE  = 0002000, PDP11_BLT  = 0002400, PDP11_BGT  = 0003000,
    PDP11_BLE  = 0003400, PDP11_BPL  = 0100000, PDP11_BMI  = 0100400,
    PDP11_BHI  = 0101000, PDP11_BLOS = 0101400, PDP11_BVC  = 0102000,
    PDP11_BVS  = 0102400, PDP11_BHIS = 0103000, PDP11_BLO  = 0103400,
    PDP11_BCC  = 0103000, PDP11_BCS  = 0103400
};

void pdp11_put16(Pdp11Buf *b, uint16_t v);
uint32_t pdp11_op_bits(Pdp11Op op);

/* Register operand  */
#define PDP11_OPR(reg) ((uint8_t)(reg) & 7u)

/* Two-operand instructions.  The opcode field layout is (base | src<<6 | dst). */
void pdp11_mov(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst);
void pdp11_movb(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst);
void pdp11_cmp(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst);
void pdp11_cmpb(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst);
void pdp11_bit(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst);
void pdp11_bitb(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst);
void pdp11_bic(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst);
void pdp11_bicb(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst);
void pdp11_bis(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst);
void pdp11_bisb(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst);
void pdp11_add(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst);
void pdp11_sub(Pdp11Buf *b, Pdp11Op src, Pdp11Op dst);

/* EIS: MUL/DIV/ASH/ASHC/XOR take a register destination that is the low half
 * of an even/odd pair (MUL: high word in R, low word in R+1; DIV: dividend in
 * R:R+1, quotient in R, remainder in R+1). */
void pdp11_mul(Pdp11Buf *b, Pdp11Op src, uint8_t reg);
void pdp11_div(Pdp11Buf *b, Pdp11Op src, uint8_t reg);
/* ASH/ASHC: `reg` is the register (pair) being shifted, `cnt_reg` holds the
 * signed shift count (positive = left, negative = right).  Both are register
 * operands only, encoded 072RSS / 073RSS with R = shifted, SS = count. */
void pdp11_ash(Pdp11Buf *b, uint8_t reg, uint8_t cnt_reg);
void pdp11_ashc(Pdp11Buf *b, uint8_t reg, uint8_t cnt_reg);
void pdp11_xor(Pdp11Buf *b, Pdp11Op src, uint8_t reg);

/* Single-operand instructions. */
void pdp11_clr(Pdp11Buf *b, Pdp11Op dst);
void pdp11_com(Pdp11Buf *b, Pdp11Op dst);
void pdp11_inc(Pdp11Buf *b, Pdp11Op dst);
void pdp11_dec(Pdp11Buf *b, Pdp11Op dst);
void pdp11_neg(Pdp11Buf *b, Pdp11Op dst);
void pdp11_adc(Pdp11Buf *b, Pdp11Op dst);
void pdp11_sbc(Pdp11Buf *b, Pdp11Op dst);
void pdp11_tst(Pdp11Buf *b, Pdp11Op dst);
void pdp11_tstb(Pdp11Buf *b, Pdp11Op dst);
void pdp11_ror(Pdp11Buf *b, Pdp11Op dst);
void pdp11_rol(Pdp11Buf *b, Pdp11Op dst);
void pdp11_asr(Pdp11Buf *b, Pdp11Op dst);
void pdp11_asl(Pdp11Buf *b, Pdp11Op dst);
void pdp11_swab(Pdp11Buf *b, Pdp11Op dst);
void pdp11_sxt(Pdp11Buf *b, Pdp11Op dst);

/* Branches take a signed word displacement relative to the word after the
 * branch (-128..127, i.e. -256..254 bytes). */
void pdp11_branch(Pdp11Buf *b, uint16_t base, int8_t words);
void pdp11_sob(Pdp11Buf *b, uint8_t reg, uint8_t words);

/* Control transfer. */
void pdp11_jmp(Pdp11Buf *b, Pdp11Op dst);
void pdp11_jsr(Pdp11Buf *b, uint8_t reg, Pdp11Op dst);
/* Emit `JSR reg, .+4`-style PC-relative call with a placeholder displacement.
 * Returns the byte offset of the displacement word so the caller can patch a
 * word displacement: value = target_word - (offset / 2 + 1). */
uint32_t pdp11_jsr_pc(Pdp11Buf *b, uint8_t reg);
void pdp11_rts(Pdp11Buf *b, uint8_t reg);
void pdp11_halt(Pdp11Buf *b);
void pdp11_nop(Pdp11Buf *b);
void pdp11_wait(Pdp11Buf *b);
void pdp11_emt(Pdp11Buf *b, uint16_t code);
void pdp11_trap(Pdp11Buf *b, uint16_t code);

/* Register save/restore helpers that operate on the stack. */
void pdp11_push(Pdp11Buf *b, uint8_t reg);
void pdp11_pop(Pdp11Buf *b, uint8_t reg);

/* Poll the DL11 transmitter until the last character has drained.  Shared by
 * the startup stub and by exit(), which both HALT. */
void cf_pdp11_emit_console_drain(Pdp11Buf *b);

#endif /* CF_PDP11_ENC_H */
