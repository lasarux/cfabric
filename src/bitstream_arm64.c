/* ============================================================================
 * CFabric — Direct ARM64 (AArch64) Machine-Code Bitstream Generator
 * Emits raw 32-bit AArch64 words straight into g_cf.jit_buf:
 *   - Native d8..d31 / s8..s31 FP instructions (zero GPR fmov round-trips!)
 *   - Full exact-width loads/stores (i8/u8/i16/u16/i32/u32/i64/f32/f64)
 *   - Hardware DSP slices (madd/msub/fmadd/fmsub/add lsl), csel/fcsel MUX
 *   - Darwin ARM64 stack-varargs & Linux AAPCS64 register-varargs FFI
 *   - Bare-metal EL1 kernel mode (--bare-metal --arch=arm64)
 * ============================================================================ */
#include "cfabric_ir.h"

#include <stdlib.h>
#include <string.h>

enum ArmFixKind {
    AFIX_LBL_B26 = 0,
    AFIX_LBL_COND19,
    AFIX_CORE_BL26,
    AFIX_CORE_TAIL26,
    AFIX_CORE_MOV64,
    AFIX_FP_POOL19
};

typedef struct {
    uint32_t patch_off;
    uint32_t kind;
    uint32_t target_id;
} ArmFixup;

#define ARM_FP_POOL_MAX 2048
static uint32_t s_off;
/* Bytes available from g_cf.jit_buf.  Defaults to the whole slab for paths
 * that emit without going through cf_bitstream_emit_arm64(); the emit entry
 * point refreshes it so library mode (where jit_buf is an advanced cursor)
 * cannot write past the end of the mmap. */
static uint32_t s_end = JIT_BUF_SIZE;
static ArmFixup s_fixups[MAX_FIXUPS];
static uint32_t s_fix_cnt;
static uint32_t s_lbl_off[MAX_LABELS];
static uint64_t s_fp_pool[ARM_FP_POOL_MAX];
static uint32_t s_fp_pool_cnt;

enum ArmRelocKind {
    RELOC_DATA, RELOC_STRING, RELOC_CORE, RELOC_EXTERN, RELOC_ERRNO,
    RELOC_GLOBAL, RELOC_PUBLIC_CORE, RELOC_CALL
};

typedef struct {
    uint32_t offset;
    uint32_t target;
    uint8_t reg;
    uint8_t kind;
} ArmReloc;

/* At most one relocatable address per IR node, recorded in code order. */
static ArmReloc s_relocs[MAX_NODES];
static uint32_t s_reloc_count;

static uint32_t arm64_add_fp_pool(uint64_t val) {
    for (uint32_t i = 0; i < s_fp_pool_cnt; i++) {
        if (s_fp_pool[i] == val) return i;
    }
    uint32_t idx = s_fp_pool_cnt++;
    s_fp_pool[idx] = val;
    return idx;
}

static bool arm64_try_fmov_imm8(uint64_t val, bool is_f32, uint32_t *out_imm8) {
    if (is_f32) {
        uint32_t v = (uint32_t)val;
        uint32_t sign = (v >> 31) & 1u;
        uint32_t exp  = (v >> 23) & 0xFFu;
        uint32_t frac = v & 0x7FFFFFu;
        if ((frac & 0x7FFFFu) != 0 || exp < 124u || exp > 131u) return false;
        uint32_t b    = (exp < 128u) ? 1u : 0u;
        uint32_t cd   = exp & 3u;
        uint32_t efgh = (v >> 19) & 0xFu;
        *out_imm8 = (sign << 7) | (b << 6) | (cd << 4) | efgh;
        return true;
    } else {
        uint32_t sign = (uint32_t)((val >> 63) & 1ULL);
        uint32_t exp  = (uint32_t)((val >> 52) & 0x7FFULL);
        uint64_t frac = val & ((1ULL << 52) - 1ULL);
        if ((frac & ((1ULL << 48) - 1ULL)) != 0 || exp < 1020u || exp > 1027u) return false;
        uint32_t b    = (exp < 1024u) ? 1u : 0u;
        uint32_t cd   = exp & 3u;
        uint32_t efgh = (uint32_t)((val >> 48) & 0xFULL);
        *out_imm8 = (sign << 7) | (b << 6) | (cd << 4) | efgh;
        return true;
    }
}

/* Per-core stack frame offsets */
static uint32_t s_gpr_save_base;
static uint32_t s_fp_save_base;
static uint32_t s_extra_int_base;
static uint32_t s_extra_fp_base;
static uint32_t s_spill_base;
static uint32_t s_local_mem_base;
static uint32_t s_frame_size;
static int      s_gpr_pairs;
static int      s_fp_pairs;
static uint32_t s_epi_lbl;

/* ARM64 pinned Flip-Flop register mapping (matches pnr.c) */
static const uint8_t ARM_INT_PIN[10] = { 19,20,21,22,23,24,25,26,27,28 };
static const uint8_t ARM_FP_PIN[8]   = { 8,9,10,11,12,13,14,15 };

static inline void emit32(uint32_t insn) {
    if (s_off + 4 > s_end) cf_die(0, "ARM64 JIT buffer overflow");
    memcpy(g_cf.jit_buf + s_off, &insn, 4);
    s_off += 4;
}

static void add_fixup(uint32_t kind, uint32_t target_id) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "ARM64 fixup table overflow");
    s_fixups[s_fix_cnt].patch_off = s_off;
    s_fixups[s_fix_cnt].kind      = kind;
    s_fixups[s_fix_cnt].target_id = target_id;
    s_fix_cnt++;
}

static uint32_t arm64_int_cc(uint8_t cc) {
    switch (cc) {
    case CC_EQ: return 0x0;
    case CC_NE: return 0x1;
    case CC_LT: return 0xB;
    case CC_LE: return 0xD;
    case CC_GT: return 0xC;
    case CC_GE: return 0xA;
    case CC_LO: return 0x3;
    case CC_LS: return 0x9;
    case CC_HI: return 0x8;
    case CC_HS: return 0x2;
    default:    return 0x1;
    }
}

static uint32_t arm64_fp_cc(uint8_t cc) {
    switch (cc) {
    case CC_EQ: return 0x0; /* EQ */
    case CC_NE: return 0x1; /* NE */
    case CC_LT: return 0x4; /* MI */
    case CC_LE: return 0x9; /* LS */
    case CC_GT: return 0xC; /* GT */
    case CC_GE: return 0xA; /* GE */
    default:    return 0x1;
    }
}

/* --- Core Instruction Emitters --- */
static void a_mov_reg(uint32_t rd, uint32_t rm) {
    if (rd == rm) return;
    emit32(0xAA0003E0u | (rm << 16) | rd);
}

static void a_fmov_reg(uint32_t dd, uint32_t dn, bool is_f32) {
    if (dd == dn) return;
    uint32_t ft = is_f32 ? 0u : 1u;
    emit32(0x1E204000u | (ft << 22) | (dn << 5) | dd);
}

static void a_vmov_reg(uint32_t vd, uint32_t vn) {
    if (vd == vn) return;
    emit32(0x4EA01C00u | (vn << 16) | (vn << 5) | vd); /* orr vd.16b, vn.16b, vn.16b */
}

static void a_mov_imm64(uint32_t rd, uint64_t val) {
    int64_t sv = (int64_t)val;
    if (sv < 0 && (~val >> 16) == 0) {
        emit32(0x92800000u | (((uint32_t)(~val) & 0xFFFFu) << 5) | rd); /* MOVN */
        return;
    }
    emit32(0xD2800000u | (((uint32_t)val & 0xFFFFu) << 5) | rd); /* MOVZ */
    for (uint32_t hw = 1; hw < 4; hw++) {
        uint32_t chunk = (uint32_t)((val >> (hw * 16)) & 0xFFFFu);
        if (chunk != 0) {
            emit32(0xF2800000u | (hw << 21) | (chunk << 5) | rd); /* MOVK */
        }
    }
}

/* Always four instructions, unlike a_mov_imm64() which drops zero chunks.
 * Link relocations patch all four immediates in place. */
static void a_mov64_placeholder(uint32_t rd) {
    emit32(0xD2800000u | rd);   /* movz rd, #0, lsl 0  */
    emit32(0xF2A00000u | rd);   /* movk rd, #0, lsl 16 */
    emit32(0xF2C00000u | rd);   /* movk rd, #0, lsl 32 */
    emit32(0xF2E00000u | rd);   /* movk rd, #0, lsl 48 */
}

static void a_reloc(uint32_t rd, enum ArmRelocKind kind, uint32_t target) {
    if (kind == RELOC_EXTERN && g_cf.externs[target].is_var &&
        strcmp(g_cf.externs[target].name, "errno") == 0) kind = RELOC_ERRNO;
    s_relocs[s_reloc_count++] = (ArmReloc){s_off, target, (uint8_t)rd, (uint8_t)kind};

    /* Reserve the same instruction widths as the linker expressions below.
     * Internal branch and literal-pool displacements stay valid as written. */
    if (kind == RELOC_CALL) {
        emit32(0x94000000u); /* bl */
        return;
    }
    emit32(0x90000000u | rd);       /* adrp */
    emit32(0x91000000u | (rd << 5) | rd); /* replaced by add or ldr */
    if (kind == RELOC_ERRNO) {
        emit32(0xD53BD051u);       /* mrs x17, tpidr_el0 */
        emit32(0x8B110000u | (rd << 5) | rd); /* add rd, rd, x17 */
    }
}

static uint32_t global_id_at_offset(uint32_t offset) {
    uint32_t lo = 0, hi = g_cf.global_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (g_cf.globals[mid].data_off <= offset) lo = mid + 1;
        else hi = mid;
    }
    if (!lo || g_cf.globals[lo - 1].data_off != offset)
        cf_die(0, "ARM64 object: no global at offset %u", offset);
    return lo - 1;
}

/* Add/subtract an arbitrary immediate.
 *
 * ADD/SUB (immediate) encodes 31 as SP; ADD/SUB (shifted register) encodes 31 as
 * XZR.  So the register fallback must not be used when either operand is SP --
 * that is how a stack frame larger than 4095 bytes used to compile to
 * `neg xzr, x16` / `add xzr, xzr, x16`, leaving SP untouched: the function then
 * ran with no frame and wrote its locals over the caller's stack.  Anything
 * expressible in one or two immediate-form instructions is decomposed instead,
 * which covers every frame size up to 16 MB. */
static void a_add_imm(uint32_t rd, uint32_t rn, uint32_t imm) {
    if (imm == 0 && rd == rn) return;
    if (imm <= 4095) {
        emit32(0x91000000u | (imm << 10) | (rn << 5) | rd);
    } else if ((imm & 0xFFFu) == 0 && (imm >> 12) <= 4095) {
        emit32(0x91400000u | ((imm >> 12) << 10) | (rn << 5) | rd);
    } else if (rd == 31 || rn == 31) {
        uint32_t hi = imm >> 12, lo = imm & 0xFFFu;
        if (hi > 4095) hi = 4095;               /* >16 MB: best effort */
        if (hi) emit32(0x91400000u | (hi << 10) | (rn << 5) | rd);
        /* Accumulate into rd: rn may be SP, and a second use of it would drop
         * the high half. */
        if (lo) emit32(0x91000000u | (lo << 10) | (rd << 5) | rd);
    } else {
        a_mov_imm64(16, imm);
        emit32(0x8B000000u | (16u << 16) | (rn << 5) | rd);
    }
}

