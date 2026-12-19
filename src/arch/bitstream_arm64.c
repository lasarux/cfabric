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
#ifdef CF_EMBED
#include "embed/embed.h"
#endif
#include "object.h"
#include "frontend/assembly.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

enum ArmFixKind {
    AFIX_LBL_B26 = 0,
    AFIX_LBL_COND19,
    AFIX_LBL_TBZ14,
    AFIX_CORE_BL26,
    AFIX_CORE_B26,
    AFIX_CORE_TAIL26,
    AFIX_CORE_MOV64,
    AFIX_FP_POOL19,
    AFIX_LBL_MOV64,
    AFIX_SWITCH_TBL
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
static ArmFixup *s_fixups;
static size_t s_fix_capacity;
static uint32_t s_fix_cnt;
static CF_SCRATCH(uint32_t, s_lbl_off, MAX_LABELS);
static uint64_t s_fp_pool[ARM_FP_POOL_MAX];
static uint32_t s_fp_pool_cnt;

enum ArmRelocKind {
    RELOC_DATA, RELOC_STRING, RELOC_CORE, RELOC_EXTERN,
    RELOC_GLOBAL, RELOC_PUBLIC_CORE, RELOC_CALL, RELOC_CALL_EXTERN, RELOC_TAIL,
    RELOC_GLOBAL_LDST, RELOC_LABEL, RELOC_TLS, RELOC_EXTERN_TLS,
    RELOC_TLSGD, RELOC_EXTERN_TLSGD, RELOC_TLSDESC, RELOC_EXTERN_TLSDESC
};

typedef struct {
    uint32_t offset;
    uint32_t target;
    uint8_t reg;
    uint8_t kind;
} ArmReloc;

/* Each batch uses bounded IR, but relocations accumulate for the whole object. */
#ifdef CF_EMBED
#define ARM_STATIC_RELOCS 256   /* grown on the heap past that */
#else
#define ARM_STATIC_RELOCS MAX_NODES
#endif
static ArmReloc s_static_relocs[ARM_STATIC_RELOCS];
static ArmReloc *s_relocs = s_static_relocs;
static size_t s_reloc_capacity = ARM_STATIC_RELOCS;
static uint32_t s_reloc_count;

static bool arm64_elf_tls_target(void) {
    return g_cf.target_os == CF_OS_LINUX || cf_target_bsd();
}

/* PIC objects and shared libraries use the general-dynamic TLS model so a
 * library can be dlopen()ed.  OpenBSD's ld.so has no dynamic TLS support. */
static bool arm64_elf_dynamic_tls(void) {
    return arm64_elf_tls_target() &&
           (g_cf.cli_flags & (CLI_SHARED | CLI_PIC)) != 0 &&
           g_cf.target_os != CF_OS_OPENBSD;
}

static uint32_t arm64_add_fp_pool(uint64_t val, uint32_t start) {
    for (uint32_t i = start; i < s_fp_pool_cnt; i++) {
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
static uint32_t s_vararg_stack;   /* bytes sp is lowered for Darwin variadic args */
/* Windows: the core calls va_start, so its prologue homes x0-x7 in the 64
 * bytes just below the stack arguments, for va_arg to walk on into them. */
static bool     s_win_va_home;
/* Windows frames too large for one stp: allocated by sub, laid out as merged
 * frames are, with the {x29, x30} record at the bottom. */
static bool     s_win_split;
static uint32_t s_frame_size;
static bool     s_dynamic_stack;
static int      s_gpr_pairs;
static int      s_fp_pairs;
static uint32_t s_epi_lbl;

/* ARM64 pinned Flip-Flop register mapping (matches pnr.c) */
static const uint8_t ARM_INT_PIN[10] = { 19,20,21,22,23,24,25,26,27,28 };
static const uint8_t ARM_FP_PIN[8]   = { 8,9,10,11,12,13,14,15 };

static inline void arm64_reserve_output(uint32_t bytes, const char *failure) {
    if (s_off <= s_end && bytes <= s_end - s_off) return;
    s_end = cf_grow_object_buffer(s_off, bytes);
    if (s_off > s_end || bytes > s_end - s_off) cf_die(0, "%s", failure);
}

static inline void emit32(uint32_t insn) {
    arm64_reserve_output(4, "ARM64 JIT buffer overflow");
    memcpy(g_cf.jit_buf + s_off, &insn, 4);
    s_off += 4;
}

static void record_fixup(uint32_t offset, uint32_t kind, uint32_t target_id) {
    if (s_fix_cnt == s_fix_capacity) {
        size_t capacity = s_fix_capacity ? 2 * s_fix_capacity : 1024;
        ArmFixup *fixups = realloc(s_fixups, capacity * sizeof(*fixups));
        if (!fixups) cf_die(0, "cannot grow ARM64 fixup table");
        s_fixups = fixups;
        s_fix_capacity = capacity;
    }
    s_fixups[s_fix_cnt++] = (ArmFixup){offset, kind, target_id};
}

static void add_fixup(uint32_t kind, uint32_t target_id) {
    record_fixup(s_off, kind, target_id);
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

static uint32_t arm64_ccmp_true_nzcv(uint32_t cc) {
    switch (cc) {
    case 0x0: /* EQ */
    case 0x9: /* LS */
    case 0xD: /* LE */ return 0x4u; /* Z=1 */
    case 0x2: /* HS */
    case 0x8: /* HI */ return 0x2u; /* C=1 */
    case 0xB: /* LT */ return 0x8u; /* N=1 */
    default:           return 0x0u; /* NE, LO, GE, GT */
    }
}

static uint32_t arm64_next_live(const IPCore *core, uint32_t pos,
                                const uint8_t *skip_emit, bool skip_zero_store_const) {
    for (uint32_t j = pos + 1u; j < core->end_node; j++) {
        const Node *nj = &g_cf.nodes[j];
        if ((nj->flags & FLAG_DEAD) || skip_emit[j] || nj->op == OP_NOP) continue;
        if (skip_zero_store_const && nj->op == OP_CONST && !(nj->flags & FLAG_FLOAT) &&
            g_cf.consts[nj->imm] == 0 && cf_pnr_arm_int_store_only(j)) {
            continue;
        }
        return j;
    }
    return core->end_node;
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

static void patch_arm_branch(const ArmFixup *fixup, uint32_t target);

static void reserve_relocations(uint32_t required) {
    if (required <= s_reloc_capacity) return;
    if (!g_cf.allow_buffer_growth) cf_die(0, "too many ARM64 relocations (use --grow-buffers)");
    size_t capacity = s_reloc_capacity;
    while (capacity < required) {
        if (capacity > SIZE_MAX / 2 / sizeof(*s_relocs)) cf_die(0, "too many ARM64 relocations");
        capacity *= 2;
    }
    bool first_growth = s_relocs == s_static_relocs;
    ArmReloc *table = realloc(first_growth ? NULL : s_relocs, capacity * sizeof(*table));
    if (!table) cf_die(0, "cannot grow ARM64 relocation table");
    if (first_growth) memcpy(table, s_static_relocs, s_reloc_count * sizeof(*table));
    s_relocs = table;
    s_reloc_capacity = capacity;
}

#ifdef CF_EMBED
#define ARM_PTRAUTH() (cf_embed_arm64_ptrauth() != 0)
#else
#define ARM_PTRAUTH() false
#endif
/* An ArmReloc register flag: a paciza of the register follows the pair. */
#define ARM_RELOC_PAC 0x40u

static void a_reloc(uint32_t rd, enum ArmRelocKind kind, uint32_t target) {
    reserve_relocations(s_reloc_count + 1);
    s_relocs[s_reloc_count++] = (ArmReloc){s_off, target, (uint8_t)rd, (uint8_t)kind};

    /* Reserve the same instruction widths as the linker expressions below.
     * Internal branch and literal-pool displacements stay valid as written. */
    if (kind == RELOC_CALL || kind == RELOC_CALL_EXTERN) {
        emit32(0x94000000u); /* bl */
        return;
    }
    if (kind == RELOC_TAIL) {
        emit32(0x14000000u); /* b */
        return;
    }
    if (kind == RELOC_GLOBAL_LDST) {
        emit32(0x90000010u); /* adrp x16, #0; caller emits ldr/str [x16] next */
        return;
    }
    if (kind == RELOC_TLSDESC || kind == RELOC_EXTERN_TLSDESC) {
        emit32(0x90000000u | rd);             /* adrp x0, desc */
        emit32(0xF9400001u | (rd << 5));      /* ldr x1, [x0] */
        emit32(0x91000000u | (rd << 5) | rd); /* add x0, x0, #0 */
        emit32(0xD63F0020u);                  /* blr x1 */
        return;
    }
    emit32(0x90000000u | rd);       /* adrp */
    emit32(0x91000000u | (rd << 5) | rd); /* replaced by add or ldr */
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

/* Fixed slots use x29 in functions where alloca moves SP. Outgoing arguments
 * still start at the actual SP. */
#define A_LDR_X 0xF9400000u
#define A_STR_X 0xF9000000u
#define A_LDR_D 0xFD400000u
#define A_STR_D 0xFD000000u
/* 128-bit forms.  imm12 is scaled by 16, not 8, so they need their own
 * address helper; a spilled vector slot or wire is 16 bytes, never 8. */
#define A_LDR_Q 0x3DC00000u
#define A_STR_Q 0x3D800000u

static uint32_t a_frame_base(void) {
    return s_dynamic_stack ? 29u : 31u;
}

/* With a dynamic stack x29 is the frame's top, or on Windows its bottom,
 * where the {x29, x30} record is. */
static int32_t a_frame_offset(uint32_t offset, uint32_t outgoing) {
    if (s_dynamic_stack) return (int32_t)offset - (cf_target_windows() ? 0 : (int32_t)s_frame_size);
    return (int32_t)(offset + outgoing);
}

static void a_stack_mem(uint32_t op, uint32_t reg, uint32_t base, int32_t off) {
    if (off >= 0 && !(off & 7) && (off >> 3) <= 4095) {
        op |= (uint32_t)(off >> 3) << 10;
    } else if (base == 29 && off >= -256 && off <= 255) {
        op = (op & ~0x01000000u) | (((uint32_t)off & 0x1FFu) << 12);
    } else if (base == 29) {
        /* LR is saved in this frame. Keep the emitter's x16/x17 temporaries live. */
        a_mov_imm64(30, (uint64_t)(int64_t)off);
        emit32(0x8B000000u | (30u << 16) | (base << 5) | 30u);
        base = 30;
    } else {
        a_add_imm(16, base, (uint32_t)off);
        base = 16;
    }
    emit32(op | (base << 5) | reg);
}

/* 128-bit stack access: same shape as a_stack_mem, but imm12 is scaled by 16. */
static void a_stack_mem_q(uint32_t op, uint32_t reg, uint32_t base, int32_t off) {
    if (off >= 0 && !(off & 15) && (off >> 4) <= 4095) {
        op |= (uint32_t)(off >> 4) << 10;
    } else {
        a_mov_imm64(16, (uint64_t)(int64_t)off);
        emit32(0x8B000000u | (16u << 16) | (base << 5) | 16u); /* add x16, base, x16 */
        base = 16;
    }
    emit32(op | (base << 5) | reg);
}

static void a_frame_mem_q(uint32_t op, uint32_t reg, uint32_t off, uint32_t outgoing) {
    a_stack_mem_q(op, reg, a_frame_base(), a_frame_offset(off, outgoing));
}

/* Which values are 128 bits wide.  A spilled vector needs LDR/STR Q (16 bytes)
 * rather than LDR/STR D (8): the D form silently drops the upper lane, so a
 * spilled vector slot or wire used to read garbage instead of its own value. */
static bool arm_op_is_vec(uint8_t op) {
    return op == OP_VLOAD || op == OP_VSPLAT || op == OP_VADD || op == OP_VSUB ||
           op == OP_VMUL || op == OP_VFMA || op == OP_VBIT || op == OP_VMIN ||
           op == OP_VMAX || op == OP_VCMPEQZ || op == OP_VPADAL;
}

static void a_frame_mem(uint32_t op, uint32_t reg, uint32_t off, uint32_t outgoing) {
    a_stack_mem(op, reg, a_frame_base(), a_frame_offset(off, outgoing));
}

static void a_frame_addr(uint32_t reg, uint32_t off, uint32_t outgoing) {
    int32_t offset = a_frame_offset(off, outgoing);
    if (offset < 0) a_sub_imm(reg, a_frame_base(), (uint32_t)-offset);
    else a_add_imm(reg, a_frame_base(), (uint32_t)offset);
}

/* Emit typed memory load/store (base_reg, optional idx_reg, scale 0..3, byte offset) */
static void emit_arm_mem_op(bool is_store, uint8_t mk, uint32_t val_reg,
                             uint32_t base_reg, uint16_t idx_w, uint8_t scale, int32_t off);

/* Load operand wire into GPR (returns register id; uses scratch if spilled) */
static uint32_t load_int_op(uint16_t w, uint32_t scratch) {
    Node *n = &g_cf.nodes[w];
    if (n->reg == REG_SPILLED) {
        if (g_cf_remat[w]) {
            if (n->op == OP_CONST) {
                a_mov_imm64(scratch, (uint64_t)g_cf.consts[n->imm]);
                return scratch;
            }
            /* PnR marked this as a single-use constant-offset load: re-execute
             * it into the consumer's scratch instead of a frame round-trip.
             * Fold the STACK_ADDR base and the field offset into one frame
             * displacement: no base register is needed, so two remat operands
             * of one instruction cannot clobber each other. */
            const Node *b = &g_cf.nodes[n->in0];
            uint8_t mk = MEM_AUX_KIND(n->aux);
            /* a_frame_mem fixes the immediate scale at 8 bytes, which is wrong
             * for sub-word loads, so materialise the address and let
             * emit_arm_mem_op apply the kind's own scale.  The outgoing
             * displacement keeps this correct while a variadic call has sp
             * lowered for its stack arguments. */
            a_frame_addr(scratch, s_local_mem_base + (uint32_t)b->imm + (uint32_t)n->imm, s_vararg_stack);
            emit_arm_mem_op(false, mk, scratch, scratch, WIRE_NONE, 0, 0);
            return scratch;
        }
        a_frame_mem(A_LDR_X, scratch, s_spill_base + (uint32_t)n->next * 8u, 0);
        return scratch;
    }
    return n->reg;
}

/* Load operand wire into FP reg d0..d31 (returns d-reg number 0..31) */
static uint32_t load_fp_op(uint16_t w, uint32_t scratch_d) {
    Node *n = &g_cf.nodes[w];
    if (n->reg == REG_SPILLED) {
        uint32_t off = s_spill_base + (uint32_t)n->next * 8u;
        if (arm_op_is_vec(n->op)) a_frame_mem_q(A_LDR_Q, scratch_d, off, 0);
        else                      a_frame_mem(A_LDR_D, scratch_d, off, 0);
        return scratch_d;
    }
    return REG_FP_NUM(n->reg);
}

static uint32_t dst_int_reg(const Node *n, uint32_t scratch) {
    return (n->reg == REG_SPILLED) ? scratch : n->reg;
}

static void store_int_dst(const Node *n, uint32_t r) {
    if (n->reg == REG_SPILLED) {
        a_frame_mem(A_STR_X, r, s_spill_base + (uint32_t)n->next * 8u, 0);
    }
}

/* Works in x16, with the modifier in x17.  An authentication checks its
 * result as arm64e code without FEAT_FPAC does: a failed one leaves bits
 * that stripping clears, and traps with BRK #0xc470 + key. */
static void emit_arm64_ptrauth(const Node *n) {
    uint32_t operation = (uint32_t)n->imm & 15u, key = ((uint32_t)n->imm >> 4) & 3u;
    uint32_t strip = (key < 2 ? 0xDAC143E0u : 0xDAC147E0u); /* xpaci / xpacd */
    if (n->in1 != WIRE_NONE) {
        uint32_t modifier = load_int_op(n->in1, 17);
        if (modifier != 17) a_mov_reg(17, modifier);
    }
    uint32_t value = load_int_op(n->in0, 16);
    if (value != 16) a_mov_reg(16, value);
    switch (operation) {
    case PTRAUTH_SIGN:
        emit32(0xDAC10000u | (key << 10) | (17u << 5) | 16u); /* pac{ia,ib,da,db} x16, x17 */
        break;
    case PTRAUTH_AUTH:
        emit32(0xDAC11000u | (key << 10) | (17u << 5) | 16u); /* aut{ia,ib,da,db} x16, x17 */
        emit32(0xAA1003F1u);                                  /* mov x17, x16 */
        emit32(strip | 17u);                                  /* xpac x17 */
        emit32(0xEB11021Fu);                                  /* cmp x16, x17 */
        emit32(0x54000040u);                                  /* b.eq 1f */
        emit32(0xD4200000u | ((0xC470u + key) << 5));         /* brk #0xc470 + key */
        break;                                                /* 1: */
    case PTRAUTH_STRIP:
        emit32(strip | 16u);
        break;
    case PTRAUTH_SIGN_GENERIC:
        emit32(0x9AC03000u | (17u << 16) | (16u << 5) | 16u); /* pacga x16, x16, x17 */
        break;
    }
    uint32_t rd = dst_int_reg(n, 16);
    if (rd != 16) a_mov_reg(rd, 16);
    store_int_dst(n, rd);
}

static uint32_t dst_fp_reg(const Node *n, uint32_t scratch_d) {
    return (n->reg == REG_SPILLED) ? scratch_d : (uint32_t)REG_FP_NUM(n->reg);
}

static void store_fp_dst(const Node *n, uint32_t d) {
    if (n->reg == REG_SPILLED) {
        uint32_t off = s_spill_base + (uint32_t)n->next * 8u;
        if (arm_op_is_vec(n->op)) a_frame_mem_q(A_STR_Q, d, off, 0);
        else                      a_frame_mem(A_STR_D, d, off, 0);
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

static bool arm64_is_ror32_node(const Node *n) {
    if (!n || n->op != OP_OR || (n->flags & FLAG_FLOAT) ||
        n->in0 == WIRE_NONE || n->in1 == WIRE_NONE) {
        return false;
    }
    const Node *na = &g_cf.nodes[n->in0];
    const Node *nb = &g_cf.nodes[n->in1];
    while (na->op == OP_UXTW && na->in0 != WIRE_NONE) na = &g_cf.nodes[na->in0];
    while (nb->op == OP_UXTW && nb->in0 != WIRE_NONE) nb = &g_cf.nodes[nb->in0];
    bool a_shl = (na->op == OP_SHL || na->op == OP_SHL_IMM);
    bool b_shl = (nb->op == OP_SHL || nb->op == OP_SHL_IMM);
    bool a_lsr = (na->op == OP_LSR || na->op == OP_LSR_IMM);
    bool b_lsr = (nb->op == OP_LSR || nb->op == OP_LSR_IMM);
    const Node *shl_n = NULL, *lsr_n = NULL;
    if (a_shl && b_lsr) { shl_n = na; lsr_n = nb; }
    else if (b_shl && a_lsr) { shl_n = nb; lsr_n = na; }
    else return false;
    if (shl_n->in0 == WIRE_NONE || lsr_n->in0 == WIRE_NONE) return false;
    int s_src = shl_n->in0, l_src = lsr_n->in0;
    while (g_cf.nodes[s_src].op == OP_UXTW && g_cf.nodes[s_src].in0 != WIRE_NONE)
        s_src = g_cf.nodes[s_src].in0;
    while (g_cf.nodes[l_src].op == OP_UXTW && g_cf.nodes[l_src].in0 != WIRE_NONE)
        l_src = g_cf.nodes[l_src].in0;
    if (s_src != l_src) return false;
    int64_t shl_amt = -1, lsr_amt = -1;
    if (shl_n->op == OP_SHL_IMM) shl_amt = (int64_t)(shl_n->aux & 63u);
    else if (shl_n->in1 != WIRE_NONE && g_cf.nodes[shl_n->in1].op == OP_CONST)
        shl_amt = g_cf.nodes[shl_n->in1].imm;
    if (lsr_n->op == OP_LSR_IMM) lsr_amt = (int64_t)(lsr_n->aux & 63u);
    else if (lsr_n->in1 != WIRE_NONE && g_cf.nodes[lsr_n->in1].op == OP_CONST)
        lsr_amt = g_cf.nodes[lsr_n->in1].imm;
    return shl_amt >= 1 && shl_amt <= 31 && lsr_amt >= 1 && lsr_amt <= 31 &&
           (shl_amt + lsr_amt) == 32;
}

static uint16_t arm64_unwrap_u32(uint16_t w) {
    while (w != WIRE_NONE &&
           (g_cf.nodes[w].op == OP_UXTW || g_cf.nodes[w].op == OP_COPY) &&
           g_cf.nodes[w].in0 != WIRE_NONE) {
        w = g_cf.nodes[w].in0;
    }
    return w;
}

static bool arm64_const_eq(uint16_t w, uint64_t val) {
    if (w == WIRE_NONE || g_cf.nodes[w].op != OP_CONST) return false;
    int32_t ci = g_cf.nodes[w].imm;
    return ci >= 0 && (uint32_t)ci < g_cf.const_count &&
           (uint64_t)g_cf.consts[ci] == val;
}

static void arm64_skip_bswap_tree(uint16_t w, uint16_t stop_src, uint32_t start, uint32_t cur_k,
                                  const uint16_t *uses, uint8_t *skip) {
    if (w == WIRE_NONE || w == stop_src || w < start || w >= cur_k) return;
    if (uses[w] != 1) return;
    const Node *n = &g_cf.nodes[w];
    if (n->op != OP_OR && n->op != OP_AND && n->op != OP_AND_IMM &&
        n->op != OP_SHL_IMM && n->op != OP_LSR_IMM &&
        n->op != OP_UXTW && n->op != OP_COPY) return;
    skip[w] = 1;
    arm64_skip_bswap_tree(n->in0, stop_src, start, cur_k, uses, skip);
    if (n->op == OP_OR || n->op == OP_AND)
        arm64_skip_bswap_tree(n->in1, stop_src, start, cur_k, uses, skip);
}

static bool arm64_and_mask_eq(uint16_t w, uint64_t val, uint16_t *out_in0) {
    if (w == WIRE_NONE) return false;
    const Node *n = &g_cf.nodes[w];
    if (n->op == OP_AND && arm64_const_eq(n->in1, val)) {
        *out_in0 = n->in0;
        return true;
    }
    if (n->op == OP_AND_IMM && n->imm >= 0 && (uint32_t)n->imm < g_cf.const_count &&
        (uint64_t)g_cf.consts[n->imm] == val) {
        *out_in0 = n->in0;
        return true;
    }
    return false;
}

/* Keep the actual input wire shared by the four terms. An earlier
 * UXTW or COPY can own the only live register for that value. */
static bool arm64_match_bswap32_term(uint16_t w, uint16_t *out_src, unsigned *out_mask) {
    w = arm64_unwrap_u32(w);
    if (w == WIRE_NONE) return false;
    const Node *n = &g_cf.nodes[w];
    uint16_t src = WIRE_NONE;
    /* Term 0: (x & 0xff) << 24 */
    if (n->op == OP_SHL_IMM && (n->aux & 63u) == 24u) {
        if (arm64_and_mask_eq(arm64_unwrap_u32(n->in0), 0xFFULL, &src)) {
            *out_src = src;
            *out_mask |= 1u;
            return true;
        }
    }
    /* Term 1: (x & 0xff00) << 8 */
    if (n->op == OP_SHL_IMM && (n->aux & 63u) == 8u) {
        if (arm64_and_mask_eq(arm64_unwrap_u32(n->in0), 0xFF00ULL, &src)) {
            *out_src = src;
            *out_mask |= 2u;
            return true;
        }
    }
    /* Term 2: (x >> 8) & 0xff00 */
    if (arm64_and_mask_eq(w, 0xFF00ULL, &src)) {
        uint16_t s = arm64_unwrap_u32(src);
        if (s != WIRE_NONE && g_cf.nodes[s].op == OP_LSR_IMM && (g_cf.nodes[s].aux & 63u) == 8u) {
            *out_src = g_cf.nodes[s].in0;
            *out_mask |= 4u;
            return true;
        }
    }
    /* Term 3: x >> 24 */
    if (n->op == OP_LSR_IMM && (n->aux & 63u) == 24u) {
        *out_src = n->in0;
        *out_mask |= 8u;
        return true;
    }
    return false;
}

static bool arm64_match_bswap32(const Node *n, uint16_t *out_src) {
    if (n->op != OP_OR || n->in0 == WIRE_NONE || n->in1 == WIRE_NONE) return false;
    uint16_t terms[4];
    int nt = 0;
    uint16_t stack[8];
    int sp = 0;
    stack[sp++] = n->in0;
    stack[sp++] = n->in1;
    while (sp > 0) {
        uint16_t cur = arm64_unwrap_u32(stack[--sp]);
        if (cur == WIRE_NONE) return false;
        const Node *cn = &g_cf.nodes[cur];
        if (cn->op == OP_OR && cn->in0 != WIRE_NONE && cn->in1 != WIRE_NONE && nt + sp < 6) {
            stack[sp++] = cn->in0;
            stack[sp++] = cn->in1;
        } else {
            if (nt >= 4) return false;
            terms[nt++] = cur;
        }
    }
    if (nt != 4) return false;
    unsigned mask = 0;
    uint16_t src = WIRE_NONE;
    for (int t = 0; t < 4; t++) {
        uint16_t ts = WIRE_NONE;
        if (!arm64_match_bswap32_term(terms[t], &ts, &mask) || ts == WIRE_NONE) return false;
        if (src == WIRE_NONE) src = ts;
        else if (src != ts) return false;
    }
    if (mask != 0xFu) return false;
    *out_src = src;
    return true;
}

static bool arm64_match_bswap64_term(uint16_t w, uint16_t *out_src, unsigned *out_mask) {
    if (w == WIRE_NONE) return false;
    const Node *n = &g_cf.nodes[w];
    if (n->op == OP_COPY && n->in0 != WIRE_NONE) return arm64_match_bswap64_term(n->in0, out_src, out_mask);
    uint16_t src = WIRE_NONE;
    /* High byte: (x & 0xff) << 56 */
    if (n->op == OP_SHL_IMM && (n->aux & 63u) == 56u) {
        if (arm64_and_mask_eq(n->in0, 0xFFULL, &src)) {
            *out_src = src; *out_mask |= 1u << 0; return true;
        }
    }
    /* (x & 0xff00) << 40 */
    if (n->op == OP_SHL_IMM && (n->aux & 63u) == 40u) {
        if (arm64_and_mask_eq(n->in0, 0xFF00ULL, &src)) {
            *out_src = src; *out_mask |= 1u << 1; return true;
        }
    }
    /* (x & 0xff0000) << 24 */
    if (n->op == OP_SHL_IMM && (n->aux & 63u) == 24u) {
        if (arm64_and_mask_eq(n->in0, 0xFF0000ULL, &src)) {
            *out_src = src; *out_mask |= 1u << 2; return true;
        }
    }
    /* (x & 0xff000000) << 8 */
    if (n->op == OP_SHL_IMM && (n->aux & 63u) == 8u) {
        if (arm64_and_mask_eq(n->in0, 0xFF000000ULL, &src)) {
            *out_src = src; *out_mask |= 1u << 3; return true;
        }
    }
    /* (x >> 8) & 0xff000000 */
    if ((n->op == OP_AND && n->in1 != WIRE_NONE && g_cf.nodes[n->in1].op == OP_CONST &&
         g_cf.nodes[n->in1].imm >= 0 && (uint32_t)g_cf.nodes[n->in1].imm < g_cf.const_count) ||
        (n->op == OP_AND_IMM && n->imm >= 0 && (uint32_t)n->imm < g_cf.const_count)) {
        uint64_t mask = (n->op == OP_AND_IMM) ? (uint64_t)g_cf.consts[n->imm]
                                              : (uint64_t)g_cf.consts[g_cf.nodes[n->in1].imm];
        uint16_t s = n->in0;
        if (s != WIRE_NONE && g_cf.nodes[s].op == OP_LSR_IMM) {
            uint32_t sh = g_cf.nodes[s].aux & 63u;
            if (mask == 0xFF000000ULL && sh == 8u)  { *out_src = g_cf.nodes[s].in0; *out_mask |= 1u << 4; return true; }
            if (mask == 0xFF0000ULL   && sh == 24u) { *out_src = g_cf.nodes[s].in0; *out_mask |= 1u << 5; return true; }
            if (mask == 0xFF00ULL     && sh == 40u) { *out_src = g_cf.nodes[s].in0; *out_mask |= 1u << 6; return true; }
        }
    }
    /* x >> 56 */
    if (n->op == OP_LSR_IMM && (n->aux & 63u) == 56u) {
        *out_src = n->in0; *out_mask |= 1u << 7; return true;
    }
    return false;
}

static bool arm64_match_bswap64(const Node *n, uint16_t *out_src) {
    if (n->op != OP_OR || n->in0 == WIRE_NONE || n->in1 == WIRE_NONE) return false;
    uint16_t terms[8];
    int nt = 0;
    uint16_t stack[16];
    int sp = 0;
    stack[sp++] = n->in0;
    stack[sp++] = n->in1;
    while (sp > 0) {
        uint16_t cur = stack[--sp];
        if (cur == WIRE_NONE) return false;
        while (g_cf.nodes[cur].op == OP_COPY && g_cf.nodes[cur].in0 != WIRE_NONE)
            cur = g_cf.nodes[cur].in0;
        const Node *cn = &g_cf.nodes[cur];
        if (cn->op == OP_OR && cn->in0 != WIRE_NONE && cn->in1 != WIRE_NONE && nt + sp < 14) {
            stack[sp++] = cn->in0;
            stack[sp++] = cn->in1;
        } else {
            if (nt >= 8) return false;
            terms[nt++] = cur;
        }
    }
    if (nt != 8) return false;
    unsigned mask = 0;
    uint16_t src = WIRE_NONE;
    for (int t = 0; t < 8; t++) {
        uint16_t ts = WIRE_NONE;
        if (!arm64_match_bswap64_term(terms[t], &ts, &mask) || ts == WIRE_NONE) return false;
        if (src == WIRE_NONE) src = ts;
        else if (src != ts) return false;
    }
    if (mask != 0xFFu) return false;
    *out_src = src;
    return true;
}

static bool arm64_ld_base_idx(uint16_t ld_w, uint16_t *out_base, uint16_t *out_idx_base, int64_t *out_delta) {
    if (ld_w == WIRE_NONE) return false;
    const Node *ln = &g_cf.nodes[ld_w];
    if (ln->op != OP_MEM_LD || cf_mem_is_volatile(ln)) return false;
    if (MEM_AUX_KIND(ln->aux) != MEM_U8 || MEM_AUX_SCALE(ln->aux) != 0) return false;
    if (ln->in0 == WIRE_NONE || ln->in1 == WIRE_NONE) return false;
    *out_base = ln->in0;
    const Node *ix = &g_cf.nodes[ln->in1];
    if (ix->op == OP_ADD_IMM && ix->in0 != WIRE_NONE) {
        *out_idx_base = ix->in0;
        *out_delta = (int64_t)ix->imm + (int64_t)ln->imm;
    } else {
        *out_idx_base = ln->in1;
        *out_delta = (int64_t)ln->imm;
    }
    return true;
}

static bool arm64_match_lebe32_load(const Node *n, uint16_t *out_base,
                                    uint16_t *out_idx, int64_t *out_off0,
                                    bool *out_be, bool *out_ok_skip,
                                    uint16_t skip_out[16], int *out_nskip) {
    if (n->op != OP_OR || n->in0 == WIRE_NONE || n->in1 == WIRE_NONE) return false;
    uint16_t terms[4];
    int nt = 0;
    uint16_t stack[8];
    int sp = 0;
    int nsk = 0;
    stack[sp++] = n->in0;
    stack[sp++] = n->in1;
    while (sp > 0) {
        uint16_t cur = stack[--sp];
        while (cur != WIRE_NONE &&
               (g_cf.nodes[cur].op == OP_UXTW || g_cf.nodes[cur].op == OP_COPY) &&
               g_cf.nodes[cur].in0 != WIRE_NONE) {
            if (nsk < 16) skip_out[nsk++] = cur;
            cur = g_cf.nodes[cur].in0;
        }
        if (cur == WIRE_NONE) return false;
        const Node *cn = &g_cf.nodes[cur];
        if (cn->op == OP_OR && cn->in0 != WIRE_NONE && cn->in1 != WIRE_NONE && nt + sp < 6) {
            if (nsk < 16) skip_out[nsk++] = cur;
            stack[sp++] = cn->in0;
            stack[sp++] = cn->in1;
        } else {
            if (nt >= 4) return false;
            terms[nt++] = cur;
        }
    }
    if (nt != 4) return false;

    uint16_t base = WIRE_NONE, idx = WIRE_NONE;
    int64_t deltas[4] = {0};
    int shifts[4] = {0};
    for (int t = 0; t < 4; t++) {
        uint16_t tw = terms[t];
        const Node *tn = &g_cf.nodes[tw];
        uint16_t ld_w = tw;
        int sh = 0;
        if (tn->op == OP_SHL_IMM && tn->in0 != WIRE_NONE) {
            sh = (int)(tn->aux & 63u);
            if (sh != 8 && sh != 16 && sh != 24) return false;
            if (nsk < 16) skip_out[nsk++] = tw;
            ld_w = arm64_unwrap_u32(tn->in0);
        }
        if (ld_w == WIRE_NONE) return false;
        uint16_t tb = WIRE_NONE, ti = WIRE_NONE;
        int64_t td = 0;
        if (!arm64_ld_base_idx(ld_w, &tb, &ti, &td)) return false;
        if (t == 0) { base = tb; idx = ti; }
        else if (tb != base || ti != idx) return false;
        deltas[t] = td;
        shifts[t] = sh;
        if (nsk < 16) skip_out[nsk++] = ld_w;
        if (g_cf.nodes[g_cf.nodes[ld_w].in1].op == OP_ADD_IMM && nsk < 16) {
            skip_out[nsk++] = g_cf.nodes[ld_w].in1;
        }
    }
    int64_t min_d = deltas[0];
    for (int t = 1; t < 4; t++) if (deltas[t] < min_d) min_d = deltas[t];
    if (min_d < 0 || min_d > 4088) return false;
    bool is_le = true, is_be = true;
    unsigned seen = 0;
    for (int t = 0; t < 4; t++) {
        int64_t rel = deltas[t] - min_d;
        if (rel < 0 || rel > 3) return false;
        seen |= (1u << (unsigned)rel);
        if (shifts[t] != (int)(rel * 8)) is_le = false;
        if (shifts[t] != (int)((3 - rel) * 8)) is_be = false;
    }
    if (seen != 0xFu || (!is_le && !is_be)) return false;
    *out_base = base;
    *out_idx = idx;
    *out_off0 = min_d;
    *out_be = is_be;
    if (out_ok_skip) *out_ok_skip = true;
    if (out_nskip) *out_nskip = nsk;
    return true;
}

static bool arm64_match_lebe64_load(const Node *n, uint16_t *out_base,
                                    uint16_t *out_idx, int64_t *out_off0,
                                    bool *out_be, uint16_t skip_out[32], int *out_nskip) {
    if (n->op != OP_OR || n->in0 == WIRE_NONE || n->in1 == WIRE_NONE) return false;
    uint16_t terms[8];
    int nt = 0;
    uint16_t stack[16];
    int sp = 0;
    int nsk = 0;
    stack[sp++] = n->in0;
    stack[sp++] = n->in1;
    while (sp > 0) {
        uint16_t cur = stack[--sp];
        while (cur != WIRE_NONE && g_cf.nodes[cur].op == OP_COPY &&
               g_cf.nodes[cur].in0 != WIRE_NONE) {
            if (nsk < 32) skip_out[nsk++] = cur;
            cur = g_cf.nodes[cur].in0;
        }
        if (cur == WIRE_NONE) return false;
        const Node *cn = &g_cf.nodes[cur];
        if (cn->op == OP_OR && cn->in0 != WIRE_NONE && cn->in1 != WIRE_NONE && nt + sp < 14) {
            if (nsk < 32) skip_out[nsk++] = cur;
            stack[sp++] = cn->in0;
            stack[sp++] = cn->in1;
        } else {
            if (nt >= 8) return false;
            terms[nt++] = cur;
        }
    }
    if (nt != 8) return false;

    uint16_t base = WIRE_NONE, idx = WIRE_NONE;
    int64_t deltas[8] = {0};
    int shifts[8] = {0};
    for (int t = 0; t < 8; t++) {
        uint16_t tw = terms[t];
        const Node *tn = &g_cf.nodes[tw];
        uint16_t ld_w = tw;
        int sh = 0;
        if (tn->op == OP_SHL_IMM && tn->in0 != WIRE_NONE) {
            sh = (int)(tn->aux & 63u);
            if (sh != 8 && sh != 16 && sh != 24 && sh != 32 && sh != 40 && sh != 48 && sh != 56)
                return false;
            if (nsk < 32) skip_out[nsk++] = tw;
            ld_w = tn->in0;
            while (ld_w != WIRE_NONE &&
                   (g_cf.nodes[ld_w].op == OP_COPY || g_cf.nodes[ld_w].op == OP_UXTW) &&
                   g_cf.nodes[ld_w].in0 != WIRE_NONE) {
                if (nsk < 32) skip_out[nsk++] = ld_w;
                ld_w = g_cf.nodes[ld_w].in0;
            }
        }
        if (ld_w == WIRE_NONE) return false;
        uint16_t tb = WIRE_NONE, ti = WIRE_NONE;
        int64_t td = 0;
        if (!arm64_ld_base_idx(ld_w, &tb, &ti, &td)) return false;
        if (t == 0) { base = tb; idx = ti; }
        else if (tb != base || ti != idx) return false;
        deltas[t] = td;
        shifts[t] = sh;
        if (nsk < 32) skip_out[nsk++] = ld_w;
        if (g_cf.nodes[g_cf.nodes[ld_w].in1].op == OP_ADD_IMM && nsk < 32) {
            skip_out[nsk++] = g_cf.nodes[ld_w].in1;
        }
    }
    int64_t min_d = deltas[0];
    for (int t = 1; t < 8; t++) if (deltas[t] < min_d) min_d = deltas[t];
    if (min_d < 0 || min_d > 4088) return false;
    bool is_le = true, is_be = true;
    unsigned seen = 0;
    for (int t = 0; t < 8; t++) {
        int64_t rel = deltas[t] - min_d;
        if (rel < 0 || rel > 7) return false;
        seen |= (1u << (unsigned)rel);
        if (shifts[t] != (int)(rel * 8)) is_le = false;
        if (shifts[t] != (int)((7 - rel) * 8)) is_be = false;
    }
    if (seen != 0xFFu || (!is_le && !is_be)) return false;
    *out_base = base;
    *out_idx = idx;
    *out_off0 = min_d;
    *out_be = is_be;
    if (out_nskip) *out_nskip = nsk;
    return true;
}

static bool arm64_is_fp_zero(uint16_t w) {
    if (w == WIRE_NONE) return false;
    const Node *n = &g_cf.nodes[w];
    if (n->op != OP_CONST || !(n->flags & FLAG_FLOAT)) return false;
    uint64_t bits = (uint64_t)g_cf.consts[n->imm];
    return (bits & 0x7FFFFFFFFFFFFFFFULL) == 0ULL;
}

static uint8_t arm64_swap_cc(uint8_t cc) {
    switch (cc) {
    case CC_LT: return CC_GT;
    case CC_LE: return CC_GE;
    case CC_GT: return CC_LT;
    case CC_GE: return CC_LE;
    default:    return cc;
    }
}

static bool arm_can_fuse_and_br(const IPCore *core, uint16_t w, uint32_t br_pos,
                                const uint16_t *uses) {
    if (w == WIRE_NONE || w < core->start_node || w >= br_pos) return false;
    const Node *wn = &g_cf.nodes[w];
    if (wn->flags & FLAG_DEAD) return false;
    if (wn->op != OP_AND && wn->op != OP_AND_IMM) return false;
    if (uses[w] != 1) return false;
    if (wn->op == OP_AND_IMM) {
        uint64_t mask = (uint64_t)g_cf.consts[wn->imm];
        if (!cf_arm64_encode_logical_imm(mask, true, NULL, NULL, NULL)) return false;
    }
    uint16_t a = wn->in0;
    uint16_t b = (wn->op == OP_AND) ? wn->in1 : WIRE_NONE;
    if (a == WIRE_NONE || (wn->op == OP_AND && b == WIRE_NONE)) return false;
    uint8_t ra = g_cf.nodes[a].reg;
    uint8_t rb = (b != WIRE_NONE) ? g_cf.nodes[b].reg : REG_NONE;
    for (uint32_t k = (uint32_t)w + 1u; k < br_pos; k++) {
        const Node *kn = &g_cf.nodes[k];
        if ((kn->flags & FLAG_DEAD) || kn->op == OP_NOP) continue;
        uint8_t kop = kn->op;
        if (kop == OP_LABEL || kop == OP_JMP || kop == OP_JMP_IND ||
            kop == OP_BRZ || kop == OP_BRNZ || kop == OP_BR_CMP ||
            kop == OP_BR_CMP_IMM || kop == OP_BR_FCMP ||
            kop == OP_CORE_CALL || kop == OP_CORE_TAIL ||
            kop == OP_EXTERN_CALL || kop == OP_CALL_IND ||
            kop == OP_RET || kop == OP_MEM_BLOCK ||
            kop == OP_ARG || kop == OP_TLS_ADDR ||
            cf_op_is_inline_asm(kop)) {
            return false;
        }
        if (ra == REG_SPILLED || ra == 8u || ra == 16u || ra == 17u) return false;
        if (b != WIRE_NONE && (rb == REG_SPILLED || rb == 8u || rb == 16u || rb == 17u)) return false;
        if (kn->reg == ra || (b != WIRE_NONE && kn->reg == rb)) return false;
        if (kop == OP_FFLOP_WR && kn->imm >= 0 && kn->imm < (int32_t)core->num_locals &&
            !core->slots[kn->imm].is_fp && core->slots[kn->imm].phys != REG_SPILLED) {
            uint8_t pr = core->slots[kn->imm].phys;
            if (pr == ra || (b != WIRE_NONE && pr == rb)) return false;
        }
    }
    return true;
}

static void emit_arm_compare_exchange(const Node *n, uint32_t base, uint32_t size,
                                      bool acquire, bool release) {
    uint32_t expected = load_int_op(n->in1, 6);
    uint32_t desired = load_int_op(n->in2, 7);
    uint32_t dest = dst_int_reg(n, 8);
    unsigned bytes = cf_mem_width(n->aux);
    uint8_t kind = bytes == 8 ? MEM_I64 : bytes == 4 ? MEM_U32 : bytes == 2 ? MEM_U16 : MEM_U8;
    emit_arm_mem_op(false, kind, 16, expected, WIRE_NONE, 0, 0);

    emit32(size | 0x085F7C00u | (acquire ? 0x8000u : 0) | (base << 5) | 8u); /* ldxr/ldaxr */
    emit32(0xEB10011Fu); /* cmp x8, x16 */
    emit32(0x540000A1u); /* b.ne failure */
    emit32(size | 0x08007C00u | (release ? 0x8000u : 0) | (base << 5) | desired); /* stxr/stlxr w0 */
    emit32(0x35FFFF80u); /* cbnz w0, retry */
    emit32(0x52800020u | dest); /* mov wD, #1 */
    emit32(0x14000004u); /* b done */
    emit32(0xD5033F5Fu); /* failure: clrex */
    emit_arm_mem_op(true, kind, 8, expected, WIRE_NONE, 0, 0);
    emit32(0x52800000u | dest); /* mov wD, #0 */
    store_int_dst(n, dest);
}

static void emit_arm_atomic(const Node *n) {
    uint32_t base = load_int_op(n->in0, 17);
    uint32_t bytes = cf_mem_width(n->aux);
    uint32_t size = (bytes == 8 ? 3u : bytes == 4 ? 2u : bytes == 2 ? 1u : 0u) << 30;
    int order = n->imm & ((1 << ATOMIC_ORDER_BITS) - 1);
    bool acquire = order != ATOMIC_RELAXED && order != ATOMIC_RELEASE;
    bool release = order >= ATOMIC_RELEASE;
    if (n->op == OP_ATOMIC_CAS) {
        bool acquire_failure = (n->imm >> ATOMIC_ORDER_BITS) != ATOMIC_RELAXED;
        emit_arm_compare_exchange(n, base, size, acquire || acquire_failure, release);
        return;
    }
    if (n->op == OP_ATOMIC_LD) {
        uint32_t dest = dst_int_reg(n, 8);
        if (acquire) emit32(size | 0x08dffc00u | (base << 5) | dest); /* ldar */
        else emit_arm_mem_op(false, n->aux, dest, base, WIRE_NONE, 0, 0);
        store_int_dst(n, dest);
        return;
    }
    uint32_t value = load_int_op(n->in1, 7);
    if (n->op == OP_ATOMIC_ST) {
        if (release) emit32(size | 0x089ffc00u | (base << 5) | value); /* stlr */
        else emit_arm_mem_op(true, n->aux, value, base, WIRE_NONE, 0, 0);
        return;
    }
    /* Keep the retry loop free of spills and preserve operands across retries. */
    static const uint32_t operations[] = {
        [ATOMIC_RMW_ADD] = 0x0B000000u, [ATOMIC_RMW_AND] = 0x0A000000u,
        [ATOMIC_RMW_OR] = 0x2A000000u, [ATOMIC_RMW_XOR] = 0x4A000000u,
    };
    unsigned operation = (unsigned)n->imm >> ATOMIC_ORDER_BITS;
    bool exchange = operation == ATOMIC_RMW_EXCHANGE;
    emit32(size | 0x085f7c00u | (acquire ? 0x8000u : 0) | (base << 5) | 8u); /* ldxr/ldaxr */
    if (!exchange)
        emit32(operations[operation] | (bytes == 8 ? 0x80000000u : 0) | (value << 16) | (8u << 5) | 16u);
    emit32(size | 0x08007c00u | (release ? 0x8000u : 0) | (base << 5) | (exchange ? value : 16u));
    emit32(exchange ? 0x35ffffc0u : 0x35ffffa0u); /* cbnz w0, retry */
    uint32_t dest = dst_int_reg(n, 8);
    a_mov_reg(dest, 8);
    store_int_dst(n, dest);
}

static bool a_arg_stacked(const Node *arg) {
    return (arg->aux & ~ARG_QUAD) >= 8u || (cf_target_darwin() && arg->next != 0xffffu);
}

/* Windows grows the stack through a guard page: before a frame of a page or
 * more is allocated, touch each page below sp, top down, as __chkstk does. */
static void a_probe_stack(uint32_t size) {
    if (!cf_target_windows() || size < 4096u) return;
    if (size / 4096u > 0xFFFFu) cf_die(0, "stack frame too large");
    emit32(0x910003F0u);                             /* mov x16, sp */
    emit32(0x52800011u | ((size / 4096u) << 5));     /* mov w17, #pages */
    emit32(0xD1400610u);                             /* 1: sub x16, x16, #4096 */
    emit32(0xF940021Fu);                             /* ldr xzr, [x16] */
    emit32(0x71000631u);                             /* subs w17, w17, #1 */
    emit32(0x54FFFFA1u);                             /* b.ne 1b */
}

/* Windows: an argument of a variadic callee, which takes floating point in
 * the integer registers too. */
static bool a_arg_in_gpr(const Node *arg) {
    return cf_target_windows() && arg->next != 0xffffu;
}

static uint32_t a_arg_stack_size(const Node *arg) {
    if (arg->aux & ARG_QUAD) return 16;
    /* Darwin packs fixed scalars and starts the unnamed arguments on an eight-byte boundary. */
    if (cf_target_darwin() && arg->next == UINT16_MAX &&
        (arg->imm == 1 || arg->imm == 2 || arg->imm == 4)) return (uint32_t)arg->imm;
    return 8;
}

static uint32_t a_reserve_stack_arg(uint32_t *offset, uint32_t size) {
    uint32_t start = (*offset + size - 1) & ~(size - 1);
    *offset = start + size;
    return start;
}

static uint8_t a_stack_arg_kind(uint32_t size, bool fp, bool is_unsigned) {
    if (fp) return size == 4 ? MEM_F32 : MEM_F64;
    switch (size) {
    case 1: return is_unsigned ? MEM_U8 : MEM_I8;
    case 2: return is_unsigned ? MEM_U16 : MEM_I16;
    case 4: return is_unsigned ? MEM_U32 : MEM_I32;
    default: return MEM_I64;
    }
}

static uint32_t a_arg_address(const Node *arg, uint32_t argument_area) {
    const Node *source = &g_cf.nodes[arg->in0];
    if (g_cf_remat[arg->in0]) return load_int_op(arg->in0, 8);
    if (source->reg != REG_SPILLED) return source->reg;
    a_frame_mem(A_LDR_X, 8, s_spill_base + (uint32_t)source->next * 8u, argument_area);
    return 8;
}

__attribute__((unused)) static void a_store_fp_call_reg(const Node *call, uint32_t src_d) {
    uint32_t dest = dst_fp_reg(call, src_d);
    if (dest != src_d) a_fmov_reg(dest, src_d, (call->flags & FLAG_F32) != 0);
    store_fp_dst(call, dest);
}

static uint32_t arm64_intern_extern(const char *name) {
    for (uint32_t e = 0; e < g_cf.extern_count; e++) {
        if (strcmp(g_cf.externs[e].name, name) == 0) return e;
    }
    if (g_cf.extern_count >= MAX_EXTERNS) cf_die(0, "extern table overflow");
    uint32_t eid = g_cf.extern_count++;
    memset(&g_cf.externs[eid], 0, sizeof(g_cf.externs[eid]));
    snprintf(g_cf.externs[eid].name, sizeof(g_cf.externs[eid].name), "%s", name);
    return eid;
}

#if defined(__APPLE__) && !defined(CF_EMBED)
static bool arm64_find_sincos_pair(const IPCore *core, uint32_t i,
                                   const uint8_t *skip_emit,
                                   uint32_t *out_arg2, uint32_t *out_call2) {
    const Node *n1 = &g_cf.nodes[i];
    if ((n1->flags & (FLAG_FLOAT | FLAG_F32)) != FLAG_FLOAT || n1->in2 != WIRE_NONE) return false;
    const char *nm1 = g_cf.externs[n1->imm].name;
    bool is_sin1 = (strcmp(nm1, "sin") == 0);
    bool is_cos1 = (strcmp(nm1, "cos") == 0);
    if (!is_sin1 && !is_cos1) return false;

    /* Find preceding OP_ARG for d0 */
    int32_t arg1_idx = -1;
    for (int32_t p = (int32_t)i - 1; p >= (int32_t)core->start_node; p--) {
        const Node *pn = &g_cf.nodes[p];
        if ((pn->flags & FLAG_DEAD) || skip_emit[p]) continue;
        if (pn->op == OP_ARG && pn->aux == 0 && (pn->flags & FLAG_FLOAT)) arg1_idx = p;
        break;
    }
    if (arg1_idx < 0) return false;
    uint16_t w1 = g_cf.nodes[arg1_idx].in0;
    if (w1 == WIRE_NONE) return false;
    int32_t slot1 = (w1 >= core->start_node && g_cf.nodes[w1].op == OP_FFLOP_RD)
                    ? g_cf.nodes[w1].imm : -1;

    /* Scan forward for matching complement call on the same argument */
    uint32_t steps = 0;
    for (uint32_t j = i + 1; j < core->end_node && steps < 8; j++) {
        const Node *jn = &g_cf.nodes[j];
        if ((jn->flags & FLAG_DEAD) || skip_emit[j]) continue;
        steps++;
        if (jn->op == OP_FFLOP_WR) {
            if (slot1 >= 0 && jn->imm == slot1) return false;
            continue;
        }
        if (jn->op == OP_FFLOP_RD || jn->op == OP_COPY) continue;
        if (jn->op == OP_ARG && jn->aux == 0 && (jn->flags & FLAG_FLOAT)) {
            uint16_t w2 = jn->in0;
            bool same_arg = (w2 == w1) ||
                            (slot1 >= 0 && w2 != WIRE_NONE && w2 >= core->start_node &&
                             g_cf.nodes[w2].op == OP_FFLOP_RD && g_cf.nodes[w2].imm == slot1);
            if (!same_arg) return false;
            uint32_t k = j + 1;
            while (k < core->end_node && ((g_cf.nodes[k].flags & FLAG_DEAD) || skip_emit[k])) k++;
            if (k >= core->end_node) return false;
            const Node *n2 = &g_cf.nodes[k];
            if (n2->op != OP_EXTERN_CALL || (n2->flags & (FLAG_FLOAT | FLAG_F32)) != FLAG_FLOAT ||
                n2->in2 != WIRE_NONE) return false;
            const char *nm2 = g_cf.externs[n2->imm].name;
            if (is_sin1 ? (strcmp(nm2, "cos") != 0) : (strcmp(nm2, "sin") != 0)) return false;
            /* Ensure storing n2 early won't collide with n1's destination */
            if (n1->reg == n2->reg && (n1->reg != REG_SPILLED || n1->next == n2->next)) return false;
            *out_arg2  = j;
            *out_call2 = k;
            return true;
        }
        return false;
    }
    return false;
}
#endif

static void a_store_call_result(const Node *call) {
    if (call->in2 != WIRE_NONE) {
        const Node *slot = &g_cf.nodes[call->in2];
        if (slot->op != OP_STACK_ADDR) cf_die(0, "invalid long double result slot");
        a_vmem_op(true, 0, a_frame_base(), WIRE_NONE,
                  a_frame_offset(s_local_mem_base + (uint32_t)slot->imm, 0));
    } else if (call->flags & FLAG_FLOAT) {
        uint32_t dest = dst_fp_reg(call, 0);
        a_fmov_reg(dest, 0, (call->flags & FLAG_F32) != 0);
        store_fp_dst(call, dest);
    } else if (call->reg != REG_NONE) {
        uint32_t dest = dst_int_reg(call, 8);
        a_mov_reg(dest, 0);
        store_int_dst(call, dest);
    }
}

static void arm64_emit_pgo_inc(uint64_t *counter) {
    a_mov_imm64(17u, (uint64_t)(uintptr_t)counter);
    emit32(0xF9400230u); /* ldr x16, [x17] */
    emit32(0x91000610u); /* add x16, x16, #1 */
    emit32(0xF9000230u); /* str x16, [x17] */
}

static void arm64_emit_pgo_cond_br(uint32_t inv_insn, bool is_tbz,
                                   uint32_t target_lbl, uint32_t cid, uint32_t br_ord) {
    uint32_t bid = g_cf_pgo_br_count++;
    g_cf_pgo_br_core_id[bid] = (uint16_t)cid;
    g_cf_pgo_br_ordinal[bid] = (uint16_t)br_ord;
    uint32_t br_off = s_off;
    emit32(inv_insn); /* patched below to jump to not-taken inc */
    arm64_emit_pgo_inc(&g_cf_pgo_br_taken[bid]);
    add_fixup(AFIX_LBL_B26, target_lbl);
    emit32(0x14000000u); /* b target_lbl */
    uint32_t delta = (s_off - br_off) >> 2;
    uint32_t patched = inv_insn | (is_tbz ? ((delta & 0x3FFFu) << 5) : ((delta & 0x7FFFFu) << 5));
    memcpy(g_cf.jit_buf + br_off, &patched, 4);
    arm64_emit_pgo_inc(&g_cf_pgo_br_not_taken[bid]);
}

static void emit_arm64_epilogue_restore(bool arm_merged) {
    if (s_dynamic_stack) a_sub_imm(31, 29, cf_target_windows() ? 0 : s_frame_size);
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
    } else if (s_win_split) {
        emit32(0xA9407BFDu); /* ldp x29, x30, [sp] */
        a_add_imm(31, 31, s_frame_size);
    } else {
        if (s_frame_size > 0) a_add_imm(31, 31, s_frame_size);
        emit32(0xA8C17BFDu); /* ldp x29, x30, [sp], #16 */
    }
    if (s_win_va_home) a_add_imm(31, 31, 64);
}

static bool sw_param_gp(const IPCore *core, uint16_t w, const uint8_t param_gp[8], uint8_t *out_gp) {
    uint32_t s = core->start_node, e = core->end_node;
    if (w == WIRE_NONE || w < s || w >= e) return false;
    const Node *n = &g_cf.nodes[w];
    if ((n->flags & FLAG_DEAD) || n->op != OP_FFLOP_RD || n->imm < 0 || n->imm >= core->num_params)
        return false;
    uint8_t gp = param_gp[n->imm];
    if (gp >= 8u) return false;
    *out_gp = gp;
    return true;
}

static bool sw_resolve_ret_expr(const IPCore *core, uint16_t w, const uint8_t param_gp[8],
                                int32_t acc_slot, int64_t acc_init,
                                bool *out_is_const, uint64_t *out_val,
                                uint8_t *out_gp, uint8_t *out_ext) {
    uint32_t s = core->start_node, e = core->end_node;
    *out_ext = 0;
    if (w == WIRE_NONE) {
        *out_is_const = false;
        *out_gp = 0xFFu;
        return true;
    }
    if (w < s || w >= e) return false;
    const Node *n = &g_cf.nodes[w];
    if (n->flags & FLAG_DEAD) return false;
    if (n->op == OP_SXTW || n->op == OP_UXTW) {
        *out_ext = n->op;
        w = n->in0;
        if (w == WIRE_NONE || w < s || w >= e) return false;
        n = &g_cf.nodes[w];
        if (n->flags & FLAG_DEAD) return false;
    }
    if (n->op == OP_CONST && !(n->flags & FLAG_FLOAT)) {
        *out_is_const = true;
        *out_val = (uint64_t)g_cf.consts[n->imm];
        return true;
    }
    uint8_t gp = 0xFFu;
    if (sw_param_gp(core, w, param_gp, &gp)) {
        *out_is_const = false;
        *out_gp = gp;
        return true;
    }
    if (acc_slot >= 0 &&
        (n->op == OP_ADD || n->op == OP_OR || n->op == OP_XOR || n->op == OP_MUL) &&
        !(n->flags & FLAG_FLOAT)) {
        bool identity_ok = (n->op == OP_MUL) ? (acc_init == 1) : (acc_init == 0);
        if (!identity_ok || n->in0 == WIRE_NONE || n->in1 == WIRE_NONE ||
            n->in0 < s || n->in0 >= e || n->in1 < s || n->in1 >= e) {
            return false;
        }
        const Node *a = &g_cf.nodes[n->in0], *b = &g_cf.nodes[n->in1];
        uint16_t other = WIRE_NONE;
        if (!(a->flags & FLAG_DEAD) && a->op == OP_FFLOP_RD && a->imm == acc_slot) other = n->in1;
        else if (!(b->flags & FLAG_DEAD) && b->op == OP_FFLOP_RD && b->imm == acc_slot) other = n->in0;
        if (other != WIRE_NONE) {
            uint8_t dummy_ext = 0;
            return sw_resolve_ret_expr(core, other, param_gp, -1, 0,
                                       out_is_const, out_val, out_gp, &dummy_ext);
        }
    }
    return false;
}

static uint32_t try_emit_arm64_shrink_wrap(const IPCore *core, uint32_t *out_skip_end) {
    if (out_skip_end) *out_skip_end = 0;
    /* On Windows the prolog must start the function, for its unwind data. */
    if (s_dynamic_stack || core->uses_va_start || cf_target_windows() ||
        core->local_mem_bytes != 0 || core->is_variadic ||
        core->num_params == 0 || core->num_params > 8 ||
        cf_core_has_quad_abi(core) || ty_is_float(core->ret_type)) {
        return UINT32_MAX;
    }
    uint8_t param_gp[8];
    uint32_t int_arg = 0;
    for (uint8_t p = 0; p < core->num_params; p++) {
        if (core->slots[p].is_fp) {
            param_gp[p] = 0xFFu;
        } else {
            param_gp[p] = (int_arg < 8u) ? (uint8_t)int_arg : 0xFFu;
            int_arg++;
        }
    }

    uint32_t start = core->start_node, end = core->end_node;
    int32_t  acc_slot = -1;
    int64_t  acc_init = 0;
    int32_t  loop_lbl = -1;
    bool     saw_label = false;
    const Node *br = NULL;
    uint32_t br_idx = 0;

    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
        uint8_t op = n->op;
        if (op == OP_CONST && !(n->flags & FLAG_FLOAT)) continue;
        if (op == OP_FFLOP_RD) {
            if (n->imm < 0) return UINT32_MAX;
            if (n->imm >= core->num_params && n->imm != acc_slot) return UINT32_MAX;
            continue;
        }
        if (op == OP_FFLOP_WR) {
            if (saw_label || acc_slot >= 0 || n->imm < core->num_params || core->slots[n->imm].is_fp)
                return UINT32_MAX;
            if (n->in0 == WIRE_NONE || n->in0 < start || n->in0 >= i) return UINT32_MAX;
            const Node *cn = &g_cf.nodes[n->in0];
            if ((cn->flags & FLAG_DEAD) || cn->op != OP_CONST || (cn->flags & FLAG_FLOAT))
                return UINT32_MAX;
            acc_slot = n->imm;
            acc_init = g_cf.consts[cn->imm];
            continue;
        }
        if (op == OP_LABEL) {
            if (saw_label || acc_slot < 0) return UINT32_MAX;
            saw_label = true;
            loop_lbl = n->imm;
            continue;
        }
        if (op == OP_BR_CMP_IMM || op == OP_BR_CMP || op == OP_BRZ || op == OP_BRNZ) {
            br = n;
            br_idx = i;
            break;
        }
        return UINT32_MAX;
    }
    if (!br) return UINT32_MAX;
    if (acc_slot >= 0 && (!saw_label || br->imm == loop_lbl)) return UINT32_MAX;

    uint8_t br_gp0 = 0xFFu, br_gp1 = 0xFFu;
    if (br->op == OP_BR_CMP_IMM) {
        if ((uint32_t)br->next > 4095u || !sw_param_gp(core, br->in0, param_gp, &br_gp0))
            return UINT32_MAX;
    } else if (br->op == OP_BR_CMP) {
        if (!sw_param_gp(core, br->in0, param_gp, &br_gp0) ||
            !sw_param_gp(core, br->in1, param_gp, &br_gp1))
            return UINT32_MAX;
    } else {
        if (!sw_param_gp(core, br->in0, param_gp, &br_gp0))
            return UINT32_MAX;
    }

    const Node *ret_node = NULL;
    for (uint32_t i = br_idx + 1u; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
        uint8_t op = n->op;
        if (op == OP_RET) { ret_node = n; break; }
        if (op == OP_CONST || op == OP_FFLOP_RD || op == OP_SXTW || op == OP_UXTW ||
            ((op == OP_ADD || op == OP_OR || op == OP_XOR || op == OP_MUL) && acc_slot >= 0)) {
            if (op == OP_FFLOP_RD && n->imm != acc_slot &&
                (n->imm < 0 || n->imm >= core->num_params)) {
                return UINT32_MAX;
            }
            continue;
        }
        return UINT32_MAX;
    }
    if (!ret_node) return UINT32_MAX;

    bool ret_is_const = false;
    uint64_t ret_val = 0;
    uint8_t ret_gp = 0xFFu, ret_ext = 0;
    if (!sw_resolve_ret_expr(core, ret_node->in0, param_gp, acc_slot, acc_init,
                             &ret_is_const, &ret_val, &ret_gp, &ret_ext)) {
        return UINT32_MAX;
    }

    uint32_t slow_lbl = cf_new_label(0);
    if (br->op == OP_BR_CMP_IMM) {
        emit32(0xF100001Fu | (((uint32_t)br->next & 0xFFFu) << 10) | ((uint32_t)br_gp0 << 5));
        add_fixup(AFIX_LBL_COND19, slow_lbl);
        emit32(0x54000000u | arm64_int_cc(br->aux));
    } else if (br->op == OP_BR_CMP) {
        emit32(0xEB00001Fu | ((uint32_t)br_gp1 << 16) | ((uint32_t)br_gp0 << 5));
        add_fixup(AFIX_LBL_COND19, slow_lbl);
        emit32(0x54000000u | arm64_int_cc(br->aux));
    } else {
        add_fixup(AFIX_LBL_COND19, slow_lbl);
        emit32((br->op == OP_BRZ ? 0xB4000000u : 0xB5000000u) | (uint32_t)br_gp0);
    }

    if (ret_node->in0 != WIRE_NONE) {
        if (ret_is_const) {
            uint64_t v = ret_val;
            if (ret_ext == OP_SXTW) v = (uint64_t)(int64_t)(int32_t)v;
            else if (ret_ext == OP_UXTW) v = (uint64_t)(uint32_t)v;
            a_mov_imm64(0, v);
        } else {
            if (ret_ext == OP_SXTW) emit32(0x93407C00u | ((uint32_t)ret_gp << 5));
            else if (ret_ext == OP_UXTW) emit32(0x2A0003E0u | ((uint32_t)ret_gp << 16));
            else a_mov_reg(0, ret_gp);
        }
    }
    emit32(0xD65F03C0u); /* ret */

    /* If this was a pure entry guard (no acc_slot init) immediately followed by br's target
     * label, and no OP_CORE_TAIL or cross-guard wire uses exist, skip re-emitting the guard
     * after the prologue. */
    if (out_skip_end && acc_slot < 0) {
        uint32_t lbl_idx = UINT32_MAX;
        for (uint32_t i = br_idx + 1; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
            if (n == ret_node) {
                for (uint32_t j = i + 1; j < end; j++) {
                    const Node *jn = &g_cf.nodes[j];
                    if ((jn->flags & FLAG_DEAD) || jn->op == OP_NOP) continue;
                    if (jn->op == OP_LABEL && jn->imm == br->imm) lbl_idx = j;
                    break;
                }
                break;
            }
        }
        if (lbl_idx != UINT32_MAX) {
            bool can_skip = true;
            for (uint32_t i = lbl_idx + 1; i < end && can_skip; i++) {
                const Node *n = &g_cf.nodes[i];
                if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
                if (n->op == OP_CORE_TAIL) { can_skip = false; break; }
                uint16_t ins[3] = { n->in0, n->in1, n->in2 };
                for (int k = 0; k < 3; k++) {
                    if (ins[k] != WIRE_NONE && ins[k] >= start && ins[k] < lbl_idx) {
                        can_skip = false; break;
                    }
                }
            }
            if (can_skip) *out_skip_end = lbl_idx;
        }
    }
    return slow_lbl;
}

static CF_SCRATCH(uint16_t, s_core_wire_uses, MAX_NODES);
static CF_SCRATCH(uint32_t, s_glob_fold_gid, MAX_NODES);
static CF_SCRATCH(uint8_t, s_arm_skip_emit, MAX_NODES);
static CF_SCRATCH(uint16_t, s_cinc_cmp, MAX_NODES);
static CF_SCRATCH(uint16_t, s_inv_cinc_cmp, MAX_NODES);
static CF_SCRATCH(uint8_t, s_cmp_flags_only, MAX_NODES);
static CF_SCRATCH(uint8_t, s_arm_frame_fold, MAX_NODES);
static CF_SCRATCH(int32_t, s_arm_frame_off, MAX_NODES);

static void a_jit_addr(uint32_t rd, uint64_t addr) {
#ifndef CF_EMBED
    uint64_t pc = (uint64_t)(uintptr_t)(g_cf.jit_buf + s_off);
    int64_t page_delta = (int64_t)(addr & ~4095ULL) - (int64_t)(pc & ~4095ULL);
    if (page_delta >= -0x80000000LL && page_delta <= 0x7FFFF000LL) {
        int64_t imm_pages = page_delta >> 12;
        uint32_t immlo = (uint32_t)(imm_pages & 3LL);
        uint32_t immhi = (uint32_t)((imm_pages >> 2) & 0x7FFFFLL);
        emit32(0x90000000u | (immlo << 29) | (immhi << 5) | rd); /* adrp rd, #page */
        uint32_t po = (uint32_t)(addr & 4095ULL);
        if (po) emit32(0x91000000u | (po << 10) | (rd << 5) | rd); /* add rd, rd, #off */
        return;
    }
#endif
    a_mov_imm64(rd, addr);
}

static int32_t a_jit_fold_addr(uint32_t rd, uint32_t data_off) {
    uint64_t addr = (uint64_t)(uintptr_t)cf_jit_data_ptr() + data_off;
#ifndef CF_EMBED
    uint64_t pc = (uint64_t)(uintptr_t)(g_cf.jit_buf + s_off);
    int64_t page_delta = (int64_t)(addr & ~4095ULL) - (int64_t)(pc & ~4095ULL);
    if (page_delta >= -0x80000000LL && page_delta <= 0x7FFFF000LL) {
        int64_t imm_pages = page_delta >> 12;
        uint32_t immlo = (uint32_t)(imm_pages & 3LL);
        uint32_t immhi = (uint32_t)((imm_pages >> 2) & 0x7FFFFLL);
        emit32(0x90000000u | (immlo << 29) | (immhi << 5) | rd);
        return (int32_t)(addr & 4095ULL);
    }
#endif
    a_mov_imm64(rd, addr);
    return 0;
}

static void arm64_emit_link_call(ExternFn *ef) {
    if (!ef->resolved_addr) {
        ef->resolved_addr = cf_link_lookup(ef->name);
        if (!ef->resolved_addr) ef->resolved_addr = cf_resolve_extern_quiet(ef->name);
    }
    if (ef->resolved_addr) {
#ifndef CF_EMBED
        intptr_t delta = (intptr_t)ef->resolved_addr - (intptr_t)(g_cf.jit_buf + s_off);
        if (delta >= -0x08000000LL && delta < 0x08000000LL && (delta & 3) == 0) {
            emit32(0x94000000u | (((uint32_t)delta >> 2) & 0x03FFFFFFu));
            return;
        }
#endif
    }
    cf_link_record_reloc(s_off, ef->name);
    emit32(0x94000000u); /* bl rel26 (patched by cf_link_finalize or via veneer) */
}

static void emit_one_core_arm64(IPCore *core) {
    uint32_t core_idx = (uint32_t)(core - g_cf.cores);
    if ((g_cf.cli_flags & (CLI_HOSTED_OBJ | CLI_GC_FUNCTIONS)) ==
        (CLI_HOSTED_OBJ | CLI_GC_FUNCTIONS) && (s_off & 4u))
        emit32(0xD503201Fu); /* Keep inline literals aligned when functions move independently. */
    core->jit_offset = s_off;
    if (CF_DEBUG) cf_debug_core(core);
    if (core->is_asm) {
        s_off = cf_emit_asm_body(core, s_off, &s_end);
        return;
    }
    s_dynamic_stack = core->dynamic_stack;

    uint32_t va_gprs = 0, va_fprs = 0;
    if (core->uses_va_start) {
        uint32_t gp = 0, fp = 0;
        for (uint8_t p = 0; p < core->num_params; p++) {
            if (core->slots[p].is_fp || ty_is_quad(g_cf.param_types[core->param_offset + p])) fp++;
            else gp++;
        }
        va_gprs = gp < 8 ? 8 - gp : 0;
        va_fprs = fp < 8 ? 8 - fp : 0;
    }
    s_win_va_home = core->uses_va_start && cf_target_windows();
    if (s_win_va_home) va_gprs = va_fprs = 0;

    int int_pins = (core->num_int_flops < 10) ? core->num_int_flops : 10;
    int fp_pins  = (core->num_fp_flops  < 8)  ? core->num_fp_flops  : 8;
    s_gpr_pairs  = (int_pins + 1) / 2;
    s_fp_pairs   = (fp_pins  + 1) / 2;

    /* Lay out the body before deciding whether to save FP/LR in the same
     * stack adjustment. Both vector spills and locals need aligned bases,
     * so odd counts of extra slots and spills each cost 8 bytes of padding. */
    uint32_t extra_base = (uint32_t)(s_gpr_pairs + s_fp_pairs) * 16u;
    uint32_t spill_base = (extra_base + (uint32_t)core->num_extra_flops * 8u + 15u) & ~15u;
    uint32_t local_base = (spill_base + (uint32_t)core->num_spills * 8u + 15u) & ~15u;
    uint32_t body_frame = (local_base + core->local_mem_bytes + 15u) & ~15u;
    body_frame += ((va_gprs * 8 + 15u) & ~15u) + va_fprs * 16;

    /* Frameless leaf fast-path when no calls, no callee saves, no spills, no
     * local stack memory. A self tail call re-enters via body_offset and
     * inherits the caller's frame layout, so a core containing OP_CORE_TAIL
     * needs a real frame; the flag is per-core (it used to be the global
     * tail-call counter, which forced a frame on every leaf in the program
     * the moment one function anywhere became tail-recursive). */
    bool arm_frameless = !s_dynamic_stack && !core->has_calls && !core->has_tail_call && !body_frame &&
                         !s_win_va_home;
    /* LDP post-index can restore at most 504 bytes, or 496 when aligned.
     * STP can encode -512, but the matching +512 would wrap to -512. */
    bool arm_merged = !s_dynamic_stack && !arm_frameless && body_frame <= 496u - 16u;
    s_win_split = cf_target_windows() && !arm_frameless && !arm_merged;

    s_gpr_save_base  = arm_merged || s_win_split ? 16u : 0u;
    s_fp_save_base   = s_gpr_save_base + (uint32_t)s_gpr_pairs * 16u;
    s_extra_int_base = s_gpr_save_base + extra_base;
    s_extra_fp_base  = s_extra_int_base;
    s_spill_base     = s_gpr_save_base + spill_base;
    s_local_mem_base = s_gpr_save_base + local_base;
    s_frame_size     = s_gpr_save_base + body_frame;

    if (getenv("CF_PNR_CHECK") != NULL &&
        s_local_mem_base + core->local_mem_bytes > s_frame_size) {
        cf_die(0, "core '%s': locals end at %u but the frame is only %u bytes",
               core->name, s_local_mem_base + core->local_mem_bytes, s_frame_size);
    }


    /* Every 16-byte spill address must be 16-byte aligned: ldr q/str q fault on a
     * misaligned address.  Checked rather than assumed, because getting it wrong
     * is a segfault in the *generated* program and it depends on the parity of
     * num_extra_flops (see the VecSpill tooling test and the Sudoku DLX crash). */
    if ((s_spill_base & 15u) != 0u) {
        cf_die(0, "spill base 0x%x is not 16-byte aligned", s_spill_base);
    }
    for (uint16_t sl = 0; sl < core->num_locals; sl++) {
        if (core->slots[sl].is_vec && core->slots[sl].phys == REG_SPILLED) {
            uint32_t off = s_extra_int_base + (uint32_t)core->slots[sl].spill_idx * 8u;
            if ((off & 15u) != 0u) {
                cf_die(0, "vector slot %u spills to 0x%x, not 16-byte aligned", sl, off);
            }
        }
    }
    for (uint32_t vi = core->start_node; vi < core->end_node; vi++) {
        const Node *vn = &g_cf.nodes[vi];
        if (vn->reg == REG_SPILLED && arm_op_is_vec(vn->op)) {
            uint32_t off = s_spill_base + (uint32_t)vn->next * 8u;
            if ((off & 15u) != 0u) {
                cf_die(0, "vector wire w%u spills to 0x%x, not 16-byte aligned", vi, off);
            }
        }
    }

    /* ---- Prologue: Frameless leaf, single-insn merged frame, or large split frame ---- */
    uint32_t shrink_skip_end = 0;
    if (!arm_frameless) {
        uint32_t shrink_lbl = try_emit_arm64_shrink_wrap(core, &shrink_skip_end);
        if (shrink_lbl != UINT32_MAX) s_lbl_off[shrink_lbl] = s_off;
        if (s_win_va_home) {
            a_sub_imm(31, 31, 64);
            for (uint32_t r = 0; r < 8; r += 2)
                emit32(0xA90003E0u | (r << 15) | ((r + 1u) << 10) | r); /* stp xr, xr+1, [sp, #8r] */
        }
        if (ARM_PTRAUTH()) emit32(0xD503237Fu); /* pacibsp */
        /* Windows unwinds frames from x29, so the prolog ends by setting it:
         * the saves before it are then found relative to it, wherever sp is. */
        bool fp_last = cf_target_windows();
        if (arm_merged) {
            uint32_t neg_imm7 = (uint32_t)(-(int32_t)(s_frame_size >> 3)) & 0x7Fu;
            emit32(0xA9807BFDu | (neg_imm7 << 15)); /* stp x29, x30, [sp, #-total]! */
            if (!fp_last) emit32(0x910003FDu);      /* mov x29, sp */
        } else if (s_win_split) {
            a_probe_stack(s_frame_size);
            a_sub_imm(31, 31, s_frame_size);
            emit32(0xA9007BFDu); /* stp x29, x30, [sp] */
        } else {
            emit32(0xA9BF7BFDu); /* stp x29, x30, [sp, #-16]! */
            emit32(0x910003FDu); /* mov x29, sp */
            a_probe_stack(s_frame_size);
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
        if (fp_last) emit32(0x910003FDu); /* mov x29, sp */
    }
#ifdef CF_EMBED
    uint32_t prolog_end = s_off;
#endif

    /* Tail-call re-entry lands right here (before parameter-to-Flip-Flop moves!) */
    core->body_offset = s_off;
    uint32_t va_vr_top = s_frame_size, va_gr_top = va_vr_top - va_fprs * 16;
    for (uint32_t i = 0; i < va_gprs; i++)
        a_stack_mem(A_STR_X, 8 - va_gprs + i, 31, (int32_t)(va_gr_top - (va_gprs - i) * 8));
    for (uint32_t i = 0; i < va_fprs; i++)
        a_vmem_op(true, 8 - va_fprs + i, 31, WIRE_NONE,
                  (int32_t)(va_vr_top - (va_fprs - i) * 16));

    /* Move incoming AAPCS64 parameters (x0..x7 / d0..d7) into PnR-assigned Flip-Flops.
     * Arguments past the 8th travel on the caller's stack at [sp] in the callee's
     * entry frame, i.e. at [sp + args_off] once our own frame is allocated.
     * Pure leaf cores may pin caller-saved x1..x5 / d3..d7, so register-to-register
     * moves are ordered topologically (breaking cycles with x16 / d31). */
    uint32_t args_off = arm_frameless ? 0u : (arm_merged || s_win_split ? s_frame_size : s_frame_size + 16u);
    uint32_t va_home = args_off;
    if (s_win_va_home) args_off += 64u;
    typedef struct { uint8_t dst, src; bool done; } ArmParMv;
    typedef struct {
        uint8_t kind, phys;
        bool quad;
        uint16_t spill_idx;
        uint32_t stack_off, quad_off;
    } ArmStkParam;
    ArmParMv int_mv[8], fp_mv[8];
    bool fp_mv_f32[8];
    int n_int_mv = 0, n_fp_mv = 0;
    ArmStkParam stk_p[MAX_CALL_ARGS];
    int n_stk_p = 0;

    uint32_t int_arg = 0, fp_arg = 0, stack_param = args_off;
    for (uint8_t p = 0; p < core->num_params; p++) {
        const FlopSlot *slot = &core->slots[p];
        CType type = g_cf.param_types[core->param_offset + p];
        bool quad = ty_is_quad(type);
        bool fp = slot->is_fp;
        /* Windows: a variadic function takes floating point in x0-x7 too. */
        bool fp_in_gpr = fp && core->is_variadic && cf_target_windows();
        uint32_t sreg = quad || (fp && !fp_in_gpr) ? fp_arg++ : int_arg++;
        uint32_t quad_off = quad ? g_cf.body_params[core->body_param_offset + p].quad_offset : 0;
        uint8_t phys = slot->phys;
        if (sreg >= 8u) {
            uint32_t size = quad ? 16 : 8;
            if (cf_target_darwin() && !quad && !ty_is_ptr_or_arr(type) && !ty_is_struct(type))
                size = cf_type_size(type);
            uint32_t offset = a_reserve_stack_arg(&stack_param, size);
            stk_p[n_stk_p++] = (ArmStkParam){
                .kind = a_stack_arg_kind(size, fp, ty_is_unsigned(type)), .phys = phys,
                .quad = quad, .spill_idx = slot->spill_idx, .stack_off = offset, .quad_off = quad_off,
            };
        } else if (quad) {
            a_vmem_op(true, sreg, 31, WIRE_NONE, (int32_t)(s_local_mem_base + quad_off));
        } else if (fp_in_gpr) {
            if (phys != REG_SPILLED && phys != REG_NONE) {
                emit32((slot->is_f32 ? 0x1E270000u : 0x9E670000u) | (sreg << 5) | (uint32_t)REG_FP_NUM(phys)); /* fmov s/d, w/x */
            } else if (phys == REG_SPILLED) {
                a_stack_mem(A_STR_X, sreg, 31, (int32_t)(s_extra_int_base + (uint32_t)slot->spill_idx * 8u));
            }
        } else if (fp) {
            if (phys != REG_SPILLED && phys != REG_NONE) {
                uint8_t dst = (uint8_t)REG_FP_NUM(phys);
                if (dst != (uint8_t)sreg) {
                    fp_mv_f32[n_fp_mv] = slot->is_f32 != 0;
                    fp_mv[n_fp_mv++] = (ArmParMv){dst, (uint8_t)sreg, false};
                }
            } else if (phys == REG_SPILLED) {
                a_stack_mem(A_STR_D, sreg, 31, (int32_t)(s_extra_int_base + (uint32_t)slot->spill_idx * 8u));
            }
        } else if (phys == REG_SPILLED) {
            a_stack_mem(A_STR_X, sreg, 31, (int32_t)(s_extra_int_base + (uint32_t)slot->spill_idx * 8u));
        } else if (phys != REG_NONE && phys != (uint8_t)sreg) {
            int_mv[n_int_mv++] = (ArmParMv){phys, (uint8_t)sreg, false};
        }
    }
    uint32_t va_stack_base = (stack_param + 7u) & ~7u;

    for (;;) {
        bool any = false, progressed = false;
        for (int k = 0; k < n_int_mv; k++) {
            if (int_mv[k].done) continue;
            any = true;
            bool busy = false;
            for (int j = 0; j < n_int_mv; j++) {
                if (!int_mv[j].done && j != k && int_mv[j].src == int_mv[k].dst) { busy = true; break; }
            }
            if (busy) continue;
            a_mov_reg(int_mv[k].dst, int_mv[k].src);
            int_mv[k].done = true;
            progressed = true;
        }
        if (!any) break;
        if (!progressed) {
            for (int k = 0; k < n_int_mv; k++) {
                if (!int_mv[k].done && int_mv[k].src != int_mv[k].dst) {
                    uint8_t old = int_mv[k].src;
                    a_mov_reg(16, old);
                    for (int j = 0; j < n_int_mv; j++) {
                        if (!int_mv[j].done && int_mv[j].src == old) int_mv[j].src = 16;
                    }
                    break;
                }
            }
        }
    }

    for (;;) {
        bool any = false, progressed = false;
        for (int k = 0; k < n_fp_mv; k++) {
            if (fp_mv[k].done) continue;
            any = true;
            bool busy = false;
            for (int j = 0; j < n_fp_mv; j++) {
                if (!fp_mv[j].done && j != k && fp_mv[j].src == fp_mv[k].dst) { busy = true; break; }
            }
            if (busy) continue;
            a_fmov_reg(fp_mv[k].dst, fp_mv[k].src, fp_mv_f32[k]);
            fp_mv[k].done = true;
            progressed = true;
        }
        if (!any) break;
        if (!progressed) {
            for (int k = 0; k < n_fp_mv; k++) {
                if (!fp_mv[k].done && fp_mv[k].src != fp_mv[k].dst) {
                    uint8_t old = fp_mv[k].src;
                    a_fmov_reg(31, old, false);
                    for (int j = 0; j < n_fp_mv; j++) {
                        if (!fp_mv[j].done && fp_mv[j].src == old) {
                            fp_mv[j].src = 31;
                            fp_mv_f32[j] = false;
                        }
                    }
                    break;
                }
            }
        }
    }

    for (int k = 0; k < n_stk_p; k++) {
        const ArmStkParam *param = &stk_p[k];
        if (param->quad) {
            a_vmem_op(false, 31, 31, WIRE_NONE, (int32_t)param->stack_off);
            a_vmem_op(true, 31, 31, WIRE_NONE, (int32_t)(s_local_mem_base + param->quad_off));
        } else if (param->phys != REG_NONE) {
            bool fp = param->kind == MEM_F32 || param->kind == MEM_F64;
            bool spilled = param->phys == REG_SPILLED;
            uint32_t reg = fp ? (spilled ? 31u : (uint32_t)REG_FP_NUM(param->phys)) :
                (spilled ? 16u : param->phys);
            emit_arm_mem_op(false, param->kind, reg, 31, WIRE_NONE, 0, (int32_t)param->stack_off);
            if (spilled)
                a_stack_mem(fp ? A_STR_D : A_STR_X, reg, 31,
                            (int32_t)(s_extra_int_base + (uint32_t)param->spill_idx * 8u));
        }
    }

    /* Reserve an epilogue label for OP_RET */
    s_epi_lbl = cf_new_label(0);
    bool epi_referenced = false;
    uint8_t last_emitted_op = OP_NOP;
    bool is_bm = (g_cf.cli_flags & CLI_BARE_METAL) != 0;
    bool object = (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0;
    bool jit_glob_fold = !object && !is_bm && !(g_cf.cli_flags & CLI_HOSTED);
    bool fold_glob = object || jit_glob_fold;
    /* LDR literals have a signed 1 MiB reach. A batched JIT unit can
     * grow far beyond that, so use the same local pools as object files. */
    bool local_pool = object || g_cf.object_ir_batched;
    uint32_t core_fp_start  = s_fp_pool_cnt;
    uint32_t core_fix_start = s_fix_cnt;

    /* Detect single-use OP_GLOB_ADDR -> OP_MEM_LD/ST pairs, AND->BRZ/BRNZ, FP zero FCMP, and cinc ADD(x, cmp) */
    for (uint32_t k = core->start_node; k < core->end_node; k++) {
        s_core_wire_uses[k] = 0;
        s_arm_skip_emit[k]  = (k < shrink_skip_end) ? 1 : 0;
        s_cinc_cmp[k]       = WIRE_NONE;
        s_inv_cinc_cmp[k]   = WIRE_NONE;
        s_cmp_flags_only[k] = 0;
        if (fold_glob) s_glob_fold_gid[k] = UINT32_MAX;
    }
    for (uint32_t k = core->start_node; k < core->end_node; k++) {
        const Node *kn = &g_cf.nodes[k];
        if (kn->flags & FLAG_DEAD) continue;
        if (kn->in0 != WIRE_NONE && kn->in0 >= core->start_node && kn->in0 < core->end_node) s_core_wire_uses[kn->in0]++;
        if (kn->in1 != WIRE_NONE && kn->in1 >= core->start_node && kn->in1 < core->end_node) s_core_wire_uses[kn->in1]++;
        if (kn->in2 != WIRE_NONE && kn->in2 >= core->start_node && kn->in2 < core->end_node) s_core_wire_uses[kn->in2]++;
    }
    for (uint32_t k = core->start_node; k < core->end_node; k++) {
        const Node *kn = &g_cf.nodes[k];
        if (kn->flags & FLAG_DEAD) continue;
        if (fold_glob && (kn->op == OP_MEM_LD || kn->op == OP_MEM_ST) && kn->in1 == WIRE_NONE &&
            kn->imm == 0 && kn->in0 != WIRE_NONE && kn->in0 >= core->start_node &&
            kn->in2 != kn->in0 && s_core_wire_uses[kn->in0] == 1) {
            const Node *gn = &g_cf.nodes[kn->in0];
            if (gn->op == OP_GLOB_ADDR && !(gn->flags & FLAG_DEAD)) {
                uint32_t width = cf_mem_width(MEM_AUX_KIND(kn->aux));
                if (object) {
                    uint32_t gid = global_id_at_offset((uint32_t)gn->imm);
                    const GlobalVar *gv = &g_cf.globals[gid];
                    uint32_t align = gv->alignment ? (uint32_t)gv->alignment : cf_type_align(gv->type);
                    if (!gv->thread_local && (gv->is_static || gv->visibility > VIS_DEFAULT) &&
                        align >= width) {
                        s_glob_fold_gid[kn->in0] = gid;
                        s_glob_fold_gid[k] = gid;
                    }
                } else {
                    uint64_t addr = (uint64_t)(uintptr_t)cf_jit_data_ptr() + (uint32_t)gn->imm;
                    if ((addr & (uint64_t)(width - 1u)) == 0) {
                        s_glob_fold_gid[kn->in0] = (uint32_t)gn->imm;
                        s_glob_fold_gid[k] = (uint32_t)gn->imm;
                    }
                }
            }
        }
        if ((kn->op == OP_BRZ || kn->op == OP_BRNZ) &&
            arm_can_fuse_and_br(core, kn->in0, k, s_core_wire_uses)) {
            s_arm_skip_emit[kn->in0] = 1;
        }
        if ((kn->op == OP_FCMP || kn->op == OP_BR_FCMP) && kn->in0 != kn->in1) {
            if (arm64_is_fp_zero(kn->in1) && kn->in1 >= core->start_node &&
                s_core_wire_uses[kn->in1] == 1) {
                s_arm_skip_emit[kn->in1] = 1;
            } else if (arm64_is_fp_zero(kn->in0) && kn->in0 >= core->start_node &&
                       s_core_wire_uses[kn->in0] == 1) {
                s_arm_skip_emit[kn->in0] = 1;
            }
        }
        if (kn->op == OP_UXTW && kn->in0 != WIRE_NONE &&
            kn->in0 >= core->start_node && kn->in0 < k &&
            s_core_wire_uses[kn->in0] == 1) {
            const Node *sn = &g_cf.nodes[kn->in0];
            if (!(sn->flags & FLAG_FLOAT) &&
                ((sn->op == OP_SHL_IMM && sn->in0 != WIRE_NONE && (sn->aux & 63u) >= 1u && (sn->aux & 63u) <= 31u) ||
                 ((sn->op == OP_ADD || sn->op == OP_SUB || sn->op == OP_MUL ||
                   sn->op == OP_AND || sn->op == OP_OR || sn->op == OP_XOR) &&
                  sn->in0 != WIRE_NONE && sn->in1 != WIRE_NONE &&
                  /* A prior fusion (e.g. REV) may own these operands.
                   * The 32-bit binary instruction needs both registers. */
                  !s_arm_skip_emit[sn->in0] && !s_arm_skip_emit[sn->in1] &&
                  !arm64_is_ror32_node(sn)))) {
                bool safe_fuse = true;
                for (uint32_t m = (uint32_t)kn->in0 + 1; m < k; m++) {
                    uint8_t mop = g_cf.nodes[m].op;
                    if (mop == OP_LABEL || mop == OP_JMP || mop == OP_JMP_IND ||
                        mop == OP_BRZ || mop == OP_BRNZ || mop == OP_BR_CMP ||
                        mop == OP_BR_CMP_IMM || mop == OP_BR_FCMP ||
                        mop == OP_CALL_IND || mop == OP_RET) {
                        safe_fuse = false;
                        break;
                    }
                }
                if (safe_fuse) s_arm_skip_emit[kn->in0] = 1;
            }
        }
        if (kn->op == OP_OR && !(kn->flags & FLAG_FLOAT) &&
            kn->in0 != WIRE_NONE && kn->in1 != WIRE_NONE) {
            uint16_t wa = kn->in0, wb = kn->in1;
            uint16_t skip_list[8];
            int nskip = 0;
            while (g_cf.nodes[wa].op == OP_UXTW && g_cf.nodes[wa].in0 != WIRE_NONE) {
                if (nskip < 8 && wa >= core->start_node && wa < k && s_core_wire_uses[wa] == 1)
                    skip_list[nskip++] = wa;
                wa = g_cf.nodes[wa].in0;
            }
            while (g_cf.nodes[wb].op == OP_UXTW && g_cf.nodes[wb].in0 != WIRE_NONE) {
                if (nskip < 8 && wb >= core->start_node && wb < k && s_core_wire_uses[wb] == 1)
                    skip_list[nskip++] = wb;
                wb = g_cf.nodes[wb].in0;
            }
            const Node *na = &g_cf.nodes[wa];
            const Node *nb = &g_cf.nodes[wb];
            bool a_shl = (na->op == OP_SHL || na->op == OP_SHL_IMM);
            bool b_shl = (nb->op == OP_SHL || nb->op == OP_SHL_IMM);
            bool a_lsr = (na->op == OP_LSR || na->op == OP_LSR_IMM);
            bool b_lsr = (nb->op == OP_LSR || nb->op == OP_LSR_IMM);
            uint16_t wshl = WIRE_NONE, wlsr = WIRE_NONE;
            if (a_shl && b_lsr) { wshl = wa; wlsr = wb; }
            else if (b_shl && a_lsr) { wshl = wb; wlsr = wa; }
            if (wshl != WIRE_NONE && wlsr != WIRE_NONE) {
                const Node *shl_n = &g_cf.nodes[wshl];
                const Node *lsr_n = &g_cf.nodes[wlsr];
                if (shl_n->in0 != WIRE_NONE && lsr_n->in0 != WIRE_NONE) {
                    uint16_t s_src = shl_n->in0, l_src = lsr_n->in0;
                    while (g_cf.nodes[s_src].op == OP_UXTW && g_cf.nodes[s_src].in0 != WIRE_NONE)
                        s_src = g_cf.nodes[s_src].in0;
                    while (g_cf.nodes[l_src].op == OP_UXTW && g_cf.nodes[l_src].in0 != WIRE_NONE)
                        l_src = g_cf.nodes[l_src].in0;
                    if (s_src == l_src) {
                        int64_t shl_amt = -1, lsr_amt = -1;
                        if (shl_n->op == OP_SHL_IMM) shl_amt = (int64_t)(shl_n->aux & 63u);
                        else if (shl_n->in1 != WIRE_NONE && g_cf.nodes[shl_n->in1].op == OP_CONST)
                            shl_amt = g_cf.nodes[shl_n->in1].imm;
                        if (lsr_n->op == OP_LSR_IMM) lsr_amt = (int64_t)(lsr_n->aux & 63u);
                        else if (lsr_n->in1 != WIRE_NONE && g_cf.nodes[lsr_n->in1].op == OP_CONST)
                            lsr_amt = g_cf.nodes[lsr_n->in1].imm;
                        if ((shl_amt >= 1 && shl_amt <= 31 &&
                             lsr_amt >= 1 && lsr_amt <= 31 &&
                             (shl_amt + lsr_amt) == 32) ||
                            (shl_amt >= 1 && shl_amt <= 63 &&
                             lsr_amt >= 1 && lsr_amt <= 63 &&
                             (shl_amt + lsr_amt) == 64 &&
                             shl_n->in0 == lsr_n->in0)) {
                            if (wshl >= core->start_node && wshl < k && s_core_wire_uses[wshl] == 1)
                                s_arm_skip_emit[wshl] = 1;
                            if (wlsr >= core->start_node && wlsr < k && s_core_wire_uses[wlsr] == 1)
                                s_arm_skip_emit[wlsr] = 1;
                            for (int si = 0; si < nskip; si++) s_arm_skip_emit[skip_list[si]] = 1;
                        }
                    }
                }
            }
        }
        if (kn->op == OP_OR && !(kn->flags & FLAG_FLOAT)) {
            uint16_t lb_base = WIRE_NONE, lb_idx = WIRE_NONE, lb_sk[16];
            int64_t lb_off0 = 0;
            int lb_nsk = 0;
            bool lb_be = false, lb_ok = false;
            if (arm64_match_lebe32_load(kn, &lb_base, &lb_idx, &lb_off0, &lb_be, &lb_ok, lb_sk, &lb_nsk)) {
                for (int si = 0; si < lb_nsk; si++) {
                    uint16_t sw = lb_sk[si];
                    if (sw >= core->start_node && sw < k && s_core_wire_uses[sw] == 1)
                        s_arm_skip_emit[sw] = 1;
                }
            } else {
                uint16_t lb64_sk[32];
                int lb64_nsk = 0;
                if (arm64_match_lebe64_load(kn, &lb_base, &lb_idx, &lb_off0, &lb_be, lb64_sk, &lb64_nsk)) {
                    for (int si = 0; si < lb64_nsk; si++) {
                        uint16_t sw = lb64_sk[si];
                        if (sw >= core->start_node && sw < k && s_core_wire_uses[sw] == 1)
                            s_arm_skip_emit[sw] = 1;
                    }
                } else {
                    uint16_t bsw_src = WIRE_NONE;
                    if (arm64_match_bswap32(kn, &bsw_src) || arm64_match_bswap64(kn, &bsw_src)) {
                        arm64_skip_bswap_tree(kn->in0, bsw_src, core->start_node, k, s_core_wire_uses, s_arm_skip_emit);
                        arm64_skip_bswap_tree(kn->in1, bsw_src, core->start_node, k, s_core_wire_uses, s_arm_skip_emit);
                    }
                }
            }
        }
        if (kn->op == OP_ADD && !(kn->flags & FLAG_FLOAT)) {
            uint16_t cands[2] = { kn->in1, kn->in0 };
            for (int side = 0; side < 2; side++) {
                uint16_t cw = cands[side];
                uint16_t ow = cands[1 - side];
                if (cw == WIRE_NONE || cw == ow || cw < core->start_node || cw >= k) continue;
                if (s_core_wire_uses[cw] != 1 || s_arm_skip_emit[cw]) continue;
                const Node *cm = &g_cf.nodes[cw];
                if ((cm->flags & FLAG_DEAD) || (cm->flags & FLAG_FLOAT)) continue;
                if (cm->op != OP_CMP && cm->op != OP_CMP_IMM) continue;
                if (cm->op == OP_CMP_IMM && (uint32_t)cm->imm > 4095u && ((uint32_t)cm->imm & 0xFFFu) != 0)
                    continue;
                bool clean_gap = true;
                for (uint32_t u = cw + 1u; u < k; u++) {
                    const Node *un = &g_cf.nodes[u];
                    if ((un->flags & FLAG_DEAD) || s_arm_skip_emit[u] || un->op == OP_NOP) continue;
                    if (un->op == OP_FFLOP_RD && (un->flags & FLAG_PINNED)) continue;
                    clean_gap = false;
                    break;
                }
                if (clean_gap) {
                    s_arm_skip_emit[cw] = 1;
                    s_cinc_cmp[k]       = cw;
                    break;
                }
            }
        }
        /* Detect ADD(base, XOR(cmp, CONST 1)) where cmp's flags are still live at ADD */
        if (kn->op == OP_ADD && s_cinc_cmp[k] == WIRE_NONE) {
            uint16_t cand[2] = { kn->in0, kn->in1 };
            for (int side = 0; side < 2; side++) {
                uint16_t xw = cand[side];
                if (xw == WIRE_NONE || xw < core->start_node || xw >= k) continue;
                if (s_core_wire_uses[xw] != 1) continue;
                const Node *xn = &g_cf.nodes[xw];
                if ((xn->flags & FLAG_DEAD) || xn->op != OP_XOR) continue;
                uint16_t cw = WIRE_NONE, c1w = WIRE_NONE;
                if (xn->in1 != WIRE_NONE && xn->in1 >= core->start_node &&
                    g_cf.nodes[xn->in1].op == OP_CONST && !(g_cf.nodes[xn->in1].flags & FLAG_FLOAT) &&
                    g_cf.consts[g_cf.nodes[xn->in1].imm] == 1) {
                    cw = xn->in0; c1w = xn->in1;
                } else if (xn->in0 != WIRE_NONE && xn->in0 >= core->start_node &&
                           g_cf.nodes[xn->in0].op == OP_CONST && !(g_cf.nodes[xn->in0].flags & FLAG_FLOAT) &&
                           g_cf.consts[g_cf.nodes[xn->in0].imm] == 1) {
                    cw = xn->in1; c1w = xn->in0;
                }
                if (cw == WIRE_NONE || cw < core->start_node || cw >= xw) continue;
                const Node *cm = &g_cf.nodes[cw];
                if ((cm->flags & FLAG_DEAD) || (cm->op != OP_CMP && cm->op != OP_CMP_IMM)) continue;
                bool flags_ok = true;
                for (uint32_t u = cw + 1; u < k; u++) {
                    const Node *un = &g_cf.nodes[u];
                    if ((un->flags & FLAG_DEAD) || un->op == OP_NOP || s_arm_skip_emit[u]) continue;
                    uint8_t uop = un->op;
                    if (uop == OP_LABEL || uop == OP_CMP || uop == OP_CMP_IMM || uop == OP_FCMP ||
                        uop == OP_BR_CMP || uop == OP_BR_CMP_IMM || uop == OP_BR_FCMP ||
                        uop == OP_CORE_CALL || uop == OP_EXTERN_CALL || uop == OP_CALL_IND ||
                        uop == OP_MUX_CMP_IMM || uop == OP_MUX_TST1 || uop == OP_LNOT ||
                        uop == OP_JMP || uop == OP_JMP_IND || uop == OP_RET || uop == OP_CORE_TAIL ||
                        uop == OP_BRZ || uop == OP_BRNZ) {
                        flags_ok = false; break;
                    }
                }
                if (flags_ok) {
                    s_arm_skip_emit[xw] = 1;
                    if (s_core_wire_uses[c1w] == 1) s_arm_skip_emit[c1w] = 1;
                    s_inv_cinc_cmp[k]   = cw;
                    break;
                }
            }
        }
    }
    /* Detect OP_CMP/OP_CMP_IMM whose uses all consume live NZCV flags (skip dead cset) */
    for (uint32_t k = core->start_node; k < core->end_node; k++) {
        const Node *kn = &g_cf.nodes[k];
        if ((kn->flags & FLAG_DEAD) || s_arm_skip_emit[k]) continue;
        if ((kn->op != OP_CMP && kn->op != OP_CMP_IMM) || s_core_wire_uses[k] == 0) continue;
        uint16_t rem = s_core_wire_uses[k];
        bool ok = true;
        for (uint32_t u = k + 1; u < core->end_node && rem > 0; u++) {
            const Node *un = &g_cf.nodes[u];
            if ((un->flags & FLAG_DEAD) || un->op == OP_NOP) continue;
            bool u0 = (un->in0 == k), u1 = (un->in1 == k), u2 = (un->in2 == k);
            if (u0 || u1 || u2) {
                uint16_t cnt = (uint16_t)(u0 + u1 + u2);
                if (s_arm_skip_emit[u] && un->op == OP_XOR) {
                    rem -= cnt;
                } else if (un->op == OP_MUX && u2 && !u0 && !u1) {
                    rem -= cnt;
                } else if (un->op == OP_ADD && (u0 ^ u1) && !u2 && s_cinc_cmp[u] == WIRE_NONE) {
                    rem -= cnt;
                } else {
                    ok = false; break;
                }
                if (rem == 0) break;
            }
            if (s_arm_skip_emit[u]) continue;
            uint8_t uop = un->op;
            if (uop == OP_LABEL || uop == OP_CMP || uop == OP_CMP_IMM || uop == OP_FCMP ||
                uop == OP_BR_CMP || uop == OP_BR_CMP_IMM || uop == OP_BR_FCMP ||
                uop == OP_CORE_CALL || uop == OP_EXTERN_CALL || uop == OP_CALL_IND ||
                uop == OP_MUX_CMP_IMM || uop == OP_MUX_TST1 || uop == OP_LNOT ||
                uop == OP_JMP || uop == OP_JMP_IND || uop == OP_RET || uop == OP_CORE_TAIL ||
                uop == OP_BRZ || uop == OP_BRNZ) {
                ok = false; break;
            }
        }
        if (ok && rem == 0) s_cmp_flags_only[k] = 1;
    }

    /* ---- Fold `sp + frame_off` stack bases into the memory operand --------
     * A local array element otherwise costs one `add xN, sp, #0xNN` per
     * STACK_ADDR plus `ldr d0, [xN, #8]`, and xN stays busy for the whole
     * function.  `ldr d0, [sp, #0xNN+8]` needs no base register at all: on the
     * 3-body kernel 62 of the 75 `add`s in the hot loop were exactly this.
     * A base is folded only when every one of its uses is a direct frame access
     * with an unsigned, naturally-aligned 12-bit-scaled offset, so an address
     * that escapes (or a huge frame) is left exactly as before. */
    for (uint32_t k = core->start_node; k < core->end_node; k++) s_arm_frame_fold[k] = 0;
    for (uint32_t k = core->start_node; k < core->end_node; k++) {
        const Node *sa = &g_cf.nodes[k];
        if ((sa->flags & FLAG_DEAD) || sa->op != OP_STACK_ADDR) continue;
        if (s_arm_skip_emit[k] || s_core_wire_uses[k] == 0) continue;
        if (sa->reg == REG_SPILLED || sa->reg == REG_NONE) continue; /* keep the spill round-trip intact */
        bool foldable = true;
        for (uint32_t u = core->start_node; u < core->end_node && foldable; u++) {
            const Node *un = &g_cf.nodes[u];
            if ((un->flags & FLAG_DEAD) || s_arm_skip_emit[u]) continue;
            if (un->in0 != (uint16_t)k) {
                if (un->in1 == (uint16_t)k || un->in2 == (uint16_t)k) foldable = false;
                continue;
            }
            if ((un->op != OP_MEM_LD && un->op != OP_MEM_ST) || un->in1 != WIRE_NONE) {
                foldable = false;
                break;
            }
            uint32_t width = cf_mem_width(MEM_AUX_KIND(un->aux));
            if (width == 0) { foldable = false; break; }
            uint32_t sh = (width >= 8u) ? 3u : (width >= 4u) ? 2u : (width >= 2u) ? 1u : 0u;
            int64_t total = (int64_t)s_local_mem_base + (int64_t)sa->imm + (int64_t)un->imm;
            if (total < 0 || (uint64_t)total > (uint64_t)(4095u << sh) ||
                (total & ((int64_t)width - 1)) != 0) {
                foldable = false;
                break;
            }
        }
        if (!foldable) continue;
        s_arm_skip_emit[k] = 1;
        for (uint32_t u = core->start_node; u < core->end_node; u++) {
            const Node *un = &g_cf.nodes[u];
            if ((un->flags & FLAG_DEAD) || s_arm_skip_emit[u] || un->in0 != (uint16_t)k) continue;
            s_arm_frame_fold[u] = 1;
            s_arm_frame_off[u]  = (int32_t)((int64_t)s_local_mem_base + (int64_t)sa->imm +
                                            (int64_t)un->imm);
        }
    }

    /* Pending call arguments bundle (Darwin ARM64 variadic args go on stack) */
    s_vararg_stack = 0;
    uint32_t stack_arg_offset = 0;
    int32_t  s_flag_wire  = -1;
    uint32_t s_flag_cc    = 1u; /* NE */

    uint32_t pgo_cid = (uint32_t)(core - g_cf.cores);
    uint32_t pgo_br_ord = 0;
    bool profile = g_cf_pgo_gen_path[0] && !core->no_profile;
    if (profile && pgo_cid < MAX_CORES) arm64_emit_pgo_inc(&g_cf_pgo_core_counts[pgo_cid]);

    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || s_arm_skip_emit[i] || g_cf_remat[i]) continue;
        if (CF_DEBUG) cf_debug_pc(s_off, CF_DEBUG->nodes[i]);
        uint8_t op = n->op;
        bool is_fp  = (n->flags & FLAG_FLOAT) != 0;
        bool is_f32 = (n->flags & FLAG_F32) != 0;

        /* Invalidate cached NZCV condition flags on control flow or flag-clobbering ops */
        if (op == OP_LABEL || op == OP_JMP || op == OP_JMP_IND || op == OP_BRZ || op == OP_BRNZ ||
            op == OP_BR_CMP || op == OP_BR_CMP_IMM || op == OP_BR_FCMP ||
            op == OP_CORE_CALL || op == OP_CORE_TAIL || op == OP_EXTERN_CALL || op == OP_CALL_IND || op == OP_RET ||
            op == OP_ATOMIC_CAS || op == OP_TLS_ADDR || op == OP_ARM64_PTRAUTH ||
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
                } else if (getenv("CF_NO_FP_POOL") == NULL &&
                           (!local_pool || (s_off - core->jit_offset) < 512u * 1024u) &&
                           s_fp_pool_cnt < ARM_FP_POOL_MAX) {
                    /* 1-insn PC-relative literal pool load: ldr dd/sd, [pc, #off] */
                    uint32_t pidx = arm64_add_fp_pool(val, local_pool ? core_fp_start : 0u);
                    add_fixup(AFIX_FP_POOL19, pidx);
                    emit32((is_f32 ? 0x1C000000u : 0x5C000000u) | dd);
                } else {
                    /* The pooled literal may be more than 1 MiB away in large objects. */
                    a_mov_imm64(8, val);
                    if (is_f32) emit32(0x1E270000u | (8u << 5) | dd); /* fmov sd, w8 */
                    else        emit32(0x9E670000u | (8u << 5) | dd); /* fmov dd, x8 */
                }
                store_fp_dst(n, dd);
            } else {
                /* An integer store can read zero directly from wzr/xzr. */
                if (val == 0 && cf_pnr_arm_int_store_only(i)) break;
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
            if (op == OP_ADD && s_cinc_cmp[i] != WIRE_NONE) {
                const Node *cm = &g_cf.nodes[s_cinc_cmp[i]];
                uint16_t other_w = (n->in0 == s_cinc_cmp[i]) ? n->in1 : n->in0;
                uint32_t cc = arm64_int_cc(cm->aux);
                if (cm->op == OP_CMP) {
                    uint32_t crn = load_int_op(cm->in0, 16);
                    uint32_t crm = load_int_op(cm->in1, 17);
                    emit32(0xEB00001Fu | (crm << 16) | (crn << 5));
                } else {
                    uint32_t crn = load_int_op(cm->in0, 16);
                    uint32_t imm = (uint32_t)cm->imm;
                    if (imm <= 4095u) emit32(0xF100001Fu | (imm << 10) | (crn << 5));
                    else              emit32(0xF140001Fu | (((imm >> 12) & 0xFFFu) << 10) | (crn << 5));
                }
                uint32_t base = load_int_op(other_w, 8);
                uint32_t rd   = dst_int_reg(n, 8);
                emit32(0x9A800400u | (base << 16) | ((cc ^ 1u) << 12) | (base << 5) | rd);
                store_int_dst(n, rd);
                s_flag_wire = -1;
                break;
            }
            if (op == OP_ADD && s_flag_wire >= 0 &&
                (g_cf.nodes[s_flag_wire].flags & FLAG_BOOL)) {
                if ((int32_t)n->in0 == s_flag_wire || (int32_t)n->in1 == s_flag_wire) {
                    uint16_t other_w = ((int32_t)n->in0 == s_flag_wire) ? n->in1 : n->in0;
                    uint32_t base = load_int_op(other_w, 8);
                    uint32_t rd   = dst_int_reg(n, 8);
                    emit32(0x9A800400u | (base << 16) | ((s_flag_cc ^ 1u) << 12) | (base << 5) | rd);
                    store_int_dst(n, rd);
                    break;
                }
                if (s_inv_cinc_cmp[i] != WIRE_NONE && (int32_t)s_inv_cinc_cmp[i] == s_flag_wire) {
                    uint16_t other_w = (s_arm_skip_emit[n->in1]) ? n->in0 : n->in1;
                    uint32_t base = load_int_op(other_w, 8);
                    uint32_t rd   = dst_int_reg(n, 8);
                    emit32(0x9A800400u | (base << 16) | (s_flag_cc << 12) | (base << 5) | rd);
                    store_int_dst(n, rd);
                    break;
                }
            }
            if (op == OP_OR && n->in0 != WIRE_NONE && n->in1 != WIRE_NONE) {
                uint16_t bsw_src = WIRE_NONE;
                uint16_t lb_base = WIRE_NONE, lb_idx = WIRE_NONE, lb_sk[16];
                int64_t lb_off0 = 0;
                int lb_nsk = 0;
                bool lb_be = false, lb_ok = false;
                if (arm64_match_lebe32_load(n, &lb_base, &lb_idx, &lb_off0, &lb_be, &lb_ok, lb_sk, &lb_nsk)) {
                    uint32_t rb = load_int_op(lb_base, 8);
                    uint32_t ri = load_int_op(lb_idx, 16);
                    uint32_t rd = dst_int_reg(n, 8);
                    uint32_t off_reg = ri;
                    if (lb_off0 != 0) {
                        /* add x17, ri, #lb_off0 */
                        a_add_imm(17u, ri, (uint32_t)lb_off0);
                        off_reg = 17u;
                    }
                    /* ldr wd, [rb, off_reg] (unaligned 32-bit LE load) */
                    emit32(0xB8606800u | (off_reg << 16) | (rb << 5) | rd);
                    if (lb_be) {
                        /* rev wd, wd */
                        emit32(0x5AC00800u | (rd << 5) | rd);
                    }
                    store_int_dst(n, rd);
                    break;
                }
                {
                    uint16_t lb64_sk[32];
                    int lb64_nsk = 0;
                    if (arm64_match_lebe64_load(n, &lb_base, &lb_idx, &lb_off0, &lb_be, lb64_sk, &lb64_nsk)) {
                        uint32_t rb = load_int_op(lb_base, 8);
                        uint32_t ri = load_int_op(lb_idx, 16);
                        uint32_t rd = dst_int_reg(n, 8);
                        uint32_t off_reg = ri;
                        if (lb_off0 != 0) {
                            a_add_imm(17u, ri, (uint32_t)lb_off0);
                            off_reg = 17u;
                        }
                        /* ldr xd, [rb, off_reg] (unaligned 64-bit LE load) */
                        emit32(0xF8606800u | (off_reg << 16) | (rb << 5) | rd);
                        if (lb_be) {
                            /* rev xd, xd */
                            emit32(0xDAC00C00u | (rd << 5) | rd);
                        }
                        store_int_dst(n, rd);
                        break;
                    }
                }
                if (arm64_match_bswap32(n, &bsw_src)) {
                    uint32_t rn = load_int_op(bsw_src, 8);
                    uint32_t rd = dst_int_reg(n, 8);
                    /* rev wd, wn */
                    emit32(0x5AC00800u | (rn << 5) | rd);
                    store_int_dst(n, rd);
                    break;
                }
                if (arm64_match_bswap64(n, &bsw_src)) {
                    uint32_t rn = load_int_op(bsw_src, 8);
                    uint32_t rd = dst_int_reg(n, 8);
                    /* rev xd, xn */
                    emit32(0xDAC00C00u | (rn << 5) | rd);
                    store_int_dst(n, rd);
                    break;
                }
                const Node *na = &g_cf.nodes[n->in0];
                const Node *nb = &g_cf.nodes[n->in1];
                while (na->op == OP_UXTW && na->in0 != WIRE_NONE) na = &g_cf.nodes[na->in0];
                while (nb->op == OP_UXTW && nb->in0 != WIRE_NONE) nb = &g_cf.nodes[nb->in0];
                const Node *shl_n = NULL, *lsr_n = NULL;
                bool a_shl = (na->op == OP_SHL || na->op == OP_SHL_IMM);
                bool b_shl = (nb->op == OP_SHL || nb->op == OP_SHL_IMM);
                bool a_lsr = (na->op == OP_LSR || na->op == OP_LSR_IMM);
                bool b_lsr = (nb->op == OP_LSR || nb->op == OP_LSR_IMM);
                if (a_shl && b_lsr) { shl_n = na; lsr_n = nb; }
                else if (b_shl && a_lsr) { shl_n = nb; lsr_n = na; }
                if (shl_n && lsr_n && shl_n->in0 != WIRE_NONE && lsr_n->in0 != WIRE_NONE) {
                    int s_src = shl_n->in0;
                    int l_src = lsr_n->in0;
                    while (g_cf.nodes[s_src].op == OP_UXTW && g_cf.nodes[s_src].in0 != WIRE_NONE)
                        s_src = g_cf.nodes[s_src].in0;
                    while (g_cf.nodes[l_src].op == OP_UXTW && g_cf.nodes[l_src].in0 != WIRE_NONE)
                        l_src = g_cf.nodes[l_src].in0;
                    if (s_src == l_src) {
                        int64_t shl_amt = -1, lsr_amt = -1;
                        if (shl_n->op == OP_SHL_IMM) shl_amt = (int64_t)(shl_n->aux & 63u);
                        else if (shl_n->in1 != WIRE_NONE && g_cf.nodes[shl_n->in1].op == OP_CONST)
                            shl_amt = g_cf.nodes[shl_n->in1].imm;
                        if (lsr_n->op == OP_LSR_IMM) lsr_amt = (int64_t)(lsr_n->aux & 63u);
                        else if (lsr_n->in1 != WIRE_NONE && g_cf.nodes[lsr_n->in1].op == OP_CONST)
                            lsr_amt = g_cf.nodes[lsr_n->in1].imm;
                        if (shl_amt >= 1 && shl_amt <= 31 &&
                            lsr_amt >= 1 && lsr_amt <= 31 &&
                            (shl_amt + lsr_amt) == 32) {
                            uint32_t rn = load_int_op(s_src, 8);
                            uint32_t rd = dst_int_reg(n, 8);
                            uint32_t ror_imm = (uint32_t)lsr_amt;
                            /* EXTR wd, wn, wn, #ror_imm == ror wd, wn, #ror_imm */
                            emit32(0x13800000u | (rn << 16) | (ror_imm << 10) | (rn << 5) | rd);
                            store_int_dst(n, rd);
                            break;
                        }
                        if (shl_amt >= 1 && shl_amt <= 63 &&
                            lsr_amt >= 1 && lsr_amt <= 63 &&
                            (shl_amt + lsr_amt) == 64 &&
                            shl_n->in0 == lsr_n->in0) {
                            uint32_t rn = load_int_op(shl_n->in0, 8);
                            uint32_t rd = dst_int_reg(n, 8);
                            uint32_t ror_imm = (uint32_t)lsr_amt;
                            /* EXTR xd, xn, xn, #ror_imm == ror xd, xn, #ror_imm */
                            emit32(0x93C00000u | (rn << 16) | (ror_imm << 10) | (rn << 5) | rd);
                            store_int_dst(n, rd);
                            break;
                        }
                    }
                }
            }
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
        case OP_CTZ: case OP_CLZ: {
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rd = dst_int_reg(n, 8);
            if (op == OP_CTZ) {
                emit32(0xDAC00000u | (rn << 5) | 16u); /* rbit x16, rn */
                rn = 16;
            }
            emit32(0xDAC01000u | (rn << 5) | rd); /* clz rd, rn */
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
            if (op == OP_UXTW && n->in0 != WIRE_NONE) {
                const Node *src = &g_cf.nodes[n->in0];
                const Node *uz = src;
                while (uz->op == OP_COPY && uz->in0 != WIRE_NONE) uz = &g_cf.nodes[uz->in0];
                bool already_u32 = (uz->op == OP_UXTW || uz->op == OP_UXTB ||
                                    uz->op == OP_UXTH || arm64_is_ror32_node(uz));
                if (!already_u32 && uz->op == OP_AND && uz->in1 != WIRE_NONE &&
                    g_cf.nodes[uz->in1].op == OP_CONST &&
                    (uint64_t)g_cf.nodes[uz->in1].imm <= 0xFFFFFFFFULL) {
                    already_u32 = true;
                }
                /* A masked AND may be both zero-extending and folded into this
                 * UXTW. Its result register is undefined until we emit it. */
                if (already_u32 && !s_arm_skip_emit[n->in0]) {
                    uint32_t rn = load_int_op(n->in0, 8);
                    uint32_t rd = dst_int_reg(n, 8);
                    if (rd != rn) emit32(0xAA0003E0u | (rn << 16) | rd); /* mov xd, xn */
                    store_int_dst(n, rd);
                    break;
                }
                if (s_arm_skip_emit[n->in0] && !(src->flags & FLAG_FLOAT) &&
                    src->op == OP_SHL_IMM && src->in0 != WIRE_NONE &&
                    (src->aux & 63u) >= 1u && (src->aux & 63u) <= 31u) {
                    uint32_t rn = load_int_op(src->in0, 8);
                    uint32_t rd = dst_int_reg(n, 8);
                    uint32_t k  = src->aux & 31u;
                    uint32_t immr = (32u - k) & 31u;
                    uint32_t imms = 31u - k;
                    /* lsl wd, wn, #k (UBFM 32-bit) */
                    emit32(0x53000000u | (immr << 16) | (imms << 10) | (rn << 5) | rd);
                    store_int_dst(n, rd);
                    break;
                }
                if (s_arm_skip_emit[n->in0] && !(src->flags & FLAG_FLOAT) &&
                    src->in0 != WIRE_NONE && src->in1 != WIRE_NONE &&
                    (src->op == OP_ADD || src->op == OP_SUB || src->op == OP_MUL ||
                     src->op == OP_AND || src->op == OP_OR || src->op == OP_XOR) &&
                    !arm64_is_ror32_node(src)) {
                    uint32_t rn = load_int_op(src->in0, 8);
                    uint32_t rm = load_int_op(src->in1, 16);
                    uint32_t rd = dst_int_reg(n, 8);
                    uint32_t opc = 0;
                    switch (src->op) {
                    case OP_ADD: opc = 0x0B000000u; break; /* add wd, wn, wm */
                    case OP_SUB: opc = 0x4B000000u; break; /* sub wd, wn, wm */
                    case OP_MUL: opc = 0x1B007C00u; break; /* mul wd, wn, wm */
                    case OP_AND: opc = 0x0A000000u; break; /* and wd, wn, wm */
                    case OP_OR:  opc = 0x2A000000u; break; /* orr wd, wn, wm */
                    case OP_XOR: opc = 0x4A000000u; break; /* eor wd, wn, wm */
                    default: break;
                    }
                    emit32(opc | (rm << 16) | (rn << 5) | rd);
                    store_int_dst(n, rd);
                    break;
                }
            }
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
            uint32_t cc = arm64_int_cc(n->aux);
            emit32(0xEB00001Fu | (rm << 16) | (rn << 5));
            if (!s_cmp_flags_only[i]) {
                uint32_t rd = dst_int_reg(n, 8);
                emit32(0x9A9F07E0u | ((cc ^ 1u) << 12) | rd);
                store_int_dst(n, rd);
            }
            s_flag_wire = (int32_t)i;
            s_flag_cc   = cc;
            break;
        }
        case OP_CMP_IMM: {
            if (n->in0 != WIRE_NONE && n->imm == 0 && n->aux == CC_NE &&
                s_flag_wire == (int32_t)n->in0) {
                uint32_t cc = s_flag_cc;
                if (!s_cmp_flags_only[i]) {
                    uint32_t rd = dst_int_reg(n, 8);
                    emit32(0x9A9F07E0u | ((cc ^ 1u) << 12) | rd);
                    store_int_dst(n, rd);
                }
                s_flag_wire = (int32_t)i;
                s_flag_cc   = cc;
                break;
            }
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t cc = arm64_int_cc(n->aux);
            uint32_t imm = (uint32_t)n->imm;
            if (imm <= 4095u) emit32(0xF100001Fu | (imm << 10) | (rn << 5));
            else              emit32(0xF140001Fu | (((imm >> 12) & 0xFFFu) << 10) | (rn << 5));
            if (!s_cmp_flags_only[i]) {
                uint32_t rd = dst_int_reg(n, 8);
                emit32(0x9A9F07E0u | ((cc ^ 1u) << 12) | rd);
                store_int_dst(n, rd);
            }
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
            uint8_t ln = 0, immr = 0, imms = 0;
            if (cf_arm64_encode_logical_imm(mask, true, &ln, &immr, &imms)) {
                emit32(0x92000000u | ((uint32_t)ln << 22) | ((uint32_t)immr << 16) |
                       ((uint32_t)imms << 10) | (rn << 5) | rd);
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
            uint32_t rd = dst_int_reg(n, 8);
            uint32_t ft = is_f32 ? 0u : 1u;
            uint32_t cc;
            if (arm64_is_fp_zero(n->in1)) {
                uint32_t dn = load_fp_op(n->in0, 0);
                cc = arm64_fp_cc(n->aux);
                emit32(0x1E202008u | (ft << 22) | (dn << 5));
            } else if (arm64_is_fp_zero(n->in0)) {
                uint32_t dm = load_fp_op(n->in1, 1);
                cc = arm64_fp_cc(arm64_swap_cc(n->aux));
                emit32(0x1E202008u | (ft << 22) | (dm << 5));
            } else {
                uint32_t dn = load_fp_op(n->in0, 0);
                uint32_t dm = load_fp_op(n->in1, 1);
                cc = arm64_fp_cc(n->aux);
                emit32(0x1E202000u | (ft << 22) | (dm << 16) | (dn << 5));
            }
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
            uint8_t phys = core->slots[slot].phys;
            if (core->slots[slot].is_vec) {
                uint32_t dd = dst_fp_reg(n, 0);
                if (phys != REG_SPILLED && phys != REG_NONE) a_vmov_reg(dd, REG_FP_NUM(phys));
                else a_frame_mem_q(A_LDR_Q, dd, s_extra_int_base + (uint32_t)core->slots[slot].spill_idx * 8u, 0);
                store_fp_dst(n, dd);
            } else if (core->slots[slot].is_fp) {
                uint32_t dd = dst_fp_reg(n, 0);
                if (phys != REG_SPILLED && phys != REG_NONE) a_fmov_reg(dd, REG_FP_NUM(phys), is_f32);
                else a_frame_mem(A_LDR_D, dd, s_extra_int_base + (uint32_t)core->slots[slot].spill_idx * 8u, 0);
                store_fp_dst(n, dd);
            } else {
                uint32_t rd = dst_int_reg(n, 8);
                if (phys != REG_SPILLED && phys != REG_NONE) a_mov_reg(rd, phys);
                else a_frame_mem(A_LDR_X, rd, s_extra_int_base + (uint32_t)core->slots[slot].spill_idx * 8u, 0);
                store_int_dst(n, rd);
            }
            break;
        }
        case OP_FFLOP_WR: {
            int slot = n->imm;
            uint8_t phys = core->slots[slot].phys;
            if (core->slots[slot].is_vec) {
                uint32_t dn = load_fp_op(n->in0, 0);
                if (phys != REG_SPILLED && phys != REG_NONE) a_vmov_reg(REG_FP_NUM(phys), dn);
                else a_frame_mem_q(A_STR_Q, dn, s_extra_int_base + (uint32_t)core->slots[slot].spill_idx * 8u, 0);
            } else if (core->slots[slot].is_fp) {
                uint32_t dn = load_fp_op(n->in0, 0);
                if (phys != REG_SPILLED && phys != REG_NONE) a_fmov_reg(REG_FP_NUM(phys), dn, is_f32);
                else a_frame_mem(A_STR_D, dn, s_extra_int_base + (uint32_t)core->slots[slot].spill_idx * 8u, 0);
            } else {
                uint32_t rn = load_int_op(n->in0, 8);
                if (phys != REG_SPILLED && phys != REG_NONE) a_mov_reg(phys, rn);
                else a_frame_mem(A_STR_X, rn, s_extra_int_base + (uint32_t)core->slots[slot].spill_idx * 8u, 0);
            }
            break;
        }

        /* --- Addresses & Typed Memory --- */
        case OP_ATOMIC_FENCE:
            /* dmb ishld for acquire/consume, dmb ish for release or stronger. */
            emit32(n->imm <= ATOMIC_ACQUIRE ? 0xD50339BFu : 0xD5033BBFu);
            break;
        case OP_ATOMIC_LD: case OP_ATOMIC_ST: case OP_ATOMIC_ADD: case OP_ATOMIC_RMW: case OP_ATOMIC_CAS:
            emit_arm_atomic(n);
            break;
        case OP_LABEL_ADDR: {
            uint32_t rd = dst_int_reg(n, 8);
            if (g_cf.cli_flags & CLI_HOSTED) {
                a_reloc(rd, RELOC_LABEL, (uint32_t)n->imm);
            } else {
                add_fixup(AFIX_LBL_MOV64, (uint32_t)n->imm);
                a_mov64_placeholder(rd);
            }
            store_int_dst(n, rd);
            break;
        }
        case OP_TLS_ADDR:
            if (cf_target_windows()) {
                if (n->aux)
                    cf_die(0, "extern thread-local '%s' is not supported in Windows ARM64 PE images",
                           g_cf.externs[n->imm].name);
                emit32(0xF9400000u | ((0x58u / 8u) << 10) | (18u << 5) | 0u); /* ldr x0,[x18,#0x58] */
                emit32(0xF9400000u);                                         /* ldr x0,[x0] */
                a_reloc(16, RELOC_TLS, (uint32_t)n->imm); /* merged .tls offset */
                emit32(0x8B100000u); /* add x0, x0, x16 */
                a_store_call_result(n);
                break;
            }
            if (g_cf.cli_flags & CLI_HOSTED) {
                if (g_cf.tls_desc && arm64_elf_tls_target() &&
                    g_cf.target_os != CF_OS_OPENBSD) {
                    a_reloc(0, n->aux ? RELOC_EXTERN_TLSDESC : RELOC_TLSDESC, (uint32_t)n->imm);
                    emit32(0xD53BD050u); /* mrs x16, tpidr_el0 */
                    emit32(0x8B100000u); /* add x0, x0, x16 */
                } else if (arm64_elf_dynamic_tls()) {
                    /* General-dynamic TLS: x0 = &tls_index, call
                     * __tls_get_addr. */
                    uint32_t eid = arm64_intern_extern("__tls_get_addr");
                    a_reloc(0, n->aux ? RELOC_EXTERN_TLSGD : RELOC_TLSGD, (uint32_t)n->imm);
                    a_reloc(0, RELOC_CALL_EXTERN, eid);
                } else {
                    a_reloc(0, n->aux ? RELOC_EXTERN_TLS : RELOC_TLS, (uint32_t)n->imm);
                    if (arm64_elf_tls_target()) {
                        /* Initial-exec ELF TLS: adrp/ldr load the TP-relative
                         * offset from the GOT, then add TPIDR_EL0.  The object
                         * writers patch the reserved add to ldr and emit the
                         * TLSIE GOT relocations. */
                        emit32(0xD53BD050u); /* mrs x16, tpidr_el0 */
                        emit32(0x8B100000u); /* add x0, x0, x16 */
                    } else {
                        emit32(0xF9400010u); /* ldr x16, [x0] */
                        emit32(0xD63F0200u); /* blr x16 */
                    }
                }
            } else if (n->aux) {
                if (is_bm)
                    cf_die(0, "extern thread-local '%s' is not available in --bare-metal mode",
                           g_cf.externs[n->imm].name);
                ExternFn *ef = &g_cf.externs[n->imm];
                if (ef->jit_tls_ref) {
                    a_jit_addr(0, (uint64_t)(uintptr_t)cf_jit_tls_ref(ef));
                    a_mov_imm64(16, (uint64_t)(uintptr_t)cf_jit_tls_extern_addr);
                    emit32(0xD63F0200u); /* blr x16 */
                } else {
                    if (!ef->resolved_addr) ef->resolved_addr = cf_resolve_extern(ef->name);
                    a_jit_addr(0, (uint64_t)(uintptr_t)ef->resolved_addr);
                }
            } else if (is_bm) {
                const GlobalVar *var = &g_cf.globals[n->imm];
                a_jit_addr(0, (uint64_t)(uintptr_t)cf_jit_data_ptr() + var->data_off);
            } else {
                /* JIT: per-thread private TLS block owned by runtime.c. */
                const GlobalVar *var = &g_cf.globals[n->imm];
                a_mov_imm64(0, (uint64_t)(uintptr_t)cf_jit_data_ptr());
                a_mov_imm64(1, var->data_off);
                a_mov_imm64(2, var->byte_size);
                a_mov_imm64(16, (uint64_t)(uintptr_t)cf_jit_tls_addr);
                emit32(0xD63F0200u); /* blr x16 */
            }
            a_store_call_result(n);
            break;
        case OP_STACK_ADDR: {
            uint32_t rd = dst_int_reg(n, 8);
            a_frame_addr(rd, s_local_mem_base + (uint32_t)n->imm, 0);
            store_int_dst(n, rd);
            break;
        }
        case OP_ALLOCA: {
            uint32_t count = load_int_op(n->in0, 8);
            uint32_t rd = dst_int_reg(n, 8);
            a_add_imm(8, count, 15);
            emit32(0x927CED08u); /* and x8, x8, #-16 */
            if (cf_target_windows()) {
                /* Step down through the guard page one page at a time. */
                emit32(0xF140051Fu); /* 1: cmp x8, #4096 */
                emit32(0x540000A3u); /* b.lo 2f */
                emit32(0xD14007FFu); /* sub sp, sp, #4096 */
                emit32(0xF94003FFu); /* ldr xzr, [sp] */
                emit32(0xD1400508u); /* sub x8, x8, #4096 */
                emit32(0x17FFFFFBu); /* b 1b */
            }
            emit32(0xCB2863FFu); /* 2: sub sp, sp, x8 */
            a_add_imm(rd, 31, 0);
            store_int_dst(n, rd);
            break;
        }
        case OP_VA_BASE: {
            uint32_t base = n->aux == VA_GR_TOP ? va_gr_top :
                            n->aux == VA_VR_TOP ? va_vr_top : s_win_va_home ? va_home : va_stack_base;
            uint32_t rd = dst_int_reg(n, 8);
            uint32_t offset = base + (uint32_t)n->imm;
            /* Address incoming stack arguments from the saved frame pointer,
             * which stays fixed while SP moves to stage outgoing arguments. */
            if (n->aux == VA_STACK && !arm_frameless)
                a_add_imm(rd, 29, offset - (arm_merged ? 0u : s_frame_size));
            else
                a_frame_addr(rd, offset, s_vararg_stack);
            store_int_dst(n, rd);
            break;
        }
        case OP_GLOB_ADDR: {
            if (fold_glob && s_glob_fold_gid[i] != UINT32_MAX) break; /* folded into MEM_LD/ST */
            uint32_t rd = dst_int_reg(n, 8);
            if (object) {
                a_reloc(rd, RELOC_GLOBAL, global_id_at_offset((uint32_t)n->imm));
            } else if (g_cf.cli_flags & CLI_HOSTED_EXE) {
                a_reloc(rd, RELOC_DATA, (uint32_t)n->imm);
            } else if (is_bm) {
                a_mov_imm64(rd, 0x41000000ULL + (uint32_t)n->imm);
            } else {
                uint64_t base = (uint64_t)(uintptr_t)cf_jit_data_ptr();
                a_jit_addr(rd, base + (uint32_t)n->imm);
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
            } else {
                uint64_t addr = (uint64_t)(uintptr_t)cf_jit_strings_ptr() + (uint64_t)(uint32_t)n->imm;
                a_jit_addr(rd, addr);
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
                if (kind != RELOC_EXTERN && ARM_PTRAUTH()) {
                    s_relocs[s_reloc_count - 1].reg |= ARM_RELOC_PAC;
                    emit32(0xDAC123E0u | rd); /* paciza rd */
                }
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
                a_jit_addr(rd, (uint64_t)(uintptr_t)ef->resolved_addr);
            } else {
                add_fixup(AFIX_CORE_MOV64, (uint32_t)n->imm);
                a_mov64_placeholder(rd);
            }
            store_int_dst(n, rd);
            break;
        }
        case OP_MEM_BLOCK: {
            bool copy = n->in1 != WIRE_NONE;
            uint32_t size = (uint32_t)n->imm;
            if (!size) break;
            uint32_t dest = load_int_op(n->in0, 8);
            uint32_t source = copy ? load_int_op(n->in1, 17) : 0;
            /* Stage the addresses out of x0/x1 before using them as copy
             * data.  PnR never assigns x0/x1/x6/x7, but a call result is
             * legitimately returned in x0 through the ABI, so `dest` or
             * `source` can be x0 here.  Without staging, `ldp x0,x1,[x0]`
             * overwrites the source address with the loaded data and the
             * next iteration reads through it.  x6/x7 are never assigned and
             * load_int_op only uses x8/x17 as spill scratch. */
            if (copy) {
                a_mov_reg(6, dest);   dest = 6;
                a_mov_reg(7, source); source = 7;
            }
            /* 16 bytes per iteration through x0..x4, all free of dest/source
             * after the staging above; dest/source keep their registers for
             * the unrolled tail. */
            uint32_t iters = size >> 4, tail = size & 15u, head = 0;
            /* Small blocks: unroll instead of paying for loop setup.  x0/x1
             * are argument registers, dead after the prologue. */
            if (size <= 64) {
                uint32_t off = 0;
                for (; off + 16 <= size; off += 16) {
                    uint32_t imm7 = (off / 8u) << 15;
                    if (copy) {
                        emit32(0xA9400000u | imm7 | (1u << 10) | (source << 5)); /* ldp x0,x1,[src] */
                        emit32(0xA9000000u | imm7 | (1u << 10) | (dest << 5));   /* stp x0,x1,[dst] */
                    } else {
                        emit32(0xA9000000u | imm7 | (31u << 10) | (dest << 5) | 31u); /* stp xzr,xzr */
                    }
                }
                for (; off + 8 <= size; off += 8) {
                    if (copy) emit_arm_mem_op(false, MEM_I64, 0, source, WIRE_NONE, 0, (int32_t)off);
                    emit_arm_mem_op(true, MEM_I64, copy ? 0u : 31u, dest, WIRE_NONE, 0, (int32_t)off);
                }
                for (; off < size;) {
                    uint32_t left = size - off;
                    unsigned width = left >= 4 ? 4 : left >= 2 ? 2 : 1;
                    uint8_t kind = width == 4 ? MEM_U32 : width == 2 ? MEM_U16 : MEM_U8;
                    if (copy) emit_arm_mem_op(false, kind, 0, source, WIRE_NONE, 0, (int32_t)off);
                    emit_arm_mem_op(true, kind, copy ? 0u : 31u, dest, WIRE_NONE, 0, (int32_t)off);
                    off += width;
                }
                break;
            }
            if (iters) {
                a_mov_reg(0, dest);                             /* x0 = dst cursor */
                if (copy) a_mov_reg(1, source);                 /* x1 = src cursor */
                a_mov_imm64(2, iters);                          /* x2 = count */
                uint32_t lbl = cf_new_label(0);
                s_lbl_off[lbl] = s_off;
                if (copy) {
                    emit32(0xA9401023u);                        /* ldp x3, x4, [x1] */
                    emit32(0xA9001003u);                        /* stp x3, x4, [x0] */
                    emit32(0x91004021u);                        /* add x1, x1, #16 */
                } else {
                    emit32(0xA9007C1Fu);                        /* stp xzr, xzr, [x0] */
                }
                emit32(0x91004000u);                            /* add x0, x0, #16 */
                emit32(0xF1000442u);                            /* subs x2, x2, #1 */
                add_fixup(AFIX_LBL_COND19, lbl);
                emit32(0x54000001u);                            /* b.ne loop */
                head = iters << 4;
            }
            for (uint32_t off = 0; off < tail;) {
                uint32_t left = tail - off;
                unsigned width = left >= 8 ? 8 : left >= 4 ? 4 : left >= 2 ? 2 : 1;
                uint8_t kind = width == 8 ? MEM_I64 : width == 4 ? MEM_U32 : width == 2 ? MEM_U16 : MEM_U8;
                int32_t pos = (int32_t)(head + off);
                if (copy) emit_arm_mem_op(false, kind, 0, source, WIRE_NONE, 0, pos);
                emit_arm_mem_op(true, kind, copy ? 0 : 31, dest, WIRE_NONE, 0, pos);
                off += width;
            }
            break;
        }
        case OP_MEM_LD: {
            uint8_t mk = MEM_AUX_KIND(n->aux);
            uint8_t sc = MEM_AUX_SCALE(n->aux);
            if (fold_glob && s_glob_fold_gid[i] != UINT32_MAX) {
                int32_t fold_off = 0;
                if (object) {
                    uint32_t shift = (mk == MEM_I8 || mk == MEM_U8) ? 0u :
                                     (mk == MEM_I16 || mk == MEM_U16) ? 1u :
                                     (mk == MEM_I32 || mk == MEM_U32 || mk == MEM_F32) ? 2u : 3u;
                    a_reloc(shift, RELOC_GLOBAL_LDST, s_glob_fold_gid[i]);
                } else {
                    fold_off = a_jit_fold_addr(16u, s_glob_fold_gid[i]);
                }
                if (mk == MEM_F32 || mk == MEM_F64) {
                    uint32_t dd = dst_fp_reg(n, 0);
                    emit_arm_mem_op(false, mk, dd, 16u, WIRE_NONE, 0, fold_off);
                    store_fp_dst(n, dd);
                } else {
                    uint32_t rd = dst_int_reg(n, 8);
                    emit_arm_mem_op(false, mk, rd, 16u, WIRE_NONE, 0, fold_off);
                    store_int_dst(n, rd);
                }
                break;
            }
            if (n->in1 == WIRE_NONE && !cf_mem_is_volatile(n) &&
                (mk == MEM_I64 || mk == MEM_F64 || mk == MEM_I32 || mk == MEM_U32 || mk == MEM_F32)) {
                uint32_t j = arm64_next_live(core, i, s_arm_skip_emit, false);
                if (j < core->end_node) {
                    const Node *n2 = &g_cf.nodes[j];
                    bool same_base = (s_arm_frame_fold[i] || s_arm_frame_fold[j])
                                         ? (s_arm_frame_fold[i] && s_arm_frame_fold[j])
                                         : (n2->in0 == n->in0);
                    if (n2->op == OP_MEM_LD && n2->in1 == WIRE_NONE && same_base && !cf_mem_is_volatile(n2) &&
                        !(fold_glob && s_glob_fold_gid[j] != UINT32_MAX) &&
                        MEM_AUX_KIND(n2->aux) == mk &&
                        n->reg != REG_NONE && n->reg != REG_SPILLED &&
                        n2->reg != REG_NONE && n2->reg != REG_SPILLED) {
                        int64_t stride = (mk == MEM_I64 || mk == MEM_F64) ? 8 : 4;
                        int64_t o1 = s_arm_frame_fold[i] ? (int64_t)s_arm_frame_off[i] : (int64_t)n->imm;
                        int64_t o2 = s_arm_frame_fold[j] ? (int64_t)s_arm_frame_off[j] : (int64_t)n2->imm;
                        int64_t lo = (o1 < o2) ? o1 : o2;
                        if ((o2 - o1 == stride || o1 - o2 == stride) &&
                            (lo % stride) == 0 && lo >= -64 * stride && lo <= 63 * stride) {
                            bool fp_mk = (mk == MEM_F32 || mk == MEM_F64);
                            uint32_t rt1 = fp_mk ? (uint32_t)REG_FP_NUM(n->reg) : (uint32_t)n->reg;
                            uint32_t rt2 = fp_mk ? (uint32_t)REG_FP_NUM(n2->reg) : (uint32_t)n2->reg;
                            if (o2 < o1) { uint32_t t = rt1; rt1 = rt2; rt2 = t; }
                            if (rt1 != rt2) {
                                uint32_t base = s_arm_frame_fold[i] ? 31u : load_int_op(n->in0, 8);
                                uint32_t opc = (mk == MEM_I64) ? 0xA9400000u :
                                               (mk == MEM_F64) ? 0x6D400000u :
                                               (mk == MEM_F32) ? 0x2D400000u :
                                               (mk == MEM_U32) ? 0x29400000u : 0x69400000u;
                                uint32_t imm7 = (uint32_t)(int32_t)(lo / stride) & 0x7Fu;
                                emit32(opc | (imm7 << 15) | (rt2 << 10) | (base << 5) | rt1);
                                i = j;
                                break;
                            }
                        }
                    }
                }
            }
            uint32_t base = s_arm_frame_fold[i] ? 31u : load_int_op(n->in0, 8);
            int32_t  mem_off = s_arm_frame_fold[i] ? s_arm_frame_off[i] : n->imm;
            if (mk == MEM_F32 || mk == MEM_F64) {
                uint32_t dd = dst_fp_reg(n, 0);
                emit_arm_mem_op(false, mk, dd, base, n->in1, sc, mem_off);
                store_fp_dst(n, dd);
            } else {
                uint32_t rd = dst_int_reg(n, 8);
                emit_arm_mem_op(false, mk, rd, base, n->in1, sc, mem_off);
                store_int_dst(n, rd);
            }
            break;
        }
        case OP_MEM_ST: {
            uint8_t mk = MEM_AUX_KIND(n->aux);
            uint8_t sc = MEM_AUX_SCALE(n->aux);
            if (fold_glob && s_glob_fold_gid[i] != UINT32_MAX) {
                int32_t fold_off = 0;
                uint32_t val_r;
                if (mk == MEM_F32 || mk == MEM_F64) {
                    val_r = load_fp_op(n->in2, 0);
                } else if (!(g_cf.nodes[n->in2].flags & FLAG_FLOAT) &&
                           g_cf.nodes[n->in2].op == OP_CONST &&
                           g_cf.consts[g_cf.nodes[n->in2].imm] == 0) {
                    val_r = 31u;
                } else {
                    val_r = load_int_op(n->in2, 7);
                }
                if (object) {
                    uint32_t shift = (mk == MEM_I8 || mk == MEM_U8) ? 0u :
                                     (mk == MEM_I16 || mk == MEM_U16) ? 1u :
                                     (mk == MEM_I32 || mk == MEM_U32 || mk == MEM_F32) ? 2u : 3u;
                    a_reloc(shift, RELOC_GLOBAL_LDST, s_glob_fold_gid[i]);
                } else {
                    fold_off = a_jit_fold_addr(16u, s_glob_fold_gid[i]);
                }
                emit_arm_mem_op(true, mk, val_r, 16u, WIRE_NONE, 0, fold_off);
                break;
            }
            if (n->in1 == WIRE_NONE && !cf_mem_is_volatile(n) &&
                (mk == MEM_I64 || mk == MEM_F64 || mk == MEM_I32 || mk == MEM_U32 || mk == MEM_F32)) {
                uint32_t j = arm64_next_live(core, i, s_arm_skip_emit, true);
                if (j < core->end_node) {
                    const Node *n2 = &g_cf.nodes[j];
                    uint8_t mk2 = MEM_AUX_KIND(n2->aux);
                    bool same_kind = (mk == mk2) ||
                                     ((mk == MEM_I32 || mk == MEM_U32) && (mk2 == MEM_I32 || mk2 == MEM_U32));
                    if (n2->op == OP_MEM_ST && n2->in1 == WIRE_NONE && !cf_mem_is_volatile(n2) &&
                        ((s_arm_frame_fold[i] || s_arm_frame_fold[j])
                             ? (s_arm_frame_fold[i] && s_arm_frame_fold[j])
                             : (n2->in0 == n->in0)) &&
                        !(fold_glob && s_glob_fold_gid[j] != UINT32_MAX) && same_kind) {
                        int64_t stride = (mk == MEM_I64 || mk == MEM_F64) ? 8 : 4;
                        int64_t o1 = s_arm_frame_fold[i] ? (int64_t)s_arm_frame_off[i] : (int64_t)n->imm;
                        int64_t o2 = s_arm_frame_fold[j] ? (int64_t)s_arm_frame_off[j] : (int64_t)n2->imm;
                        int64_t lo = (o1 < o2) ? o1 : o2;
                        if ((o2 - o1 == stride || o1 - o2 == stride) &&
                            (lo % stride) == 0 && lo >= -64 * stride && lo <= 63 * stride) {
                            bool fp_mk = (mk == MEM_F32 || mk == MEM_F64);
                            bool ok_pair = true;
                            uint32_t rt1 = 0, rt2 = 0;
                            if (fp_mk) {
                                bool sp1 = (g_cf.nodes[n->in2].reg == REG_SPILLED);
                                bool sp2 = (g_cf.nodes[n2->in2].reg == REG_SPILLED);
                                uint32_t raw1 = sp1 ? 0u : (uint32_t)REG_FP_NUM(g_cf.nodes[n->in2].reg);
                                uint32_t raw2 = sp2 ? 1u : (uint32_t)REG_FP_NUM(g_cf.nodes[n2->in2].reg);
                                if ((sp1 && !sp2 && raw2 == 0u) || (sp2 && !sp1 && raw1 == 1u)) {
                                    ok_pair = false;
                                } else {
                                    rt1 = load_fp_op(n->in2, 0);
                                    rt2 = load_fp_op(n2->in2, 1);
                                }
                            } else {
                                bool z1 = !(g_cf.nodes[n->in2].flags & FLAG_FLOAT) &&
                                          g_cf.nodes[n->in2].op == OP_CONST &&
                                          g_cf.consts[g_cf.nodes[n->in2].imm] == 0;
                                bool z2 = !(g_cf.nodes[n2->in2].flags & FLAG_FLOAT) &&
                                          g_cf.nodes[n2->in2].op == OP_CONST &&
                                          g_cf.consts[g_cf.nodes[n2->in2].imm] == 0;
                                bool sp1 = !z1 && (g_cf.nodes[n->in2].reg == REG_SPILLED);
                                bool sp2 = !z2 && (g_cf.nodes[n2->in2].reg == REG_SPILLED);
                                uint32_t raw1 = z1 ? 31u : (sp1 ? 7u : (uint32_t)g_cf.nodes[n->in2].reg);
                                uint32_t raw2 = z2 ? 31u : (sp2 ? 17u : (uint32_t)g_cf.nodes[n2->in2].reg);
                                if ((sp1 && !sp2 && raw2 == 7u) || (sp2 && !sp1 && raw1 == 17u)) {
                                    ok_pair = false;
                                } else {
                                    rt1 = z1 ? 31u : load_int_op(n->in2, 7);
                                    rt2 = z2 ? 31u : load_int_op(n2->in2, 17);
                                }
                            }
                            if (ok_pair) {
                                uint32_t base = s_arm_frame_fold[i] ? 31u : load_int_op(n->in0, 8);
                                if (o2 < o1) { uint32_t t = rt1; rt1 = rt2; rt2 = t; }
                                uint32_t opc = (mk == MEM_I64) ? 0xA9000000u :
                                               (mk == MEM_F64) ? 0x6D000000u :
                                               (mk == MEM_F32) ? 0x2D000000u : 0x29000000u;
                                uint32_t imm7 = (uint32_t)(int32_t)(lo / stride) & 0x7Fu;
                                emit32(opc | (imm7 << 15) | (rt2 << 10) | (base << 5) | rt1);
                                i = j;
                                break;
                            }
                        }
                    }
                }
            }
            uint32_t base = s_arm_frame_fold[i] ? 31u : load_int_op(n->in0, 8);
            int32_t  mem_off = s_arm_frame_fold[i] ? s_arm_frame_off[i] : n->imm;
            if (mk == MEM_F32 || mk == MEM_F64) {
                uint32_t ds = load_fp_op(n->in2, 0);
                emit_arm_mem_op(true, mk, ds, base, n->in1, sc, mem_off);
            } else if (!(g_cf.nodes[n->in2].flags & FLAG_FLOAT) &&
                       g_cf.nodes[n->in2].op == OP_CONST &&
                       g_cf.consts[g_cf.nodes[n->in2].imm] == 0) {
                /* Hardware zero register wzr/xzr (reg 31) — 0 mov instructions! */
                emit_arm_mem_op(true, mk, 31u, base, n->in1, sc, mem_off);
            } else {
                /* Use x7 as scratch for spilled store value so it never collides with x8 (base), x16 (addr), or x17 (idx)! */
                uint32_t rs = load_int_op(n->in2, 7);
                emit_arm_mem_op(true, mk, rs, base, n->in1, sc, mem_off);
            }
            break;
        }

        /* --- Control Flow --- */
        case OP_LABEL:
            /* 16-byte align loop-header labels for optimal Apple Silicon / ARM64
             * fetch.  --density trades that padding for size (code is already
             * 4-byte aligned). */
            if (!(g_cf.cli_flags & CLI_DENSITY) &&
                i < (core->cold_start ? core->cold_start : core->end_node) &&
                cf_pnr_is_loop_header((uint32_t)n->imm, i)) {
                while ((s_off & 15u) != 0) emit32(0xD503201Fu); /* nop */
            }
            s_lbl_off[n->imm] = s_off;
            if (profile && n->imm >= 0 && n->imm < MAX_LABELS &&
                cf_pnr_is_loop_header((uint32_t)n->imm, i)) {
                a_mov_imm64(17u, (uint64_t)(uintptr_t)&g_cf_pgo_lbl_counts[n->imm]);
                emit32(0xF9400230u); /* ldr x16, [x17] */
                emit32(0x91000610u); /* add x16, x16, #1 */
                emit32(0xF9000230u); /* str x16, [x17] */
            }
            break;
        case OP_JMP:
            add_fixup(AFIX_LBL_B26, (uint32_t)n->imm);
            emit32(0x14000000u); /* b #0 */
            break;
        case OP_JMP_IND: {
            uint32_t rn = load_int_op(n->in0, 8);
            emit32(0xD61F0000u | (rn << 5)); /* br xn */
            break;
        }
        case OP_SWITCH_TBL: {
            uint32_t tid = (uint32_t)n->imm;
            uint32_t cnt = g_cf.switch_tables[tid].count;
            uint32_t def = g_cf.switch_tables[tid].default_lbl;
            int64_t  min_v = g_cf.switch_tables[tid].min_val;
            uint32_t rn = load_int_op(n->in0, 16);
            /* With min_v == 0 the operand needs no adjustment, so `cmp` and the
             * table load can both use it in place.  Copying it into x16 first
             * cost a `mov` on every dispatch, and dispatch is the hot path in
             * interpreter-shaped code (sampling the Bytecode VM shows 67% of
             * samples inside this sequence, with the spare `mov x16, xN` and a
             * second spare `mov` for `pc + 1` accounting for two of the nine
             * instructions). */
            if (min_v == 0) {
                /* fall through with rn used directly */
            } else if (min_v > 0 && min_v <= 4095) {
                emit32(0xD1000010u | (((uint32_t)min_v & 0xFFFu) << 10) | (rn << 5)); /* sub x16, rn, #min_v */
                rn = 16u;
            } else if (min_v < 0 && -min_v <= 4095) {
                emit32(0x91000010u | (((uint32_t)(-min_v) & 0xFFFu) << 10) | (rn << 5)); /* add x16, rn, #-min_v */
                rn = 16u;
            } else {
                a_mov_imm64(17u, (uint64_t)min_v);
                emit32(0xCB110010u | (rn << 5)); /* sub x16, rn, x17 */
                rn = 16u;
            }
            emit32(0xF1000000u | ((cnt & 0xFFFu) << 10) | (rn << 5) | 31u); /* cmp rn, #cnt */
            add_fixup(AFIX_LBL_COND19, def);
            emit32(0x54000002u);                          /* b.hs def */
            emit32(0x10000091u);                          /* adr x17, #16 (.Ltbl) */
            emit32(0xB8A07A30u | (rn << 16));             /* ldrsw x16, [x17, rn, lsl #2] */
            emit32(0x8B100231u);                          /* add x17, x17, x16 */
            emit32(0xD61F0220u);                          /* br x17 */
            add_fixup(AFIX_SWITCH_TBL, tid);
            for (uint32_t k = 0; k < cnt; k++) emit32(0u);
            s_flag_wire = -1;
            break;
        }
        case OP_BRZ: case OP_BRNZ: {
            bool do_pgo = profile && g_cf_pgo_br_count < MAX_PGO_BRANCHES;
            uint32_t br_ord = pgo_br_ord++;
            if (n->in0 != WIRE_NONE && n->in0 >= core->start_node && s_arm_skip_emit[n->in0]) {
                const Node *wn = &g_cf.nodes[n->in0];
                bool is_nz = (op == OP_BRNZ);
                if (wn->op == OP_AND_IMM) {
                    uint64_t mask = (uint64_t)g_cf.consts[wn->imm];
                    uint32_t rn = load_int_op(wn->in0, 8);
                    if (mask != 0ULL && (mask & (mask - 1ULL)) == 0ULL &&
                        (core->end_node - core->start_node) < 2048u) {
                        uint32_t bit = (uint32_t)__builtin_ctzll(mask);
                        uint32_t b5  = (bit >> 5) & 1u;
                        uint32_t b40 = bit & 31u;
                        uint32_t insn = (is_nz ? 0x37000000u : 0x36000000u) |
                                        (b5 << 31) | (b40 << 19) | rn;
                        if (do_pgo) {
                            arm64_emit_pgo_cond_br(insn ^ 0x01000000u, true, (uint32_t)n->imm, pgo_cid, br_ord);
                        } else {
                            add_fixup(AFIX_LBL_TBZ14, (uint32_t)n->imm);
                            emit32(insn);
                        }
                    } else {
                        uint8_t ln = 0, immr = 0, imms = 0;
                        cf_arm64_encode_logical_imm(mask, true, &ln, &immr, &imms);
                        emit32(0xF200001Fu | ((uint32_t)ln << 22) | ((uint32_t)immr << 16) |
                               ((uint32_t)imms << 10) | (rn << 5));
                        uint32_t cc = is_nz ? 1u : 0u;
                        if (do_pgo) {
                            arm64_emit_pgo_cond_br(0x54000000u | (cc ^ 1u), false, (uint32_t)n->imm, pgo_cid, br_ord);
                        } else {
                            add_fixup(AFIX_LBL_COND19, (uint32_t)n->imm);
                            emit32(0x54000000u | cc);
                        }
                    }
                } else {
                    uint32_t rn = load_int_op(wn->in0, 8);
                    uint32_t rm = load_int_op(wn->in1, 16);
                    emit32(0xEA00001Fu | (rm << 16) | (rn << 5));
                    uint32_t cc = is_nz ? 1u : 0u;
                    if (do_pgo) {
                        arm64_emit_pgo_cond_br(0x54000000u | (cc ^ 1u), false, (uint32_t)n->imm, pgo_cid, br_ord);
                    } else {
                        add_fixup(AFIX_LBL_COND19, (uint32_t)n->imm);
                        emit32(0x54000000u | cc);
                    }
                }
                break;
            }
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t insn = (op == OP_BRZ ? 0xB4000000u : 0xB5000000u) | rn;
            if (do_pgo) {
                arm64_emit_pgo_cond_br(insn ^ 0x01000000u, false, (uint32_t)n->imm, pgo_cid, br_ord);
            } else {
                add_fixup(AFIX_LBL_COND19, (uint32_t)n->imm);
                emit32(insn); /* cbz / cbnz */
            }
            break;
        }
        case OP_BR_CMP: {
            bool do_pgo = profile && g_cf_pgo_br_count < MAX_PGO_BRANCHES;
            uint32_t br_ord = pgo_br_ord++;
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t rm = load_int_op(n->in1, 16);
            emit32(0xEB00001Fu | (rm << 16) | (rn << 5));
            uint32_t cc1 = arm64_int_cc(n->aux);
            uint32_t j = arm64_next_live(core, i, s_arm_skip_emit, false);
            if (!profile && j < core->end_node) {
                const Node *n2 = &g_cf.nodes[j];
                if (n2->imm == n->imm &&
                    (n2->op == OP_BR_CMP || (n2->op == OP_BR_CMP_IMM && (uint32_t)n2->next <= 31u))) {
                    uint32_t cc2  = arm64_int_cc(n2->aux);
                    uint32_t nzcv = arm64_ccmp_true_nzcv(cc2);
                    uint32_t rn2  = load_int_op(n2->in0, 8);
                    if (n2->op == OP_BR_CMP) {
                        uint32_t rm2 = load_int_op(n2->in1, 16);
                        emit32(0xFA400000u | (rm2 << 16) | ((cc1 ^ 1u) << 12) | (rn2 << 5) | nzcv);
                    } else {
                        emit32(0xFA400800u | (((uint32_t)n2->next & 31u) << 16) |
                               ((cc1 ^ 1u) << 12) | (rn2 << 5) | nzcv);
                    }
                    add_fixup(AFIX_LBL_COND19, (uint32_t)n->imm);
                    emit32(0x54000000u | cc2);
                    i = j;
                    break;
                }
            }
            if (do_pgo) {
                arm64_emit_pgo_cond_br(0x54000000u | (cc1 ^ 1u), false, (uint32_t)n->imm, pgo_cid, br_ord);
            } else {
                add_fixup(AFIX_LBL_COND19, (uint32_t)n->imm);
                emit32(0x54000000u | cc1); /* b.cond */
            }
            break;
        }
        case OP_BR_CMP_IMM: {
            bool do_pgo = profile && g_cf_pgo_br_count < MAX_PGO_BRANCHES;
            uint32_t br_ord = pgo_br_ord++;
            uint32_t rn = load_int_op(n->in0, 8);
            uint32_t imm = (uint32_t)n->next;
            if (imm <= 4095u) emit32(0xF100001Fu | (imm << 10) | (rn << 5));
            else              emit32(0xF140001Fu | (((imm >> 12) & 0xFFFu) << 10) | (rn << 5));
            uint32_t cc1 = arm64_int_cc(n->aux);
            uint32_t j = arm64_next_live(core, i, s_arm_skip_emit, false);
            if (!profile && j < core->end_node) {
                const Node *n2 = &g_cf.nodes[j];
                if (n2->imm == n->imm &&
                    (n2->op == OP_BR_CMP || (n2->op == OP_BR_CMP_IMM && (uint32_t)n2->next <= 31u))) {
                    uint32_t cc2  = arm64_int_cc(n2->aux);
                    uint32_t nzcv = arm64_ccmp_true_nzcv(cc2);
                    uint32_t rn2  = load_int_op(n2->in0, 8);
                    if (n2->op == OP_BR_CMP) {
                        uint32_t rm2 = load_int_op(n2->in1, 16);
                        emit32(0xFA400000u | (rm2 << 16) | ((cc1 ^ 1u) << 12) | (rn2 << 5) | nzcv);
                    } else {
                        emit32(0xFA400800u | (((uint32_t)n2->next & 31u) << 16) |
                               ((cc1 ^ 1u) << 12) | (rn2 << 5) | nzcv);
                    }
                    add_fixup(AFIX_LBL_COND19, (uint32_t)n->imm);
                    emit32(0x54000000u | cc2);
                    i = j;
                    break;
                }
            }
            if (do_pgo) {
                arm64_emit_pgo_cond_br(0x54000000u | (cc1 ^ 1u), false, (uint32_t)n->imm, pgo_cid, br_ord);
            } else {
                add_fixup(AFIX_LBL_COND19, (uint32_t)n->imm);
                emit32(0x54000000u | cc1);
            }
            break;
        }
        case OP_BR_FCMP: {
            bool do_pgo = profile && g_cf_pgo_br_count < MAX_PGO_BRANCHES;
            uint32_t br_ord = pgo_br_ord++;
            uint32_t ft = is_f32 ? 0u : 1u;
            uint32_t cc;
            if (arm64_is_fp_zero(n->in1)) {
                uint32_t dn = load_fp_op(n->in0, 0);
                cc = arm64_fp_cc(n->aux);
                emit32(0x1E202008u | (ft << 22) | (dn << 5));
            } else if (arm64_is_fp_zero(n->in0)) {
                uint32_t dm = load_fp_op(n->in1, 1);
                cc = arm64_fp_cc(arm64_swap_cc(n->aux));
                emit32(0x1E202008u | (ft << 22) | (dm << 5));
            } else {
                uint32_t dn = load_fp_op(n->in0, 0);
                uint32_t dm = load_fp_op(n->in1, 1);
                cc = arm64_fp_cc(n->aux);
                emit32(0x1E202000u | (ft << 22) | (dm << 16) | (dn << 5));
            }
            if (do_pgo) {
                arm64_emit_pgo_cond_br(0x54000000u | (cc ^ 1u), false, (uint32_t)n->imm, pgo_cid, br_ord);
            } else {
                add_fixup(AFIX_LBL_COND19, (uint32_t)n->imm);
                emit32(0x54000000u | cc);
            }
            break;
        }

        /* --- Function Calls & Variadic Darwin/Linux ABI --- */
        case OP_ARG: {
            uint32_t ridx = n->aux & ~ARG_QUAD;
            bool quad = (n->aux & ARG_QUAD) != 0;
            if (a_arg_stacked(n)) {
                if (s_vararg_stack == 0) {
                    uint32_t size = 0;
                    for (uint32_t j = i; j < core->end_node && g_cf.nodes[j].op == OP_ARG; j++) {
                        const Node *arg = &g_cf.nodes[j];
                        if (a_arg_stacked(arg))
                            a_reserve_stack_arg(&size, a_arg_stack_size(arg));
                    }
                    s_vararg_stack = (size + 15u) & ~15u;
                    a_sub_imm(31, 31, s_vararg_stack);
                    stack_arg_offset = 0;
                }
                uint32_t size = a_arg_stack_size(n);
                uint32_t offset = a_reserve_stack_arg(&stack_arg_offset, size);
                if (quad) {
                    uint32_t address = a_arg_address(n, s_vararg_stack);
                    for (uint32_t part = 0; part < 16; part += 8) {
                        emit_arm_mem_op(false, MEM_I64, 16, address, WIRE_NONE, 0, (int32_t)part);
                        a_stack_mem(A_STR_X, 16, 31, (int32_t)(offset + part));
                    }
                    break;
                }
                const Node *src = &g_cf.nodes[n->in0];
                uint32_t reg;
                if (g_cf_remat[n->in0]) {
                    reg = load_int_op(n->in0, 8);
                } else if (src->reg == REG_SPILLED) {
                    reg = is_fp ? 31 : 8;
                    a_frame_mem(is_fp ? A_LDR_D : A_LDR_X, reg,
                                s_spill_base + (uint32_t)src->next * 8u, s_vararg_stack);
                } else if (is_fp) {
                    reg = REG_FP_NUM(src->reg);
                } else {
                    reg = src->reg;
                }
                uint8_t kind = a_stack_arg_kind(size, is_fp, true);
                emit_arm_mem_op(true, kind, reg, 31, WIRE_NONE, 0, (int32_t)offset);
                break;
            }
            if (quad) {
                a_vmem_op(false, ridx, a_arg_address(n, s_vararg_stack), WIRE_NONE, 0);
            } else if (is_fp && a_arg_in_gpr(n)) {
                const Node *src = &g_cf.nodes[n->in0];
                if (src->reg == REG_SPILLED)
                    a_frame_mem(A_LDR_X, ridx, s_spill_base + (uint32_t)src->next * 8u, s_vararg_stack);
                else
                    emit32((is_f32 ? 0x1E260000u : 0x9E660000u) | ((uint32_t)REG_FP_NUM(src->reg) << 5) | ridx); /* fmov w/x, s/d */
            } else if (is_fp) {
                const Node *src = &g_cf.nodes[n->in0];
                if (src->reg == REG_SPILLED) {
                    a_frame_mem(A_LDR_D, ridx, s_spill_base + (uint32_t)src->next * 8u, s_vararg_stack);
                } else {
                    a_fmov_reg(ridx, REG_FP_NUM(src->reg), is_f32);
                }
            } else {
                Node *src = &g_cf.nodes[n->in0];
                if (g_cf_remat[n->in0]) {
                    uint32_t r = load_int_op(n->in0, ridx);
                    if (r != ridx) a_mov_reg(ridx, r);
                } else if (src->reg == REG_SPILLED) {
                    a_frame_mem(A_LDR_X, ridx, s_spill_base + (uint32_t)src->next * 8u, s_vararg_stack);
                } else {
                    a_mov_reg(ridx, src->reg);
                }
            }
            break;
        }

        case OP_CORE_CALL: {
            const IPCore *callee = &g_cf.cores[n->imm];
            if (cf_preemptible_function(callee) && callee->weak) {
                /* A same-object branch to a weak definition can be resolved
                 * by the assembler before the linker chooses its definition. */
                a_reloc(16, RELOC_PUBLIC_CORE, (uint32_t)n->imm);
                if (ARM_PTRAUTH()) {
                    s_relocs[s_reloc_count - 1].reg |= ARM_RELOC_PAC;
                    emit32(0xDAC123F0u); /* paciza x16 */
                    emit32(0xD63F0A1Fu); /* blraaz x16 */
                } else {
                    emit32(0xD63F0200u); /* blr x16 */
                }
            } else if ((g_cf.cli_flags & (CLI_HOSTED_OBJ | CLI_GC_FUNCTIONS)) ==
                       (CLI_HOSTED_OBJ | CLI_GC_FUNCTIONS)) {
                a_reloc(0, RELOC_CALL, (uint32_t)n->imm);
#ifndef __APPLE__
            } else if (cf_preemptible_function(callee)) {
                a_reloc(0, RELOC_CALL, (uint32_t)n->imm);
#endif
            } else {
                /* Mach-O emits one text atom, so the assembler would resolve
                 * same-object strong calls to this displacement anyway. */
                add_fixup(AFIX_CORE_BL26, (uint32_t)n->imm);
                emit32(0x94000000u); /* bl #0 */
            }
            if (s_vararg_stack > 0) { a_add_imm(31, 31, s_vararg_stack); s_vararg_stack = 0; }
            a_store_call_result(n);
            break;
        }
        case OP_CORE_TAIL: {
            if ((uint32_t)n->imm == core_idx) {
                add_fixup(AFIX_CORE_TAIL26, (uint32_t)n->imm);
                emit32(0x14000000u); /* b body_offset */
            } else {
                if (!arm_frameless) {
                    emit_arm64_epilogue_restore(arm_merged);
                    if (ARM_PTRAUTH()) emit32(0xD50323FFu); /* autibsp */
                }
                if ((g_cf.cli_flags & (CLI_HOSTED_OBJ | CLI_GC_FUNCTIONS)) ==
                    (CLI_HOSTED_OBJ | CLI_GC_FUNCTIONS)) {
                    a_reloc(0, RELOC_TAIL, (uint32_t)n->imm);
                } else {
                    add_fixup(AFIX_CORE_B26, (uint32_t)n->imm);
                    emit32(0x14000000u); /* b callee->jit_offset */
                }
            }
            break;
        }
        case OP_EXTERN_CALL: {
            ExternFn *ef = &g_cf.externs[n->imm];
            if (is_bm) cf_die(0, "extern call '%s' not available in --bare-metal mode", ef->name);
#if defined(__APPLE__) && !defined(CF_EMBED)
            uint32_t sc_arg2 = 0, sc_call2 = 0;
            if (s_vararg_stack == 0 && !ef->weak &&
                arm64_find_sincos_pair(core, i, s_arm_skip_emit, &sc_arg2, &sc_call2)) {
                uint32_t sc_eid = arm64_intern_extern("__sincos_stret");
                ExternFn *sc_ef = &g_cf.externs[sc_eid];
                if (g_cf.cli_flags & CLI_HOSTED) {
                    a_reloc(0, RELOC_CALL_EXTERN, sc_eid);
                } else if (cf_link_active()) {
                    arm64_emit_link_call(sc_ef);
                } else {
                    if (!sc_ef->resolved_addr) sc_ef->resolved_addr = cf_resolve_extern(sc_ef->name);
                    if (!sc_ef->resolved_addr) {
                        cf_die(0, "unresolved external symbol '%s'", sc_ef->name);
                    }
                    a_mov_imm64(16, (uint64_t)(uintptr_t)sc_ef->resolved_addr);
                    emit32(0xD63F0200u); /* blr x16 */
                }
                const Node *n2 = &g_cf.nodes[sc_call2];
                bool is_sin1 = (strcmp(ef->name, "sin") == 0);
                /* Darwin __sincos_stret returns sin in d0, cos in d1. */
                if (is_sin1) {
                    a_store_fp_call_reg(n2, 1u); /* cos -> d1 */
                    a_store_fp_call_reg(n,  0u); /* sin -> d0 */
                } else {
                    a_store_fp_call_reg(n,  1u); /* cos -> d1 */
                    a_store_fp_call_reg(n2, 0u); /* sin -> d0 */
                }
                s_arm_skip_emit[sc_arg2]  = 1;
                s_arm_skip_emit[sc_call2] = 1;
                break;
            }
#endif
            if (g_cf.cli_flags & CLI_HOSTED) {
                if (ef->weak) {
                    a_reloc(16, RELOC_EXTERN, (uint32_t)n->imm);
                    emit32(ARM_PTRAUTH() ? 0xD63F0A1Fu : 0xD63F0200u); /* blraaz x16 / blr x16 */
                } else {
                    a_reloc(0, RELOC_CALL_EXTERN, (uint32_t)n->imm);
                }
            } else if (cf_link_active()) {
                arm64_emit_link_call(ef);
            } else {
                if (!ef->resolved_addr) ef->resolved_addr = cf_resolve_extern(ef->name);
                if (!ef->resolved_addr) {
                    cf_die(0, "unresolved external symbol '%s' (not available for this target)",
                           ef->name);
                }
                a_mov_imm64(16, (uint64_t)(uintptr_t)ef->resolved_addr);
                emit32(0xD63F0200u); /* blr x16 */
            }
            if (s_vararg_stack > 0) { a_add_imm(31, 31, s_vararg_stack); s_vararg_stack = 0; }
            a_store_call_result(n);
            break;
        }
        case OP_CALL_IND: {
            const Node *src = &g_cf.nodes[n->in0];
            if (g_cf_remat[n->in0]) {
                uint32_t r = load_int_op(n->in0, 17);
                if (r != 17u) a_mov_reg(17, r);
            } else if (src->reg == REG_SPILLED) {
                a_frame_mem(A_LDR_X, 17, s_spill_base + (uint32_t)src->next * 8u, s_vararg_stack);
            } else {
                a_mov_reg(17, src->reg);
            }
            emit32((ARM_PTRAUTH() ? 0xD63F081Fu : 0xD63F0000u) | (17u << 5)); /* blraaz x17 / blr x17 */
            if (s_vararg_stack > 0) { a_add_imm(31, 31, s_vararg_stack); s_vararg_stack = 0; }
            a_store_call_result(n);
            break;
        }

        case OP_RET: {
            if (n->in0 != WIRE_NONE) {
                if (n->aux & ARG_QUAD) {
                    a_vmem_op(false, 0, load_int_op(n->in0, 8), WIRE_NONE, 0);
                } else if (is_fp) {
                    uint32_t dn = load_fp_op(n->in0, 0);
                    a_fmov_reg(0, dn, is_f32);
                } else {
                    uint32_t rn = load_int_op(n->in0, 0);
                    a_mov_reg(0, rn);
                }
            }
            if (i + 1 < core->end_node) {
                if (arm_frameless) {
                    emit32(0xD65F03C0u); /* ret */
                } else {
                    add_fixup(AFIX_LBL_B26, s_epi_lbl);
                    epi_referenced = true;
                    emit32(0x14000000u);
                }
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
        case OP_VADD: case OP_VSUB: case OP_VMUL: case OP_VMIN: case OP_VMAX: {
            uint32_t vn = load_fp_op(n->in0, 0);
            uint32_t vm = load_fp_op(n->in1, 1);
            uint32_t vd = dst_fp_reg(n, 0);
            uint32_t opc = 0;
            if (op == OP_VADD) {
                opc = (n->aux == VEC_I8x16) ? 0x4E208400u :   /* add.16b */
                      (n->aux == VEC_I32x4) ? 0x4EA08400u :
                      (n->aux == VEC_I64x2) ? 0x4EE08400u :
                      (n->aux == VEC_F32x4) ? 0x4E20D400u : 0x4E60D400u;
            } else if (op == OP_VSUB) {
                opc = (n->aux == VEC_I8x16) ? 0x6E208400u :   /* sub.16b */
                      (n->aux == VEC_I32x4) ? 0x6EA08400u :
                      (n->aux == VEC_I64x2) ? 0x6EE08400u :
                      (n->aux == VEC_F32x4) ? 0x4EA0D400u : 0x4EE0D400u;
            } else if (op == OP_VMIN) {
                opc = (n->aux == VEC_I32x4) ? 0x4EA06C00u :
                      (n->aux == VEC_F32x4) ? 0x4EA0F400u : 0x4EE0F400u;
            } else if (op == OP_VMAX) {
                opc = (n->aux == VEC_I32x4) ? 0x4EA06400u :
                      (n->aux == VEC_F32x4) ? 0x4E20F400u : 0x4E60F400u;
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
        case OP_VCMPEQZ: {
            uint32_t vn = load_fp_op(n->in0, 0);
            uint32_t vd = dst_fp_reg(n, 0);
            emit32(0x4E209800u | (vn << 5) | vd); /* cmeq vd.16b, vn.16b, #0 */
            store_fp_dst(n, vd);
            break;
        }
        case OP_VPADAL: {
            /* acc.4s += pairwise-widen(u8 src) twice: uaddlp to u16, then
             * uadalp to u32.  All 16 source bytes land in the accumulator.
             * v0-v2 are the only scratch registers (as VFMA assumes); v8-v15
             * are call-crossing slots and v16-v31 combinational wires. */
            uint32_t va = load_fp_op(n->in0, 0);
            uint32_t vs = load_fp_op(n->in1, 1);
            uint32_t vd = dst_fp_reg(n, 0);
            if (vd == va) {
                uint32_t tmp = (vs != 0u && va != 0u) ? 0u : (vs != 1u && va != 1u) ? 1u : 2u;
                emit32(0x6E202800u | (vs << 5) | tmp);  /* uaddlp tmp.8h, vs.16b */
                emit32(0x6E606800u | (tmp << 5) | va);  /* uadalp va.4s, tmp.8h */
            } else {
                emit32(0x6E202800u | (vs << 5) | vd);   /* uaddlp vd.8h, vs.16b */
                emit32(0x6E606800u | (vd << 5) | va);   /* uadalp va.4s, vd.8h */
                a_vmov_reg(vd, va);
            }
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
        case OP_ASM_FIXED:
            emit32((uint32_t)n->imm);
            break;
        case OP_ARM64_ASM_REG: {
            uint32_t lhs = load_int_op(n->in0, 8);
            bool unary = n->in1 == WIRE_NONE;
            uint32_t rhs = unary ? 0 : load_int_op(n->in1, 16);
            uint32_t rd = dst_int_reg(n, 8);
            emit32(cf_arm64_asm_regs((uint32_t)n->imm, unary, rd, lhs, rhs));
            store_int_dst(n, rd);
            break;
        }
        case OP_ARM64_PTRAUTH:
            emit_arm64_ptrauth(n);
            break;
        case OP_COMPILER_BARRIER:
            break;
        case OP_BREAKPOINT:
            emit32(0xD4200000u | ((uint32_t)n->imm << 5));
            break;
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
        last_emitted_op = (uint8_t)op;
    }

    /* ---- Epilogue: Restore d8..d15, x19..x28, frame, FP/LR, ret ---- */
    s_lbl_off[s_epi_lbl] = s_off;

    if (epi_referenced || (last_emitted_op != OP_CORE_TAIL && last_emitted_op != OP_JMP)) {
        static struct {
            uint8_t  gpr_pairs, fp_pairs;
            uint16_t frame_size;
            uint32_t off;
        } s_epi_stubs[128];
        static uint32_t s_epi_stub_cnt = 0;
        static uint8_t *s_epi_buf = NULL;
        static uint32_t s_epi_last_off = 0;
        if (s_epi_buf != g_cf.jit_buf || s_off < s_epi_last_off) {
            s_epi_stub_cnt = 0;
            s_epi_buf = g_cf.jit_buf;
        }
        s_epi_last_off = s_off;

        bool can_share_epi = cf_link_active() &&
                             !(g_cf.cli_flags & (CLI_HOSTED | CLI_BARE_METAL)) &&
                             !arm_frameless && arm_merged && !s_dynamic_stack &&
                             !s_win_split && !s_win_va_home && !ARM_PTRAUTH() &&
                             (s_gpr_pairs + s_fp_pairs) >= 1 &&
                             s_frame_size <= UINT16_MAX;
        uint32_t found_off = UINT32_MAX;
        if (can_share_epi) {
            for (uint32_t e = 0; e < s_epi_stub_cnt; e++) {
                if (s_epi_stubs[e].gpr_pairs == (uint8_t)s_gpr_pairs &&
                    s_epi_stubs[e].fp_pairs == (uint8_t)s_fp_pairs &&
                    s_epi_stubs[e].frame_size == (uint16_t)s_frame_size &&
                    s_off > s_epi_stubs[e].off &&
                    (s_off - s_epi_stubs[e].off) < 0x07ffffffu) {
                    found_off = s_epi_stubs[e].off;
                    break;
                }
            }
        }
        if (found_off != UINT32_MAX) {
            int32_t rel = (int32_t)found_off - (int32_t)s_off;
            emit32(0x14000000u | (((uint32_t)(rel >> 2)) & 0x03FFFFFFu)); /* b shared_epilogue */
        } else {
            uint32_t stub_off = s_off;
            if (!arm_frameless) emit_arm64_epilogue_restore(arm_merged);
            emit32(!arm_frameless && ARM_PTRAUTH() ? 0xD65F0FFFu : 0xD65F03C0u); /* retab / ret */
            if (can_share_epi && s_epi_stub_cnt < 128) {
                s_epi_stubs[s_epi_stub_cnt].gpr_pairs  = (uint8_t)s_gpr_pairs;
                s_epi_stubs[s_epi_stub_cnt].fp_pairs   = (uint8_t)s_fp_pairs;
                s_epi_stubs[s_epi_stub_cnt].frame_size = (uint16_t)s_frame_size;
                s_epi_stubs[s_epi_stub_cnt].off        = stub_off;
                s_epi_stub_cnt++;
            }
        }
    }

    /* Place the function's literals after its return. */
    if (local_pool && s_fp_pool_cnt > core_fp_start) {
        if (s_off & 4u) emit32(0xD503201Fu); /* nop to 8-byte align */
        uint32_t fp_base = s_off;
        uint32_t n_lit = s_fp_pool_cnt - core_fp_start;
        arm64_reserve_output(n_lit * 8u, "ARM64 local FP pool overflow");
        memcpy(g_cf.jit_buf + s_off, s_fp_pool + core_fp_start, (size_t)n_lit * 8u);
        s_off += n_lit * 8u;
        uint32_t out_fix = core_fix_start;
        for (uint32_t f = core_fix_start; f < s_fix_cnt; f++) {
            if (s_fixups[f].kind == AFIX_FP_POOL19) {
                uint32_t target = fp_base + (s_fixups[f].target_id - core_fp_start) * 8u;
                patch_arm_branch(&s_fixups[f], target);
            } else {
                s_fixups[out_fix++] = s_fixups[f];
            }
        }
        s_fix_cnt = out_fix;
        s_fp_pool_cnt = core_fp_start;
    }
#ifdef CF_EMBED
    if (cf_target_windows()) cf_embed_arm64_frame(core->jit_offset, prolog_end, s_off);
#endif
}

static uint32_t s_bm_str_patch;

void cf_arm64_emit_start(void) {
    s_off         = cf_link_active() ? g_cf.jit_base_off : 0;
    s_end         = cf_jit_capacity();
    s_fix_cnt     = 0;
    s_fp_pool_cnt = 0;
    if (s_relocs != s_static_relocs) free(s_relocs);
    s_relocs = s_static_relocs;
    s_reloc_capacity = ARM_STATIC_RELOCS;
    s_reloc_count = 0;
#ifdef CF_EMBED
    cf_embed_arm64_frames_reset();
#endif

    if (g_cf.cli_flags & CLI_BARE_METAL) {
        uint32_t bm_main_bl, bm_init_bl;
        bool has_init = g_cf.init_core_id >= 0;
        s_off = cf_bm_arm64_emit_stub(g_cf.jit_buf, &bm_main_bl,
                                    has_init ? &bm_init_bl : NULL, &s_bm_str_patch);
        if (g_cf.main_core_id < 0) cf_die(0, "--bare-metal requires main() or kmain()");
        if (has_init) record_fixup(bm_init_bl, AFIX_CORE_BL26, (uint32_t)g_cf.init_core_id);
        record_fixup(bm_main_bl, AFIX_CORE_BL26, (uint32_t)g_cf.main_core_id);
    }
}

void cf_arm64_emit_batch(void) {
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (cf_core_has_body(core)) emit_one_core_arm64(core);
    }
}

static void patch_arm_branch(const ArmFixup *fixup, uint32_t target) {
    int32_t delta = ((int32_t)target - (int32_t)fixup->patch_off) >> 2;
    uint32_t insn;
    memcpy(&insn, g_cf.jit_buf + fixup->patch_off, 4);
    if (fixup->kind == AFIX_LBL_TBZ14) {
        if (delta < -8192 || delta >= 8192)
            cf_die(0, "ARM64 tbz/tbnz branch offset out of range (%d)", delta);
        insn |= ((uint32_t)delta & 0x3FFFu) << 5;
    } else if (fixup->kind == AFIX_LBL_COND19 || fixup->kind == AFIX_FP_POOL19) {
        if (delta < -262144 || delta >= 262144)
            cf_die(0, "ARM64 19-bit PC-relative offset out of range (%d)", delta);
        insn |= ((uint32_t)delta & 0x7FFFFu) << 5;
    } else {
        insn |= ((uint32_t)delta & 0x03FFFFFFu);
    }
    memcpy(g_cf.jit_buf + fixup->patch_off, &insn, 4);
}

/* Offsets are relative to the table, so placement of a complete batch
 * leaves them intact. Worker labels must resolve inside that batch. */
static bool patch_switch_table(const ArmFixup *fixup) {
    uint32_t tid = fixup->target_id;
    uint32_t start = g_cf.switch_tables[tid].entry_offset;
    uint32_t count = g_cf.switch_tables[tid].count;
    for (uint32_t k = 0; k < count; k++) {
        uint32_t target = s_lbl_off[g_cf.switch_labels[start + k]];
        if (target >= s_off) return false;
        int32_t rel = (int32_t)(target - fixup->patch_off);
        memcpy(g_cf.jit_buf + fixup->patch_off + k * 4u, &rel, 4);
    }
    return true;
}

void cf_arm64_emit_finish(void) {
    bool is_bm = (g_cf.cli_flags & CLI_BARE_METAL) != 0;
    /* Emit 8-byte aligned read-only FP constant pool right after executable code */
    uint32_t fp_pool_base = 0;
    if (s_fp_pool_cnt > 0) {
        if (s_off & 4u) emit32(0xD503201Fu); /* nop to 8-byte align */
        fp_pool_base = s_off;
        arm64_reserve_output(s_fp_pool_cnt * 8u, "ARM64 JIT FP pool overflow");
        memcpy(g_cf.jit_buf + s_off, s_fp_pool, (size_t)s_fp_pool_cnt * 8u);
        s_off += s_fp_pool_cnt * 8u;
    }

    /* Patch all forward branches, calls & FP literal pool loads */
    for (uint32_t i = 0; i < s_fix_cnt; i++) {
        uint32_t poff = s_fixups[i].patch_off;
        if (s_fixups[i].kind == AFIX_SWITCH_TBL) {
            if (!patch_switch_table(&s_fixups[i])) cf_die(0, "unresolved switch table entry");
            continue;
        }
        if (s_fixups[i].kind == AFIX_CORE_MOV64 || s_fixups[i].kind == AFIX_LBL_MOV64) {
            uint32_t id = s_fixups[i].target_id;
            uint32_t off = s_fixups[i].kind == AFIX_LBL_MOV64 ? s_lbl_off[id] : g_cf.cores[id].jit_offset;
            uint64_t addr = (is_bm ? 0x40080000ULL : (uint64_t)(uintptr_t)g_cf.jit_buf) + off;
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
        case AFIX_LBL_COND19:
        case AFIX_LBL_TBZ14:   target = s_lbl_off[s_fixups[i].target_id]; break;
        case AFIX_CORE_BL26:
        case AFIX_CORE_B26:    target = g_cf.cores[s_fixups[i].target_id].jit_offset; break;
        case AFIX_CORE_TAIL26: target = g_cf.cores[s_fixups[i].target_id].body_offset; break;
        case AFIX_FP_POOL19:   target = fp_pool_base + s_fixups[i].target_id * 8u; break;
        }
        patch_arm_branch(&s_fixups[i], target);
    }

    /* In bare-metal mode, append g_cf.str_pool and patch str_off */
    if (is_bm) {
        uint32_t str_off = s_off;
        memcpy(g_cf.jit_buf + s_bm_str_patch, &str_off, 4);
        if (g_cf.str_used > 0) {
            if (s_off + g_cf.str_used > s_end)
                cf_die(0, "ARM64 JIT buffer overflow (string pool)");
            memcpy(g_cf.jit_buf + s_off, g_cf.str_pool, g_cf.str_used);
            s_off = (s_off + g_cf.str_used + 7u) & ~7u;
        }
    }

    g_cf.jit_len = s_off;
}

void cf_bitstream_emit_arm64(void) {
    g_cf_pgo_br_count = 0;
    cf_arm64_emit_start();
    cf_arm64_emit_batch();
    cf_arm64_emit_finish();
}

#if CF_FRONTEND_C && defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__)) && \
    !defined(CF_EMBED)
#include "bitstream_arm64_parallel.inc"
#endif

#if (defined(__APPLE__) || defined(__linux__)) && !defined(CF_EMBED)
/* The ELF and Mach-O image writers share an object model. Decorate public
 * C symbols for the target, including when cross-compiling. */
#define ARM_ASM_PREFIX (cf_target_darwin() ? "_" : "")
#ifdef __APPLE__
/* Retain named local symbols as relocation targets in large sections. */
#define ARM_ASM_LOCAL "l"
/* Mach-O PAGE relocations carry a signed 24-bit addend. */
#define ARM_ASM_STRING_SPAN (1u << 23)
#else
#define ARM_ASM_LOCAL ".L"
#endif

#define ARM_ASM_CODE ARM_ASM_LOCAL "cf_code"
#define ARM_ASM_DATA ARM_ASM_LOCAL "cf_data"
#define ARM_ASM_STRINGS ARM_ASM_LOCAL "cf_strings"

/* In-memory relocation markers for ELF initial-exec TLS GOT pairs.  They
 * occupy unused 4-bit Mach-O relocation type numbers because the ELF image
 * writer shares the ARM64 MachObject container internally. */
#define CF_ARM64_RELOC_TLSIE_PAGE21 11
#define CF_ARM64_RELOC_TLSIE_PAGEOFF12 12
#define CF_ARM64_RELOC_TLSGD_PAGE21 13
#define CF_ARM64_RELOC_TLSGD_PAGEOFF12 14
/* TLSDESC uses the last 4-bit relocation type with r_pcrel/r_length grading:
 * page21 (pcrel=1,len=2), ld64_lo12 (pcrel=0,len=2), add_lo12 (pcrel=0,len=3). */
#define CF_ARM64_RELOC_TLSDESC 15
/* The PE writer uses the same internal container, independently of ELF. */
#define CF_ARM64_RELOC_PE_TLS_OFFSET 11

static bool arm_object_is_asm(void) {
    /* A standalone assembly translation unit creates only assembly cores. */
    return cf_standalone_asm();
}

static const char *object_core_name(uint32_t id, char local[32], const char **prefix) {
    const IPCore *core = &g_cf.cores[id];
    if (!core->is_static) {
        *prefix = core->is_asm ? "" : ARM_ASM_PREFIX;
        return core->name;
    }
    *prefix = "";
    snprintf(local, 32, "cf.static.fn.%u", id);
    return local;
}

static const char *object_global_name(uint32_t id, char local[32], const char **prefix) {
    if (!g_cf.globals[id].is_static) {
        *prefix = ARM_ASM_PREFIX;
        return g_cf.globals[id].name;
    }
    *prefix = "";
    snprintf(local, 32, ARM_ASM_LOCAL "cf_var_%u", id);
    return local;
}

static const char *object_extern_name(const ExternFn *symbol, const char **prefix) {
    *prefix = ARM_ASM_PREFIX;
    if (symbol->asm_label) {
        *prefix = "";
        return g_cf.str_pool + symbol->asm_label - 1;
    }
    if (cf_target_darwin() && symbol->is_var) {
        if (strcmp(symbol->name, "stdin") == 0) return "__stdinp";
        if (strcmp(symbol->name, "stdout") == 0) return "__stdoutp";
        if (strcmp(symbol->name, "stderr") == 0) return "__stderrp";
    }
    return symbol->name;
}

typedef struct {
    const char *name;
    const char *prefix;
    const ExternFn *external;
    int64_t addend;
} ArmSymbolRef;

static ArmSymbolRef arm_reloc_symbol(const ArmReloc *addr, char local[32], bool *got) {
    unsigned id = addr->target;
    ArmSymbolRef target = { .prefix = "" };
    *got = true;
    switch (addr->kind) {
    case RELOC_CALL:
    case RELOC_TAIL:
    case RELOC_PUBLIC_CORE:
        target.name = object_core_name(id, local, &target.prefix);
        break;
    case RELOC_CORE:
        if (g_cf.cli_flags & CLI_GC_FUNCTIONS) {
            target.name = object_core_name(id, local, &target.prefix);
        } else {
            target.name = ARM_ASM_CODE;
            target.addend = g_cf.cores[id].jit_offset;
        }
        *got = false;
        break;
    case RELOC_EXTERN:
    case RELOC_EXTERN_TLS:
    case RELOC_EXTERN_TLSGD:
    case RELOC_EXTERN_TLSDESC:
    case RELOC_CALL_EXTERN:
        target.external = &g_cf.externs[id];
        target.name = object_extern_name(target.external, &target.prefix);
        *got = (addr->kind != RELOC_CALL_EXTERN && addr->kind != RELOC_EXTERN_TLSGD &&
                addr->kind != RELOC_EXTERN_TLSDESC) &&
               (target.external->visibility <= VIS_DEFAULT);
        break;
    case RELOC_TLS:
        target.name = object_global_name(id, local, &target.prefix);
        break;
    case RELOC_TLSGD:
    case RELOC_TLSDESC:
        target.name = object_global_name(id, local, &target.prefix);
        *got = false;
        break;
    case RELOC_LABEL:
        target.name = ARM_ASM_CODE;
        target.addend = s_lbl_off[id];
        *got = false;
        break;
    case RELOC_GLOBAL:
    case RELOC_GLOBAL_LDST: {
        uint32_t def_id = cf_global_definition(id);
        if (g_cf.globals[def_id].in_static_bss) {
            target.name = ARM_ASM_LOCAL "cf_static_bss";
            target.prefix = "";
            target.addend += g_cf.globals[def_id].static_bss_off;
            *got = false;
            break;
        }
        target.name = object_global_name(id, local, &target.prefix);
        *got = (addr->kind != RELOC_GLOBAL_LDST) &&
               !g_cf.globals[id].is_static && g_cf.globals[id].visibility <= VIS_DEFAULT;
        break;
    }
    case RELOC_STRING:
        target.name = ARM_ASM_STRINGS;
        target.addend = id;
#ifdef __APPLE__
        if (id >= ARM_ASM_STRING_SPAN) {
            snprintf(local, 32, ARM_ASM_STRINGS "_%u", id / ARM_ASM_STRING_SPAN);
            target.name = local;
            target.addend = id % ARM_ASM_STRING_SPAN;
        }
#endif
        *got = false;
        break;
    default:
        target.name = addr->kind == RELOC_DATA ? ARM_ASM_DATA : ARM_ASM_CODE;
        target.addend = id;
        *got = false;
        break;
    }
    return target;
}

static ArmSymbolRef pointer_init_symbol(const GlobalInit *init, char local[32]) {
    unsigned id = init->sym_id;
    ArmSymbolRef target = { .prefix = "", .addend = init->val };
    switch (init->sym_kind) {
    case INIT_CORE:
        if (g_cf.cores[id].is_static && g_cf.cores[id].is_defined &&
            !(g_cf.cli_flags & CLI_GC_FUNCTIONS)) {
            target.name = ARM_ASM_CODE;
            target.addend = g_cf.cores[id].jit_offset;
        } else {
            target.name = object_core_name(id, local, &target.prefix);
        }
        break;
    case INIT_GLOBAL: {
        uint32_t def_id = cf_global_definition(id);
        if (g_cf.globals[def_id].in_static_bss) {
            target.name = ARM_ASM_LOCAL "cf_static_bss";
            target.prefix = "";
            target.addend += g_cf.globals[def_id].static_bss_off;
        } else {
            target.name = object_global_name(def_id, local, &target.prefix);
        }
        break;
    }
    case INIT_EXTERN:
        target.external = &g_cf.externs[id];
        target.name = object_extern_name(target.external, &target.prefix);
        break;
    case INIT_LABEL:
        target.name = ARM_ASM_CODE;
        target.addend = s_lbl_off[id];
        break;
    default: target.name = ARM_ASM_STRINGS; break;
    }
    return target;
}

static void *object_reserve(void *old, size_t *capacity, size_t count, size_t item_size) {
    if (count <= *capacity) return old;
    if (count > SIZE_MAX / item_size) cf_die(0, "native object buffer overflow");
    size_t next = *capacity ? *capacity : 256;
    while (next < count && next <= (SIZE_MAX / item_size) / 2) next *= 2;
    if (next < count) next = count;
    void *result = realloc(old, next * item_size);
    if (!result) cf_die(0, "cannot allocate native object buffer");
    *capacity = next;
    return result;
}

#include "dwarf.h"
#include "bitstream_arm64_macho.inc"
#include "bitstream_arm64_elf.inc"
#endif

#ifdef CF_EMBED
#include "embed/image_arm64.inc"
#endif

#ifdef CF_EMBED
const CfScratch cf_scratch_arm64[] = {
    CF_SCRATCH_ENTRY(s_lbl_off),
    CF_SCRATCH_ENTRY(s_core_wire_uses),
    CF_SCRATCH_ENTRY(s_glob_fold_gid),
    CF_SCRATCH_ENTRY(s_arm_skip_emit),
    CF_SCRATCH_ENTRY(s_cinc_cmp),
    CF_SCRATCH_ENTRY(s_inv_cinc_cmp),
    CF_SCRATCH_ENTRY(s_cmp_flags_only),
    CF_SCRATCH_ENTRY(s_arm_frame_fold),
    CF_SCRATCH_ENTRY(s_arm_frame_off),
    {NULL, 0}
};
#endif
