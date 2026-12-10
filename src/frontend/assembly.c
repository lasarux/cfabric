#include "assembly.h"
#include "frontend.h"
#include "cfabric_ir.h"

#include <ctype.h>
#include <stdlib.h>

static bool asm_uint16(CfStr text, unsigned *value) {
    asm_skip_space(&text);
    asm_take(&text, CF_STR_LIT("#"));
    asm_skip_space(&text);
    if (!asm_digit(text)) return false;
    char *end;
    unsigned long number = strtoul(text.ptr, &end, 0);
    if (end != text.ptr + text.len || number > UINT16_MAX) return false;
    *value = (unsigned)number;
    return true;
}

const Arm64AsmOp *cf_arm64_asm_op(CfStr mnemonic) {
    static const Arm64AsmOp ops[] = {
        { CF_STR_INIT("mov"), 0xAA0003E0u, true },
        { CF_STR_INIT("mvn"), 0xAA2003E0u, true },
        { CF_STR_INIT("neg"), 0xCB0003E0u, true },
        { CF_STR_INIT("add"), 0x8B000000u, false },
        { CF_STR_INIT("sub"), 0xCB000000u, false },
        { CF_STR_INIT("mul"), 0x9B007C00u, false },
        { CF_STR_INIT("smulh"), 0x9B407C00u, false },
        { CF_STR_INIT("umulh"), 0x9BC07C00u, false },
        { CF_STR_INIT("and"), 0x8A000000u, false },
        { CF_STR_INIT("orr"), 0xAA000000u, false },
        { CF_STR_INIT("eor"), 0xCA000000u, false },
        { CF_STR_INIT("lsl"), 0x9AC02000u, false },
        { CF_STR_INIT("lsr"), 0x9AC02400u, false },
        { CF_STR_INIT("asr"), 0x9AC02800u, false },
        { CF_STR_INIT("udiv"), 0x9AC00800u, false },
        { CF_STR_INIT("sdiv"), 0x9AC00C00u, false },
    };
    for (size_t i = 0; i < sizeof(ops) / sizeof(*ops); i++)
        if (cf_str_eq(mnemonic, ops[i].mnemonic)) return &ops[i];
    return NULL;
}

AsmInsn cf_asm_fixed(int arch, CfStr mnemonic, CfStr operands) {
    if (arch == ARCH_ARM64 && cf_str_eq(mnemonic, CF_STR_LIT("brk"))) {
        unsigned value;
        if (asm_uint16(operands, &value)) return (AsmInsn){0xD4200000u | (value << 5), 4};
        return (AsmInsn){0};
    }
    if (arch == ARCH_ARM64 &&
        (cf_str_eq(mnemonic, CF_STR_LIT("dmb")) || cf_str_eq(mnemonic, CF_STR_LIT("dsb")))) {
        static const CfStr domains[16] = {
            [1] = CF_STR_INIT("oshld"), [2] = CF_STR_INIT("oshst"), [3] = CF_STR_INIT("osh"),
            [5] = CF_STR_INIT("nshld"), [6] = CF_STR_INIT("nshst"), [7] = CF_STR_INIT("nsh"),
            [9] = CF_STR_INIT("ishld"), [10] = CF_STR_INIT("ishst"), [11] = CF_STR_INIT("ish"),
            [13] = CF_STR_INIT("ld"), [14] = CF_STR_INIT("st"), [15] = CF_STR_INIT("sy"),
        };
        for (unsigned i = 1; i < 16; i++) {
            if (operands.len && cf_str_eq(operands, domains[i])) {
                uint32_t code = cf_str_eq(mnemonic, CF_STR_LIT("dmb")) ? 0xD50330BFu : 0xD503309Fu;
                return (AsmInsn){code | (i << 8), 4};
            }
        }
        return (AsmInsn){0};
    }
    if (arch == ARCH_ARM64 && cf_str_eq(mnemonic, CF_STR_LIT("isb")) &&
        (!operands.len || cf_str_eq(operands, CF_STR_LIT("sy")))) {
        return (AsmInsn){0xD5033FDFu, 4};
    }
    if (operands.len) return (AsmInsn){0};
    static const struct {
        CfStr mnemonic;
        uint32_t bits;
        uint8_t arch, size;
    } ops[] = {
        { CF_STR_INIT("nop"), 0xD503201Fu, ARCH_ARM64, 4 },
        { CF_STR_INIT("yield"), 0xD503203Fu, ARCH_ARM64, 4 },
        { CF_STR_INIT("wfe"), 0xD503205Fu, ARCH_ARM64, 4 },
        { CF_STR_INIT("wfi"), 0xD503207Fu, ARCH_ARM64, 4 },
        { CF_STR_INIT("sev"), 0xD503209Fu, ARCH_ARM64, 4 },
        { CF_STR_INIT("sevl"), 0xD50320BFu, ARCH_ARM64, 4 },
        { CF_STR_INIT("int3"), 0xCCu, ARCH_X64, 1 },
        { CF_STR_INIT("nop"), 0x90u, ARCH_X64, 1 },
        { CF_STR_INIT("pause"), 0x90F3u, ARCH_X64, 2 },
        { CF_STR_INIT("lfence"), 0xE8AE0Fu, ARCH_X64, 3 },
        { CF_STR_INIT("mfence"), 0xF0AE0Fu, ARCH_X64, 3 },
        { CF_STR_INIT("sfence"), 0xF8AE0Fu, ARCH_X64, 3 },
        { CF_STR_INIT("nop"), 0x00000013u, ARCH_RV64, 4 },
        { CF_STR_INIT("fence"), 0x0FF0000Fu, ARCH_RV64, 4 },
        { CF_STR_INIT("ebreak"), 0x00100073u, ARCH_RV64, 4 },
    };
    for (size_t i = 0; i < sizeof(ops) / sizeof(*ops); i++) {
        if (ops[i].arch != arch || !cf_str_eq(mnemonic, ops[i].mnemonic)) continue;
        return (AsmInsn){ops[i].bits, ops[i].size};
    }
    return (AsmInsn){0};
}