static void a_sub_imm(uint32_t rd, uint32_t rn, uint32_t imm) {
    if (imm == 0 && rd == rn) return;
    if (imm <= 4095) {
        emit32(0xD1000000u | (imm << 10) | (rn << 5) | rd);
    } else if ((imm & 0xFFFu) == 0 && (imm >> 12) <= 4095) {
        emit32(0xD1400000u | ((imm >> 12) << 10) | (rn << 5) | rd);
    } else if (rd == 31 || rn == 31) {
        uint32_t hi = imm >> 12, lo = imm & 0xFFFu;
        if (hi > 4095) hi = 4095;               /* >16 MB: best effort */
        if (hi) emit32(0xD1400000u | (hi << 10) | (rn << 5) | rd);
        /* Accumulate into rd; see a_add_imm. */
        if (lo) emit32(0xD1000000u | (lo << 10) | (rd << 5) | rd);
    } else {
        a_mov_imm64(16, imm);
        emit32(0xCB000000u | (16u << 16) | (rn << 5) | rd);
    }
}

/* Load/Store 64-bit integer or FP at [SP + byte_off] (handles arbitrary offsets) */
static void a_ldr_sp_x(uint32_t rd, uint32_t off) {
    if ((off & 7u) == 0 && (off >> 3) <= 4095) {
        emit32(0xF94003E0u | ((off >> 3) << 10) | rd);
    } else {
        a_add_imm(16, 31, off);
        emit32(0xF9400000u | (16u << 5) | rd);
    }
}

static void a_str_sp_x(uint32_t rs, uint32_t off) {
    if ((off & 7u) == 0 && (off >> 3) <= 4095) {
        emit32(0xF90003E0u | ((off >> 3) << 10) | rs);
    } else {
        a_add_imm(16, 31, off);
        emit32(0xF9000000u | (16u << 5) | rs);
    }
}

static void a_ldr_sp_d(uint32_t dd, uint32_t off) {
    if ((off & 7u) == 0 && (off >> 3) <= 4095) {
        emit32(0xFD4003E0u | ((off >> 3) << 10) | dd);
    } else {
        a_add_imm(16, 31, off);
        emit32(0xFD400000u | (16u << 5) | dd);
    }
}

static void a_str_sp_d(uint32_t ds, uint32_t off) {
    if ((off & 7u) == 0 && (off >> 3) <= 4095) {
        emit32(0xFD0003E0u | ((off >> 3) << 10) | ds);
    } else {
        a_add_imm(16, 31, off);
        emit32(0xFD000000u | (16u << 5) | ds);
    }
}

/* Load operand wire into GPR (returns register id; uses scratch if spilled) */
static uint32_t load_int_op(uint16_t w, uint32_t scratch) {
    Node *n = &g_cf.nodes[w];
    if (n->reg == REG_SPILLED) {
        a_ldr_sp_x(scratch, s_spill_base + (uint32_t)n->next * 8u);
        return scratch;
    }
    return n->reg;
}

/* Load operand wire into FP reg d0..d31 (returns d-reg number 0..31) */
static uint32_t load_fp_op(uint16_t w, uint32_t scratch_d) {
    Node *n = &g_cf.nodes[w];
    if (n->reg == REG_SPILLED) {
        a_ldr_sp_d(scratch_d, s_spill_base + (uint32_t)n->next * 8u);
        return scratch_d;
    }
    return REG_FP_NUM(n->reg);
}

static uint32_t dst_int_reg(const Node *n, uint32_t scratch) {
    return (n->reg == REG_SPILLED) ? scratch : n->reg;
}

static void store_int_dst(const Node *n, uint32_t r) {
    if (n->reg == REG_SPILLED) {
        a_str_sp_x(r, s_spill_base + (uint32_t)n->next * 8u);
    }
}

static uint32_t dst_fp_reg(const Node *n, uint32_t scratch_d) {
    return (n->reg == REG_SPILLED) ? scratch_d : REG_FP_NUM(n->reg);
}

static void store_fp_dst(const Node *n, uint32_t d) {
    if (n->reg == REG_SPILLED) {
        a_str_sp_d(d, s_spill_base + (uint32_t)n->next * 8u);
    }
}

static void a_vmem_op(bool is_store, uint32_t vreg, uint32_t base_reg, uint16_t idx_w, int32_t off) {
    uint32_t addr = base_reg;
    if (idx_w != WIRE_NONE) {
        uint32_t idx_r = load_int_op(idx_w, 17);
        emit32(0x8B000000u | (idx_r << 16) | (addr << 5) | 16u); /* add x16, addr, idx_r */
        addr = 16;
    }
    uint32_t opc = is_store ? 0x3D800000u : 0x3DC00000u; /* str/ldr qt, [xn, #uimm12*16] */
    if (off >= 0 && ((uint32_t)off & 15u) == 0 && ((uint32_t)off >> 4) <= 4095u) {
        emit32(opc | (((uint32_t)off >> 4) << 10) | (addr << 5) | vreg);
    } else {
        if (off > 0) a_add_imm(16, addr, (uint32_t)off);
        else if (off < 0) a_sub_imm(16, addr, (uint32_t)(-off));
        emit32(opc | ((off != 0 ? 16u : addr) << 5) | vreg);
    }
}

/* Emit typed memory load/store (base_reg, optional idx_reg, scale 0..3, byte offset) */
static void emit_arm_mem_op(bool is_store, uint8_t mk, uint32_t val_reg,
                            uint32_t base_reg, uint16_t idx_w, uint8_t scale, int32_t off) {
    uint32_t nat_shift = 3;
    switch (mk) {
    case MEM_I8: case MEM_U8:   nat_shift = 0; break;
    case MEM_I16: case MEM_U16: nat_shift = 1; break;
    case MEM_I32: case MEM_U32: case MEM_F32: nat_shift = 2; break;
    case MEM_I64: case MEM_F64: nat_shift = 3; break;
    }

    uint32_t addr = base_reg;
    if (idx_w != WIRE_NONE) {
        if (off != 0) {
            if (off > 0) a_add_imm(16, addr, (uint32_t)off);
            else         a_sub_imm(16, addr, (uint32_t)(-off));
            addr = 16;
        }
        uint32_t idx_r = load_int_op(idx_w, 17);
        if (scale != 0 && scale != nat_shift) {
            /* Unusual scale != natural element size: materialize base + (idx << scale) */
            emit32(0x8B000000u | (idx_r << 16) | ((uint32_t)scale << 10) | (addr << 5) | 16u);
            addr = 16;
            idx_w = WIRE_NONE;
            off = 0;
        } else {
            uint32_t sbit = (scale > 0 && scale == nat_shift) ? (1u << 12) : 0u;
            uint32_t opc = 0;
            if (!is_store) {
                switch (mk) {
                case MEM_I8:  opc = 0x38A06800u; break;
                case MEM_U8:  opc = 0x38606800u; break;
                case MEM_I16: opc = 0x78A06800u; break;
                case MEM_U16: opc = 0x78606800u; break;
                case MEM_I32: opc = 0xB8A06800u; break;
                case MEM_U32: opc = 0xB8606800u; break;
                case MEM_I64: opc = 0xF8606800u; break;
                case MEM_F32: opc = 0xBC606800u; break;
                case MEM_F64: opc = 0xFC606800u; break;
                }
            } else {
                switch (mk) {
                case MEM_I8: case MEM_U8:   opc = 0x38206800u; break;
                case MEM_I16: case MEM_U16: opc = 0x78206800u; break;
                case MEM_I32: case MEM_U32: opc = 0xB8206800u; break;
                case MEM_I64:               opc = 0xF8206800u; break;
                case MEM_F32:               opc = 0xBC206800u; break;
                case MEM_F64:               opc = 0xFC206800u; break;
                }
            }
            emit32(opc | sbit | (idx_r << 16) | (addr << 5) | val_reg);
            return;
        }
    }

    /* Base + constant offset */
    uint32_t mask = (1u << nat_shift) - 1u;
    uint32_t uimm12 = 0;
    if (off >= 0 && ((uint32_t)off & mask) == 0 && ((uint32_t)off >> nat_shift) <= 4095u) {
        uimm12 = (uint32_t)off >> nat_shift;
    } else if (off != 0) {
        if (off > 0) a_add_imm(16, addr, (uint32_t)off);
        else         a_sub_imm(16, addr, (uint32_t)(-off));
        addr = 16;
        uimm12 = 0;
    }

    uint32_t opc = 0;
    if (!is_store) {
        switch (mk) {
        case MEM_I8:  opc = 0x39800000u; break;
        case MEM_U8:  opc = 0x39400000u; break;
        case MEM_I16: opc = 0x79800000u; break;
        case MEM_U16: opc = 0x79400000u; break;
        case MEM_I32: opc = 0xB9800000u; break;
        case MEM_U32: opc = 0xB9400000u; break;
        case MEM_I64: opc = 0xF9400000u; break;
        case MEM_F32: opc = 0xBD400000u; break;
        case MEM_F64: opc = 0xFD400000u; break;
        }
    } else {
        switch (mk) {
        case MEM_I8: case MEM_U8:   opc = 0x39000000u; break;
        case MEM_I16: case MEM_U16: opc = 0x79000000u; break;
        case MEM_I32: case MEM_U32: opc = 0xB9000000u; break;
        case MEM_I64:               opc = 0xF9000000u; break;
        case MEM_F32:               opc = 0xBD000000u; break;
        case MEM_F64:               opc = 0xFD000000u; break;
        }
    }
    emit32(opc | (uimm12 << 10) | (addr << 5) | val_reg);
}

