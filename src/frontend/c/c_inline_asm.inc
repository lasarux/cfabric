/* Inline assembly is parsed here and encoded by the target emitter. */
#include "assembly.h"

typedef struct {
    CfStr name;
    LVal target;
    uint16_t wire;
} AsmRegister;

static CfStr asm_statement(CfStr *text) {
    while (text->len) {
        size_t length = 0;
        while (length < text->len && text->ptr[length] != '\n' && text->ptr[length] != ';') length++;
        CfStr statement = cf_str(text->ptr, length);
        size_t skip = length + (length < text->len);
        text->ptr += skip;
        text->len -= skip;
        statement = asm_trim(statement);
        if (statement.len) return statement;
    }
    return CF_STR_LIT("");
}

static AsmRegister *asm_register(CfStr *text, AsmRegister *regs, unsigned count) {
    asm_skip_space(text);
    if (!asm_take(text, CF_STR_LIT("%")))
        cf_die((int)cur_line(), "expected an inline assembly register operand");
    asm_take(text, CF_STR_LIT("x")); /* %x0 and %x[name] explicitly select 64-bit registers. */
    if (asm_take(text, CF_STR_LIT("["))) {
        const char *end = memchr(text->ptr, ']', text->len);
        if (!end) cf_die((int)cur_line(), "unterminated assembly register name");
        CfStr name = cf_str_between(text->ptr, end);
        text->ptr += name.len + 1;
        text->len -= name.len + 1;
        for (unsigned i = 0; i < count; i++)
            if (cf_str_eq(name, regs[i].name)) return &regs[i];
        cf_die((int)cur_line(), "unknown assembly register '%.*s'", CF_STR_FMT(name));
    } else if (asm_digit(*text)) {
        unsigned index = 0;
        do {
            index = index * 10u + (unsigned)(*text->ptr - '0');
            text->ptr++;
            text->len--;
            if (index >= count) cf_die((int)cur_line(), "assembly register index is out of range");
        } while (asm_digit(*text));
        return &regs[index];
    }
    cf_die((int)cur_line(), "expected a named or numbered assembly register");
    return NULL;
}

static void asm_comma(CfStr *text) {
    asm_skip_space(text);
    if (!asm_take(text, CF_STR_LIT(","))) cf_die((int)cur_line(), "expected ',' in assembly template");
}

static bool asm_clobbers(void) {
    bool memory = false;
    if (peek_kind() != TOK_COLON) return false;
    cf_token_pos++;
    if (peek_kind() == TOK_RPAREN) return false;
    for (;;) {
        CfStr clobber = asm_string();
        if (cf_str_eq(clobber, CF_STR_LIT("memory"))) memory = true;
        else if (!cf_str_eq(clobber, CF_STR_LIT("cc")))
            cf_die((int)cur_line(), "unsupported inline assembly clobber '%.*s'", CF_STR_FMT(clobber));
        if (peek_kind() != TOK_COMMA) break;
        cf_token_pos++;
    }
    return memory;
}

static void asm_emit_barrier(uint16_t input) {
    emit_node(OP_COMPILER_BARRIER, 0, 0, input, WIRE_NONE, WIRE_NONE, 0);
}

static bool asm_fixed_instruction(CfStr mnemonic, CfStr operands) {
    AsmInsn insn = cf_asm_fixed(g_cf.target_arch, mnemonic, operands);
    if (!insn.size) return false;
    emit_node(OP_ASM_FIXED, 0, insn.size, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)insn.bits);
    return true;
}