static bool arm64_register(CfStr *text, char width, unsigned *reg) {
    asm_skip_space(text);
    if (!text->len || text->ptr[0] != width) return false;
    text->ptr++;
    text->len--;
    if (asm_take(text, CF_STR_LIT("zr"))) {
        *reg = 31;
        return true;
    }
    if (!asm_digit(*text)) return false;
    unsigned number = 0;
    do {
        number = 10 * number + (unsigned)(*text->ptr - '0');
        if (number > 30) return false;
        text->ptr++;
        text->len--;
    } while (asm_digit(*text));
    *reg = number;
    return true;
}

static bool asm_separator(CfStr *text) {
    asm_skip_space(text);
    return asm_take(text, CF_STR_LIT(","));
}

static AsmInsn arm64_register_insn(CfStr mnemonic, CfStr operands) {
    const Arm64AsmOp *op = cf_arm64_asm_op(mnemonic);
    if (!op) return (AsmInsn){0};
    unsigned dest, lhs, rhs = 0;
    char width = operands.len && *operands.ptr == 'w' ? 'w' : 'x';
    if (!arm64_register(&operands, width, &dest) || !asm_separator(&operands)) return (AsmInsn){0};
    if (cf_str_eq(mnemonic, CF_STR_LIT("mov"))) {
        unsigned immediate;
        if (asm_uint16(operands, &immediate)) {
            uint32_t bits = width == 'w' ? 0x52800000u : 0xD2800000u;
            return (AsmInsn){bits | (immediate << 5) | dest, 4};
        }
    }
    if (width != 'x' || !arm64_register(&operands, 'x', &lhs)) return (AsmInsn){0};
    if (!op->unary && (!asm_separator(&operands) || !arm64_register(&operands, 'x', &rhs)))
        return (AsmInsn){0};
    if (asm_trim(operands).len) return (AsmInsn){0};
    return (AsmInsn){cf_arm64_asm_regs(op->bits, op->unary, dest, lhs, rhs), 4};
}

