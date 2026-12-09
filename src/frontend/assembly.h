#ifndef CF_ASSEMBLY_H
#define CF_ASSEMBLY_H

#include "cf_str.h"

typedef struct {
    uint32_t bits;
    uint8_t size;
} AsmInsn;

typedef struct {
    CfStr mnemonic;
    uint32_t bits;
    bool unary;
} Arm64AsmOp;

/* One resolved IA-32 assembly operand. */
enum X86AsmArgKind { X86A_REG = 0, X86A_IMM, X86A_MEM };

typedef struct {
    uint8_t kind;      /* enum X86AsmArgKind */
    uint8_t reg;       /* REG / MEM base: 0..7 (eax, ecx, edx, ebx, esp, ebp, esi, edi) */
    uint8_t size;      /* 0 = 32-bit, 1 = 8-bit, 2 = 16-bit */
    int32_t imm;       /* IMM value or MEM displacement */
    bool    cr;        /* `%cr0`..`%cr4` control register */
    uint8_t crno;
} X86AsmArg;

#define X86_ASM_MAX_BYTES 32
typedef struct {
    uint8_t bytes[X86_ASM_MAX_BYTES];
    uint8_t len;
} X86AsmInsn;

/* Encode one AT&T-syntax IA-32 instruction with already-resolved operands.
 * Returns false when the mnemonic or operand shape is unsupported. */
bool cf_x86_asm_encode(CfStr mnemonic, const X86AsmArg *args, unsigned nargs, X86AsmInsn *out);

AsmInsn cf_asm_fixed(int arch, CfStr mnemonic, CfStr operands);
const Arm64AsmOp *cf_arm64_asm_op(CfStr mnemonic);

static inline bool asm_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f';
}

static inline void asm_skip_space(CfStr *text) {
    while (text->len && asm_space(*text->ptr)) {
        text->ptr++;
        text->len--;
    }
}

static inline bool asm_take(CfStr *text, CfStr prefix) {
    if (text->len < prefix.len || memcmp(text->ptr, prefix.ptr, prefix.len)) return false;
    text->ptr += prefix.len;
    text->len -= prefix.len;
    return true;
}

static inline CfStr asm_mnemonic(CfStr *statement) {
    size_t length = 0;
    while (length < statement->len && !asm_space(statement->ptr[length])) length++;
    CfStr mnemonic = cf_str(statement->ptr, length);
    statement->ptr += length;
    statement->len -= length;
    asm_skip_space(statement);
    return mnemonic;
}

static inline bool asm_digit(CfStr text) {
    return text.len && *text.ptr >= '0' && *text.ptr <= '9';
}

static inline CfStr asm_trim(CfStr text) {
    asm_skip_space(&text);
    while (text.len && asm_space(text.ptr[text.len - 1])) text.len--;
    return text;
}

static inline uint32_t cf_arm64_asm_regs(uint32_t bits, bool unary,
                                         unsigned dest, unsigned lhs, unsigned rhs) {
    return bits | dest | (unary ? lhs << 16 : (rhs << 16) | (lhs << 5));
}

#endif