static void synth_arm64_asm_registers(CfStr text, bool is_volatile) {
    size_t text_offset = (size_t)(text.ptr - g_cf.str_pool);
    AsmRegister regs[16];
    unsigned count = 0;
    for (unsigned group = 0; group < 2; group++) {
        bool output = group == 0;
        expect_tok(TOK_COLON, output ? "':' before assembly outputs" : "':' before assembly inputs");
        while (peek_kind() != TOK_COLON && peek_kind() != TOK_RPAREN) {
            if (count == sizeof(regs) / sizeof(*regs))
                cf_die((int)cur_line(), "too many inline assembly registers");
            CfStr name = {0};
            if (peek_kind() == TOK_LBRACK) {
                cf_token_pos++;
                if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected assembly register name");
                name = tok_name(cur_tok());
                cf_token_pos++;
                for (unsigned i = 0; i < count; i++)
                    if (cf_str_eq(regs[i].name, name))
                        cf_die((int)cur_line(), "duplicate assembly register '%.*s'", CF_STR_FMT(name));
                expect_tok(TOK_RBRACK, "']' after assembly register name");
            }
            CfStr constraint = asm_string();
            bool valid = output ? cf_str_eq(constraint, CF_STR_LIT("=r")) ||
                                  cf_str_eq(constraint, CF_STR_LIT("=&r"))
                                : cf_str_eq(constraint, CF_STR_LIT("r"));
            if (!valid) cf_die((int)cur_line(), "unsupported ARM64 assembly operand constraint");
            expect_tok(TOK_LPAREN, "'(' before assembly operand");
            AsmRegister *reg = &regs[count++];
            *reg = (AsmRegister){.name = name, .wire = WIRE_NONE};
            CType type;
            if (output) {
                reg->target = synth_operand_lvalue();
                if (reg->target.kind == LV_NONE || reg->target.kind == LV_BITFIELD)
                    cf_die((int)cur_line(), "assembly output requires a writable lvalue");
                type = reg->target.type;
            } else {
                ExprVal input = synth_expr();
                reg->wire = input.wire;
                type = input.type;
            }
            if (type.ptr_depth || type.is_array || (type.base != TY_I64 && type.base != TY_U64))
                cf_die((int)cur_line(), "ARM64 assembly requires a 64-bit integer operand");
            expect_tok(TOK_RPAREN, "')' after assembly operand");
            if (peek_kind() != TOK_COMMA) break;
            cf_token_pos++;
            if (peek_kind() != TOK_STR && peek_kind() != TOK_LBRACK)
                cf_die((int)cur_line(), "expected an assembly operand after ','");
        }
    }
    bool memory_clobber = asm_clobbers();
    expect_tok(TOK_RPAREN, "')' after inline assembly");

    text.ptr = g_cf.str_pool + text_offset;
    for (CfStr instruction = asm_statement(&text); instruction.len; instruction = asm_statement(&text)) {
        CfStr mnemonic = asm_mnemonic(&instruction);
        const Arm64AsmOp *op = cf_arm64_asm_op(mnemonic);
        if (!op) {
            if (!asm_fixed_instruction(mnemonic, instruction))
                cf_die((int)cur_line(), "unsupported ARM64 assembly instruction '%.*s'", CF_STR_FMT(mnemonic));
            continue;
        }
        AsmRegister *dest = asm_register(&instruction, regs, count);
        asm_comma(&instruction);
        AsmRegister *lhs = asm_register(&instruction, regs, count);
        AsmRegister *rhs = NULL;
        if (!op->unary) {
            asm_comma(&instruction);
            rhs = asm_register(&instruction, regs, count);
        }
        asm_skip_space(&instruction);
        if (instruction.len) cf_die((int)cur_line(), "unexpected text after assembly operand");
        if (!dest->target.kind || lhs->wire == WIRE_NONE || (rhs && rhs->wire == WIRE_NONE))
            cf_die((int)cur_line(), "invalid assembly register use");
        dest->wire = emit_node(OP_ARM64_ASM_REG, FLAG_PURE, 0, lhs->wire,
                               rhs ? rhs->wire : WIRE_NONE, WIRE_NONE, (int32_t)op->bits);
        if (is_volatile) asm_emit_barrier(dest->wire);
    }
    for (unsigned i = 0; i < count; i++) {
        const AsmRegister *reg = &regs[i];
        if (!reg->target.kind) continue;
        if (reg->wire == WIRE_NONE) cf_die((int)cur_line(), "assembly output was not assigned");
        if (reg->target.kind == LV_FLOP) write_flop((uint16_t)reg->target.slot, reg->wire);
        else emit_mem_store(reg->target, reg->wire);
    }
    if (memory_clobber) asm_emit_barrier(WIRE_NONE);
}