static AsmInsn asm_file_insn(int arch, CfStr mnemonic, CfStr operands) {
    if (!operands.len && cf_str_eq(mnemonic, CF_STR_LIT("ret"))) {
        if (arch == ARCH_ARM64) return (AsmInsn){0xD65F03C0u, 4};
        if (arch == ARCH_X64) return (AsmInsn){0xC3u, 1};
        return (AsmInsn){0x00008067u, 4};
    }
    AsmInsn insn = cf_asm_fixed(arch, mnemonic, operands);
    if (!insn.size && arch == ARCH_ARM64) insn = arm64_register_insn(mnemonic, operands);
    return insn;
}

static IPCore *asm_symbol(CfStr name, int line) {
    if (!name.len || name.len >= CF_IDENT_SIZE || asm_digit(name))
        cf_die(line, "invalid assembly symbol '%.*s'", CF_STR_FMT(name));
    for (size_t i = 0; i < name.len; i++) {
        unsigned char c = (unsigned char)name.ptr[i];
        if (!isalnum(c) && c != '_' && c != '.' && c != '$')
            cf_die(line, "invalid assembly symbol '%.*s'", CF_STR_FMT(name));
    }
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        if (cf_str_eq(name, cf_str_cstr(g_cf.cores[i].name))) return &g_cf.cores[i];
    }
    if (g_cf.core_count == MAX_CORES) cf_die(line, "too many assembly symbols");
    IPCore *core = &g_cf.cores[g_cf.core_count++];
    cf_reset_core(core);
    cf_str_terminate(core->name, name);
    core->is_static = true;
    core->is_asm = true;
    return core;
}

static void asm_file_statement(CfStr text, uint32_t *offset, uint32_t capacity, int line) {
    const char *colon;
    while (text.len && (colon = memchr(text.ptr, ':', text.len))) {
        IPCore *core = asm_symbol(asm_trim(cf_str_between(text.ptr, colon)), line);
        if (core->is_defined) cf_die(line, "duplicate assembly label '%s'", core->name);
        core->is_defined = true;
        core->jit_offset = core->body_offset = *offset;
        size_t used = (size_t)(colon + 1 - text.ptr);
        text = asm_trim(cf_str(colon + 1, text.len - used));
    }
    if (!text.len) return;

    CfStr mnemonic = asm_mnemonic(&text);
    if (cf_str_eq(mnemonic, CF_STR_LIT(".text")) && !text.len) return;
    if (cf_str_eq(mnemonic, CF_STR_LIT(".global")) || cf_str_eq(mnemonic, CF_STR_LIT(".globl"))) {
        asm_symbol(text, line)->is_static = false;
        return;
    }
    AsmInsn insn = asm_file_insn(g_cf.target_arch, mnemonic, text);
    if (!insn.size) cf_die(line, "unsupported assembly instruction or directive '%.*s'", CF_STR_FMT(mnemonic));
    if (*offset > capacity || insn.size > capacity - *offset) cf_die(line, "assembly code buffer overflow");
    for (unsigned i = 0; i < insn.size; i++)
        g_cf.jit_buf[(*offset)++] = (uint8_t)(insn.bits >> (8 * i));
}