static void emit_one_core_arm64(IPCore *core) {
    core->jit_offset = s_off;

    int int_pins = (core->num_int_flops < 10) ? core->num_int_flops : 10;
    int fp_pins  = (core->num_fp_flops  < 8)  ? core->num_fp_flops  : 8;
    s_gpr_pairs  = (int_pins + 1) / 2;
    s_fp_pairs   = (fp_pins  + 1) / 2;

    uint32_t body_frame = (uint32_t)s_gpr_pairs * 16u + (uint32_t)s_fp_pairs * 16u +
                          (uint32_t)core->num_extra_flops * 8u + (uint32_t)core->num_spills * 8u;
    body_frame = (body_frame + 15u) & ~15u;
    body_frame = (body_frame + core->local_mem_bytes + 15u) & ~15u;

    /* Frameless leaf fast-path when no calls, no callee saves, no spills, no local stack memory */
    bool arm_frameless = (!core->has_calls && g_cf.stat_tail_calls == 0 && body_frame == 0);
    bool arm_merged    = (!arm_frameless && body_frame + 16u <= 496u);

    s_gpr_save_base  = arm_merged ? 16u : 0u;
    s_fp_save_base   = s_gpr_save_base + (uint32_t)s_gpr_pairs * 16u;
    s_extra_int_base = s_fp_save_base + (uint32_t)s_fp_pairs * 16u;
    s_extra_fp_base  = s_extra_int_base;
    s_spill_base     = s_extra_int_base + (uint32_t)core->num_extra_flops * 8u;
    s_local_mem_base = (s_spill_base + (uint32_t)core->num_spills * 8u + 15u) & ~15u;
    s_frame_size     = arm_merged ? (body_frame + 16u) : body_frame;

    /* ---- Prologue: Frameless leaf, single-insn merged frame, or large split frame ---- */
    if (!arm_frameless) {
        if (arm_merged) {
            uint32_t neg_imm7 = (uint32_t)(-(int32_t)(s_frame_size >> 3)) & 0x7Fu;
            emit32(0xA9807BFDu | (neg_imm7 << 15)); /* stp x29, x30, [sp, #-total]! */
            emit32(0x910003FDu);                    /* mov x29, sp */
        } else {
            emit32(0xA9BF7BFDu); /* stp x29, x30, [sp, #-16]! */
            emit32(0x910003FDu); /* mov x29, sp */
            if (s_frame_size > 0) a_sub_imm(31, 31, s_frame_size);
        }
        for (int p = 0; p < s_gpr_pairs; p++) {
            uint32_t r1 = ARM_INT_PIN[p * 2];
            uint32_t r2 = ARM_INT_PIN[p * 2 + 1];
            uint32_t imm7 = (s_gpr_save_base + (uint32_t)p * 16u) >> 3;
            emit32(0xA90003E0u | ((imm7 & 0x7Fu) << 15) | (r2 << 10) | r1); /* stp r1, r2, [sp, #off] */
        }
        for (int p = 0; p < s_fp_pairs; p++) {
            uint32_t d1 = ARM_FP_PIN[p * 2];
            uint32_t d2 = ARM_FP_PIN[p * 2 + 1];
            uint32_t imm7 = (s_fp_save_base + (uint32_t)p * 16u) >> 3;
            emit32(0x6D0003E0u | ((imm7 & 0x7Fu) << 15) | (d2 << 10) | d1); /* stp d1, d2, [sp, #off] */
        }
    }

    /* Tail-call re-entry lands right here (before parameter-to-Flip-Flop moves!) */
    core->body_offset = s_off;

    /* Move incoming AAPCS64 parameters (x0..x7 / d0..d7) into PnR-assigned Flip-Flops.
     * Arguments past the 8th travel on the caller's stack at [sp] in the callee's
     * entry frame, i.e. at [sp + args_off] once our own frame is allocated. */
    uint32_t args_off = arm_frameless ? 0u : (arm_merged ? s_frame_size : s_frame_size + 16u);
    uint32_t int_arg = 0, fp_arg = 0;
    for (uint8_t p = 0; p < core->num_params; p++) {
        uint8_t phys = core->flop_phys[p];
        if (core->flop_is_fp[p]) {
            uint32_t sreg = (fp_arg < 8u) ? fp_arg : 0u;
            bool on_stk = (fp_arg >= 8u);
            if (on_stk) { a_ldr_sp_d(9, args_off + (fp_arg - 8u) * 8u); sreg = 9; }
            if (phys != REG_SPILLED && phys != REG_NONE) {
                a_fmov_reg(REG_FP_NUM(phys), sreg, core->flop_is_f32[p] != 0);
            } else {
                a_str_sp_d(sreg, s_extra_int_base + (uint32_t)core->flop_spill_idx[p] * 8u);
            }
            fp_arg++;
        } else {
            uint32_t sreg = (int_arg < 8u) ? int_arg : 9u;
            bool on_stk = (int_arg >= 8u);
            if (on_stk) a_ldr_sp_x(sreg, args_off + (int_arg - 8u) * 8u);
            if (phys != REG_SPILLED && phys != REG_NONE) {
                a_mov_reg(phys, sreg);
            } else {
                a_str_sp_x(sreg, s_extra_int_base + (uint32_t)core->flop_spill_idx[p] * 8u);
            }
            int_arg++;
        }
    }

    /* Reserve an epilogue label for OP_RET */
    s_epi_lbl = g_cf.label_count++;
    bool is_bm = (g_cf.cli_flags & CLI_BARE_METAL) != 0;
    bool object = (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0;

    /* Pending call arguments bundle (Darwin ARM64 variadic args go on stack) */
    uint32_t vararg_stack = 0;
    int32_t  s_flag_wire  = -1;
    uint32_t s_flag_cc    = 1u; /* NE */

    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        uint8_t op = n->op;
        bool is_fp  = (n->flags & FLAG_FLOAT) != 0;
        bool is_f32 = (n->flags & FLAG_F32) != 0;

        /* Invalidate cached NZCV condition flags on control flow or flag-clobbering ops */
        if (op == OP_LABEL || op == OP_JMP || op == OP_BRZ || op == OP_BRNZ ||
            op == OP_BR_CMP || op == OP_BR_CMP_IMM || op == OP_BR_FCMP ||
            op == OP_CORE_CALL || op == OP_CORE_TAIL || op == OP_EXTERN_CALL || op == OP_CALL_IND || op == OP_RET ||
            op == OP_CMP || op == OP_CMP_IMM || op == OP_FCMP || op == OP_LNOT || op == OP_ABS ||
            op == OP_MUX_CMP_IMM || op == OP_MUX_TST1) {
            s_flag_wire = -1;
        }

        switch (op) {
        case OP_NOP:
            break;

        case OP_CONST: {
            uint64_t val = (uint64_t)g_cf.consts[n->imm];
            if (is_fp) {
                uint32_t dd = dst_fp_reg(n, 0);
                uint32_t imm8 = 0;
                if (val == 0) {
                    /* 1-insn zero: fmov dd, xzr / fmov sd, wzr */
                    emit32((is_f32 ? 0x1E2703E0u : 0x9E6703E0u) | dd);
                } else if (arm64_try_fmov_imm8(val, is_f32, &imm8)) {
                    /* 1-insn immediate: fmov dd/sd, #imm8 (covers 0.5, 1.0, 2.0, etc.) */
                    uint32_t ft = is_f32 ? 0u : 1u;
                    emit32(0x1E201000u | (ft << 22) | (imm8 << 13) | dd);
                } else if (s_fp_pool_cnt < ARM_FP_POOL_MAX) {
                    /* 1-insn PC-relative literal pool load: ldr dd/sd, [pc, #off] */
                    uint32_t pidx = arm64_add_fp_pool(val);
                    add_fixup(AFIX_FP_POOL19, pidx);
                    emit32((is_f32 ? 0x1C000000u : 0x5C000000u) | dd);
                } else {
                    a_mov_imm64(8, val);
                    if (is_f32) emit32(0x1E270000u | (8u << 5) | dd); /* fmov sd, w8 */
                    else        emit32(0x9E670000u | (8u << 5) | dd); /* fmov dd, x8 */
                }
                store_fp_dst(n, dd);
            } else {
                /* Skip materializing integer 0 if exclusively stored via OP_MEM_ST (uses wzr/xzr!) */
                if (val == 0 && i + 1 < core->end_node) {
                    bool only_zero_st = true;
                    bool any_use = false;
                    for (uint32_t u = i + 1; u < core->end_node; u++) {
                        const Node *un = &g_cf.nodes[u];
                        if (un->flags & FLAG_DEAD) continue;
                        if (un->in0 == i || un->in1 == i) { only_zero_st = false; break; }
                        if (un->in2 == i) {
                            any_use = true;
                            if (un->op != OP_MEM_ST) { only_zero_st = false; break; }
                            uint8_t mk = MEM_AUX_KIND(un->aux);
                            if (mk == MEM_F32 || mk == MEM_F64) { only_zero_st = false; break; }
                        }
                    }
                    if (any_use && only_zero_st) break;
                }
                uint32_t rd = dst_int_reg(n, 8);
                a_mov_imm64(rd, val);
                store_int_dst(n, rd);
            }
            break;
        }

        case OP_COPY: {
            if (is_fp) {
                uint32_t sn = load_fp_op(n->in0, 0);
                uint32_t dd = dst_fp_reg(n, 0);
                a_fmov_reg(dd, sn, is_f32);
                store_fp_dst(n, dd);
            } else {
                uint32_t rn = load_int_op(n->in0, 8);
                uint32_t rd = dst_int_reg(n, 8);
                a_mov_reg(rd, rn);
                store_int_dst(n, rd);
            }
            break;
        }

        /* --- Integer ALU --- */
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_AND: case OP_OR: case OP_XOR:
        case OP_SHL: case OP_ASR: case OP_LSR: case OP_SDIV: case OP_UDIV: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rm = load_int_op(n->in1, 16);
            uint32_t rd = dst_int_reg(n, 8);
            uint32_t opc = 0;
            switch (op) {
            case OP_ADD:  opc = 0x8B000000u; break;
            case OP_SUB:  opc = 0xCB000000u; break;
            case OP_MUL:  opc = 0x9B007C00u; break;
            case OP_AND:  opc = 0x8A000000u; break;
            case OP_OR:   opc = 0xAA000000u; break;
            case OP_XOR:  opc = 0xCA000000u; break;
            case OP_SHL:  opc = 0x9AC02000u; break;
            case OP_ASR:  opc = 0x9AC02800u; break;
            case OP_LSR:  opc = 0x9AC02400u; break;
            case OP_SDIV: opc = 0x9AC00C00u; break;
            case OP_UDIV: opc = 0x9AC00800u; break;
            }
            emit32(opc | (rm << 16) | (rn << 5) | rd);
            store_int_dst(n, rd);
            break;
        }

        case OP_SMOD: case OP_UMOD: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rm = load_int_op(n->in1, 16);
            uint32_t rd = dst_int_reg(n, 8);
            uint32_t div_opc = (op == OP_SMOD) ? 0x9AC00C00u : 0x9AC00800u;
            emit32(div_opc | (rm << 16) | (rn << 5) | 17u);                /* q = rn / rm */
            emit32(0x9B008000u | (rm << 16) | (rn << 10) | (17u << 5) | rd); /* rd = rn - q*rm */
            store_int_dst(n, rd);
            break;
        }

        case OP_NEG: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rd = dst_int_reg(n, 8);
            emit32(0xCB0003E0u | (rn << 16) | rd); /* sub rd, xzr, rn */
            store_int_dst(n, rd);
            break;
        }
        case OP_BITNOT: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rd = dst_int_reg(n, 8);
            emit32(0xAA2003E0u | (rn << 16) | rd); /* mvn rd, rn */
            store_int_dst(n, rd);
            break;
        }
        case OP_LNOT: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rd = dst_int_reg(n, 8);
            emit32(0xF100001Fu | (rn << 5));       /* cmp rn, #0 */
            emit32(0x9A9F17E0u | rd);              /* cset rd, eq */
            store_int_dst(n, rd);
            break;
        }
        case OP_ABS: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rd = dst_int_reg(n, 8);
            emit32(0xF100001Fu | (rn << 5));                              /* cmp rn, #0 */
            emit32(0xDA800400u | (rn << 16) | (0xAu << 12) | (rn << 5) | rd); /* csneg rd, rn, rn, ge */
            store_int_dst(n, rd);
            break;
        }
        case OP_POPCNT: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rd = dst_int_reg(n, 8);
            emit32(0x9E670000u | (rn << 5) | 0u); /* fmov d0, rn */
            emit32(0x0E205800u);                  /* cnt v0.8b, v0.8b */
            emit32(0x0E31B800u);                  /* addv b0, v0.8b */
            emit32(0x0E013C00u | rd);             /* umov wd, v0.b[0] */
            store_int_dst(n, rd);
            break;
        }
        case OP_CTZ: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rd = dst_int_reg(n, 8);
            emit32(0xDAC00000u | (rn << 5) | 16u); /* rbit x16, rn */
            emit32(0xDAC01000u | (16u << 5) | rd); /* clz rd, x16 */
            store_int_dst(n, rd);
            break;
        }

        case OP_SXTB: case OP_SXTH: case OP_SXTW: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rd = dst_int_reg(n, 8);
            uint32_t imms = (op == OP_SXTB) ? 7u : (op == OP_SXTH ? 15u : 31u);
            emit32(0x93400000u | (imms << 10) | (rn << 5) | rd);
            store_int_dst(n, rd);
            break;
        }
        case OP_UXTB: case OP_UXTH: case OP_UXTW: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rd = dst_int_reg(n, 8);
            if (op == OP_UXTB)      emit32(0x53001C00u | (rn << 5) | rd);
            else if (op == OP_UXTH) emit32(0x53003C00u | (rn << 5) | rd);
            else                    emit32(0x2A0003E0u | (rn << 16) | rd); /* mov wd, wn */
            store_int_dst(n, rd);
            break;
        }

        case OP_CMP: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rm = load_int_op(n->in1, 16);
            uint32_t rd = dst_int_reg(n, 8);
            uint32_t cc = arm64_int_cc(n->aux);
            emit32(0xEB00001Fu | (rm << 16) | (rn << 5));
            emit32(0x9A9F07E0u | ((cc ^ 1u) << 12) | rd);
            store_int_dst(n, rd);
            s_flag_wire = (int32_t)i;
            s_flag_cc   = cc;
            break;
        }
        case OP_CMP_IMM: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rd = dst_int_reg(n, 8);
            uint32_t cc = arm64_int_cc(n->aux);
            uint32_t imm = (uint32_t)n->imm;
            if (imm <= 4095u) emit32(0xF100001Fu | (imm << 10) | (rn << 5));
            else              emit32(0xF140001Fu | (((imm >> 12) & 0xFFFu) << 10) | (rn << 5));
            emit32(0x9A9F07E0u | ((cc ^ 1u) << 12) | rd);
            store_int_dst(n, rd);
            s_flag_wire = (int32_t)i;
            s_flag_cc   = cc;
            break;
        }

        /* --- Immediate ALU & DSP Slices --- */
        case OP_ADD_IMM: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rd = dst_int_reg(n, 8);
            a_add_imm(rd, rn, (uint32_t)n->imm);
            store_int_dst(n, rd);
            break;
        }
        case OP_SUB_IMM: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rd = dst_int_reg(n, 8);
            a_sub_imm(rd, rn, (uint32_t)n->imm);
            store_int_dst(n, rd);
            break;
        }
        case OP_SHL_IMM: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rd = dst_int_reg(n, 8);
            uint32_t k  = n->aux & 63u;
            uint32_t immr = (64u - k) & 63u;
            uint32_t imms = 63u - k;
            emit32(0xD3400000u | (immr << 16) | (imms << 10) | (rn << 5) | rd);
            store_int_dst(n, rd);
            break;
        }
        case OP_ASR_IMM: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rd = dst_int_reg(n, 8);
            emit32(0x9340FC00u | (((uint32_t)n->aux & 63u) << 16) | (rn << 5) | rd);
            store_int_dst(n, rd);
            break;
        }
        case OP_LSR_IMM: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rd = dst_int_reg(n, 8);
            emit32(0xD340FC00u | (((uint32_t)n->aux & 63u) << 16) | (rn << 5) | rd);
            store_int_dst(n, rd);
            break;
        }
        case OP_AND_IMM: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rd = dst_int_reg(n, 8);
            uint64_t mask = (uint64_t)g_cf.consts[n->imm];
            /* Single-instruction logical immediate for 2^k - 1 masks */
            if (mask > 0 && ((mask + 1) & mask) == 0 && mask != ~0ULL) {
                uint32_t bits = 0;
                uint64_t m = mask;
                while (m & 1u) { bits++; m >>= 1; }
                emit32(0x92400000u | ((bits - 1u) << 10) | (rn << 5) | rd);
            } else {
                a_mov_imm64(16, mask);
                emit32(0x8A000000u | (16u << 16) | (rn << 5) | rd);
            }
            store_int_dst(n, rd);
            break;
        }

        case OP_DSP_MADD: case OP_DSP_MSUB: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rm = load_int_op(n->in1, 16);
            uint32_t ra = load_int_op(n->in2, 17);
            uint32_t rd = dst_int_reg(n, 8);
            uint32_t opc = (op == OP_DSP_MADD) ? 0x9B000000u : 0x9B008000u;
            emit32(opc | (rm << 16) | (ra << 10) | (rn << 5) | rd);
            store_int_dst(n, rd);
            break;
        }
        case OP_DSP_ADD_SHL: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rm = load_int_op(n->in1, 16);
            uint32_t rd = dst_int_reg(n, 8);
            emit32(0x8B000000u | (rm << 16) | (((uint32_t)n->aux & 63u) << 10) | (rn << 5) | rd);
            store_int_dst(n, rd);
            break;
        }
        case OP_DSP_ADD_ASR: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rm = load_int_op(n->in1, 16);
            uint32_t rd = dst_int_reg(n, 8);
            /* ADD Xd, Xn, Xm, ASR #k  (shift = 0b10 << 22 = 0x00800000) */
            emit32(0x8B800000u | (rm << 16) | (((uint32_t)n->aux & 63u) << 10) | (rn << 5) | rd);
            store_int_dst(n, rd);
            break;
        }
        case OP_SMULH: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rm = load_int_op(n->in1, 16);
            uint32_t rd = dst_int_reg(n, 8);
            /* SMULH Xd, Xn, Xm */
            emit32(0x9B407C00u | (rm << 16) | (rn << 5) | rd);
            store_int_dst(n, rd);
            break;
        }

        /* --- Branchless 2:1 FPGA MUX --- */
        case OP_MUX: {
            uint32_t cc = 1u; /* NE */
            if ((int32_t)n->in2 == s_flag_wire) {
                cc = s_flag_cc;
            } else {
                uint32_t rc = load_int_op(n->in2, 17);
                emit32(0xF100001Fu | (rc << 5)); /* cmp rc, #0 */
                s_flag_wire = (int32_t)n->in2;
                s_flag_cc   = 1u;
            }
            if (is_fp) {
                uint32_t dt = load_fp_op(n->in0, 0);
                uint32_t df = load_fp_op(n->in1, 1);
                uint32_t dd = dst_fp_reg(n, 0);
                uint32_t ft = is_f32 ? 0u : 1u;
                emit32(0x1E200C00u | (ft << 22) | (df << 16) | (cc << 12) | (dt << 5) | dd); /* fcsel cc */
                store_fp_dst(n, dd);
            } else {
                uint32_t rt = load_int_op(n->in0, 8);
                uint32_t rf = load_int_op(n->in1, 16);
                uint32_t rd = dst_int_reg(n, 8);
                emit32(0x9A800000u | (rf << 16) | (cc << 12) | (rt << 5) | rd); /* csel cc */
                store_int_dst(n, rd);
            }
            break;
        }
        case OP_MUX_CMP_IMM: {
            uint32_t rt = load_int_op(n->in0, 8);
            uint32_t rf = load_int_op(n->in1, 16);
            uint32_t rc = load_int_op(n->in2, 17);
            uint32_t rd = dst_int_reg(n, 8);
            uint32_t cc = arm64_int_cc(n->aux);
            emit32(0xF100001Fu | (((uint32_t)n->imm & 0xFFFu) << 10) | (rc << 5));
            emit32(0x9A800000u | (rf << 16) | (cc << 12) | (rt << 5) | rd);
            store_int_dst(n, rd);
            break;
        }
        case OP_MUX_TST1: {
            uint32_t rt = load_int_op(n->in0, 8);
            uint32_t rf = load_int_op(n->in1, 16);
            uint32_t rc = load_int_op(n->in2, 17);
            uint32_t rd = dst_int_reg(n, 8);
            /* TST Xc, #1  (ANDS XZR, Xc, #1: sf=1, opc=11, 100100, N=1, immr=0, imms=0 -> 0xF240001F) */
            emit32(0xF240001Fu | (rc << 5));
            if (n->aux == 1) {
                /* CSINC Xd, Xt, Xf, EQ  (0x9A800400 | rf<<16 | 0<<12 | rt<<5 | rd) */
                emit32(0x9A800400u | (rf << 16) | (rt << 5) | rd);
            } else {
                /* CSEL Xd, Xt, Xf, EQ */
                emit32(0x9A800000u | (rf << 16) | (rt << 5) | rd);
            }
            store_int_dst(n, rd);
            break;
        }

        /* --- Native IEEE-754 Floating-Point Hardware Ops (d8..d31 / s8..s31!) --- */
        case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: case OP_FMIN: case OP_FMAX: {
            uint32_t dn = load_fp_op(n->in0, 0);
            uint32_t dm = load_fp_op(n->in1, 1);
            uint32_t dd = dst_fp_reg(n, 0);
            uint32_t ft = is_f32 ? 0u : 1u;
            uint32_t opc = (op == OP_FADD) ? 0x1E202800u :
                           (op == OP_FSUB) ? 0x1E203800u :
                           (op == OP_FMUL) ? 0x1E200800u :
                           (op == OP_FDIV) ? 0x1E201800u :
                           (op == OP_FMIN) ? 0x1E205800u : 0x1E204800u;
            emit32(opc | (ft << 22) | (dm << 16) | (dn << 5) | dd);
            store_fp_dst(n, dd);
            break;
        }
        case OP_DSP_FMADD: case OP_DSP_FMSUB: {
            uint32_t dn = load_fp_op(n->in0, 0);
            uint32_t dm = load_fp_op(n->in1, 1);
            uint32_t da = load_fp_op(n->in2, 2);
            uint32_t dd = dst_fp_reg(n, 0);
            uint32_t ft = is_f32 ? 0u : 1u;
            uint32_t opc = (op == OP_DSP_FMADD) ? 0x1F000000u : 0x1F008000u;
            emit32(opc | (ft << 22) | (dm << 16) | (da << 10) | (dn << 5) | dd);
            store_fp_dst(n, dd);
            break;
        }
        case OP_FNEG: case OP_FABS: case OP_FSQRT: case OP_FFLOOR: {
            uint32_t dn = load_fp_op(n->in0, 0);
            uint32_t dd = dst_fp_reg(n, 0);
            uint32_t ft = is_f32 ? 0u : 1u;
            uint32_t opc = (op == OP_FNEG)  ? 0x1E214000u :
                           (op == OP_FABS)  ? 0x1E20C000u :
                           (op == OP_FSQRT) ? 0x1E21C000u : 0x1E254000u; /* frintm */
            emit32(opc | (ft << 22) | (dn << 5) | dd);
            store_fp_dst(n, dd);
            break;
        }
        case OP_FCMP: {
            uint32_t dn = load_fp_op(n->in0, 0);
            uint32_t dm = load_fp_op(n->in1, 1);
            uint32_t rd = dst_int_reg(n, 8);
            uint32_t ft = is_f32 ? 0u : 1u;
            uint32_t cc = arm64_fp_cc(n->aux);
            emit32(0x1E202000u | (ft << 22) | (dm << 16) | (dn << 5));
            emit32(0x9A9F07E0u | ((cc ^ 1u) << 12) | rd);
            store_int_dst(n, rd);
            break;
        }
        case OP_ITOF: case OP_UTOF: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t dd = dst_fp_reg(n, 0);
            uint32_t ft = is_f32 ? 0u : 1u;
            uint32_t opc = (op == OP_ITOF) ? 0x9E220000u : 0x9E230000u;
            emit32(opc | (ft << 22) | (rn << 5) | dd);
            store_fp_dst(n, dd);
            break;
        }
        case OP_FTOI: case OP_FTOU: {
            uint32_t dn = load_fp_op(n->in0, 0);
            uint32_t rd = dst_int_reg(n, 8);
            uint32_t ft = is_f32 ? 0u : 1u;
            uint32_t opc = (op == OP_FTOI) ? 0x9E380000u : 0x9E390000u;
            emit32(opc | (ft << 22) | (dn << 5) | rd);
            store_int_dst(n, rd);
            break;
        }
        case OP_F32_TO_F64: {
            uint32_t sn = load_fp_op(n->in0, 0);
            uint32_t dd = dst_fp_reg(n, 0);
            emit32(0x1E22C000u | (sn << 5) | dd); /* fcvt dd, sn */
            store_fp_dst(n, dd);
            break;
        }
        case OP_F64_TO_F32: {
            uint32_t dn = load_fp_op(n->in0, 0);
            uint32_t sd = dst_fp_reg(n, 0);
            emit32(0x1E624000u | (dn << 5) | sd); /* fcvt sd, dn */
            store_fp_dst(n, sd);
            break;
        }

        /* --- Flip-Flops --- */
        case OP_FFLOP_RD: {
            if (n->flags & FLAG_PINNED) break; /* 0 instructions! */
            int slot = n->imm;
            uint8_t phys = core->flop_phys[slot];
            if (core->flop_is_vec[slot]) {
                uint32_t dd = dst_fp_reg(n, 0);
                if (phys != REG_SPILLED && phys != REG_NONE) a_vmov_reg(dd, REG_FP_NUM(phys));
                store_fp_dst(n, dd);
            } else if (core->flop_is_fp[slot]) {
                uint32_t dd = dst_fp_reg(n, 0);
                if (phys != REG_SPILLED && phys != REG_NONE) a_fmov_reg(dd, REG_FP_NUM(phys), is_f32);
                else a_ldr_sp_d(dd, s_extra_int_base + (uint32_t)core->flop_spill_idx[slot] * 8u);
                store_fp_dst(n, dd);
            } else {
                uint32_t rd = dst_int_reg(n, 8);
                if (phys != REG_SPILLED && phys != REG_NONE) a_mov_reg(rd, phys);
                else a_ldr_sp_x(rd, s_extra_int_base + (uint32_t)core->flop_spill_idx[slot] * 8u);
                store_int_dst(n, rd);
            }
            break;
        }
        case OP_FFLOP_WR: {
            int slot = n->imm;
            uint8_t phys = core->flop_phys[slot];
            if (core->flop_is_vec[slot]) {
                uint32_t dn = load_fp_op(n->in0, 0);
                if (phys != REG_SPILLED && phys != REG_NONE) a_vmov_reg(REG_FP_NUM(phys), dn);
            } else if (core->flop_is_fp[slot]) {
                uint32_t dn = load_fp_op(n->in0, 0);
                if (phys != REG_SPILLED && phys != REG_NONE) a_fmov_reg(REG_FP_NUM(phys), dn, is_f32);
                else a_str_sp_d(dn, s_extra_int_base + (uint32_t)core->flop_spill_idx[slot] * 8u);
            } else {
                uint32_t rn = load_int_op(n->in0, 8);
                if (phys != REG_SPILLED && phys != REG_NONE) a_mov_reg(phys, rn);
                else a_str_sp_x(rn, s_extra_int_base + (uint32_t)core->flop_spill_idx[slot] * 8u);
            }
            break;
        }

        /* --- Addresses & Typed Memory --- */
        case OP_STACK_ADDR: {
            uint32_t rd = dst_int_reg(n, 8);
            a_add_imm(rd, 31, s_local_mem_base + (uint32_t)n->imm);
            store_int_dst(n, rd);
            break;
        }
        case OP_VA_BASE: {
            /* First variadic argument.  On Darwin ARM64 the caller passes
             * variadic arguments on the stack, so this is the caller's sp,
             * which the prologue left at sp + s_frame_size (+ any transient
             * vararg area this function has pushed for its own calls). */
            uint32_t rd = dst_int_reg(n, 8);
            a_add_imm(rd, 31, s_frame_size + (uint32_t)n->imm + vararg_stack);
            store_int_dst(n, rd);
            break;
        }
        case OP_GLOB_ADDR: {
            uint32_t rd = dst_int_reg(n, 8);
            if (object) {
                a_reloc(rd, RELOC_GLOBAL, global_id_at_offset((uint32_t)n->imm));
            } else if (g_cf.cli_flags & CLI_HOSTED_EXE) {
                a_reloc(rd, RELOC_DATA, (uint32_t)n->imm);
            } else {
                uint64_t base = is_bm ? 0x41000000ULL
                                      : (uint64_t)(uintptr_t)g_cf.data_arena + g_cf.data_base;
                a_mov_imm64(rd, base + (uint32_t)n->imm);
            }
            store_int_dst(n, rd);
            break;
        }
        case OP_STR_ADDR: {
            uint32_t rd = dst_int_reg(n, 8);
            if (is_bm) {
                /* In bare-metal ARM64, strings sit at load_base (0x40080000) + str_off;
                 * _bm_meta[+8] holds runtime PC-relative load_base + str_pool_off! */
                a_mov_imm64(16, 0x41001008ULL);
                emit32(0xF9400000u | (16u << 5) | rd); /* ldr rd, [x16] */
                a_add_imm(rd, rd, (uint32_t)n->imm);
            } else if (g_cf.cli_flags & CLI_HOSTED) {
                a_reloc(rd, RELOC_STRING, (uint32_t)n->imm);
            } else if (cf_link_active()) {
                uint64_t addr = (uint64_t)(uintptr_t)g_cf.data_arena +
                                (uint64_t)g_cf.data_base +
                                (uint64_t)((g_cf.data_used + 15u) & ~15u) +
                                (uint64_t)(uint32_t)n->imm;
                a_mov_imm64(rd, addr);
            } else {
                uint64_t addr = (uint64_t)(uintptr_t)g_cf.str_pool + (uint64_t)(uint32_t)n->imm;
                a_mov_imm64(rd, addr);
            }
            store_int_dst(n, rd);
            break;
        }
        case OP_CORE_ADDR: {
            uint32_t rd = dst_int_reg(n, 8);
            if (g_cf.cli_flags & CLI_HOSTED) {
                enum ArmRelocKind kind = RELOC_CORE;
                if (n->aux == 1) kind = RELOC_EXTERN;
                else if (cf_preemptible_function(&g_cf.cores[n->imm])) kind = RELOC_PUBLIC_CORE;
                a_reloc(rd, kind, (uint32_t)n->imm);
            } else if (n->aux == 1) {
                ExternFn *ef = &g_cf.externs[n->imm];
                bool link = cf_link_active();
                if (!ef->resolved_addr && link) {
                    ef->resolved_addr = cf_link_lookup(ef->name);
                    if (!ef->resolved_addr) ef->resolved_addr = cf_resolve_extern_quiet(ef->name);
                    if (!ef->resolved_addr) {
                        cf_link_record_reloc(s_off, ef->name);
                        a_mov64_placeholder(rd);
                        store_int_dst(n, rd);
                        break;
                    }
                }
                if (!ef->resolved_addr) ef->resolved_addr = cf_resolve_extern(ef->name);
                if (!ef->resolved_addr) {
                    /* Never emit a call through address 0: an extern that
                     * dlsym cannot resolve is a hard error on every target, not
                     * just the host -- a cross build used to call address 0. */
                    cf_die(0, "unresolved external symbol '%s' (not available for this target)",
                           ef->name);
                }
                a_mov_imm64(rd, (uint64_t)(uintptr_t)ef->resolved_addr);
            } else {
                add_fixup(AFIX_CORE_MOV64, (uint32_t)n->imm);
                a_mov64_placeholder(rd);
            }
            store_int_dst(n, rd);
            break;
        }
        case OP_MEM_LD: {
            uint32_t base = load_int_op(n->in0, 8);
            uint8_t mk = MEM_AUX_KIND(n->aux);
            uint8_t sc = MEM_AUX_SCALE(n->aux);
            if (mk == MEM_F32 || mk == MEM_F64) {
                uint32_t dd = dst_fp_reg(n, 0);
                emit_arm_mem_op(false, mk, dd, base, n->in1, sc, n->imm);
                store_fp_dst(n, dd);
            } else {
                uint32_t rd = dst_int_reg(n, 8);
                emit_arm_mem_op(false, mk, rd, base, n->in1, sc, n->imm);
                store_int_dst(n, rd);
            }
            break;
        }
        case OP_MEM_ST: {
            uint32_t base = load_int_op(n->in0, 8);
            uint8_t mk = MEM_AUX_KIND(n->aux);
            uint8_t sc = MEM_AUX_SCALE(n->aux);
            if (mk == MEM_F32 || mk == MEM_F64) {
                uint32_t ds = load_fp_op(n->in2, 0);
                emit_arm_mem_op(true, mk, ds, base, n->in1, sc, n->imm);
            } else if (!(g_cf.nodes[n->in2].flags & FLAG_FLOAT) &&
                       g_cf.nodes[n->in2].op == OP_CONST &&
                       g_cf.consts[g_cf.nodes[n->in2].imm] == 0) {
                /* Hardware zero register wzr/xzr (reg 31) — 0 mov instructions! */
                emit_arm_mem_op(true, mk, 31u, base, n->in1, sc, n->imm);
            } else {
                /* Use x7 as scratch for spilled store value so it never collides with x8 (base), x16 (addr), or x17 (idx)! */
                uint32_t rs = load_int_op(n->in2, 7);
                emit_arm_mem_op(true, mk, rs, base, n->in1, sc, n->imm);
            }
            break;
        }

        /* --- Control Flow --- */
        case OP_LABEL:
            /* 16-byte align loop-header labels for optimal Apple Silicon / ARM64 fetch */
            if (i < (core->cold_start ? core->cold_start : core->end_node)) {
                bool is_loop_hdr = false;
                uint32_t scan_end = core->cold_start ? core->cold_start : core->end_node;
                for (uint32_t b = i + 1; b < scan_end; b++) {
                    const Node *bn = &g_cf.nodes[b];
                    if (!(bn->flags & FLAG_DEAD) &&
                        (bn->op == OP_JMP || bn->op == OP_BRZ || bn->op == OP_BRNZ ||
                         bn->op == OP_BR_CMP || bn->op == OP_BR_CMP_IMM || bn->op == OP_BR_FCMP) &&
                        bn->imm == n->imm) {
                        is_loop_hdr = true;
                        break;
                    }
                }
                if (is_loop_hdr) {
                    while ((s_off & 15u) != 0) emit32(0xD503201Fu); /* nop */
                }
            }
            s_lbl_off[n->imm] = s_off;
            break;
        case OP_JMP:
            add_fixup(AFIX_LBL_B26, (uint32_t)n->imm);
            emit32(0x14000000u); /* b #0 */
            break;
        case OP_BRZ: case OP_BRNZ: {
            uint32_t rn = load_int_op(n->in0, 8);
            add_fixup(AFIX_LBL_COND19, (uint32_t)n->imm);
            emit32((op == OP_BRZ ? 0xB4000000u : 0xB5000000u) | rn); /* cbz / cbnz */
            break;
        }
        case OP_BR_CMP: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rm = load_int_op(n->in1, 16);
            emit32(0xEB00001Fu | (rm << 16) | (rn << 5));
            add_fixup(AFIX_LBL_COND19, (uint32_t)n->imm);
            emit32(0x54000000u | arm64_int_cc(n->aux)); /* b.cond */
            break;
        }
        case OP_BR_CMP_IMM: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t imm = (uint32_t)n->next;
            if (imm <= 4095u) emit32(0xF100001Fu | (imm << 10) | (rn << 5));
            else              emit32(0xF140001Fu | (((imm >> 12) & 0xFFFu) << 10) | (rn << 5));
            add_fixup(AFIX_LBL_COND19, (uint32_t)n->imm);
            emit32(0x54000000u | arm64_int_cc(n->aux));
            break;
        }
        case OP_BR_FCMP: {
            uint32_t dn = load_fp_op(n->in0, 0);
            uint32_t dm = load_fp_op(n->in1, 1);
            uint32_t ft = is_f32 ? 0u : 1u;
            emit32(0x1E202000u | (ft << 22) | (dm << 16) | (dn << 5));
            add_fixup(AFIX_LBL_COND19, (uint32_t)n->imm);
            emit32(0x54000000u | arm64_fp_cc(n->aux));
            break;
        }

        /* --- Function Calls & Variadic Darwin/Linux ABI --- */
        case OP_ARG: {
            /* Check if this is the first arg of an upcoming variadic call on Darwin ARM64 */
            bool is_va = (n->next != 0xFFFFu);
#if CF_ABI_DARWIN
            if (is_va) {
                if (vararg_stack == 0) {
                    /* Look ahead to count total varargs in this call bundle */
                    uint32_t j = i;
                    uint32_t max_va = 0;
                    while (j < core->end_node && g_cf.nodes[j].op == OP_ARG) {
                        if (g_cf.nodes[j].next != 0xFFFFu && (uint32_t)g_cf.nodes[j].next + 1u > max_va) {
                            max_va = (uint32_t)g_cf.nodes[j].next + 1u;
                        }
                        j++;
                    }
                    vararg_stack = ((max_va * 8u) + 15u) & ~15u;
                    a_sub_imm(31, 31, vararg_stack);
                }
                /* Note: sp shifted down by vararg_stack, so adjust spill loads if spilled! */
                if (is_fp) {
                    uint32_t dn;
                    Node *src = &g_cf.nodes[n->in0];
                    if (src->reg == REG_SPILLED) {
                        a_ldr_sp_d(0, vararg_stack + s_spill_base + (uint32_t)src->next * 8u);
                        dn = 0;
                    } else {
                        dn = REG_FP_NUM(src->reg);
                    }
                    a_str_sp_d(dn, (uint32_t)n->next * 8u);
                } else {
                    uint32_t rn;
                    Node *src = &g_cf.nodes[n->in0];
                    if (src->reg == REG_SPILLED) {
                        a_ldr_sp_x(8, vararg_stack + s_spill_base + (uint32_t)src->next * 8u);
                        rn = 8;
                    } else {
                        rn = src->reg;
                    }
                    a_str_sp_x(rn, (uint32_t)n->next * 8u);
                }
                break;
            }
#else
            (void)is_va;
#endif
            /* Fixed argument (or Linux ARM64 vararg) -> x0..x7 / d0..d7,
             * spill 9th+ onto the caller's outgoing stack area. */
            uint32_t ridx = n->aux; /* do NOT mask: args past the 8th go on the stack */
            if (ridx >= 8u) {
                if (vararg_stack == 0) {
                    /* One-shot reservation for the fixed stack args of this call
                     * (plus any varargs, which are laid out after them). */
                    uint32_t j = i, max_va = 0, max_fix = 0;
                    while (j < core->end_node && g_cf.nodes[j].op == OP_ARG) {
                        if (g_cf.nodes[j].next != 0xFFFFu) {
                            if ((uint32_t)g_cf.nodes[j].next + 1u > max_va) max_va = (uint32_t)g_cf.nodes[j].next + 1u;
                        } else if (!(g_cf.nodes[j].flags & FLAG_FLOAT) && (uint32_t)g_cf.nodes[j].aux >= 8u) {
                            if ((uint32_t)g_cf.nodes[j].aux - 8u + 1u > max_fix) max_fix = (uint32_t)g_cf.nodes[j].aux - 8u + 1u;
                        } else if ((g_cf.nodes[j].flags & FLAG_FLOAT) && (uint32_t)g_cf.nodes[j].aux >= 8u) {
                            if ((uint32_t)g_cf.nodes[j].aux - 8u + 1u > max_fix) max_fix = (uint32_t)g_cf.nodes[j].aux - 8u + 1u;
                        }
                        j++;
                    }
                    vararg_stack = ((max_fix * 8u) + (max_va * 8u) + 15u) & ~15u;
                    a_sub_imm(31, 31, vararg_stack);
                }
                Node *src = &g_cf.nodes[n->in0];
                uint32_t soff = (ridx - 8u) * 8u;
                if (is_fp) {
                    uint32_t dn;
                    if (src->reg == REG_SPILLED) {
                        a_ldr_sp_d(0, vararg_stack + s_spill_base + (uint32_t)src->next * 8u);
                        dn = 0;
                    } else {
                        dn = REG_FP_NUM(src->reg);
                    }
                    a_str_sp_d(dn, soff);
                } else {
                    uint32_t rn;
                    if (src->reg == REG_SPILLED) {
                        a_ldr_sp_x(8, vararg_stack + s_spill_base + (uint32_t)src->next * 8u);
                        rn = 8;
                    } else {
                        rn = src->reg;
                    }
                    a_str_sp_x(rn, soff);
                }
                break;
            }
            if (is_fp) {
                Node *src = &g_cf.nodes[n->in0];
                if (src->reg == REG_SPILLED) {
                    a_ldr_sp_d(ridx, vararg_stack + s_spill_base + (uint32_t)src->next * 8u);
                } else {
                    a_fmov_reg(ridx, REG_FP_NUM(src->reg), is_f32);
                }
            } else {
                Node *src = &g_cf.nodes[n->in0];
                if (src->reg == REG_SPILLED) {
                    a_ldr_sp_x(ridx, vararg_stack + s_spill_base + (uint32_t)src->next * 8u);
                } else {
                    a_mov_reg(ridx, src->reg);
                }
            }
            break;
        }

        case OP_CORE_CALL: {
            if (cf_preemptible_function(&g_cf.cores[n->imm])) {
                a_reloc(0, RELOC_CALL, (uint32_t)n->imm);
            } else {
                add_fixup(AFIX_CORE_BL26, (uint32_t)n->imm);
                emit32(0x94000000u); /* bl #0 */
            }
            if (vararg_stack > 0) { a_add_imm(31, 31, vararg_stack); vararg_stack = 0; }
            if (is_fp) {
                uint32_t dd = dst_fp_reg(n, 0);
                a_fmov_reg(dd, 0, is_f32);
                store_fp_dst(n, dd);
            } else if (n->reg != REG_NONE) {
                uint32_t rd = dst_int_reg(n, 8);
                a_mov_reg(rd, 0);
                store_int_dst(n, rd);
            }
            break;
        }
        case OP_CORE_TAIL: {
            add_fixup(AFIX_CORE_TAIL26, (uint32_t)n->imm);
            emit32(0x14000000u); /* b body_offset */
            break;
        }
        case OP_EXTERN_CALL: {
            ExternFn *ef = &g_cf.externs[n->imm];
            if (is_bm) cf_die(0, "extern call '%s' not available in --bare-metal mode", ef->name);
            if (g_cf.cli_flags & CLI_HOSTED) {
                a_reloc(16, RELOC_EXTERN, (uint32_t)n->imm);
            } else if (cf_link_active()) {
                if (!ef->resolved_addr) {
                    ef->resolved_addr = cf_link_lookup(ef->name);
                    if (!ef->resolved_addr) ef->resolved_addr = cf_resolve_extern_quiet(ef->name);
                }
                if (ef->resolved_addr) {
                    a_mov_imm64(16, (uint64_t)(uintptr_t)ef->resolved_addr);
                } else {
                    cf_link_record_reloc(s_off, ef->name);
                    a_mov64_placeholder(16);
                }
            } else {
                if (!ef->resolved_addr) ef->resolved_addr = cf_resolve_extern(ef->name);
                if (!ef->resolved_addr) {
                    cf_die(0, "unresolved external symbol '%s' (not available for this target)",
                           ef->name);
                }
                a_mov_imm64(16, (uint64_t)(uintptr_t)ef->resolved_addr);
            }
            emit32(0xD63F0200u); /* blr x16 */
            if (vararg_stack > 0) { a_add_imm(31, 31, vararg_stack); vararg_stack = 0; }
            if (is_fp) {
                uint32_t dd = dst_fp_reg(n, 0);
                a_fmov_reg(dd, 0, is_f32);
                store_fp_dst(n, dd);
            } else if (n->reg != REG_NONE) {
                uint32_t rd = dst_int_reg(n, 8);
                a_mov_reg(rd, 0);
                store_int_dst(n, rd);
            }
            break;
        }
        case OP_CALL_IND: {
            const Node *src = &g_cf.nodes[n->in0];
            if (src->reg == REG_SPILLED) {
                a_ldr_sp_x(17, vararg_stack + s_spill_base + (uint32_t)src->next * 8u);
            } else {
                a_mov_reg(17, src->reg);
            }
            emit32(0xD63F0000u | (17u << 5)); /* blr x17 */
            if (vararg_stack > 0) { a_add_imm(31, 31, vararg_stack); vararg_stack = 0; }
            if (is_fp) {
                uint32_t dd = dst_fp_reg(n, 0);
                a_fmov_reg(dd, 0, is_f32);
                store_fp_dst(n, dd);
            } else if (n->reg != REG_NONE) {
                uint32_t rd = dst_int_reg(n, 8);
                a_mov_reg(rd, 0);
                store_int_dst(n, rd);
            }
            break;
        }

        case OP_RET: {
            if (n->in0 != WIRE_NONE) {
                if (is_fp) {
                    uint32_t dn = load_fp_op(n->in0, 0);
                    a_fmov_reg(0, dn, is_f32);
                } else {
                    uint32_t rn = load_int_op(n->in0, 0);
                    a_mov_reg(0, rn);
                }
            }
            if (i + 1 < core->end_node) {
                add_fixup(AFIX_LBL_B26, s_epi_lbl);
                emit32(0x14000000u);
            }
            break;
        }

        /* --- 128-bit NEON SIMD Vector Ops --- */
        case OP_VLOAD: {
            uint32_t base = load_int_op(n->in0, 8);
            uint32_t vd   = dst_fp_reg(n, 0);
            a_vmem_op(false, vd, base, n->in1, n->imm);
            store_fp_dst(n, vd);
            break;
        }
        case OP_VSTORE: {
            uint32_t base = load_int_op(n->in0, 8);
            uint32_t vs   = load_fp_op(n->in2, 0);
            a_vmem_op(true, vs, base, n->in1, n->imm);
            break;
        }
        case OP_VSPLAT: {
            uint32_t vd = dst_fp_reg(n, 0);
            if (n->aux == VEC_F32x4 || n->aux == VEC_F64x2) {
                uint32_t vn = load_fp_op(n->in0, 0);
                uint32_t imm5 = (n->aux == VEC_F32x4) ? 0x04u : 0x08u;
                emit32(0x4E000400u | (imm5 << 16) | (vn << 5) | vd); /* dup vd.4s/2d, vn[0] */
            } else {
                uint32_t rn = load_int_op(n->in0, 8);
                uint32_t imm5 = (n->aux == VEC_I8x16) ? 0x01u : (n->aux == VEC_I32x4 ? 0x04u : 0x08u);
                emit32(0x4E000C00u | (imm5 << 16) | (rn << 5) | vd); /* dup vd.16b/4s/2d, rn */
            }
            store_fp_dst(n, vd);
            break;
        }
        case OP_VADD: case OP_VSUB: case OP_VMUL: {
            uint32_t vn = load_fp_op(n->in0, 0);
            uint32_t vm = load_fp_op(n->in1, 1);
            uint32_t vd = dst_fp_reg(n, 0);
            uint32_t opc = 0;
            if (op == OP_VADD) {
                opc = (n->aux == VEC_I32x4) ? 0x4EA08400u :
                      (n->aux == VEC_I64x2) ? 0x4EE08400u :
                      (n->aux == VEC_F32x4) ? 0x4E20D400u : 0x4E60D400u;
            } else if (op == OP_VSUB) {
                opc = (n->aux == VEC_I32x4) ? 0x6EA08400u :
                      (n->aux == VEC_I64x2) ? 0x6EE08400u :
                      (n->aux == VEC_F32x4) ? 0x4EA0D400u : 0x4EE0D400u;
            } else {
                opc = (n->aux == VEC_I32x4) ? 0x4EA09C00u :
                      (n->aux == VEC_F32x4) ? 0x6E20DC00u : 0x6E60DC00u;
            }
            emit32(opc | (vm << 16) | (vn << 5) | vd);
            store_fp_dst(n, vd);
            break;
        }
        case OP_VFMA: {
            uint32_t vn = load_fp_op(n->in0, 0);
            uint32_t vm = load_fp_op(n->in1, 1);
            uint32_t va = load_fp_op(n->in2, 2);
            uint32_t vd = dst_fp_reg(n, 2);
            if (vd == vn && vd != va) { a_vmov_reg(0, vn); vn = 0; }
            if (vd == vm && vd != va) { a_vmov_reg(1, vm); vm = 1; }
            a_vmov_reg(vd, va);
            uint32_t opc = (n->aux == VEC_F32x4) ? 0x4E20CC00u : 0x4E60CC00u; /* fmla.4s / fmla.2d */
            emit32(opc | (vm << 16) | (vn << 5) | vd);
            store_fp_dst(n, vd);
            break;
        }
        case OP_VBIT: {
            uint32_t vn = load_fp_op(n->in0, 0);
            uint32_t vm = load_fp_op(n->in1, 1);
            uint32_t vd = dst_fp_reg(n, 0);
            uint32_t opc = (n->aux == 0) ? 0x4E201C00u : (n->aux == 1 ? 0x4EA01C00u : 0x6E201C00u);
            emit32(opc | (vm << 16) | (vn << 5) | vd);
            store_fp_dst(n, vd);
            break;
        }
        case OP_VHSUM: {
            uint32_t vn = load_fp_op(n->in0, 0);
            if (n->aux == VEC_F64x2) {
                uint32_t dd = dst_fp_reg(n, 0);
                emit32(0x7E70D800u | (vn << 5) | dd); /* faddp dd, vn.2d */
                store_fp_dst(n, dd);
            } else if (n->aux == VEC_F32x4) {
                uint32_t sd = dst_fp_reg(n, 0);
                emit32(0x6E20D400u | (vn << 16) | (vn << 5) | 0u); /* faddp v0.4s, vn.4s, vn.4s */
                emit32(0x7E30D800u | (0u << 5) | sd);              /* faddp sd, v0.2s */
                store_fp_dst(n, sd);
            } else if (n->aux == VEC_I32x4) {
                uint32_t rd = dst_int_reg(n, 8);
                emit32(0x4EB1B800u | (vn << 5) | 0u); /* addv s0, vn.4s */
                emit32(0x4E042C00u | (0u << 5) | rd); /* smov rd, v0.s[0] */
                store_int_dst(n, rd);
            } else { /* VEC_I64x2 */
                uint32_t rd = dst_int_reg(n, 8);
                emit32(0x5EF1B800u | (vn << 5) | 0u); /* addp d0, vn.2d */
                emit32(0x9E660000u | (0u << 5) | rd); /* fmov rd, d0 */
                store_int_dst(n, rd);
            }
            break;
        }

        /* --- Bare-Metal Hardware Intrinsics --- */
        case OP_PEEK8: case OP_PEEK32: case OP_PEEK64: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rd = dst_int_reg(n, 8);
            uint32_t opc = (op == OP_PEEK8) ? 0x39400000u : (op == OP_PEEK32 ? 0xB9400000u : 0xF9400000u);
            emit32(opc | (rn << 5) | rd);
            emit32(0xD5033FBFu); /* dmb sy */
            store_int_dst(n, rd);
            break;
        }
        case OP_POKE8: case OP_POKE32: case OP_POKE64: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rm = load_int_op(n->in1, 16);
            uint32_t opc = (op == OP_POKE8) ? 0x39000000u : (op == OP_POKE32 ? 0xB9000000u : 0xF9000000u);
            emit32(0xD5033FBFu); /* dmb sy */
            emit32(opc | (rn << 5) | rm);
            emit32(0xD5033FBFu); /* dmb sy */
            break;
        }
        case OP_TIMER_TICKS: {
            uint32_t rd = dst_int_reg(n, 8);
            emit32(0xD53BE020u | rd); /* mrs rd, CNTPCT_EL0 */
            store_int_dst(n, rd);
            break;
        }
        case OP_TIMER_FREQ: {
            uint32_t rd = dst_int_reg(n, 8);
            emit32(0xD53BE000u | rd); /* mrs rd, CNTFRQ_EL0 */
            store_int_dst(n, rd);
            break;
        }
        case OP_WFI:
            emit32(0xD503207Fu); /* wfi */
            break;
        case OP_POWEROFF:
            a_mov_imm64(0, 0x84000008ULL); /* PSCI SYSTEM_OFF */
            emit32(0xD4000002u);           /* hvc #0 */
            break;
        default:
            /* Every opcode the synthesizer can produce must have a case here. A silent
             * no-op would drop the node's result wire and miscompile downstream uses
             * without any diagnostic (e.g. io_inb()/io_outb() are x86-only). Fail loudly,
             * matching the RV64 and Wasm backends. */
            cf_die(0, "ARM64 backend: unsupported opcode %u in core '%s'",
                   (unsigned)op, core->name);
        }
    }

    /* ---- Epilogue: Restore d8..d15, x19..x28, frame, FP/LR, ret ---- */
    s_lbl_off[s_epi_lbl] = s_off;

    if (!arm_frameless) {
        for (int p = 0; p < s_fp_pairs; p++) {
            uint32_t d1 = ARM_FP_PIN[p * 2];
            uint32_t d2 = ARM_FP_PIN[p * 2 + 1];
            uint32_t imm7 = (s_fp_save_base + (uint32_t)p * 16u) >> 3;
            emit32(0x6D4003E0u | ((imm7 & 0x7Fu) << 15) | (d2 << 10) | d1);
        }
        for (int p = 0; p < s_gpr_pairs; p++) {
            uint32_t r1 = ARM_INT_PIN[p * 2];
            uint32_t r2 = ARM_INT_PIN[p * 2 + 1];
            uint32_t imm7 = (s_gpr_save_base + (uint32_t)p * 16u) >> 3;
            emit32(0xA94003E0u | ((imm7 & 0x7Fu) << 15) | (r2 << 10) | r1);
        }
        if (arm_merged) {
            uint32_t pos_imm7 = (s_frame_size >> 3) & 0x7Fu;
            emit32(0xA8C07BFDu | (pos_imm7 << 15)); /* ldp x29, x30, [sp], #total */
        } else {
            if (s_frame_size > 0) a_add_imm(31, 31, s_frame_size);
            emit32(0xA8C17BFDu); /* ldp x29, x30, [sp], #16 */
        }
    }
    emit32(0xD65F03C0u); /* ret */
}