static void synth_fixed_asm(CfStr text) {
    CfStr instruction = asm_statement(&text);
    bool empty = !instruction.len;
    for (; instruction.len; instruction = asm_statement(&text)) {
        CfStr operands = instruction;
        CfStr mnemonic = asm_mnemonic(&operands);
        if (!asm_fixed_instruction(mnemonic, operands))
            cf_die((int)cur_line(), "unsupported inline assembly '%.*s'", CF_STR_FMT(instruction));
    }
    bool memory_clobber = false;
    if (peek_kind() == TOK_COLON) {
        cf_token_pos++;
        expect_tok(TOK_COLON, "':' after empty assembly outputs");
        if (empty && peek_kind() == TOK_STR) {
            for (;;) {
                if (!cf_str_eq(asm_string(), CF_STR_LIT("r")))
                    cf_die((int)cur_line(), "only register inputs are supported in an assembly barrier");
                expect_tok(TOK_LPAREN, "'(' before assembly input");
                ExprVal value = synth_expr();
                expect_tok(TOK_RPAREN, "')' after assembly input");
                asm_emit_barrier(value.wire);
                if (peek_kind() != TOK_COMMA) break;
                cf_token_pos++;
            }
        }
        memory_clobber = asm_clobbers();
    }
    expect_tok(TOK_RPAREN, "')' after inline assembly");
    if (empty || memory_clobber) asm_emit_barrier(WIRE_NONE);
}

/* --- IA-32 inline assembly --------------------------------------------------
 * Implements the GCC extended-asm subset the bare-metal corpus uses:
 *   "=a" "a" "b" "c" "d" "S" "D" "=r" "r" "Nd" "m" "g"  and clobbers
 *   "memory", "cc", plus explicit registers such as "ax".
 * Every input is staged into its assigned physical register, the encoded
 * instruction bytes run, and outputs are stored back.  The block is a full
 * barrier: Flop values are flushed to memory first and invalidated after, so
 * the fixed scratch/argument registers can be used freely.
 */
#define X86_ASM_MAX_OPERANDS 8

typedef struct {
    X86AsmArg arg;          /* resolved register/immediate form */
    uint8_t  reg;           /* assigned physical register */
    bool     output;
    bool     also_input;    /* read-modify-write ('+') constraint */
    bool     fixed_reg;     /* constraint pinned the register */
    LVal     target;        /* output lvalue */
    uint16_t wire;          /* input value */
    CType    type;
} X86AsmOperand;

/* Size suffix of an AT&T mnemonic: 0 = 32-bit, 1 = byte, 2 = word. */
static uint8_t x86_asm_size(CfStr mnemonic) {
    if (!mnemonic.len) return 0;
    char last = mnemonic.ptr[mnemonic.len - 1];
    if (last == 'b') return 1;
    if (last == 'w') return 2;
    return 0;
}

/* Parse one AT&T operand.  `%N`/`%%name`/`$imm`/`(%N)`/`imm`.  Operand indices
 * refer to `ops`; a literal register name resolves directly. */
