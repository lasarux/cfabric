/*
 * ONE-BIT: a fantasy console with a bit-serial CPU and a 1-bit framebuffer.
 *
 * The datapath is one bit wide: the only arithmetic unit is a 1-bit full
 * adder, and every 8-bit word operation streams through it one bit at a
 * time.  Control state (PC, instruction register) is conventional.
 */
#ifndef ONEBIT_H
#define ONEBIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define OB_MEM_BITS  65536u
#define OB_MEM_BYTES (OB_MEM_BITS / 8u)

/* Memory map (bit addresses). */
#define OB_FB_BASE    0x2000u
#define OB_FB_WIDTH   128
#define OB_FB_HEIGHT  64
#define OB_ACC        0x4000u /* 8-bit accumulator */
#define OB_PTR        0x4008u /* 16-bit pointer, little-endian bits */
#define OB_IN_BASE    0x5000u /* 8 input bits */
#define OB_OUT_BASE   0x5008u /* 8 output bits */

enum {
    OB_NOP = 0,
    OB_LDAI,  /* load accumulator with an immediate 8-bit value */
    OB_LDA,   /* load accumulator from a bit address */
    OB_STA,   /* store accumulator to a bit address */
    OB_ADD,   /* accumulator += memory word */
    OB_SUB,   /* accumulator -= memory word */
    OB_AND,
    OB_OR,
    OB_XOR,
    OB_SHL,
    OB_SHR,
    OB_JMP,
    OB_JZ,    /* jump if the last word result was zero */
    OB_JNC,   /* jump if the last add did not carry */
    OB_IN,    /* accumulator = input bits */
    OB_OUT,   /* output bits = accumulator */
    OB_HALT,
    OB_NOT,
    OB_CMP,   /* compare accumulator with a word, set Z and C */
    OB_STP,   /* store accumulator through the 16-bit pointer */
    OB_LDP,   /* load accumulator through the 16-bit pointer */
    OB_INCP,  /* increment the 16-bit pointer */
    OB_DECP,  /* decrement the 16-bit pointer */
    OB_JA,    /* jump if the 1-bit accumulator is set */
    OB_OPCODE_COUNT
};

#define OB_INSTRUCTION_BITS 24
#define OB_OPCODE_BITS      5
#define OB_ADDRESS_BITS     16

typedef struct {
    uint8_t mem[OB_MEM_BYTES];
    uint16_t pc;
    uint8_t a, c, z; /* 1-bit ALU flags */
    uint8_t input, output;
    uint64_t bit_cycles;
    bool halted;
} OneBit;

void onebit_reset(OneBit *machine);
bool onebit_load(OneBit *machine, const char *bits);
bool onebit_step(OneBit *machine);
uint8_t onebit_mem_get(const OneBit *machine, uint16_t address);
void onebit_mem_set(OneBit *machine, uint16_t address, uint8_t value);
uint8_t onebit_pixel(const OneBit *machine, int x, int y);
uint32_t onebit_frame_hash(const OneBit *machine);
void onebit_render(const OneBit *machine, FILE *out);
const char *onebit_opcode_name(unsigned opcode);

#endif