void cf_bitstream_emit_arm64(void) {
    s_off         = cf_link_active() ? g_cf.jit_base_off : 0;
    s_end         = cf_jit_capacity();
    s_fix_cnt     = 0;
    s_fp_pool_cnt = 0;
    s_reloc_count = 0;

    bool is_bm = (g_cf.cli_flags & CLI_BARE_METAL) != 0;
    uint32_t bm_main_bl = 0, bm_str_patch = 0;

    if (is_bm) {
        s_off = cf_bm_arm64_emit_stub(g_cf.jit_buf, &bm_main_bl, &bm_str_patch);
        if (g_cf.main_core_id < 0) cf_die(0, "--bare-metal requires main() or kmain()");
        s_fixups[s_fix_cnt].patch_off = bm_main_bl;
        s_fixups[s_fix_cnt].kind      = AFIX_CORE_BL26;
        s_fixups[s_fix_cnt].target_id = (uint32_t)g_cf.main_core_id;
        s_fix_cnt++;
    }

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (!g_cf.cores[c].is_defined) continue;
        emit_one_core_arm64(&g_cf.cores[c]);
    }

    /* Emit 8-byte aligned read-only FP constant pool right after executable code */
    uint32_t fp_pool_base = 0;
    if (s_fp_pool_cnt > 0) {
        if (s_off & 4u) emit32(0xD503201Fu); /* nop to 8-byte align */
        fp_pool_base = s_off;
        if (s_off + s_fp_pool_cnt * 8u > s_end) cf_die(0, "ARM64 JIT FP pool overflow");
        memcpy(g_cf.jit_buf + s_off, s_fp_pool, (size_t)s_fp_pool_cnt * 8u);
        s_off += s_fp_pool_cnt * 8u;
    }

    /* Patch all forward branches, calls & FP literal pool loads */
    for (uint32_t i = 0; i < s_fix_cnt; i++) {
        uint32_t poff = s_fixups[i].patch_off;
        if (s_fixups[i].kind == AFIX_CORE_MOV64) {
            uint64_t addr = (is_bm ? 0x40080000ULL : (uint64_t)(uintptr_t)g_cf.jit_buf) +
                            (uint64_t)g_cf.cores[s_fixups[i].target_id].jit_offset;
            for (int k = 0; k < 4; k++) {
                uint32_t insn = 0;
                memcpy(&insn, g_cf.jit_buf + poff + (uint32_t)k * 4u, 4);
                insn |= (uint32_t)((addr >> (k * 16)) & 0xFFFFu) << 5;
                memcpy(g_cf.jit_buf + poff + (uint32_t)k * 4u, &insn, 4);
            }
            continue;
        }
        uint32_t target = 0;
        switch (s_fixups[i].kind) {
        case AFIX_LBL_B26:
        case AFIX_LBL_COND19:  target = s_lbl_off[s_fixups[i].target_id]; break;
        case AFIX_CORE_BL26:   target = g_cf.cores[s_fixups[i].target_id].jit_offset; break;
        case AFIX_CORE_TAIL26: target = g_cf.cores[s_fixups[i].target_id].body_offset; break;
        case AFIX_FP_POOL19:   target = fp_pool_base + s_fixups[i].target_id * 8u; break;
        }
        int32_t delta = ((int32_t)target - (int32_t)poff) >> 2;
        uint32_t insn = 0;
        memcpy(&insn, g_cf.jit_buf + poff, 4);
        if (s_fixups[i].kind == AFIX_LBL_COND19 || s_fixups[i].kind == AFIX_FP_POOL19) {
            insn |= ((uint32_t)delta & 0x7FFFFu) << 5;
        } else {
            insn |= ((uint32_t)delta & 0x03FFFFFFu);
        }
        memcpy(g_cf.jit_buf + poff, &insn, 4);
    }

    /* In bare-metal mode, append g_cf.str_pool and patch str_off */
    if (is_bm) {
        uint32_t str_off = s_off;
        memcpy(g_cf.jit_buf + bm_str_patch, &str_off, 4);
        if (g_cf.str_used > 0) {
            if (s_off + g_cf.str_used > s_end)
                cf_die(0, "ARM64 JIT buffer overflow (string pool)");
            memcpy(g_cf.jit_buf + s_off, g_cf.str_pool, g_cf.str_used);
            s_off = (s_off + g_cf.str_used + 7u) & ~7u;
        }
    }

    g_cf.jit_len = s_off;
}