static bool x86_asm_operand(CfStr *text, const X86AsmOperand *ops, unsigned count,
                            uint8_t size, X86AsmArg *out) {
    memset(out, 0, sizeof(*out));
    out->size = size;
    asm_skip_space(text);
    bool memory = false;
    if (asm_take(text, CF_STR_LIT("("))) memory = true;
    if (asm_take(text, CF_STR_LIT("$"))) {
        /* Immediate. */
        bool neg = asm_take(text, CF_STR_LIT("-"));
        int32_t value = 0;
        if (asm_take(text, CF_STR_LIT("0x")) || asm_take(text, CF_STR_LIT("0X"))) {
            while (text->len && isxdigit((unsigned char)*text->ptr)) {
                char c = *text->ptr++;
                text->len--;
                value = value * 16 + (c <= '9' ? c - '0' : (c | 32) - 'a' + 10);
            }
        } else {
            while (text->len && *text->ptr >= '0' && *text->ptr <= '9') {
                value = value * 10 + (*text->ptr++ - '0');
                text->len--;
            }
        }
        out->kind = X86A_IMM;
        out->imm = neg ? -value : value;
        if (memory) return false;
        return true;
    }
    if (asm_take(text, CF_STR_LIT("%"))) {
        bool literal = asm_take(text, CF_STR_LIT("%")); /* %%name is a literal register */
        if (!literal && asm_digit(*text)) {
            unsigned index = 0;
            while (text->len && *text->ptr >= '0' && *text->ptr <= '9') {
                index = index * 10 + (unsigned)(*text->ptr++ - '0');
                text->len--;
            }
            if (index >= count) cf_die((int)cur_line(), "inline assembly operand %u is out of range", index);
            *out = ops[index].arg;
            out->size = size ? size : ops[index].arg.size;
            out->kind = memory ? X86A_MEM : X86A_REG;
            if (memory) out->reg = ops[index].reg;
            else out->reg = ops[index].reg;
            if (memory) asm_take(text, CF_STR_LIT(")"));
            return true;
        }
        /* Literal register name: eax..edi, and cr0..cr4. */
        size_t n = 0;
        while (n < text->len && (isalnum((unsigned char)text->ptr[n]))) n++;
        CfStr name = cf_str(text->ptr, n);
        text->ptr += n;
        text->len -= n;
        out->kind = memory ? X86A_MEM : X86A_REG;
        if (name.len == 3 && name.ptr[0] == 'c' && name.ptr[1] == 'r') {
            out->cr = true;
            out->crno = (uint8_t)(name.ptr[2] - '0');
            out->reg = 0;
        } else {
            static const struct { const char *n; uint8_t r; uint8_t sz; } regs[] = {
                {"eax",0,0},{"ecx",1,0},{"edx",2,0},{"ebx",3,0},{"esp",4,0},{"ebp",5,0},{"esi",6,0},{"edi",7,0},
                {"ax",0,2},{"cx",1,2},{"dx",2,2},{"bx",3,2},{"si",6,2},{"di",7,2},
                {"al",0,1},{"cl",1,1},{"dl",2,1},{"bl",3,1},
            };
            bool found = false;
            for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
                if (name.len == strlen(regs[i].n) && !memcmp(name.ptr, regs[i].n, name.len)) {
                    out->reg = regs[i].r;
                    if (!size) out->size = regs[i].sz;
                    found = true;
                    break;
                }
            }
            if (!found) cf_die((int)cur_line(), "unknown IA-32 assembly register '%.*s'", CF_STR_FMT(name));
        }
        if (memory) asm_take(text, CF_STR_LIT(")"));
        return true;
    }
    /* Bare number (displacement) is unsupported. */
    return false;
}

