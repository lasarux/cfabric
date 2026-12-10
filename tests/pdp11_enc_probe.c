/* ============================================================================
 * PDP-11 encoder probe for tests/test_pdp11_enc.py
 *
 * Encodes one instruction per line and prints the resulting words in the
 * order they appear in memory.  The expected values live in the Python test.
 * ============================================================================ */
#include <stdio.h>
#include <string.h>

#include "pdp11_enc.h"

static Pdp11Buf b;
static uint8_t  buf[64];

static void start(void) {
    memset(buf, 0, sizeof(buf));
    b.buf = buf;
    b.off = 0;
    b.cap = sizeof(buf);
}

static void dump(const char *name) {
    printf("%s:", name);
    for (uint32_t i = 0; i < b.off; i += 2)
        printf(" %04x", (unsigned)(buf[i] | ((uint16_t)buf[i + 1u] << 8)));
    printf("\n");
}

int main(void) {
    start(); pdp11_mov(&b, pdp11_r(PDP11_R0), pdp11_r(PDP11_R1));          dump("mov_r0_r1");
    start(); pdp11_mov(&b, pdp11_imm(1), pdp11_r(PDP11_R0));                dump("mov_imm_r0");
    start(); pdp11_push(&b, PDP11_R0);                                      dump("push_r0");
    start(); pdp11_pop(&b, PDP11_R1);                                       dump("pop_r1");
    start(); pdp11_mov(&b, pdp11_idx(PDP11_R4, -4), pdp11_r(PDP11_R0));     dump("mov_idx_r4_r0");
    start(); pdp11_mov(&b, pdp11_imm(5), pdp11_idx(PDP11_R3, 2));           dump("mov_imm_idx");
    start(); pdp11_mov(&b, pdp11_r(PDP11_R0), pdp11_idx(PDP11_R4, -4));     dump("mov_r0_idx");
    start(); pdp11_add(&b, pdp11_r(PDP11_R1), pdp11_r(PDP11_R0));           dump("add_r1_r0");
    start(); pdp11_add(&b, pdp11_idx(PDP11_R4, -2), pdp11_r(PDP11_R0));     dump("add_idx_r0");
    start(); pdp11_sub(&b, pdp11_imm(10), pdp11_r(PDP11_R0));               dump("sub_imm_r0");
    start(); pdp11_cmp(&b, pdp11_r(PDP11_R1), pdp11_r(PDP11_R0));           dump("cmp_r1_r0");
    start(); pdp11_bis(&b, pdp11_imm(1), pdp11_r(PDP11_R0));                dump("bis_imm_r0");
    start(); pdp11_bic(&b, pdp11_r(PDP11_R1), pdp11_r(PDP11_R0));           dump("bic_r1_r0");
    start(); pdp11_bit(&b, pdp11_r(PDP11_R1), pdp11_r(PDP11_R0));           dump("bit_r1_r0");
    start(); pdp11_clr(&b, pdp11_r(PDP11_R0));                              dump("clr_r0");
    start(); pdp11_com(&b, pdp11_r(PDP11_R0));                              dump("com_r0");
    start(); pdp11_inc(&b, pdp11_r(PDP11_R0));                              dump("inc_r0");
    start(); pdp11_dec(&b, pdp11_r(PDP11_R0));                              dump("dec_r0");
    start(); pdp11_neg(&b, pdp11_r(PDP11_R0));                              dump("neg_r0");
    start(); pdp11_adc(&b, pdp11_r(PDP11_R0));                              dump("adc_r0");
    start(); pdp11_sbc(&b, pdp11_r(PDP11_R0));                              dump("sbc_r0");
    start(); pdp11_tst(&b, pdp11_r(PDP11_R0));                              dump("tst_r0");
    start(); pdp11_tstb(&b, pdp11_r(PDP11_R0));                             dump("tstb_r0");
    start(); pdp11_ror(&b, pdp11_r(PDP11_R0));                              dump("ror_r0");
    start(); pdp11_rol(&b, pdp11_r(PDP11_R0));                              dump("rol_r0");
    start(); pdp11_asr(&b, pdp11_r(PDP11_R0));                              dump("asr_r0");
    start(); pdp11_asl(&b, pdp11_r(PDP11_R0));                              dump("asl_r0");
    start(); pdp11_swab(&b, pdp11_r(PDP11_R0));                             dump("swab_r0");
    start(); pdp11_sxt(&b, pdp11_r(PDP11_R0));                              dump("sxt_r0");
    start(); pdp11_branch(&b, PDP11_BR, 0);                                 dump("br_0");
    start(); pdp11_branch(&b, PDP11_BR, -2);                                dump("br_m2");
    start(); pdp11_branch(&b, PDP11_BNE, 4);                                dump("bne_4");
    start(); pdp11_branch(&b, PDP11_BLT, -1);                               dump("blt_m1");
    start(); pdp11_branch(&b, PDP11_BHI, -3);                               dump("bhi_m3");
    start(); pdp11_branch(&b, PDP11_BLOS, 7);                               dump("blos_7");
    start(); pdp11_branch(&b, PDP11_BHIS, 1);                               dump("bhis_1");
    start(); pdp11_branch(&b, PDP11_BLO, 2);                                dump("blo_2");
    start(); pdp11_jsr(&b, PDP11_R5, pdp11_idx(PDP11_PC, 0));               dump("jsr_r5_pc");
    start(); pdp11_jsr(&b, PDP11_R4, pdp11_at(PDP11_R3));                   dump("jsr_r4_ind_r3");
    start(); pdp11_rts(&b, PDP11_R5);                                       dump("rts_r5");
    start(); pdp11_halt(&b);                                                dump("halt");
    start(); pdp11_nop(&b);                                                 dump("nop");
    start(); pdp11_wait(&b);                                                dump("wait");
    start(); pdp11_mul(&b, pdp11_r(PDP11_R1), PDP11_R0);                    dump("mul_r1_r0");
    start(); pdp11_div(&b, pdp11_at(PDP11_R2), PDP11_R4);                   dump("div_ind_r2_r4");
    start(); pdp11_ash(&b, PDP11_R0, PDP11_R1);                             dump("ash_r0_r1");
    start(); pdp11_ashc(&b, PDP11_R2, PDP11_R3);                            dump("ashc_r2_r3");
    start(); pdp11_xor(&b, pdp11_r(PDP11_R1), PDP11_R0);                    dump("xor_r1_r0");
    start(); pdp11_sob(&b, PDP11_R1, 1);                                    dump("sob_r1_1");
    start(); pdp11_jmp(&b, pdp11_abs(0x1000));                              dump("jmp_abs");
    start(); pdp11_jmp(&b, pdp11_idx(PDP11_R5, -2));                        dump("jmp_idx_r5");
    start(); pdp11_movb(&b, pdp11_at(PDP11_R0), pdp11_r(PDP11_R1));         dump("movb_ind_r0_r1");
    start(); pdp11_movb(&b, pdp11_r(PDP11_R1), pdp11_idx(PDP11_R4, -3));    dump("movb_r1_idx");
    start(); pdp11_cmpb(&b, pdp11_imm(0), pdp11_r(PDP11_R0));               dump("cmpb_imm_r0");
    start(); pdp11_bitb(&b, pdp11_imm(1), pdp11_r(PDP11_R0));               dump("bitb_imm_r0");
    start(); pdp11_emt(&b, 0342);                                           dump("emt_342");
    start(); pdp11_trap(&b, 0);                                             dump("trap_0");
    start(); pdp11_mov(&b, pdp11_post(PDP11_R2), pdp11_pre(PDP11_R3));       dump("mov_inc_dec");
    start(); pdp11_mov(&b, pdp11_ind_post(PDP11_R2), pdp11_ind_pre(PDP11_R3));     dump("mov_incd_decd");
    start(); pdp11_mov(&b, pdp11_abs(0x2000), pdp11_r(PDP11_R0));           dump("mov_abs_r0");
    start(); pdp11_mov(&b, pdp11_idxd(PDP11_R4, -4), pdp11_r(PDP11_R0));    dump("mov_idxd_r0");
    start(); pdp11_movb(&b, pdp11_r(PDP11_R1), pdp11_idxd(PDP11_R4, -6));   dump("movb_r1_idxd");
    return 0;
}