static const char *object_global_name(uint32_t id, char local[32]) {
    if (!g_cf.globals[id].is_static) return g_cf.globals[id].name;
    snprintf(local, 32, ".Lcf_var_%u", id);
    return local;
}

static uint32_t write_reloc(FILE *out, const ArmReloc *addr) {
    unsigned rd = addr->reg;
    unsigned id = addr->target;
    if (addr->kind == RELOC_CALL) {
        fprintf(out, "\tbl %s\n", g_cf.cores[id].name);
        return 4;
    }
    if (addr->kind == RELOC_ERRNO) {
        fprintf(out, "\tadrp x%u, :gottprel:errno\n"
                     "\tldr x%u, [x%u, :gottprel_lo12:errno]\n"
                     "\tmrs x17, tpidr_el0\n\tadd x%u, x%u, x17\n",
                rd, rd, rd, rd, rd);
        return 16;
    }

    char local[32];
    const char *label;
    uint32_t offset = 0;
    bool got = true;
    switch (addr->kind) {
    case RELOC_EXTERN: label = g_cf.externs[id].name; break;
    case RELOC_PUBLIC_CORE: label = g_cf.cores[id].name; break;
    case RELOC_GLOBAL:
        label = object_global_name(id, local);
        got = !g_cf.globals[id].is_static;
        break;
    default:
        label = addr->kind == RELOC_DATA ? ".Lcf_data" :
                addr->kind == RELOC_STRING ? ".Lcf_strings" : ".Lcf_code";
        offset = addr->kind == RELOC_CORE ? g_cf.cores[id].jit_offset : id;
        got = false;
        break;
    }
    if (got) {
        fprintf(out, "\tadrp x%u, :got:%s\n\tldr x%u, [x%u, :got_lo12:%s]\n",
                rd, label, rd, rd, label);
    } else {
        fprintf(out, "\tadrp x%u, %s+%u\n\tadd x%u, x%u, :lo12:%s+%u\n",
                rd, label, offset, rd, rd, label, offset);
    }
    return 8;
}