void cf_assemble(const char *source, const char *path) {
    int arch = g_cf.target_arch;
    if (arch != ARCH_ARM64 && arch != ARCH_X64 && arch != ARCH_RV64)
        cf_die(0, "assembly requires an ARM64, x86-64 or RV64 target");
    if (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL))
        cf_die(0, "standalone assembly is unsupported with --verilog or --bare-metal");
    const char *suffix = path ? strrchr(path, '.') : NULL;
    if (suffix && !strcmp(suffix, ".S")) cf_die(0, "assembly preprocessing is unsupported; use a .s file");
    int64_t start = cf_now_ns();
    cf_reset_ir();
    g_cf.str_used = 0;
    g_cf.parse_ns = g_cf.ir_gen_ns = g_cf.opt_ns = 0;
    g_cf.stat_nodes_live = g_cf.stat_dsp_fusions = 0;
    g_cf.diagnostic_file = path;

    bool link = cf_link_active();
    uint32_t offset = link ? g_cf.jit_base_off : 0;
    uint32_t capacity = cf_jit_capacity();
    cf_fabric_write_enable();
    for (int line = 1; *source; line++) {
        const char *end = strchr(source, '\n');
        if (!end) end = source + strlen(source);
        CfStr text = asm_trim(cf_str_between(source, end));
        source = end + (*end == '\n');
        if (asm_take(&text, CF_STR_LIT("#"))) continue;
        const char *comment = memchr(text.ptr, '/', text.len);
        if (comment && comment + 1 < text.ptr + text.len && comment[1] == '/')
            text.len = (size_t)(comment - text.ptr);
        if (arch != ARCH_ARM64 && (comment = memchr(text.ptr, '#', text.len)))
            text.len = (size_t)(comment - text.ptr);
        while (text.len) {
            const char *sep = memchr(text.ptr, ';', text.len);
            size_t len = sep ? (size_t)(sep - text.ptr) : text.len;
            asm_file_statement(asm_trim(cf_str(text.ptr, len)), &offset, capacity, line);
            size_t used = len + (sep != NULL);
            text.ptr += used;
            text.len -= used;
        }
    }
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (!core->is_defined) cf_die(0, "assembly symbol '%s' has no definition", core->name);
        if (core->jit_offset < offset && !strcmp(core->name, "main")) g_cf.main_core_id = (int32_t)i;
    }
    g_cf.jit_len = offset;
    if (!link) {
        cf_fabric_exec_enable();
        if (arch == HOST_ARCH) cf_fabric_flush_icache(g_cf.jit_buf, offset);
    }
    g_cf.diagnostic_file = NULL;
    g_cf.compile_ns = g_cf.codegen_ns = cf_now_ns() - start;
}

/* ============================================================================
 * IA-32 (AT&T syntax) instruction encoder
 *
 * Covers the inline-assembly shapes the bare-metal corpus uses: port I/O,
 * control/status register moves, descriptor-table loads, MSR access, string
 * moves, interrupt and simple register/immediate ALU forms.  Operands are
 * already resolved by the frontend (constraints mapped to physical registers),
 * so this only has to pick the encoding.
 * ============================================================================ */
static void x86_emit(X86AsmInsn *out, uint8_t b) {
    if (out->len >= X86_ASM_MAX_BYTES) cf_die(0, "IA-32 inline assembly instruction is too long");
    out->bytes[out->len++] = b;
}
static void x86_emit32(X86AsmInsn *out, uint32_t v) {
    for (int i = 0; i < 4; i++) x86_emit(out, (uint8_t)(v >> (8 * i)));
}
static void x86_emit_modrm(X86AsmInsn *out, uint8_t reg, uint8_t rm) {
    x86_emit(out, (uint8_t)(0xC0u | ((reg & 7u) << 3) | (rm & 7u)));
}
/* [reg] with no displacement (mod=00, rm=reg, except ebp/esp need a byte). */
static void x86_emit_mem(X86AsmInsn *out, uint8_t reg, const X86AsmArg *m) {
    if (m->kind != X86A_MEM) cf_die(0, "IA-32 inline assembly expected a memory operand");
    if (m->reg == 4) { /* esp base needs a SIB byte */
        x86_emit(out, (uint8_t)(((reg & 7u) << 3) | 4u));
        x86_emit(out, 0x24); /* base=esp, no index */
        return;
    }
    if (m->reg == 5) { /* ebp base cannot use mod=00 */
        x86_emit(out, (uint8_t)(0x40u | ((reg & 7u) << 3) | 5u));
        x86_emit(out, 0);
        return;
    }
    x86_emit(out, (uint8_t)(((reg & 7u) << 3) | (m->reg & 7u)));
}

static bool x86_asm_is(CfStr m, const char *name) {
    size_t n = strlen(name);
    return m.len == n && !memcmp(m.ptr, name, n);
}