static void synth_x86_asm(CfStr text, bool is_volatile) {
    X86AsmOperand ops[X86_ASM_MAX_OPERANDS];
    memset(ops, 0, sizeof(ops));
    unsigned count = 0;
    bool memory_clobber = false;

    /* Parse outputs then inputs (`: outputs : inputs : clobbers`). */
    for (unsigned group = 0; group < 2; group++) {
        bool output = group == 0;
        if (peek_kind() == TOK_COLON) cf_token_pos++;
        else break;
        if (peek_kind() != TOK_STR) continue;
        for (;;) {
            if (peek_kind() != TOK_STR)
                cf_die((int)cur_line(), "expected an assembly operand constraint");
            CfStr constraint = asm_string();
            expect_tok(TOK_LPAREN, "'(' before assembly operand");
            if (output) {
                if (count == X86_ASM_MAX_OPERANDS) cf_die((int)cur_line(), "too many inline assembly operands");
                LVal target = synth_operand_lvalue();
                if (target.kind == LV_NONE || target.kind == LV_BITFIELD)
                    cf_die((int)cur_line(), "assembly output requires a writable lvalue");
                ops[count].output = true;
                ops[count].target = target;
                ops[count].type = target.type;
                ops[count].reg = 0xFF;
                /* A read-modify-write ("+") constraint also supplies an input:
                 * capture its current value now, before any later stage can
                 * overwrite the register it lands in. */
                if (constraint.len && constraint.ptr[0] == '+') {
                    ExprVal cur = lval_to_rval(target);
                    ops[count].wire = cur.wire;
                    ops[count].also_input = true;
                }
                /* "=a" / "=b" / "=c" / "=d" / "=S" / "=D" / "=r" / "=&r" */
                const char *c = constraint.len ? constraint.ptr : "";
                bool also_input = false;
                for (const char *p = constraint.ptr; p < constraint.ptr + constraint.len; p++)
                    if (*p == '+') also_input = true;
                while (*c == '=' || *c == '&' || *c == '+') c++;
                if (!strcmp(c, "a")) { ops[count].reg = 0; ops[count].fixed_reg = true; }
                else if (!strcmp(c, "b")) { ops[count].reg = 3; ops[count].fixed_reg = true; }
                else if (!strcmp(c, "c")) { ops[count].reg = 1; ops[count].fixed_reg = true; }
                else if (!strcmp(c, "d")) { ops[count].reg = 2; ops[count].fixed_reg = true; }
                else if (!strcmp(c, "S")) { ops[count].reg = 6; ops[count].fixed_reg = true; }
                else if (!strcmp(c, "D")) { ops[count].reg = 7; ops[count].fixed_reg = true; }
                else if (!strcmp(c, "r")) { ops[count].reg = 0xFF; }
                else cf_die((int)cur_line(), "unsupported IA-32 assembly output constraint '%.*s'", CF_STR_FMT(constraint));
                ops[count].also_input = also_input;
            } else {
                if (count == X86_ASM_MAX_OPERANDS) cf_die((int)cur_line(), "too many inline assembly operands");
                ExprVal input = synth_expr();
                ops[count].output = false;
                ops[count].wire = input.wire;
                ops[count].type = input.type;
                ops[count].reg = 0xFF;
                const char *c = constraint.len ? constraint.ptr : "";
                if (!strncmp(c, "Nd", 2) || !strcmp(c, "d")) {
                    /* Port: the dx form is always encodable. */
                    ops[count].reg = 2; ops[count].fixed_reg = true;
                } else if (!strcmp(c, "a")) { ops[count].reg = 0; ops[count].fixed_reg = true; }
                else if (!strcmp(c, "b")) { ops[count].reg = 3; ops[count].fixed_reg = true; }
                else if (!strcmp(c, "c")) { ops[count].reg = 1; ops[count].fixed_reg = true; }
                else if (!strcmp(c, "S")) { ops[count].reg = 6; ops[count].fixed_reg = true; }
                else if (!strcmp(c, "D")) { ops[count].reg = 7; ops[count].fixed_reg = true; }
                else if (!strcmp(c, "r") || !strcmp(c, "g")) { ops[count].reg = 0xFF; }
                else if (!strcmp(c, "m")) { ops[count].reg = 0xFF; }
                else cf_die((int)cur_line(), "unsupported IA-32 assembly input constraint '%.*s'", CF_STR_FMT(constraint));
            }
            expect_tok(TOK_RPAREN, "')' after assembly operand");
            count++;
            if (peek_kind() != TOK_COMMA) break;
            cf_token_pos++;
            if (peek_kind() != TOK_STR)
                cf_die((int)cur_line(), "expected an assembly operand constraint after ','");
        }
    }
    if (peek_kind() == TOK_COLON) {
        cf_token_pos++;
        if (peek_kind() == TOK_STR) {
            for (;;) {
                CfStr clobber = asm_string();
                if (cf_str_eq(clobber, CF_STR_LIT("memory"))) memory_clobber = true;
                else if (cf_str_eq(clobber, CF_STR_LIT("cc"))) { /* flags: already a barrier */ }
                else {
                    /* Explicit register clobber ("ax", "eax", ...): the block is
                     * already a full barrier, so nothing more is required. */
                }
                if (peek_kind() != TOK_COMMA) break;
                cf_token_pos++;
                if (peek_kind() != TOK_STR) break;
            }
        }
    }
    expect_tok(TOK_RPAREN, "')' after inline assembly");

    /* Assign the unconstrained operands physical registers.  eax/ecx/edx are
     * emitter scratch and can never hold a live value, so they are free; the
     * Flop registers ebx/esi/edi are free too once flops are flushed. */
    bool used[8] = { false };
    used[4] = used[5] = true; /* esp, ebp */
    for (unsigned i = 0; i < count; i++)
        if (ops[i].fixed_reg) used[ops[i].reg] = true;
    static const uint8_t order[8] = { 0, 1, 2, 3, 6, 7, 4, 5 };
    for (unsigned i = 0; i < count; i++) {
        if (ops[i].reg != 0xFF) continue;
        bool assigned = false;
        for (unsigned k = 0; k < 8; k++) {
            uint8_t r = order[k];
            if (used[r]) continue;
            ops[i].reg = r;
            used[r] = true;
            assigned = true;
            break;
        }
        if (!assigned) cf_die((int)cur_line(), "IA-32 inline assembly needs more registers than are available");
        ops[i].arg.kind = X86A_REG;
        ops[i].arg.reg = ops[i].reg;
        ops[i].arg.size = 0;
        ops[i].arg.cr = false;
    }

    flush_and_invalidate_flops();

    /* Stage inputs, including read-modify-write ("+") outputs whose incoming
     * value the template reads (rep movsl's "+D"/"+S"/"+c").  Every input is
     * first parked in its own frame temp: a stage into a fixed register must
     * not clobber a value another operand still needs from that register. */
    uint16_t staged[MAX_LOCALS < 64 ? MAX_LOCALS : X86_ASM_MAX_OPERANDS];
    if (count > sizeof(staged) / sizeof(staged[0]))
        cf_die((int)cur_line(), "too many inline assembly operands");
    for (unsigned i = 0; i < count; i++) {
        if (ops[i].output && !ops[i].also_input) continue;
        int32_t off = (int32_t)reserve_local_storage(make_type(TY_U32), 0);
        uint16_t addr = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
        LVal tmp = { LV_MEM, 0, addr, WIRE_NONE, 0, 0, make_type(TY_U32) };
        emit_mem_store(tmp, ops[i].wire);
        staged[i] = emit_mem_load(tmp);
    }
    /* Last operand first: a stage into a fixed register must not clobber a
     * wire whose home that fixed register already holds (e.g. rep movsl's
     * "+c" counter vs the "+D" destination). */
    for (unsigned k = count; k-- > 0;) {
        if (!ops[k].output || !ops[k].also_input) continue;
        emit_node(OP_X86_ASM_STAGE, 0, 0, staged[k], WIRE_NONE, WIRE_NONE, (int32_t)ops[k].reg);
    }
    for (unsigned i = 0; i < count; i++) {
        if (ops[i].output) continue;
        emit_node(OP_X86_ASM_STAGE, 0, 0, staged[i], WIRE_NONE, WIRE_NONE, (int32_t)ops[i].reg);
    }

    /* Encode and emit each statement. */
    for (CfStr rest = text; rest.len; ) {
        CfStr statement = asm_statement(&rest);
        if (!statement.len) continue;
        size_t len = 0;
        while (len < statement.len && !asm_space(statement.ptr[len])) len++;
        CfStr mnemonic = cf_str(statement.ptr, len);
        CfStr operand_text = cf_str(statement.ptr + len, statement.len - len);
        asm_skip_space(&operand_text);
        uint8_t size = x86_asm_size(mnemonic);

        /* Assembler directives that only steer layout (`reboot.c`'s
         * `.rept 64 / hlt / .endr` fault handler) are ignored: emitting the
         * body once keeps the semantics and the code stays a halt loop. */
        if (mnemonic.len && mnemonic.ptr[0] == '.' &&
            (cf_str_eq(mnemonic, CF_STR_LIT(".rept")) ||
             cf_str_eq(mnemonic, CF_STR_LIT(".endr")) ||
             cf_str_eq(mnemonic, CF_STR_LIT(".code32")) ||
             cf_str_eq(mnemonic, CF_STR_LIT(".align")) ||
             cf_str_eq(mnemonic, CF_STR_LIT(".p2align"))))
            continue;

        /* `rep` and `lock` prefixes: emit the prefix byte, then the rest. */
        if (cf_str_eq(mnemonic, CF_STR_LIT("rep")) || cf_str_eq(mnemonic, CF_STR_LIT("lock"))) {
            uint8_t prefix = cf_str_eq(mnemonic, CF_STR_LIT("rep")) ? 0xF3 : 0xF0;
            emit_node(OP_ASM_BYTES, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                      (int32_t)cf_store_literal(&prefix, 1));
            /* reparse the remainder as the next statement */
            statement = asm_trim(operand_text);
            len = 0;
            while (len < statement.len && !asm_space(statement.ptr[len])) len++;
            mnemonic = cf_str(statement.ptr, len);
            operand_text = cf_str(statement.ptr + len, statement.len - len);
            asm_skip_space(&operand_text);
            size = x86_asm_size(mnemonic);
        }

        X86AsmArg args[4];
        unsigned nargs = 0;
        while (operand_text.len) {
            if (nargs == 4) cf_die((int)cur_line(), "too many operands in one IA-32 assembly instruction");
            CfStr one = operand_text;
            const char *comma = memchr(one.ptr, ',', one.len);
            size_t take = comma ? (size_t)(comma - one.ptr) : one.len;
            one.len = take;
            one = asm_trim(one);
            if (!x86_asm_operand(&one, (const X86AsmOperand *)ops, count, size, &args[nargs]))
                cf_die((int)cur_line(), "unsupported IA-32 assembly operand '%.*s'",
                       CF_STR_FMT(one));
            nargs++;
            operand_text.ptr += take;
            operand_text.len -= take;
            if (operand_text.len) { operand_text.ptr++; operand_text.len--; }
        }

        X86AsmInsn insn;
        if (!cf_x86_asm_encode(mnemonic, args, nargs, &insn))
            cf_die((int)cur_line(), "unsupported IA-32 assembly instruction '%.*s'", CF_STR_FMT(statement));
        if (insn.len) {
            uint32_t off = cf_store_literal(insn.bytes, insn.len);
            emit_node(OP_ASM_BYTES, 0, insn.len, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
        }
    }

    /* Store outputs back to their frame homes, then reload everything. */
    for (unsigned i = 0; i < count; i++) {
        if (!ops[i].output) continue;
        int32_t off = (int32_t)reserve_local_storage(make_type(TY_U32), 0);
        emit_node(OP_X86_ASM_STORE, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
        g_cf.nodes[g_cf.node_count - 1].aux = ops[i].reg;
        uint16_t addr = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
        LVal tmp = { LV_MEM, 0, addr, WIRE_NONE, 0, 0, ops[i].type };
        uint16_t value = emit_mem_load(tmp);
        if (ops[i].target.kind == LV_FLOP) write_flop((uint16_t)ops[i].target.slot, value);
        else emit_mem_store(ops[i].target, value);
    }
    if (is_volatile || memory_clobber) asm_emit_barrier(WIRE_NONE);
    flush_and_invalidate_flops();
}

static void synth_inline_asm(void) {
    if (g_cf.cli_flags & CLI_VERILOG) cf_die((int)cur_line(), "inline assembly requires a software target");
    cf_token_pos++;
    bool is_volatile = peek_kind() == TOK_KW_VOLATILE ||
        tok_is_ident_eq(cur_tok(), CF_STR_LIT("__volatile__")) ||
        tok_is_ident_eq(cur_tok(), CF_STR_LIT("__volatile"));
    if (is_volatile) cf_token_pos++;
    expect_tok(TOK_LPAREN, "'(' before inline assembly");
    CfStr text = asm_string();
    bool has_registers = false;
    if (g_cf.target_arch == ARCH_ARM64) {
        CfStr remaining = text;
        for (CfStr instruction = asm_statement(&remaining); instruction.len;
             instruction = asm_statement(&remaining)) {
            if (cf_arm64_asm_op(asm_mnemonic(&instruction))) {
                has_registers = true;
                break;
            }
        }
    }
    if (has_registers)
        synth_arm64_asm_registers(text, is_volatile);
    else if (g_cf.target_arch == ARCH_X86)
        synth_x86_asm(text, is_volatile);
    else
        synth_fixed_asm(text);
    expect_tok(TOK_SEMI, "';' after inline assembly");
}