static void write_pointer_init(FILE *out, const GlobalInit *init) {
    char local[32];
    unsigned id = init->sym_id;
    const char *label;
    int64_t addend = init->val;
    switch (init->sym_kind) {
    case INIT_CORE:
        label = g_cf.cores[id].name;
        if (g_cf.cores[id].is_static && g_cf.cores[id].is_defined) {
            label = ".Lcf_code";
            addend = g_cf.cores[id].jit_offset;
        }
        break;
    case INIT_GLOBAL: label = object_global_name(cf_global_definition(id), local); break;
    case INIT_EXTERN: label = g_cf.externs[id].name; break;
    default: label = ".Lcf_strings"; break;
    }
    fprintf(out, "\t.xword %s%+lld\n", label, (long long)addend);
}

/* Preserve source order for writes to the same aligned word, including
 * repeated designators. Every supported scalar fits in a single word. */
static int compare_init_word(const void *ap, const void *bp) {
    const GlobalInit *a = *(const GlobalInit *const *)ap;
    const GlobalInit *b = *(const GlobalInit *const *)bp;
    uint32_t wa = a->data_off / 8, wb = b->data_off / 8;
    if (wa != wb) return wa < wb ? -1 : 1;
    return (a > b) - (a < b);
}

static bool write_object_globals(FILE *out) {
    static const GlobalInit *ordered[MAX_GLOB_INITS];
    static const uint8_t sizes[] = {1, 1, 2, 2, 4, 4, 8, 4, 8};
    uint32_t count, next = 0;
    const GlobalInit *inits = cf_global_initializers(&count);
    for (uint32_t i = 0; i < count; i++) ordered[i] = &inits[i];
    qsort(ordered, count, sizeof(ordered[0]), compare_init_word);

    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        const GlobalVar *var = &g_cf.globals[i];
        if (var->replacement) continue;
        uint32_t off = var->data_off, end = off + var->byte_size;
        char local[32];
        const char *name = object_global_name(i, local);
        fputs(next < count && ordered[next]->data_off < end ? "\t.data\n" : "\t.bss\n", out);
        if (!var->is_static) fprintf(out, "\t.globl %s\n", name);
        fprintf(out, "\t.balign %u\n\t.type %s, %%object\n%s:\n",
                (unsigned)cf_type_align(var->type), name, name);

        while (next < count && ordered[next]->data_off < end) {
            uint32_t word = ordered[next]->data_off & ~7u;
            uint32_t stop = word + 8 < end ? word + 8 : end;
            if (off < word) {
                fprintf(out, "\t.zero %u\n", word - off);
                off = word;
            }
            uint8_t bytes[8] = {0};
            const GlobalInit *pointer = NULL;
            do {
                const GlobalInit *init = ordered[next++];
                uint32_t width = sizes[init->mem_kind];
                if (init->data_off < off || width > stop - init->data_off) {
                    fprintf(stderr, "cfabric: invalid initializer layout for '%s'\n", var->name);
                    return false;
                }
                if (init->sym_kind == INIT_VALUE) {
                    for (uint32_t b = 0; b < width; b++)
                        bytes[init->data_off - off + b] = (uint8_t)((uint64_t)init->val >> (b * 8));
                    pointer = NULL;
                } else {
                    memset(bytes, 0, sizeof(bytes));
                    pointer = init;
                }
            } while (next < count && ordered[next]->data_off < stop);
            if (pointer) write_pointer_init(out, pointer);
            else for (uint32_t b = 0; b < stop - off; b++) fprintf(out, "\t.byte %u\n", bytes[b]);
            off = stop;
        }
        if (off < end) fprintf(out, "\t.zero %u\n", end - off);
        fprintf(out, "\t.size %s, %u\n", name, var->byte_size);
    }
    return true;
}