bool cf_x86_asm_encode(CfStr mnemonic, const X86AsmArg *args, unsigned nargs, X86AsmInsn *out) {
    out->len = 0;
    CfStr m = mnemonic;
    /* Optional size suffix. */
    uint8_t size = 0;
    if (m.len > 1) {
        char last = m.ptr[m.len - 1];
        if (last == 'b') { size = 1; m.len--; }
        else if (last == 'w') { size = 2; m.len--; }
        else if (last == 'l') { size = 0; m.len--; }
        else if (m.len > 2 && last == 'l' && m.ptr[m.len - 2] == 's') { size = 0; m.len -= 2; } /* movsl */
        else if (m.len > 2 && last == 'd' && m.ptr[m.len - 2] == 's') { size = 0; m.len -= 2; } /* movsd */
    }
    const X86AsmArg *a0 = nargs > 0 ? &args[0] : NULL;
    const X86AsmArg *a1 = nargs > 1 ? &args[1] : NULL;

    /* --- No-operand instructions --- */
    if (x86_asm_is(m, "nop"))  { x86_emit(out, 0x90); return true; }
    if (x86_asm_is(m, "cld"))  { x86_emit(out, 0xFC); return true; }
    if (x86_asm_is(m, "std"))  { x86_emit(out, 0xFD); return true; }
    if (x86_asm_is(m, "cli"))  { x86_emit(out, 0xFA); return true; }
    if (x86_asm_is(m, "sti"))  { x86_emit(out, 0xFB); return true; }
    if (x86_asm_is(m, "hlt"))  { x86_emit(out, 0xF4); return true; }
    if (x86_asm_is(m, "pause")){ x86_emit(out, 0xF3); x86_emit(out, 0x90); return true; }
    if (x86_asm_is(m, "cpuid")){ x86_emit(out, 0x0F); x86_emit(out, 0xA2); return true; }
    if (x86_asm_is(m, "rdtsc")){ x86_emit(out, 0x0F); x86_emit(out, 0x31); return true; }
    if (x86_asm_is(m, "rdmsr")){ x86_emit(out, 0x0F); x86_emit(out, 0x32); return true; }
    if (x86_asm_is(m, "wrmsr")){ x86_emit(out, 0x0F); x86_emit(out, 0x30); return true; }
    if (x86_asm_is(m, "wbinvd")){ x86_emit(out, 0x0F); x86_emit(out, 0x09); return true; }
    if (x86_asm_is(m, "pushf")){ x86_emit(out, 0x9C); return true; }
    if (x86_asm_is(m, "popf")) { x86_emit(out, 0x9D); return true; }
    if (x86_asm_is(m, "leave")){ x86_emit(out, 0xC9); return true; }
    if (x86_asm_is(m, "iret")) { x86_emit(out, 0xCF); return true; }

    /* --- String operations (rep prefix is part of the mnemonic's operand text) --- */
    if (x86_asm_is(m, "rep")) {
        /* handled by the caller as a prefix; not reachable here */
        return false;
    }
    if (x86_asm_is(m, "movs"))  { if (size == 2) x86_emit(out, 0x66); x86_emit(out, size == 1 ? 0xA4 : 0xA5); return true; }
    if (x86_asm_is(m, "stos"))  { if (size == 2) x86_emit(out, 0x66); x86_emit(out, size == 1 ? 0xAA : 0xAB); return true; }
    if (x86_asm_is(m, "lods"))  { if (size == 2) x86_emit(out, 0x66); x86_emit(out, size == 1 ? 0xAC : 0xAD); return true; }
    if (x86_asm_is(m, "ins"))   { if (size == 2) x86_emit(out, 0x66); x86_emit(out, size == 1 ? 0x6C : 0x6D); return true; }
    if (x86_asm_is(m, "outs"))  { if (size == 2) x86_emit(out, 0x66); x86_emit(out, size == 1 ? 0x6E : 0x6F); return true; }

    /* --- Port I/O --- */
    if (x86_asm_is(m, "in") || x86_asm_is(m, "out")) {
        bool in = x86_asm_is(m, "in");
        const X86AsmArg *port = in ? a0 : a1;
        if (!port) return false;
        if (size == 2) x86_emit(out, 0x66);
        if (port->kind == X86A_IMM) {
            x86_emit(out, (uint8_t)(in ? 0xE4 : 0xE6));
            x86_emit(out, (uint8_t)port->imm);
        } else {
            x86_emit(out, (uint8_t)(in ? 0xEC : 0xEE));
        }
        return true;
    }

    /* --- Interrupt --- */
    if (x86_asm_is(m, "int")) {
        if (!a0 || a0->kind != X86A_IMM) return false;
        x86_emit(out, 0xCD); x86_emit(out, (uint8_t)a0->imm);
        return true;
    }
    if (x86_asm_is(m, "int3")) { x86_emit(out, 0xCC); return true; }

    /* --- push / pop --- */
    if (x86_asm_is(m, "push") || x86_asm_is(m, "pop")) {
        bool push = x86_asm_is(m, "push");
        if (!a0 || a0->kind != X86A_REG) return false;
        if (a0->cr) return false;
        if (size == 2) x86_emit(out, 0x66);
        x86_emit(out, (uint8_t)((push ? 0x50 : 0x58) + (a0->reg & 7)));
        return true;
    }

    /* --- imul r, r --- */
    if (x86_asm_is(m, "imul")) {
        if (!a0 || !a1 || a0->kind != X86A_REG || a1->kind != X86A_REG) return false;
        x86_emit(out, 0x0F); x86_emit(out, 0xAF);
        x86_emit_modrm(out, a0->reg, a1->reg);
        return true;
    }

    /* --- mov --- */
    if (x86_asm_is(m, "mov")) {
        if (!a0 || !a1) return false;
        /* mov %crN, %r  /  mov %r, %crN */
        if (a1->kind == X86A_REG && (a1->cr || a0->cr)) {
            const X86AsmArg *cr = a0->cr ? a0 : a1;
            const X86AsmArg *gp = a0->cr ? a1 : a0;
            if (gp->kind != X86A_REG) return false;
            x86_emit(out, 0x0F);
            /* 0F 20 /r = MOV r32, CRn (read), 0F 22 /r = MOV CRn, r32
             * (write): the direction follows which side holds the CR
             * operand.  These were swapped, so `mov %%cr0, %0` wrote a
             * garbage value into CR0 and `mov %0, %%cr3` read CR3 --
             * paging_init then left CR0.PG clear and the first `invlpg`
             * raised #UD. */
            x86_emit(out, (uint8_t)(a0->cr ? 0x20u : 0x22u)); /* from cr / to cr */
            x86_emit_modrm(out, cr->crno, gp->reg);
            return true;
        }
        if (a0->kind == X86A_IMM && a1->kind == X86A_REG) {
            if (a1->reg == 0 && size == 0) { x86_emit(out, 0xB8); x86_emit32(out, (uint32_t)a0->imm); return true; }
            if (size == 2) x86_emit(out, 0x66);
            x86_emit(out, (uint8_t)((size == 1 ? 0xB0 : 0xB8) + (a1->reg & 7)));
            if (size == 1) x86_emit(out, (uint8_t)a0->imm);
            else if (size == 2) { x86_emit(out, (uint8_t)a0->imm); x86_emit(out, (uint8_t)(a0->imm >> 8)); }
            else x86_emit32(out, (uint32_t)a0->imm);
            return true;
        }
        if (a0->kind == X86A_REG && a1->kind == X86A_REG) {
            if (size == 2) x86_emit(out, 0x66);
            x86_emit(out, (uint8_t)(size == 1 ? 0x88 : 0x89));
            x86_emit_modrm(out, a0->reg, a1->reg);
            return true;
        }
        if (a0->kind == X86A_MEM && a1->kind == X86A_REG) {
            if (size == 2) x86_emit(out, 0x66);
            x86_emit(out, (uint8_t)(size == 1 ? 0x8A : 0x8B));
            x86_emit_mem(out, a1->reg, a0);
            return true;
        }
        if (a0->kind == X86A_REG && a1->kind == X86A_MEM) {
            if (size == 2) x86_emit(out, 0x66);
            x86_emit(out, (uint8_t)(size == 1 ? 0x88 : 0x89));
            x86_emit_mem(out, a0->reg, a1);
            return true;
        }
        if (a0->kind == X86A_IMM && a1->kind == X86A_MEM) {
            if (size == 2) x86_emit(out, 0x66);
            x86_emit(out, (uint8_t)(size == 1 ? 0xC6 : 0xC7));
            x86_emit_mem(out, 0, a1);
            if (size == 1) x86_emit(out, (uint8_t)a0->imm);
            else x86_emit32(out, (uint32_t)a0->imm);
            return true;
        }
        return false;
    }

    /* --- ALU: add/or/adc/sbb/and/sub/xor/cmp --- */
    {
        static const struct { const char *name; uint8_t base; } alu[] = {
            {"add", 0}, {"or", 1}, {"adc", 2}, {"sbb", 3},
            {"and", 4}, {"sub", 5}, {"xor", 6}, {"cmp", 7},
        };
        for (unsigned i = 0; i < sizeof(alu) / sizeof(alu[0]); i++) {
            if (!x86_asm_is(m, alu[i].name)) continue;
            if (!a0 || !a1) return false;
            uint8_t sub = alu[i].base;
            if (a0->kind == X86A_REG && a1->kind == X86A_REG) {
                if (size == 2) x86_emit(out, 0x66);
                x86_emit(out, (uint8_t)((size == 1 ? 0x00 : 0x01) | (sub << 3)));
                x86_emit_modrm(out, a0->reg, a1->reg);
                return true;
            }
            if (a0->kind == X86A_IMM && a1->kind == X86A_REG &&
                (sub == 4 || sub == 6)) { /* and/xor with immediate use 81/83 */
                if (size == 2) x86_emit(out, 0x66);
                if (a0->imm >= -128 && a0->imm <= 127) {
                    x86_emit(out, 0x83); x86_emit_modrm(out, sub, a1->reg); x86_emit(out, (uint8_t)a0->imm);
                } else {
                    x86_emit(out, 0x81); x86_emit_modrm(out, sub, a1->reg); x86_emit32(out, (uint32_t)a0->imm);
                }
                return true;
            }
            if (a0->kind == X86A_IMM && a1->kind == X86A_REG) {
                if (size == 2) x86_emit(out, 0x66);
                if (a0->imm >= -128 && a0->imm <= 127) {
                    x86_emit(out, 0x83); x86_emit_modrm(out, sub, a1->reg); x86_emit(out, (uint8_t)a0->imm);
                } else {
                    x86_emit(out, 0x81); x86_emit_modrm(out, sub, a1->reg); x86_emit32(out, (uint32_t)a0->imm);
                }
                return true;
            }
            return false;
        }
    }

    /* --- invlpg (m) --- */
    if (x86_asm_is(m, "invlpg")) {
        if (!a0) return false;
        x86_emit(out, 0x0F); x86_emit(out, 0x01);
        if (a0->kind == X86A_MEM) { x86_emit_mem(out, 7, a0); return true; }
        if (a0->kind == X86A_REG) { x86_emit_modrm(out, 7, a0->reg); return true; }
        return false;
    }

    /* --- lgdt / lidt / sgdt / sidt (m) --- */
    {
        static const struct { const char *name; uint8_t sub; } dt[] = {
            {"sgdt", 0}, {"sidt", 1}, {"lgdt", 2}, {"lidt", 3},
        };
        for (unsigned i = 0; i < sizeof(dt) / sizeof(dt[0]); i++) {
            if (!x86_asm_is(m, dt[i].name)) continue;
            if (!a0) return false;
            x86_emit(out, 0x0F); x86_emit(out, 0x01);
            if (a0->kind == X86A_MEM) x86_emit_mem(out, dt[i].sub, a0);
            else if (a0->kind == X86A_REG) x86_emit_modrm(out, dt[i].sub, a0->reg);
            else return false;
            return true;
        }
    }

    /* --- ltr / str (r/m16) --- */
    if (x86_asm_is(m, "ltr") || x86_asm_is(m, "str")) {
        if (!a0 || a0->kind != X86A_REG) return false;
        x86_emit(out, 0x0F); x86_emit(out, 0x00);
        x86_emit_modrm(out, x86_asm_is(m, "ltr") ? 3 : 1, a0->reg);
        return true;
    }

    /* --- lldt / sldt (r/m16) --- */
    if (x86_asm_is(m, "lldt") || x86_asm_is(m, "sldt")) {
        if (!a0 || a0->kind != X86A_REG) return false;
        x86_emit(out, 0x0F); x86_emit(out, 0x00);
        x86_emit_modrm(out, x86_asm_is(m, "lldt") ? 2 : 0, a0->reg);
        return true;
    }

    return false;
}