bool cf_arm64_write_hosted_asm(FILE *out) {
    bool object = (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0;
    fputs("\t.text\n\t.p2align 3\n.Lcf_code:\n", out);
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (object ? (!core->is_defined || core->is_static) : (i != (uint32_t)g_cf.main_core_id)) continue;
        fprintf(out, "\t.globl %s\n\t.type %s, %%function\n\t.set %s, .Lcf_code+%u\n",
                core->name, core->name, core->name, core->jit_offset);
    }

    uint32_t next_addr = 0;
    for (uint32_t off = 0; off < g_cf.jit_len;) {
        if (next_addr < s_reloc_count && s_relocs[next_addr].offset == off) {
            off += write_reloc(out, &s_relocs[next_addr++]);
        } else {
            uint32_t word;
            memcpy(&word, g_cf.jit_buf + off, sizeof(word));
            fprintf(out, "\t.inst 0x%08x\n", word);
            off += sizeof(word);
        }
    }

    fputs("\t.section .rodata\n\t.p2align 4\n.Lcf_strings:\n", out);
    for (uint32_t i = 0; i < g_cf.str_used; i++) {
        fputs(i % 16 == 0 ? "\t.byte " : ",", out);
        fprintf(out, "%u", (unsigned)(unsigned char)g_cf.str_pool[i]);
        if (i % 16 == 15 || i + 1 == g_cf.str_used) fputc('\n', out);
    }
    if (object) {
        if (!write_object_globals(out)) return false;
    } else {
        fputs("\t.bss\n\t.p2align 4\n.Lcf_data:\n", out);
        if (g_cf.data_used) fprintf(out, "\t.zero %u\n", g_cf.data_used);
        if (g_cf.init_core_id >= 0) {
            fprintf(out, "\t.section .init_array,\"aw\",%%init_array\n\t.p2align 3\n"
                         "\t.xword .Lcf_code+%u\n", g_cf.cores[g_cf.init_core_id].jit_offset);
        }
    }
    fputs("\t.section .note.GNU-stack,\"\",%progbits\n", out);
    return true;
}
