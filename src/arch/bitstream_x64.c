/* ============================================================================
 * CFabric — Direct x86-64 (SysV AMD64) Machine-Code Bitstream Generator
 * Emits raw x86-64 bytes straight into g_cf.jit_buf:
 *   - Callee-saved GPR Flip-Flops: rbx, r12..r15 (5 pinned)
 *   - Leaf-core XMM Flip-Flops: xmm4..xmm11 (8 pinned, zero stack traffic!)
 *   - Hardware slices: cmovcc (branchless MUX), lea [base + idx*(1<<k)],
 *     SSE2/SSE4.1 native xmm FP ops (100% compatible with all x86-64 & Rosetta 2)
 *   - Conflict-free SysV AMD64 call staging (guarantees 16B rsp alignment & al=#xmm)
 * ============================================================================ */
#include "cfabric_ir.h"
#include "object.h"
#ifdef CF_EMBED
#include "embed/embed.h"
#endif

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* x86-64 GPR indices */
enum X64Reg {
    X_RAX = 0, X_RCX = 1, X_RDX = 2, X_RBX = 3,
    X_RSP = 4, X_RBP = 5, X_RSI = 6, X_RDI = 7,
    X_R8  = 8, X_R9  = 9, X_R10 = 10, X_R11 = 11,
    X_R12 = 12, X_R13 = 13, X_R14 = 14, X_R15 = 15
};

static const uint8_t X64_CALLEE_LIST[5] = { X_RBX, X_R12, X_R13, X_R14, X_R15 };
static const uint8_t X64_ARG_GPR[6] = { X_RDI, X_RSI, X_RDX, X_RCX, X_R8, X_R9 };

enum X64FixKind {
    XFIX_LBL_REL32 = 0,
    XFIX_CORE_REL32,
    XFIX_TAIL_REL32,
    XFIX_CORE_ABS64,
    XFIX_FP_POOL32,
    XFIX_ABS_DATA,
    XFIX_ABS_STRING,
    XFIX_ABS_EXTERN,
    XFIX_IMAGE_CODE64,
    XFIX_PC_DATA,
    XFIX_PC_STRING,
    XFIX_GOT_GLOBAL,
    XFIX_GOT_CORE,
    XFIX_GOT_EXTERN,
    XFIX_PLT_CORE
};

typedef struct {
    uint32_t patch_off;
    uint32_t kind;
    uint32_t target_id;
    uint8_t  extern_is_var;
    char     extern_name[CF_IDENT_SIZE];
} X64Fixup;

#define X64_FP_POOL_MAX 2048

/* Per-node use summary for the integer-constant immediate-store decision. */
enum {
    X64_USE_OTHER  = 1u, /* used as in0/in1: must be materialized */
    X64_USE_IMM_ST = 2u, /* used as in2 of a byte/dword MEM_ST */
    X64_USE_BAD    = 4u  /* used as in2 of anything else */
};

static uint32_t s_off;
/* Bytes available from g_cf.jit_buf; see the note in bitstream_arm64.c. */
static uint32_t s_end = JIT_BUF_SIZE;
static CF_SCRATCH(X64Fixup, s_fixups, MAX_FIXUPS);
static uint32_t s_fix_cnt;
static CF_SCRATCH(uint32_t, s_lbl_off, MAX_LABELS);
static CF_SCRATCH(uint8_t, s_lbl_seen, MAX_LABELS);
static CF_SCRATCH(uint8_t, s_use_flags, MAX_NODES);
static uint64_t s_fp_pool[X64_FP_POOL_MAX];
static uint32_t s_fp_pool_cnt;

static uint32_t x64_add_fp_pool(uint64_t val) {
    for (uint32_t i = 0; i < s_fp_pool_cnt; i++) {
        if (s_fp_pool[i] == val) return i;
    }
    uint32_t idx = s_fp_pool_cnt++;
    s_fp_pool[idx] = val;
    return idx;
}

/* Per-core RBP-negative frame offsets (everything addressed as [rbp - off]) */
static int32_t  s_extra_flop_off;  /* spilled Flip-Flops (int or FP) */
static int32_t  s_spill_off;       /* spilled combinational wires */
static int32_t  s_local_mem_off;   /* &local, local arrays, structs */
static int32_t  s_va_off;          /* distance from rbp to the variadic save area */
static uint32_t s_frame_below;     /* total bytes between rbp and rsp (steady state) */

/* Register staging is addressed from rbp so a dynamic alloca (which lowers
 * rsp) cannot move it.  Outgoing stack arguments stay rsp-relative. */
static inline int32_t x64_stage_disp(uint32_t off) {
    return (int32_t)off - (int32_t)s_frame_below;
}
static int32_t  s_param_off;       /* incoming int-arg staging (6 slots) */
static uint32_t s_sub_rsp;         /* total bytes subtracted from rsp after pushes */
static uint32_t s_stage_base;      /* outgoing stack-arg extent (16-aligned): the staging
                                    * area sits above it so the two can never overlap */
static uint32_t s_indirect_off;    /* slot for the indirect-call target, above staging */
static uint8_t  s_saved_gprs[7];
static int      s_n_int_saved;
static uint32_t s_epi_lbl;
static bool     s_win64;
static bool     s_dynamic_stack;   /* alloca: rsp is lowered during the body */
static int32_t  s_x87_scratch;     /* 16-byte frame scratch for x87 <-> SSE/GPR */
static uint32_t s_x64_fix_start;   /* first fixup owned by this emit run */
/* Hosted ELF object on Linux x86-64: absolute references are left as
 * relocations for the object writer instead of being patched to runtime
 * addresses.  Distinct from s_win64, which targets a fixed-address PE image. */


/* Each spill slot is 8 bytes on SysV.  Windows x64 has far fewer allocatable
 * XMM registers, so 128-bit vector values do spill there; reserve 16 bytes per
 * slot so a `movdqu` store cannot overlap the next value. */
static inline int32_t x64_flop_stride(void) { return s_win64 ? 16 : 8; }
static inline int32_t x64_spill_stride(void) { return s_win64 ? 16 : 8; }

/* Windows x64 argument registers and frame geometry. */
static const uint8_t X64_WIN_ARG_GPR[4] = { X_RCX, X_RDX, X_R8, X_R9 };
#define X64_WIN_SHADOW 32
#define X64_WIN_FIRST_STACK_ARG 48   /* [rbp+48] after push rbp */

/* Bare-metal x86-64 physical RAM addresses */
#define BM_X64_GLOBALS_ADDR 0x00400000ULL
#define BM_X64_STR_BASE     0x00180000ULL /* strings copied here by bm_x64.c */

#ifdef CF_EMBED
#define X64_HAS(feature) ((cf_embed_x64_features() & CF_EMBED_X64_##feature) != 0)
#else
#define X64_HAS(feature) true
#endif

/* --- Low-Level Byte Emitters --- */
static inline void x64_reserve_output(uint32_t bytes) {
    if (s_off <= s_end && bytes <= s_end - s_off) return;
    s_end = cf_grow_object_buffer(s_off, bytes);
    if (s_off > s_end || bytes > s_end - s_off) cf_die(0, "x86-64 JIT buffer overflow");
}

static inline void eb(uint8_t b) {
    x64_reserve_output(1);
    g_cf.jit_buf[s_off++] = b;
}

static inline void e32(uint32_t v) {
    x64_reserve_output(4);
    memcpy(g_cf.jit_buf + s_off, &v, 4);
    s_off += 4;
}

static inline void e64(uint64_t v) {
    x64_reserve_output(8);
    memcpy(g_cf.jit_buf + s_off, &v, 8);
    s_off += 8;
}

static inline void x_movabs_opcode(int dst);
static void add_xfix(uint32_t kind, uint32_t target_id) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "x86-64 fixup overflow");
    s_fixups[s_fix_cnt].patch_off = s_off;
    s_fixups[s_fix_cnt].kind      = kind;
    s_fixups[s_fix_cnt].target_id = target_id;
    s_fixups[s_fix_cnt].extern_name[0] = '\0';
    s_fixups[s_fix_cnt].extern_is_var = 0;
    s_fix_cnt++;
    e32(0);
}

/* Absolute 64-bit address that must be resolved after the output layout is
 * known (JIT slab or PE image). */
static void add_xfix_abs(uint32_t kind, uint32_t target_id) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "x86-64 fixup overflow");
    s_fixups[s_fix_cnt].patch_off = s_off;
    s_fixups[s_fix_cnt].kind      = kind;
    s_fixups[s_fix_cnt].target_id = target_id;
    s_fixups[s_fix_cnt].extern_name[0] = '\0';
    s_fixups[s_fix_cnt].extern_is_var = 0;
    s_fix_cnt++;
    e64(0);
}

static void x_mov_fixup64(int dst, uint32_t kind, uint32_t target_id) {
    x_movabs_opcode(dst);
    add_xfix_abs(kind, target_id);
}

/* --density: emit a rel8 transfer when the target is already laid out and the
 * displacement fits.  Only backward labels are known in this single pass; the
 * displacement is relative to the end of the 2-byte instruction. */
static bool try_rel8(uint8_t opcode, uint32_t lbl) {
    if (!(g_cf.cli_flags & CLI_DENSITY) || !s_lbl_seen[lbl]) return false;
    /* The 2-byte instruction is emitted next, so its end is s_off + 2. */
    int32_t d = (int32_t)s_lbl_off[lbl] - (int32_t)(s_off + 2);
    if (d < -128 || d > 127) return false;
    eb(opcode);
    eb((uint8_t)(int8_t)d);
    return true;
}

static inline void rex(bool w, int r, int x, int b) {
    uint8_t v = 0x40u | (w ? 8u : 0u) | ((r & 8) ? 4u : 0u) | ((x & 8) ? 2u : 0u) | ((b & 8) ? 1u : 0u);
    if (v != 0x40u) eb(v);
}

static inline void rex_force(bool w, int r, int x, int b) {
    eb((uint8_t)(0x40u | (w ? 8u : 0u) | ((r & 8) ? 4u : 0u) | ((x & 8) ? 2u : 0u) | ((b & 8) ? 1u : 0u)));
}

static inline void modrm_rr(int reg, int rm) {
    eb((uint8_t)(0xC0u | ((reg & 7) << 3) | (rm & 7)));
}

/* Unified ModR/M + SIB + disp emitter for [base + disp] or [base + idx*(1<<scale) + disp] */
static void modrm_mem(int reg, int base, int idx, int scale, int32_t disp) {
    int mod;
    if (disp == 0 && (base & 7) != 5) mod = 0;
    else if (disp >= -128 && disp <= 127) mod = 1;
    else mod = 2;

    if (idx >= 0) {
        eb((uint8_t)((mod << 6) | ((reg & 7) << 3) | 4)); /* rm=4 -> SIB */
        eb((uint8_t)(((scale & 3) << 6) | ((idx & 7) << 3) | (base & 7)));
    } else if ((base & 7) == 4) {
        /* rsp / r12 requires SIB with index=4 (none) */
        eb((uint8_t)((mod << 6) | ((reg & 7) << 3) | 4));
        eb((uint8_t)(0x20u | (base & 7)));
    } else {
        eb((uint8_t)((mod << 6) | ((reg & 7) << 3) | (base & 7)));
    }

    if (mod == 1) eb((uint8_t)(int8_t)disp);
    else if (mod == 2) e32((uint32_t)disp);
}

/* Allocate a frame.  Windows grows the user stack through a guard page, so a
 * single large `sub rsp` would jump over it: touch each page below rsp first,
 * top down, as __chkstk does, so that the prologue stays short enough for
 * its unwind data to describe. */
static void x64_sub_rsp(uint32_t n) {
    if (s_win64 && n >= 4096) {
        eb(0x49); eb(0x89); eb(0xE3);                      /* mov r11, rsp */
        eb(0xB8); e32(n / 4096);                           /* mov eax, pages */
        eb(0x49); eb(0x81); eb(0xEB); e32(4096);           /* 1: sub r11, 4096 */
        eb(0x41); eb(0x84); eb(0x03);                      /* test [r11], al */
        eb(0xFF); eb(0xC8);                                /* dec eax */
        eb(0x75); eb(0xF2);                                /* jnz 1b */
    }
    if (n <= 127) {
        rex(true, 0, 0, X_RSP); eb(0x83); modrm_rr(5, X_RSP); eb((uint8_t)n);
    } else {
        rex(true, 0, 0, X_RSP); eb(0x81); modrm_rr(5, X_RSP); e32(n);
    }
}

static void x64_add_rsp(uint32_t n) {
    if (n <= 127) {
        rex(true, 0, 0, X_RSP); eb(0x83); modrm_rr(0, X_RSP); eb((uint8_t)n);
    } else {
        rex(true, 0, 0, X_RSP); eb(0x81); modrm_rr(0, X_RSP); e32(n);
    }
}

static uint8_t x64_int_cc(uint8_t cc) {
    switch (cc) {
    case CC_EQ: return 0x4; /* E  */
    case CC_NE: return 0x5; /* NE */
    case CC_LT: return 0xC; /* L  */
    case CC_LE: return 0xE; /* LE */
    case CC_GT: return 0xF; /* G  */
    case CC_GE: return 0xD; /* GE */
    case CC_LO: return 0x2; /* B  */
    case CC_LS: return 0x6; /* BE */
    case CC_HI: return 0x7; /* A  */
    case CC_HS: return 0x3; /* AE */
    default:    return 0x5;
    }
}

static uint8_t x64_fp_cc(uint8_t cc) {
    switch (cc) {
    case CC_EQ: return 0x4; /* E  */
    case CC_NE: return 0x5; /* NE */
    case CC_LT: return 0x2; /* B  */
    case CC_LO: return 0x2; /* B  - same flags as LT after ucomisd */
    case CC_LE: return 0x6; /* BE */
    case CC_LS: return 0x6; /* BE - same flags as LE after ucomisd */
    case CC_GT: return 0x7; /* A  */
    case CC_HI: return 0x7; /* A  - same flags as GT after ucomisd */
    case CC_GE: return 0x3; /* AE */
    case CC_HS: return 0x3; /* AE - same flags as GE after ucomisd */
    default:    return 0x5;
    }
}

/* --- Core x86-64 Instruction Helpers --- */
static void x_mov_rr(int dst, int src) {
    if (dst == src) return;
    rex(true, src, 0, dst);
    eb(0x89);
    modrm_rr(src, dst);
}

static void x_movabs_opcode(int dst) {
    rex(true, 0, 0, dst);
    eb((uint8_t)(0xB8 + (dst & 7)));
}

static void x_mov_ri64(int dst, uint64_t val) {
    if (val == 0) {
        /* xor r32, r32 (clears upper 32 bits too!) */
        rex(false, dst, 0, dst);
        eb(0x31);
        modrm_rr(dst, dst);
    } else if (val <= 0x7FFFFFFFULL) {
        /* mov r32, imm32 (zero-extends to 64-bit!) */
        rex(false, 0, 0, dst);
        eb((uint8_t)(0xB8 + (dst & 7)));
        e32((uint32_t)val);
    } else if ((int64_t)val >= -2147483648LL && (int64_t)val <= 2147483647LL) {
        /* mov r/m64, sign-ext imm32 */
        rex(true, 0, 0, dst);
        eb(0xC7);
        modrm_rr(0, dst);
        e32((uint32_t)(int32_t)val);
    } else {
        /* movabs r64, imm64 */
        x_movabs_opcode(dst);
        e64(val);
    }
}

static bool x64_native_object(void) {
#ifdef CF_EMBED
    return (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0; /* position-independent images, Windows too */
#else
    return (g_cf.cli_flags & CLI_HOSTED_OBJ) && !cf_target_windows();
#endif
}

static void x_object_addr(int dst, enum CfObjectTarget kind, uint32_t target) {
    cf_object_add_ref(s_off, kind, target, (unsigned)dst);
    rex(true, dst, 0, 0);
    eb(0x8D);
    eb(0x05u | ((dst & 7) << 3));
    e32(0);
}

static void x_mov_extern(int dst, ExternFn *ef) {
    if (x64_native_object()) {
        x_object_addr(dst, CF_OBJ_EXTERN, (uint32_t)(ef - g_cf.externs));
        return;
    }
    if (cf_target_windows() && !(g_cf.cli_flags & CLI_BARE_METAL)) {
        if (ef->is_var && !(g_cf.cli_flags & CLI_HOSTED_OBJ) && !cf_link_active())
            cf_die(0, "Windows image: extern data symbol '%s' is not supported yet", ef->name);
        x_mov_fixup64(dst, XFIX_ABS_EXTERN, (uint32_t)(ef - g_cf.externs));
        snprintf(s_fixups[s_fix_cnt - 1].extern_name,
                 sizeof(s_fixups[s_fix_cnt - 1].extern_name), "%s", ef->name);
        s_fixups[s_fix_cnt - 1].extern_is_var = ef->is_var ? 1 : 0;
        return;
    }
    if (!ef->resolved_addr) {
        if (cf_link_active()) {
            ef->resolved_addr = cf_resolve_extern_quiet(ef->name);
            if (!ef->resolved_addr) {
                x_movabs_opcode(dst);
                cf_link_record_reloc(s_off, ef->name);
                e64(0);
                return;
            }
        } else {
            ef->resolved_addr = cf_resolve_extern(ef->name);
            if (!ef->resolved_addr) {
                cf_die(0, "unresolved external symbol '%s' (not available for this target)",
                       ef->name);
            }
        }
    }
    x_mov_ri64(dst, (uint64_t)(uintptr_t)ef->resolved_addr);
}

static const char *x64_fix_extern_name(uint32_t i) {
    if (s_fixups[i].extern_name[0]) return s_fixups[i].extern_name;
    return g_cf.externs[s_fixups[i].target_id].name;
}

static void x_ldr_rbp(int dst, int32_t neg_off) {
    rex(true, dst, 0, X_RBP);
    eb(0x8B);
    modrm_mem(dst, X_RBP, -1, 0, -neg_off);
}

static void x_str_rbp(int src, int32_t neg_off) {
    rex(true, src, 0, X_RBP);
    eb(0x89);
    modrm_mem(src, X_RBP, -1, 0, -neg_off);
}

static void x_movsd_rr(int dst, int src, bool is_f32) {
    (void)is_f32;
    if (dst == src) return;
    /* Use full-register movapd (66 0F 28) instead of partial-lane movsd/movss:
     * breaks false upper-lane dependencies on x86-64 & translates 1:1 on Rosetta 2! */
    eb(0x66);
    rex(false, dst, 0, src);
    eb(0x0F); eb(0x28);
    modrm_rr(dst, src);
}

/* 64-bit exact moves between GPR and XMM. In the 0F 6E/7E family the ModRM
 * reg field is always the XMM side and rm is the GPR side (unlike 0F 28):
 *   movq r64, xmm : 66 REX.W 0F 7E /r  (reg=xmm src, rm=gpr dst)
 *   movq xmm, r64 : 66 REX.W 0F 6E /r  (reg=xmm dst, rm=gpr src)
 * Bit-exact for f32 and f64 alike, NaN payloads preserved. Used for the
 * branchless FP OP_MUX select: values ride GPRs through cmovcc, then
 * return to XMM. */
static void x_movq_xr(int dst_gpr, int src_xmm) {
    eb(0x66);
    rex(true, src_xmm, 0, dst_gpr);
    eb(0x0F); eb(0x7E);
    modrm_rr(src_xmm, dst_gpr);
}

static void x_movq_rx(int dst_xmm, int src_gpr) {
    eb(0x66);
    rex(true, dst_xmm, 0, src_gpr);
    eb(0x0F); eb(0x6E);
    modrm_rr(dst_xmm, src_gpr);
}

/* Fallbacks for CPUs without POPCNT or SSE4.1.  rax, rcx and rdx only
 * ever hold values consumed by the very next node (pnr.c), so here they are
 * free unless they are the operands. */
static int x_free_gpr(int a, int b, int skip) {
    static const int candidates[3] = { X_RAX, X_RCX, X_RDX };
    for (int i = 0; i < 3; i++)
        if (candidates[i] != a && candidates[i] != b && candidates[i] != skip) return candidates[i];
    return -1;
}

static void x_shr_imm(int r, uint8_t bits) {
    rex(true, 0, 0, r); eb(0xC1); modrm_rr(5, r); eb(bits);
}

static void x_alu_rr(uint8_t opc, int dst, int src) {
    rex(true, src, 0, dst); eb(opc); modrm_rr(src, dst);
}

static void x_popcnt_sse2(int rd, int rn) {
    int t = x_free_gpr(rd, -1, -1);
    int m = x_free_gpr(rd, t, -1);
    x_mov_rr(rd, rn);
    x_mov_rr(t, rd); x_shr_imm(t, 1);
    x_mov_ri64(m, 0x5555555555555555ULL); x_alu_rr(0x21, t, m);           /* and t, m */
    x_alu_rr(0x29, rd, t);                                                 /* sub rd, t */
    x_mov_rr(t, rd); x_shr_imm(t, 2);
    x_mov_ri64(m, 0x3333333333333333ULL); x_alu_rr(0x21, t, m); x_alu_rr(0x21, rd, m);
    x_alu_rr(0x01, rd, t);                                                 /* add rd, t */
    x_mov_rr(t, rd); x_shr_imm(t, 4); x_alu_rr(0x01, rd, t);
    x_mov_ri64(m, 0x0F0F0F0F0F0F0F0FULL); x_alu_rr(0x21, rd, m);
    x_mov_ri64(m, 0x0101010101010101ULL);
    rex(true, rd, 0, m); eb(0x0F); eb(0xAF); modrm_rr(rd, m);              /* imul rd, m */
    x_shr_imm(rd, 56);
}

/* floor() without roundsd: values of magnitude 2^52 (2^23) and up, infinities
 * and NaNs are already integral; others truncate, step down when truncation
 * rounded up, and keep the sign of the input (floor(-0.0) is -0.0). */
static void x_floor_sse2(int xd, int xn, bool is_f32) {
    uint8_t prefix = is_f32 ? 0xF3 : 0xF2;
    x_movq_xr(X_RCX, xn);
    x_mov_rr(X_RDX, X_RCX);
    if (is_f32) {
        eb(0xD1); modrm_rr(4, X_RDX);                                      /* shl edx, 1 */
        eb(0x81); modrm_rr(7, X_RDX); e32(0x96000000u);                    /* cmp edx, 2^23 << 1 */
    } else {
        rex(true, 0, 0, X_RDX); eb(0xD1); modrm_rr(4, X_RDX);              /* shl rdx, 1 */
        x_mov_ri64(X_RAX, 0x8660000000000000ULL);                          /* 2^52 << 1 */
        x_alu_rr(0x39, X_RDX, X_RAX);                                      /* cmp rdx, rax */
    }
    eb(0x73); uint32_t big = s_off; eb(0);                                 /* jae big */
    eb(prefix); rex(true, X_RDX, 0, xn); eb(0x0F); eb(0x2C); modrm_rr(X_RDX, xn);   /* cvttsd2si rdx, xn */
    eb(prefix); rex(true, 2, 0, X_RDX); eb(0x0F); eb(0x2A); modrm_rr(2, X_RDX);     /* cvtsi2sd xmm2, rdx */
    if (!is_f32) eb(0x66);
    rex(false, 2, 0, xn); eb(0x0F); eb(0x2E); modrm_rr(2, xn);             /* ucomisd xmm2, xn */
    eb(0x76); uint32_t exact = s_off; eb(0);                               /* jbe exact */
    rex(true, 0, 0, X_RDX); eb(0xFF); modrm_rr(1, X_RDX);                  /* dec rdx */
    eb(prefix); rex(true, 2, 0, X_RDX); eb(0x0F); eb(0x2A); modrm_rr(2, X_RDX);
    g_cf.jit_buf[exact] = (uint8_t)(s_off - exact - 1);
    x_movq_xr(X_RDX, 2);
    rex(!is_f32, 0, 0, X_RCX); eb(0xC1); modrm_rr(5, X_RCX); eb(is_f32 ? 31 : 63);  /* shr rcx */
    rex(!is_f32, 0, 0, X_RCX); eb(0xC1); modrm_rr(4, X_RCX); eb(is_f32 ? 31 : 63);  /* shl rcx */
    x_alu_rr(0x09, X_RDX, X_RCX);                                          /* or rdx, rcx */
    x_movq_rx(xd, X_RDX);
    eb(0xEB); uint32_t done = s_off; eb(0);                                /* jmp done */
    g_cf.jit_buf[big] = (uint8_t)(s_off - big - 1);
    x_movsd_rr(xd, xn, is_f32);
    g_cf.jit_buf[done] = (uint8_t)(s_off - done - 1);
}

/* pmulld / pminsd / pmaxsd, one lane at a time through the stack. */
static void x_i32x4_lanes_sse2(uint8_t op, int xd, int xm) {
    eb(0x48); eb(0x83); eb(0xEC); eb(32);                                  /* sub rsp, 32 */
    eb(0xF3); rex(false, xd, 0, X_RSP); eb(0x0F); eb(0x7F); modrm_mem(xd, X_RSP, -1, 0, 0);   /* movdqu */
    eb(0xF3); rex(false, xm, 0, X_RSP); eb(0x0F); eb(0x7F); modrm_mem(xm, X_RSP, -1, 0, 16);
    for (int32_t k = 0; k < 4; k++) {
        eb(0x8B); modrm_mem(X_RAX, X_RSP, -1, 0, 4 * k);                   /* mov eax, [rsp + 4k] */
        if (op == OP_VMUL) {
            eb(0x0F); eb(0xAF); modrm_mem(X_RAX, X_RSP, -1, 0, 16 + 4 * k);   /* imul eax, [...] */
        } else {
            eb(0x8B); modrm_mem(X_RCX, X_RSP, -1, 0, 16 + 4 * k);          /* mov ecx, [...] */
            eb(0x39); modrm_rr(X_RCX, X_RAX);                              /* cmp eax, ecx */
            eb(0x0F); eb(op == OP_VMIN ? 0x4F : 0x4C); modrm_rr(X_RAX, X_RCX);   /* cmovg / cmovl */
        }
        eb(0x89); modrm_mem(X_RAX, X_RSP, -1, 0, 4 * k);
    }
    eb(0xF3); rex(false, xd, 0, X_RSP); eb(0x0F); eb(0x6F); modrm_mem(xd, X_RSP, -1, 0, 0);
    eb(0x48); eb(0x83); eb(0xC4); eb(32);                                  /* add rsp, 32 */
}

static void x_movsd_rip_pool(int xd, uint64_t val, bool is_f32) {
    uint32_t pidx = x64_add_fp_pool(val);
    eb(is_f32 ? 0xF3 : 0xF2);
    rex(false, xd, 0, 0);
    eb(0x0F); eb(0x10);
    eb((uint8_t)(((xd & 7) << 3) | 5)); /* [rip + disp32] */
    add_xfix(XFIX_FP_POOL32, pidx);
}

static void x_ldr_xmm_rbp(int dst, int32_t neg_off) {
    eb(0xF2);
    rex(false, dst, 0, X_RBP);
    eb(0x0F); eb(0x10);
    modrm_mem(dst, X_RBP, -1, 0, -neg_off);
}

static void x_str_xmm_rbp(int src, int32_t neg_off) {
    eb(0xF2);
    rex(false, src, 0, X_RBP);
    eb(0x0F); eb(0x11);
    modrm_mem(src, X_RBP, -1, 0, -neg_off);
}

/* 128-bit spill traffic.  Vector values must not be truncated to the low
 * 64 bits when they are written to or read from a spill slot. */
static void x_ldr_xmm16_rbp(int dst, int32_t neg_off) {
    eb(0xF3);
    rex(false, dst, 0, X_RBP);
    eb(0x0F); eb(0x6F);             /* movdqu xmm, [rbp - off] */
    modrm_mem(dst, X_RBP, -1, 0, -neg_off);
}

static void x_str_xmm16_rbp(int src, int32_t neg_off) {
    eb(0xF3);
    rex(false, src, 0, X_RBP);
    eb(0x0F); eb(0x7F);             /* movdqu [rbp - off], xmm */
    modrm_mem(src, X_RBP, -1, 0, -neg_off);
}

static int load_xint(uint16_t w, int scratch) {
    Node *n = &g_cf.nodes[w];
    if (n->reg == REG_SPILLED) {
        if (g_cf_remat[w] && n->op == OP_CONST)
            { x_mov_ri64(scratch, (uint64_t)g_cf.consts[n->imm]); return scratch; }
        x_ldr_rbp(scratch, s_spill_off + (int32_t)n->next * x64_spill_stride());
        return scratch;
    }
    return n->reg;
}

/* A spilled operand can serve directly as a memory operand (cmp/add/mul/
 * addsd all take r/m64), skipping the load into a scratch register. Returns
 * the displacement to use with modrm_mem(): the emitter addresses spill
 * slots as [rbp - off], so modrm_mem needs the negated displacement. */
static bool spill_disp(uint16_t w, int32_t *disp) {
    if (w == WIRE_NONE) return false;
    const Node *m = &g_cf.nodes[w];
    if (m->reg != REG_SPILLED || g_cf_remat[w]) return false;
    *disp = -(s_spill_off + (int32_t)m->next * x64_spill_stride());
    return true;
}

static int load_xfp(uint16_t w, int scratch_xmm) {
    Node *n = &g_cf.nodes[w];
    if (n->reg == REG_SPILLED) {
        x_ldr_xmm_rbp(scratch_xmm, s_spill_off + (int32_t)n->next * x64_spill_stride());
        return scratch_xmm;
    }
    return REG_FP_NUM(n->reg);
}

static int dst_xint(const Node *n, int scratch) {
    return (n->reg == REG_SPILLED) ? scratch : n->reg;
}

static void store_xint(const Node *n, int r) {
    if (g_cf_remat[n - g_cf.nodes]) return;   /* re-materialised at each use */
    if (n->reg == REG_SPILLED) {
        x_str_rbp(r, s_spill_off + (int32_t)n->next * x64_spill_stride());
    }
}

static int dst_xfp(const Node *n, int scratch_xmm) {
    return (n->reg == REG_SPILLED) ? scratch_xmm : REG_FP_NUM(n->reg);
}

static void store_xfp(const Node *n, int x) {
    if (n->reg == REG_SPILLED) {
        x_str_xmm_rbp(x, s_spill_off + (int32_t)n->next * x64_spill_stride());
    }
}

static int load_xvec(uint16_t w, int scratch_xmm) {
    Node *n = &g_cf.nodes[w];
    if (n->reg == REG_SPILLED) {
        x_ldr_xmm16_rbp(scratch_xmm, s_spill_off + (int32_t)n->next * x64_spill_stride());
        return scratch_xmm;
    }
    return REG_FP_NUM(n->reg);
}

static void store_xvec(const Node *n, int x) {
    if (n->reg == REG_SPILLED) {
        x_str_xmm16_rbp(x, s_spill_off + (int32_t)n->next * x64_spill_stride());
    }
}

static void emit_x64_mem_op(bool is_store, uint8_t mk, int vreg,
                            int base, int idx, int scale, int32_t disp) {
    if (!is_store) {
        switch (mk) {
        case MEM_I8:  rex(true,  vreg, idx >= 0 ? idx : 0, base); eb(0x0F); eb(0xBE); break;
        case MEM_U8:  rex(false, vreg, idx >= 0 ? idx : 0, base); eb(0x0F); eb(0xB6); break;
        case MEM_I16: rex(true,  vreg, idx >= 0 ? idx : 0, base); eb(0x0F); eb(0xBF); break;
        case MEM_U16: rex(false, vreg, idx >= 0 ? idx : 0, base); eb(0x0F); eb(0xB7); break;
        case MEM_I32: rex(true,  vreg, idx >= 0 ? idx : 0, base); eb(0x63); break;
        case MEM_U32: rex(false, vreg, idx >= 0 ? idx : 0, base); eb(0x8B); break;
        case MEM_I64: rex(true,  vreg, idx >= 0 ? idx : 0, base); eb(0x8B); break;
        case MEM_F32: eb(0xF3); rex(false, vreg, idx >= 0 ? idx : 0, base); eb(0x0F); eb(0x10); break;
        case MEM_F64: eb(0xF2); rex(false, vreg, idx >= 0 ? idx : 0, base); eb(0x0F); eb(0x10); break;
        }
        modrm_mem(vreg, base, idx, scale, disp);
    } else {
        switch (mk) {
        case MEM_I8: case MEM_U8:
            if (vreg >= 4) rex_force(false, vreg, idx >= 0 ? idx : 0, base);
            else           rex(false, vreg, idx >= 0 ? idx : 0, base);
            eb(0x88);
            break;
        case MEM_I16: case MEM_U16:
            eb(0x66);
            rex(false, vreg, idx >= 0 ? idx : 0, base);
            eb(0x89);
            break;
        case MEM_I32: case MEM_U32:
            rex(false, vreg, idx >= 0 ? idx : 0, base);
            eb(0x89);
            break;
        case MEM_I64:
            rex(true, vreg, idx >= 0 ? idx : 0, base);
            eb(0x89);
            break;
        case MEM_F32:
            eb(0xF3); rex(false, vreg, idx >= 0 ? idx : 0, base); eb(0x0F); eb(0x11);
            break;
        case MEM_F64:
            eb(0xF2); rex(false, vreg, idx >= 0 ? idx : 0, base); eb(0x0F); eb(0x11);
            break;
        }
        modrm_mem(vreg, base, idx, scale, disp);
    }
}

/* --- x87 extended precision ---------------------------------------------
 * `long double` on x86-64 SysV is an 80-bit x87 value in a 16-byte object.
 * Values travel as addresses (like TY_F128 on ARM64); the x87 register stack
 * is pure scratch and is left empty after every operation except a function
 * return, which leaves its result in st(0). */
static void x87_mem(uint8_t opc, int subop, int base, int32_t disp) {
    rex(false, 0, 0, base);
    eb(opc);
    modrm_mem(subop, base, -1, 0, disp);
}
static void x87_fldt(int base, int32_t disp)  { x87_mem(0xDB, 5, base, disp); }
static void x87_fstpt(int base, int32_t disp) { x87_mem(0xDB, 7, base, disp); }
static void x87_fldl(int base, int32_t disp)  { x87_mem(0xDD, 0, base, disp); }
static void x87_flds(int base, int32_t disp)  { x87_mem(0xD9, 0, base, disp); }
static void x87_fstpl(int base, int32_t disp) { x87_mem(0xDD, 3, base, disp); }
static void x87_fstps(int base, int32_t disp) { x87_mem(0xD9, 3, base, disp); }
static void x87_fildq(int base, int32_t disp) { x87_mem(0xDF, 5, base, disp); }
static void x87_fisttq(int base, int32_t disp) { x87_mem(0xDD, 1, base, disp); }

/* fstpt writes 10 bytes; zero the six padding bytes first so a 16-byte copy
 * or union read of the value sees a canonical object (as GCC produces). */
static void x87_store80(int base, int32_t disp) {
    eb(0x31); eb(0xC9);                              /* xor ecx, ecx */
    rex(true, X_RCX, 0, base); eb(0x89); modrm_mem(X_RCX, base, -1, 0, disp + 8);
    x87_fstpt(base, disp);
}
/* Copy an 80-bit value, zeroing the padding in the destination. */
static void x87_copy80(int dst_base, int32_t dst_disp, int src_base, int32_t src_disp) {
    rex(true, X_RCX, 0, src_base); eb(0x8B); modrm_mem(X_RCX, src_base, -1, 0, src_disp);
    rex(true, X_RCX, 0, dst_base); eb(0x89); modrm_mem(X_RCX, dst_base, -1, 0, dst_disp);
    rex(false, X_RCX, 0, src_base); eb(0x0F); eb(0xB7);
    modrm_mem(X_RCX, src_base, -1, 0, src_disp + 8);  /* movzx ecx, word [src+8] */
    rex(true, X_RCX, 0, dst_base); eb(0x89); modrm_mem(X_RCX, dst_base, -1, 0, dst_disp + 8);
}

/* fucomip leaves ZF/PF/CF.  C comparisons are ordered except !=, which is
 * true for NaN; combine the setcc result with the parity flag accordingly. */
static void x87_compare_flags(uint8_t sub) {
    uint8_t first, second = 0;
    bool mask_and = true;
    switch (sub) {
    case X87_CMP_EQ: first = 0x94; second = 0x9B; break;              /* sete  & setnp */
    case X87_CMP_NE: first = 0x95; second = 0x9A; mask_and = false; break; /* setne | setp */
    case X87_CMP_LT: first = 0x92; second = 0x9B; break;              /* setb  & setnp */
    case X87_CMP_LE: first = 0x96; second = 0x9B; break;              /* setbe & setnp */
    case X87_CMP_GT: first = 0x97; break;                             /* seta */
    default:         first = 0x93; break;                             /* setae */
    }
    eb(0x0F); eb(first); eb(0xC0);                    /* setcc al */
    if (second) {
        eb(0x0F); eb(second); eb(0xC1);               /* setcc cl */
        eb(mask_and ? 0x20 : 0x08); eb(0xC8);         /* and/or al, cl */
    }
}

static void emit_x64_x87(const Node *n) {
    const int32_t sc = -s_x87_scratch;   /* raw rbp displacement */
    switch (n->aux) {
    case X87_ADD: case X87_SUB: case X87_MUL: case X87_DIV: {
        int ra = load_xint(n->in0, X_RAX);
        int rb = load_xint(n->in1, X_RCX);
        int rr = load_xint(n->in2, X_RDX);
        x87_fldt(ra, 0);
        x87_fldt(rb, 0);                 /* st0 = b, st1 = a */
        if (n->aux == X87_ADD)      { eb(0xDE); eb(0xC1); } /* faddp */
        else if (n->aux == X87_SUB) { eb(0xDE); eb(0xE9); } /* fsubp  a-b */
        else if (n->aux == X87_MUL) { eb(0xDE); eb(0xC9); } /* fmulp */
        else                       { eb(0xDE); eb(0xF9); } /* fdivp  a/b */
        x87_store80(rr, 0);
        int rd = dst_xint(n, X_RAX);
        x_mov_rr(rd, rr);               /* result value is the slot address */
        store_xint(n, rd);
        break;
    }
    case X87_NEG: {
        int ra = load_xint(n->in0, X_RAX);
        int rr = load_xint(n->in2, X_RDX);
        x87_fldt(ra, 0);
        eb(0xD9); eb(0xE0);              /* fchs */
        x87_store80(rr, 0);
        int rd = dst_xint(n, X_RAX);
        x_mov_rr(rd, rr);
        store_xint(n, rd);
        break;
    }
    case X87_CMP_EQ: case X87_CMP_NE: case X87_CMP_LT:
    case X87_CMP_LE: case X87_CMP_GT: case X87_CMP_GE: {
        int ra = load_xint(n->in0, X_RAX);
        int rb = load_xint(n->in1, X_RCX);
        x87_fldt(rb, 0);
        x87_fldt(ra, 0);                /* st0 = a, st1 = b */
        eb(0xDF); eb(0xE9);             /* fucomip st, st(1) */
        eb(0xDD); eb(0xD8);             /* fstp st(0) */
        x87_compare_flags(n->aux);
        int rd = dst_xint(n, X_RAX);
        rex(false, rd, 0, X_RAX); eb(0x0F); eb(0xB6); modrm_rr(rd, X_RAX); /* movzx rd, al */
        store_xint(n, rd);
        break;
    }
    case X87_TRUTH: {
        int ra = load_xint(n->in0, X_RAX);
        eb(0xD9); eb(0xEE);             /* fldz */
        x87_fldt(ra, 0);
        eb(0xDF); eb(0xE9);             /* fucomip st, st(1) */
        eb(0xDD); eb(0xD8);             /* fstp st(0) */
        eb(0x0F); eb(0x95); eb(0xC0);   /* setne al */
        eb(0x0F); eb(0x9A); eb(0xC1);   /* setp cl */
        eb(0x08); eb(0xC8);             /* or al, cl */
        int rd = dst_xint(n, X_RAX);
        rex(false, rd, 0, X_RAX); eb(0x0F); eb(0xB6); modrm_rr(rd, X_RAX);
        store_xint(n, rd);
        break;
    }
    case X87_FROM_F64: case X87_FROM_F32: {
        bool f32 = n->aux == X87_FROM_F32;
        int xm = load_xfp(n->in0, 0);
        int rr = load_xint(n->in2, X_RDX);
        eb(f32 ? 0xF3 : 0xF2); rex(false, xm, 0, X_RBP); eb(0x0F); eb(0x11);
        modrm_mem(xm, X_RBP, -1, 0, sc);
        if (f32) x87_flds(X_RBP, sc); else x87_fldl(X_RBP, sc);
        x87_store80(rr, 0);
        int rd = dst_xint(n, X_RAX);
        x_mov_rr(rd, rr);
        store_xint(n, rd);
        break;
    }
    case X87_TO_F64: case X87_TO_F32: {
        bool f32 = n->aux == X87_TO_F32;
        int ra = load_xint(n->in0, X_RAX);
        x87_fldt(ra, 0);
        if (f32) x87_fstps(X_RBP, sc); else x87_fstpl(X_RBP, sc);
        int xd = dst_xfp(n, 0);
        eb(f32 ? 0xF3 : 0xF2); rex(false, xd, 0, X_RBP); eb(0x0F); eb(0x10);
        modrm_mem(xd, X_RBP, -1, 0, sc);
        store_xfp(n, xd);
        break;
    }
    case X87_FROM_I64: case X87_FROM_U64: {
        int r  = load_xint(n->in0, X_RAX);
        int rr = load_xint(n->in2, X_RDX);
        if (n->aux == X87_FROM_I64) {
            rex(true, r, 0, X_RBP); eb(0x89); modrm_mem(r, X_RBP, -1, 0, sc);
            x87_fildq(X_RBP, sc);
        } else {
            /* x = 2*(x>>1) + (x&1): both halves fit a signed 64-bit fild. */
            x_mov_rr(X_RCX, r);                                   /* mov rcx, r */
            rex(true, 0, 0, X_RCX); eb(0xD1); eb(0xE9);            /* shr rcx, 1 */
            rex(true, X_RCX, 0, X_RBP); eb(0x89); modrm_mem(X_RCX, X_RBP, -1, 0, sc);
            x87_fildq(X_RBP, sc);
            eb(0xD8); eb(0xC0);                                   /* fadd st0, st0 */
            x_mov_rr(X_RCX, r);                                   /* mov rcx, r */
            rex(true, 0, 0, X_RCX); eb(0x83); eb(0xE1); eb(0x01);  /* and rcx, 1 */
            rex(true, X_RCX, 0, X_RBP); eb(0x89); modrm_mem(X_RCX, X_RBP, -1, 0, sc + 8);
            x87_fildq(X_RBP, sc + 8);
            eb(0xDE); eb(0xC1);                                   /* faddp */
        }
        x87_store80(rr, 0);
        int rd = dst_xint(n, X_RAX);
        x_mov_rr(rd, rr);
        store_xint(n, rd);
        break;
    }
    case X87_TO_I64: case X87_TO_U64: {
        int ra = load_xint(n->in0, X_RAX);
        x87_fldt(ra, 0);
        x87_fisttq(X_RBP, sc);          /* truncate toward zero (SSE3) */
        x_ldr_rbp(X_RCX, s_x87_scratch);
        if (n->aux == X87_TO_U64) {
            /* [2^63, 2^64) has exponent 0x403e and an integral significand,
             * which is exactly the unsigned result. */
            rex(false, X_RDX, 0, ra); eb(0x0F); eb(0xB7); modrm_mem(X_RDX, ra, -1, 0, 8);
            eb(0x81); eb(0xE2); e32(0x7fff);                   /* and edx, 0x7fff */
            eb(0x81); eb(0xFA); e32(0x403e);                   /* cmp edx, 0x403e */
            rex(true, X_RCX, 0, ra); eb(0x0F); eb(0x43); modrm_mem(X_RCX, ra, -1, 0, 0);
        }
        int rd = dst_xint(n, X_RAX);
        x_mov_rr(rd, X_RCX);
        store_xint(n, rd);
        break;
    }
    default:
        cf_die(0, "x86-64 backend: unknown x87 sub-operation %u", (unsigned)n->aux);
    }
}

static uint32_t s_cur_x64_core_idx;
static bool     s_cur_x64_frameless;

/* Emit a conflict-free SysV AMD64 call bundle from collected OP_ARG indices */
static void emit_x64_call_bundle(const uint32_t *arg_nodes, uint32_t n_args, uint32_t call_idx, bool is_bm) {
    Node *cn = &g_cf.nodes[call_idx];

    /* For indirect calls, save target fn ptr into [rsp + 144] before moving arguments */
    if (cn->op == OP_CALL_IND) {
        int fpr = load_xint(cn->in0, X_RAX);
        rex(true, fpr, 0, X_RBP); eb(0x89);
        modrm_mem(fpr, X_RBP, -1, 0, x64_stage_disp((uint32_t)s_indirect_off));
    }

    /* Direct parallel move into the ABI argument registers when every int
     * arg fits in registers < 6 and every FP arg in registers < 8. Argument
     * sources may BE ABI arg registers (a wire's home can be rdi..r9), so
     * the moves form a small dependency graph: move i must run before move
     * j whenever i's source is j's destination. Order them topologically
     * (Kahn): repeatedly emit a move whose destination nobody still reads.
     * FP register cycles are broken by parking one value in a stack slot
     * (every xmm register may be an argument destination, a call pin or a
     * live home, so no xmm scratch is safe); GPR cycles fall back to stack
     * staging. */
    int n_int = 0, n_fp = 0;
    const int32_t cycle_save_off = (int32_t)s_indirect_off + 8; /* free stage slot */

    /* A call node's `next` field doubles as a spill slot when its result is
     * spilled, so it cannot be trusted for the vararg count.  The OP_ARG
     * nodes carry the stable vararg ordinal instead. */
    bool bundle_variadic = false;
    for (uint32_t k = 0; k < n_args; k++)
        if (g_cf.nodes[arg_nodes[k]].next != 0xFFFFu) { bundle_variadic = true; break; }

    typedef struct { bool fp, f32, via_scratch; int dst, src; uint16_t wire; } ArgMove;
    ArgMove am[14] = {0};
    int nm = 0;
    bool direct_ok = true;
    /* Win64 argument slots are positional across the integer and FP classes,
     * and variadic FP arguments also need a GPR duplicate.  The staging path
     * below handles both; keep the direct-move fast path for single,
     * non-variadic arguments only. */
    if (s_win64 && (n_args > 1 || bundle_variadic)) direct_ok = false;
    for (uint32_t k = 0; k < n_args && direct_ok; k++) {
        Node *an  = &g_cf.nodes[arg_nodes[k]];
        Node *src = &g_cf.nodes[an->in0];
        bool afp  = (an->flags & FLAG_FLOAT) != 0;
        int  ridx = s_win64 ? (int)k : (int)an->aux;
        if (afp) {
            if (ridx >= 8) { direct_ok = false; break; }
            int sreg = (src->reg == REG_SPILLED) ? -1 : REG_FP_NUM(src->reg);
            if (ridx + 1 > n_fp) n_fp = ridx + 1;
            if (sreg == ridx) continue;      /* already in its ABI register */
            am[nm].fp = true;
            am[nm].f32 = (an->flags & FLAG_F32) != 0;
            am[nm].dst = ridx;
            am[nm].src = sreg;
            am[nm].wire = an->in0;
        } else {
            int arg_gprs = s_win64 ? 4 : 6;
            if (ridx >= arg_gprs) { direct_ok = false; break; }
            int dstreg = s_win64 ? X64_WIN_ARG_GPR[ridx] : X64_ARG_GPR[ridx];
            int sreg = (src->reg == REG_SPILLED) ? -1 : (int)src->reg;
            if (ridx + 1 > n_int) n_int = ridx + 1;
            if (sreg == dstreg) continue; /* already in place */
            am[nm].fp = false;
            am[nm].f32 = false;
            am[nm].dst = dstreg;
            am[nm].src = sreg;
            am[nm].wire = an->in0;
        }
        nm++;
    }

    int order[14];
    int n_order = 0;
    bool scratch_used = false;
    if (direct_ok) {
        bool done[14] = {false};
        for (int emitted = 0; emitted < nm; ) {
            bool progress = false;
            for (int i = 0; i < nm; i++) {
                if (done[i]) continue;
                bool blocked = false;
                for (int j = 0; j < nm && !blocked; j++)
                    if (!done[j] && am[j].src == am[i].dst) blocked = true;
                if (blocked) continue;
                order[n_order++] = i;
                done[i] = true;
                emitted++;
                progress = true;
            }
            if (!progress) {
                /* FP register cycle: park the value a move is about to
                 * destroy in a stack slot and point its readers there. Only
                 * one park per bundle; anything else falls back. */
                bool broke = false;
                if (!scratch_used) {
                    for (int i = 0; i < nm; i++) {
                        if (done[i] || !am[i].fp) continue;
                        bool contested = false;
                        for (int j = 0; j < nm; j++)
                            if (!done[j] && j != i && am[j].src == am[i].dst) contested = true;
                        if (!contested) continue;
                        for (int j = 0; j < nm; j++)
                            if (!done[j] && j != i && am[j].src == am[i].dst)
                                am[j].src = -2;   /* the destroyed value lives in the slot */
                        am[i].via_scratch = true; /* emit stores its own dest first */
                        order[n_order++] = i;
                        done[i] = true;
                        emitted++;
                        progress = true;
                        scratch_used = true;
                        broke = true;
                        break;
                    }
                }
                if (!broke) { direct_ok = false; break; }
            }
        }
    }

    static int trace_env = -1;
    if (trace_env == -1) trace_env = getenv("CF_CALL_TRACE") != NULL;
    if (direct_ok && trace_env) {
        for (int oi = 0; oi < n_order; oi++) {
            ArgMove *m = &am[order[oi]];
            fprintf(stderr, "  argmove %d: %s d%d <- src=%d wire=%u%s\n", oi,
                    m->fp ? "fp" : "gp", m->dst, m->src, m->wire, m->via_scratch ? " VIA_SCRATCH" : "");
        }
    }
    if (direct_ok) {
        for (int oi = 0; oi < n_order; oi++) {
            ArgMove *m = &am[order[oi]];
            if (m->fp) {
                if (m->via_scratch) {
                    /* park the value about to be destroyed in the stage slot */
                    eb(0xF2); rex(false, m->dst, 0, X_RBP); eb(0x0F); eb(0x11);
                    modrm_mem(m->dst, X_RBP, -1, 0, x64_stage_disp((uint32_t)cycle_save_off));
                }
                if (m->src == -2) {
                    /* redirected reader: load the parked value straight in */
                    eb(0xF2); rex(false, m->dst, 0, X_RBP); eb(0x0F); eb(0x10);
                    modrm_mem(m->dst, X_RBP, -1, 0, x64_stage_disp((uint32_t)cycle_save_off));
                } else {
                    int xm = load_xfp(m->wire, m->dst);
                    x_movsd_rr(m->dst, xm, m->f32);
                }
            } else {
                int r = load_xint(m->wire, m->dst);
                x_mov_rr(m->dst, r);
            }
        }
    } else if (n_args > 0) {
        if (s_win64) {
            int32_t stage_slot[4] = {0, 0, 0, 0};
            bool stage_fp[4] = {false, false, false, false};
            bool stage_va[4] = {false, false, false, false};
            int n_slots = 0;
            int32_t stack_off = X64_WIN_SHADOW;
            bool variadic = bundle_variadic;
            for (uint32_t k = 0; k < n_args; k++) {
                Node *an = &g_cf.nodes[arg_nodes[k]];
                bool afp = (an->flags & FLAG_FLOAT) != 0;
                int pos = (int)k;
                if (pos < 4) {
                    stage_slot[pos] = (int32_t)s_stage_base + pos * 8;
                    stage_fp[pos] = afp;
                    stage_va[pos] = variadic && an->next != 0xFFFFu;
                    if (afp) {
                        int xm = load_xfp(an->in0, 0);
                        eb(0xF2); rex(false, xm, 0, X_RBP); eb(0x0F); eb(0x11);
                        modrm_mem(xm, X_RBP, -1, 0, x64_stage_disp((uint32_t)stage_slot[pos]));
                    } else {
                        int r = load_xint(an->in0, X_RAX);
                        rex(true, r, 0, X_RBP); eb(0x89);
                        modrm_mem(r, X_RBP, -1, 0, x64_stage_disp((uint32_t)stage_slot[pos]));
                    }
                    if (pos + 1 > n_slots) n_slots = pos + 1;
                } else {
                    if (afp) {
                        int xm = load_xfp(an->in0, 0);
                        eb(0xF2); rex(false, xm, 0, X_RSP); eb(0x0F); eb(0x11);
                        modrm_mem(xm, X_RSP, -1, 0, stack_off);
                    } else {
                        int r = load_xint(an->in0, X_RAX);
                        rex(true, r, 0, X_RSP); eb(0x89);
                        modrm_mem(r, X_RSP, -1, 0, stack_off);
                    }
                    stack_off += 8;
                }
            }
            for (int i = 0; i < n_slots; i++) {
                if (stage_fp[i]) {
                    eb(0xF2); rex(false, i, 0, X_RBP); eb(0x0F); eb(0x10);
                    modrm_mem(i, X_RBP, -1, 0, x64_stage_disp((uint32_t)stage_slot[i]));
                    if (stage_va[i]) {
                        /* Win64 variadic doubles must also be present in the
                         * positional GPR slot for va_arg. */
                        rex(true, X64_WIN_ARG_GPR[i], 0, X_RBP); eb(0x8B);
                        modrm_mem(X64_WIN_ARG_GPR[i], X_RBP, -1, 0, x64_stage_disp((uint32_t)stage_slot[i]));
                    }
                } else {
                    rex(true, X64_WIN_ARG_GPR[i], 0, X_RBP); eb(0x8B);
                    modrm_mem(X64_WIN_ARG_GPR[i], X_RBP, -1, 0, x64_stage_disp((uint32_t)stage_slot[i]));
                }
            }
            n_fp = n_slots;
        } else {
        int stage_int[6];
        int stage_fp[8];
        bool stage_f32[8];
        int32_t stack_off = 0;
        for (uint32_t k = 0; k < n_args; k++) {
            Node *an = &g_cf.nodes[arg_nodes[k]];
            bool afp  = (an->flags & FLAG_FLOAT) != 0;
            bool af32 = (an->flags & FLAG_F32) != 0;
            int  ridx = an->aux; /* full index: args past the 8th live in the outgoing area */
            if (an->aux & ARG_QUAD) {
                /* Memory class: copy the 16-byte x87 object onto the stack,
                 * 16-byte aligned, in argument order. */
                stack_off = (stack_off + 15) & ~15;
                int r = load_xint(an->in0, X_RAX);
                x87_copy80(X_RSP, (int32_t)stack_off, r, 0);
                stack_off += 16;
                continue;
            }
            if (afp) {
                int xm = load_xfp(an->in0, 0);
                int32_t soff;
                bool soff_rbp = ridx < 8;
                if (soff_rbp) {
                    soff = (int32_t)(s_stage_base + 48u) + ridx * 8;
                    stage_fp[ridx] = soff;
                    stage_f32[ridx] = af32;
                    if (ridx + 1 > n_fp) n_fp = ridx + 1;
                } else {
                    soff = stack_off;
                    stack_off += 8;
                }
                int sb = soff_rbp ? X_RBP : X_RSP;
                int32_t sd = soff_rbp ? x64_stage_disp((uint32_t)soff) : soff;
                eb(0xF2); rex(false, xm, 0, sb); eb(0x0F); eb(0x11); modrm_mem(xm, sb, -1, 0, sd);
            } else {
                int r = load_xint(an->in0, X_RAX);
                int32_t soff;
                bool soff_rbp = ridx < 6;
                if (soff_rbp) {
                    soff = (int32_t)s_stage_base + ridx * 8;
                    stage_int[ridx] = soff;
                    if (ridx + 1 > n_int) n_int = ridx + 1;
                } else {
                    soff = stack_off;
                    stack_off += 8;
                }
                int sb = soff_rbp ? X_RBP : X_RSP;
                int32_t sd = soff_rbp ? x64_stage_disp((uint32_t)soff) : soff;
                rex(true, r, 0, sb); eb(0x89); modrm_mem(r, sb, -1, 0, sd);
            }
        }
        /* Load staged args cleanly into ABI registers */
        for (int i = 0; i < n_int; i++) {
            int dst = X64_ARG_GPR[i];
            rex(true, dst, 0, X_RBP); eb(0x8B);
            modrm_mem(dst, X_RBP, -1, 0, x64_stage_disp((uint32_t)stage_int[i]));
        }
        for (int i = 0; i < n_fp; i++) {
            eb(stage_f32[i] ? 0xF3 : 0xF2);
            rex(false, i, 0, X_RBP); eb(0x0F); eb(0x10);
            modrm_mem(i, X_RBP, -1, 0, x64_stage_disp((uint32_t)stage_fp[i]));
        }
        }
    }

    if (cn->op == OP_CORE_TAIL) {
        if ((uint32_t)cn->imm == s_cur_x64_core_idx) {
            eb(0xE9); /* jmp rel32 body_offset */
            add_xfix(XFIX_TAIL_REL32, (uint32_t)cn->imm);
        } else {
            if (!s_cur_x64_frameless) {
                if (s_dynamic_stack) {
                    rex(true, X_RSP, 0, X_RBP); eb(0x8D);
                    modrm_mem(X_RSP, X_RBP, -1, 0, -(int32_t)(s_n_int_saved * 8));
                } else if (s_sub_rsp > 0) {
                    x64_add_rsp(s_sub_rsp);
                }
            }
            for (int ri = s_n_int_saved - 1; ri >= 0; ri--) {
                int r = s_saved_gprs[ri];
                rex(false, 0, 0, r); eb((uint8_t)(0x58 + (r & 7)));
            }
            if (!s_cur_x64_frameless) eb(0x5D);
            if (x64_native_object()) {
                x_object_addr(X_R11, CF_OBJ_CORE, (uint32_t)cn->imm);
                rex(false, 0, 0, X_R11); eb(0xFF); modrm_rr(4, X_R11);
            } else {
                eb(0xE9); /* jmp rel32 callee */
                add_xfix(XFIX_CORE_REL32, (uint32_t)cn->imm);
            }
        }
        return;
    }

    if (cn->op == OP_CORE_CALL) {
        if (x64_native_object()) {
            x_object_addr(X_R11, CF_OBJ_CORE, (uint32_t)cn->imm);
            rex(false, 0, 0, X_R11); eb(0xFF); modrm_rr(2, X_R11);
        } else {
            eb(0xE8); /* call rel32 */
            add_xfix(XFIX_CORE_REL32, (uint32_t)cn->imm);
        }
    } else if (cn->op == OP_CALL_IND) {
        if (!s_win64) x_mov_ri64(X_RAX, (uint64_t)n_fp);
        rex(true, X_R11, 0, X_RBP); eb(0x8B);
        modrm_mem(X_R11, X_RBP, -1, 0, x64_stage_disp((uint32_t)s_indirect_off));
        rex(false, 0, 0, X_R11); eb(0xFF); modrm_rr(2, X_R11); /* call r11 */
    } else {
        /* OP_EXTERN_CALL: SysV AMD64 variadic convention requires al = #xmm args */
        ExternFn *ef = &g_cf.externs[cn->imm];
        if (is_bm) cf_die(0, "extern call '%s' not available in --bare-metal mode", ef->name);
        if (!s_win64) x_mov_ri64(X_RAX, (uint64_t)n_fp);
        /* Use r11 for call target (safe: all args loaded, r11 is caller-saved) */
        x_mov_extern(X_R11, ef);
        rex(false, 0, 0, X_R11); eb(0xFF); modrm_rr(2, X_R11); /* call r11 */
    }

    bool rfp  = (cn->flags & FLAG_FLOAT) != 0;
    bool rf32 = (cn->flags & FLAG_F32) != 0;
    if (cn->in2 != WIRE_NONE) {
        /* x87 `long double` result: the frontend passed a 16-byte slot and
         * the callee left the value in st(0). */
        int rd = load_xint(cn->in2, X_RAX);
        x87_store80(rd, 0);
    } else if (rfp) {
        int xd = dst_xfp(cn, 0);
        x_movsd_rr(xd, 0, rf32);
        store_xfp(cn, xd);
    } else if (cn->reg != REG_NONE) {
        int rd = dst_xint(cn, X_RAX);
        x_mov_rr(rd, X_RAX);
        store_xint(cn, rd);
    }
}

/* --- Atomics -------------------------------------------------------------
 * PnR never hands rax/rcx/rdx to wires (see the X64 pools), so they are safe
 * scratch here: rcx holds the object address, rdx the value, rax the
 * cmpxchg accumulator.  Width comes from the node's MemKind. */
/* Takes the opcode of the 16- to 64-bit form; byte objects use the byte one,
 * one less, with a REX prefix so that registers 4-7 are spl-dil. */
static void x64_atom_mem(uint8_t mk, int reg, int base, bool lock,
                         uint8_t op0, int op1) {
    uint32_t w = cf_mem_width(mk);
    if (lock) eb(0xF0);
    if (w == 2) eb(0x66);
    if (w == 1) {
        rex_force(false, reg, 0, base);
        if (op1 >= 0) op1--;
        else op0--;
    } else {
        rex(w == 8, reg, 0, base);
    }
    eb(op0);
    if (op1 >= 0) eb((uint8_t)op1);
    modrm_mem(reg, base, -1, 0, 0);
}

static void x64_stage(uint16_t w, int target) {
    int r = load_xint(w, target);
    if (r != target) x_mov_rr(target, r);
}

static void x64_patch_rel8(uint32_t at, uint32_t target) {
    g_cf.jit_buf[at] = (uint8_t)(int8_t)((int32_t)target - (int32_t)(at + 1));
}

static void x64_mov_rdx_rax(uint8_t mk) {
    uint32_t w = cf_mem_width(mk);
    if (w == 2) eb(0x66);
    rex(w == 8, X_RDX, 0, X_RAX);
    eb(w == 1 ? 0x8A : 0x8B);       /* mov rdx, rax (reg = destination) */
    modrm_rr(X_RDX, X_RAX);
}

/* Canonicalise an atomic result in `reg` the way a typed MEM_LD would:
 * sign/zero-extend sub-word and 32-bit values so the upper bits are not stale. */
static void x64_extend_result(uint8_t mk, int reg) {
    switch (mk) {
    case MEM_U8:  rex_force(false, reg, 0, reg); eb(0x0F); eb(0xB6); modrm_rr(reg, reg); break;
    case MEM_I8:  rex(true, reg, 0, reg); eb(0x0F); eb(0xBE); modrm_rr(reg, reg); break;
    case MEM_U16: rex(false, reg, 0, reg); eb(0x0F); eb(0xB7); modrm_rr(reg, reg); break;
    case MEM_I16: rex(true, reg, 0, reg); eb(0x0F); eb(0xBF); modrm_rr(reg, reg); break;
    case MEM_U32: rex(false, reg, 0, reg); eb(0x89); modrm_rr(reg, reg); break;
    case MEM_I32: rex(true,  reg, 0, reg); eb(0x63); modrm_rr(reg, reg); break;
    default: break;   /* 64-bit needs nothing */
    }
}

static void x64_alu_rdx_rsp(uint8_t mk, uint8_t op32, uint8_t op8) {
    uint32_t w = cf_mem_width(mk);
    if (w == 2) eb(0x66);
    rex(w == 8, X_RDX, 0, X_RSP);
    eb(w == 1 ? op8 : op32);
    modrm_mem(X_RDX, X_RSP, -1, 0, 0);
}

static void emit_x64_atomic(const Node *n) {
    uint8_t mk = (uint8_t)n->aux;
    int order = n->imm & ((1 << ATOMIC_ORDER_BITS) - 1);

    if (n->op == OP_ATOMIC_FENCE) {
        if (order >= ATOMIC_SEQ_CST || order == ATOMIC_ACQ_REL) { eb(0x0F); eb(0xAE); eb(0xF0); }
        else if (order == ATOMIC_ACQUIRE || order == ATOMIC_CONSUME) { eb(0x0F); eb(0xAE); eb(0xE8); }
        else if (order == ATOMIC_RELEASE) { eb(0x0F); eb(0xAE); eb(0xF8); }
        return;   /* relaxed fence is a compiler barrier only */
    }
    if (n->op == OP_ATOMIC_LD) {
        x64_stage(n->in0, X_RCX);
        int rd = dst_xint(n, X_RAX);
        x64_atom_mem(mk, rd, X_RCX, false, 0x8B, -1);
        x64_extend_result(mk, rd);
        store_xint(n, rd);
        return;
    }
    if (n->op == OP_ATOMIC_ST) {
        x64_stage(n->in0, X_RCX);
        int v = load_xint(n->in1, X_RDX);
        x64_atom_mem(mk, v, X_RCX, false, 0x89, -1);
        if (order == ATOMIC_SEQ_CST) { eb(0x0F); eb(0xAE); eb(0xF0); }
        return;
    }
    if (n->op == OP_ATOMIC_ADD) {
        x64_stage(n->in0, X_RCX);
        x64_stage(n->in1, X_RDX);
        x64_atom_mem(mk, X_RDX, X_RCX, true, 0x0F, 0xC1);   /* lock xadd */
        x64_extend_result(mk, X_RDX);
        int rd = dst_xint(n, X_RDX);
        if (rd != X_RDX) x_mov_rr(rd, X_RDX);
        store_xint(n, rd);
        return;
    }
    if (n->op == OP_ATOMIC_CAS) {
        x64_stage(n->in0, X_RCX);
        x64_stage(n->in1, X_RDX);
        x64_atom_mem(mk, X_RAX, X_RDX, false, 0x8B, -1);     /* mov expected, [rdx] */
        eb(0x52);                                            /* push rdx (keep ptr) */
        int d = load_xint(n->in2, X_RDX);
        x64_atom_mem(mk, d, X_RCX, true, 0x0F, 0xB1);         /* lock cmpxchg */
        eb(0x5A);                                            /* pop rdx: keeps flags */
        eb(0x75); uint32_t jf = s_off; eb(0x00);              /* jne fail */
        eb(0xB8); e32(1);                                    /* mov eax, 1 */
        eb(0xEB); uint32_t jd = s_off; eb(0x00);              /* jmp done */
        uint32_t fail = s_off;
        x64_atom_mem(mk, X_RAX, X_RDX, false, 0x89, -1);      /* *expected = actual */
        eb(0x31); eb(0xC0);                                   /* xor eax, eax */
        uint32_t done = s_off;
        x64_patch_rel8(jf, fail);
        x64_patch_rel8(jd, done);
        int rd = dst_xint(n, X_RAX);
        if (rd != X_RAX) x_mov_rr(rd, X_RAX);
        store_xint(n, rd);
        return;
    }

    /* OP_ATOMIC_RMW */
    unsigned operation = (unsigned)n->imm >> ATOMIC_ORDER_BITS;
    x64_stage(n->in0, X_RCX);
    if (operation == ATOMIC_RMW_EXCHANGE) {
        x64_stage(n->in1, X_RDX);
        x64_atom_mem(mk, X_RDX, X_RCX, false, 0x87, -1);      /* xchg [rcx], rdx */
        x64_extend_result(mk, X_RDX);
        int rd = dst_xint(n, X_RDX);
        if (rd != X_RDX) x_mov_rr(rd, X_RDX);
        store_xint(n, rd);
        return;
    }
    uint8_t op32, op8;
    if (operation == ATOMIC_RMW_ADD)      { op32 = 0x03; op8 = 0x02; }
    else if (operation == ATOMIC_RMW_AND) { op32 = 0x23; op8 = 0x22; }
    else if (operation == ATOMIC_RMW_OR)  { op32 = 0x0B; op8 = 0x0A; }
    else if (operation == ATOMIC_RMW_XOR) { op32 = 0x33; op8 = 0x32; }
    else cf_die(0, "x86-64 backend: unsupported atomic RMW operation %u", operation);

    /* Retry loop.  The value lives on the stack so rcx (base) and rax
     * (expected) stay live across the cmpxchg. */
    x64_stage(n->in1, X_RDX);
    eb(0x52);                                                /* push rdx (value) */
    x64_atom_mem(mk, X_RAX, X_RCX, false, 0x8B, -1);          /* mov rax, [rcx] */
    uint32_t loop = s_off;
    x64_mov_rdx_rax(mk);                                     /* mov rdx, rax */
    x64_alu_rdx_rsp(mk, op32, op8);                          /* op rdx, [rsp] */
    x64_atom_mem(mk, X_RDX, X_RCX, true, 0x0F, 0xB1);        /* lock cmpxchg */
    eb(0x75); uint32_t jn = s_off;
    eb((uint8_t)(int8_t)((int32_t)loop - (int32_t)(jn + 1)));/* jne loop */
    eb(0x48); eb(0x83); eb(0xC4); eb(0x08);                  /* add rsp, 8 */
    x64_extend_result(mk, X_RAX);
    int rd = dst_xint(n, X_RAX);
    if (rd != X_RAX) x_mov_rr(rd, X_RAX);
    store_xint(n, rd);
}

static void emit_one_core_x64(IPCore *core) {
    s_dynamic_stack = core->dynamic_stack;
    core->jit_offset = s_off;

    /* Collect exact callee-saved GPRs actually assigned by PnR */
    s_n_int_saved = 0;
    for (int k = 0; k < 5; k++) {
        uint8_t r = X64_CALLEE_LIST[k];
        if (core->used_callee_mask & (1u << r)) {
            s_saved_gprs[s_n_int_saved++] = r;
        }
    }
    /* rsi and rdi are non-volatile on Windows: save them where the unwind
     * data can restore them from, rather than around each block copy. */
    bool win64_block_regs = false;
    for (uint32_t ni = core->start_node; s_win64 && ni < core->end_node; ni++) {
        const Node *bn = &g_cf.nodes[ni];
        if (!(bn->flags & FLAG_DEAD) && bn->op == OP_MEM_BLOCK && (uint32_t)bn->imm > 64) win64_block_regs = true;
    }
    if (win64_block_regs) {
        s_saved_gprs[s_n_int_saved++] = X_RSI;
        s_saved_gprs[s_n_int_saved++] = X_RDI;
    }

    int32_t cur = s_n_int_saved * 8;
    if (s_win64) {
        /* 16-byte slots must not overlap the saved GPRs just below rbp. */
        cur = (cur + 15) & ~15;
        s_extra_flop_off = cur + 16; cur += (int32_t)core->num_extra_flops * 16;
        cur = (cur + 15) & ~15;
        s_spill_off      = cur + 16; cur += (int32_t)core->num_spills * 16;
    } else {
        s_extra_flop_off = cur + 8; cur += (int32_t)core->num_extra_flops * 8;
        s_spill_off      = cur + 8; cur += (int32_t)core->num_spills * 8;
    }
    cur = (cur + 15) & ~15;
    s_local_mem_off = cur + (int32_t)core->local_mem_bytes;
    cur += (int32_t)core->local_mem_bytes;
    /* SysV variadic register-save area: 6 GPRs + 8 XMM regs (48 + 128 bytes). */
    s_va_off = 0;
    if (core->uses_va_start) {
        cur = (cur + 15) & ~15;
        cur += 176;
        s_va_off = cur;
    }
    /* Incoming GPRs can overlap PnR destinations, so stage the integer parameters.
     * x87 `long double` parameters are memory-class and consume no register. */
    int n_int_params = 0;
    for (uint8_t p = 0; p < core->num_params; p++) {
        if (ty_is_quad(g_cf.param_types[core->param_offset + p])) continue;
        if (!core->slots[p].is_fp) n_int_params++;
    }
    int n_param_slots = s_win64 ? (int)core->num_params : n_int_params;
    s_param_off = cur + 8;
    cur += n_param_slots * 8;

    /* Size the outgoing-call area from the arguments this core actually passes.
     * The old fixed 160 bytes assumed at most 4 stack arguments: a call with 10
     * or more integer arguments overwrote its own staging area and crashed.
     * Layout, bottom of stack upwards: stack args [0, S), int staging [S, S+48),
     * fp staging [S+48, S+48+F), indirect-target slot, all 16-aligned.
     * Windows adds the 32-byte shadow space below the stack arguments. */
    uint32_t max_stack_ext = 0, stack_ext = 0;
    uint32_t arg_pos = 0;
    bool has_large_block = false;
    bool has_x87_scratch = false;
    for (uint32_t ni = core->start_node; ni < core->end_node; ni++) {
        const Node *an = &g_cf.nodes[ni];
        if (an->flags & FLAG_DEAD) continue;
        if (an->op == OP_ARG) {
            if (an->aux & ARG_QUAD) {
                /* x87 long double: 16 bytes, 16-byte aligned, no register. */
                stack_ext = (stack_ext + 15u) & ~15u;
                stack_ext += 16;
            } else if (s_win64) {
                if (arg_pos >= 4u) stack_ext += 8;
                arg_pos++;
            } else if (an->aux >= ((an->flags & FLAG_FLOAT) ? 8u : 6u)) {
                stack_ext += 8;
            }
        } else if (an->op == OP_CORE_CALL || an->op == OP_EXTERN_CALL ||
                   an->op == OP_CORE_TAIL || an->op == OP_CALL_IND) {
            if (stack_ext > max_stack_ext) max_stack_ext = stack_ext;
            stack_ext = 0;
            arg_pos = 0;
        } else if (an->op == OP_MEM_BLOCK && (uint32_t)an->imm > 64) {
            has_large_block = true;
        } else if (an->op == OP_X87 && an->aux >= X87_FROM_F64) {
            has_x87_scratch = true;
        }
    }
    int32_t block_save_off = cur;
    if (has_large_block) cur += 16;
    s_x87_scratch = 0;
    if (has_x87_scratch) {
        /* Regions are addressed at their low end: rbp - (offset + size). */
        cur = (cur + 15) & ~15;
        cur += 16;
        s_x87_scratch = cur;
    }
    bool has_any_tail = core->has_tail_call != 0;
    for (uint32_t ni = core->start_node; ni < core->end_node && !has_any_tail; ni++) {
        if (!(g_cf.nodes[ni].flags & FLAG_DEAD) && g_cf.nodes[ni].op == OP_CORE_TAIL)
            has_any_tail = true;
    }
    s_stage_base   = ((max_stack_ext + 15u) & ~15u) + (s_win64 ? X64_WIN_SHADOW : 0u);
    s_indirect_off = s_stage_base + 48u + 64u;
    uint32_t call_stage = (core->has_calls || has_any_tail)
                        ? ((s_indirect_off + 8u + 15u) & ~15u) : 0u;
    uint32_t total_below_rbp = (uint32_t)cur + call_stage;
    total_below_rbp = (total_below_rbp + 15u) & ~15u;
    s_frame_below = total_below_rbp;
    s_sub_rsp = total_below_rbp - (uint32_t)(s_n_int_saved * 8);

    bool frameless = (!core->has_calls && !has_any_tail && !has_large_block &&
                      !has_x87_scratch &&
                      !core->uses_va_start && !core->dynamic_stack &&
                      core->local_mem_bytes == 0 && core->num_spills == 0 &&
                      core->num_extra_flops == 0 && n_int_params == 0 && core->num_params <= 8 &&
                      (!s_win64 || core->num_params == 0)); /* Win64 stages parameters through rbp */
    s_cur_x64_core_idx  = (uint32_t)(core - g_cf.cores);
    s_cur_x64_frameless = frameless;

    /* ---- Prologue ---- */
#ifdef CF_EMBED
    CfEmbedX64Frame unwind = { .start = s_off, .frame = !frameless, .saved_count = (uint8_t)s_n_int_saved };
#endif
    if (!frameless) {
        eb(0x55);                     /* push rbp */
        x_mov_rr(X_RBP, X_RSP);       /* mov rbp, rsp */
    }
    for (int i = 0; i < s_n_int_saved; i++) {
        int r = s_saved_gprs[i];
        rex(false, 0, 0, r); eb((uint8_t)(0x50 + (r & 7))); /* push r */
#ifdef CF_EMBED
        unwind.saved[i] = (uint8_t)r;
        unwind.saved_end[i] = s_off;
#endif
    }
    if (!frameless && s_sub_rsp > 0) {
        x64_sub_rsp(s_sub_rsp);
    }
#ifdef CF_EMBED
    unwind.prologue_end = s_off;
#endif
    /* Save incoming argument registers for va_start before any parameter is
     * moved into its PnR destination. */
    if (core->uses_va_start && !s_win64) {
        for (int k = 0; k < 6; k++)
            x_str_rbp(X64_ARG_GPR[k], s_va_off - 8 * k);
        for (int k = 0; k < 8; k++)
            x_str_xmm16_rbp(k, s_va_off - (48 + 16 * k));
    }

    /* Windows x64: home the register arguments in the caller's shadow space,
     * where va_arg finds them followed by the stack arguments. */
    if (core->uses_va_start && s_win64) {
        for (int k = 0; k < 4; k++)
            x_str_rbp(X64_WIN_ARG_GPR[k], -(16 + 8 * k));
    }

    /* Tail-call re-entry lands right here (before parameter moves!) */
    core->body_offset = s_off;

    /* Move incoming parameters into their PnR-assigned Flip-Flop locations.
     * Integer parameters are staged on the stack first: their destinations
     * are allocatable registers that overlap the incoming argument registers,
     * so a direct sequential copy can clobber a parameter that has not been
     * read yet (observed as `ny` in r8 being overwritten by `path` in rdi).
     * SysV copies FP params in reverse order because destinations xmm4..xmm11
     * are above the xmm0..xmm7 argument registers.
     *
     * Windows x64 uses four positional argument slots: whether a slot is an
     * integer or an FP argument, it is slot N, and arguments beyond slot 4
     * live on the stack starting at [rbp+48].  Stage every parameter first,
     * then load the assigned registers. */
    if (s_win64) {
        int32_t param_slot[MAX_CALL_ARGS];
        int32_t stack_off = X64_WIN_FIRST_STACK_ARG;
        for (uint8_t p = 0; p < core->num_params; p++) {
            bool fp = core->slots[p].is_fp != 0;
            param_slot[p] = s_param_off + (int32_t)p * 8;
            if (p < 4) {
                if (fp) {
                    x_str_xmm_rbp((int)p, param_slot[p]);
                } else {
                    x_str_rbp(X64_WIN_ARG_GPR[p], param_slot[p]);
                }
            } else {
                if (fp) {
                    eb(0xF2); rex(false, 0, 0, X_RBP); eb(0x0F); eb(0x10);
                    modrm_mem(0, X_RBP, -1, 0, stack_off);
                    x_str_xmm_rbp(0, param_slot[p]);
                } else {
                    rex(true, X_RAX, 0, X_RBP); eb(0x8B);
                    modrm_mem(X_RAX, X_RBP, -1, 0, stack_off);
                    x_str_rbp(X_RAX, param_slot[p]);
                }
                stack_off += 8;
            }
        }
        for (uint8_t p = 0; p < core->num_params; p++) {
            uint8_t phys = core->slots[p].phys;
            if (core->slots[p].is_fp) {
                bool spill = phys == REG_SPILLED || phys == REG_NONE;
                int dst = spill ? 0 : REG_FP_NUM(phys);
                x_ldr_xmm_rbp(dst, param_slot[p]);
                if (spill)
                    x_str_xmm_rbp(dst, s_extra_flop_off + (int32_t)core->slots[p].spill_idx * x64_flop_stride());
            } else {
                if (phys != REG_SPILLED && phys != REG_NONE) {
                    x_ldr_rbp(phys, param_slot[p]);
                } else {
                    x_ldr_rbp(X_RAX, param_slot[p]);
                    x_str_rbp(X_RAX, s_extra_flop_off + (int32_t)core->slots[p].spill_idx * x64_flop_stride());
                }
            }
        }
    } else {
    int int_arg = 0, fp_total = 0, stack_arg = 16;
    uint8_t fp_param_idx[MAX_CALL_ARGS];
    int32_t fp_stack_off[MAX_CALL_ARGS];

    for (uint8_t p = 0; p < core->num_params; p++) {
        if (ty_is_quad(g_cf.param_types[core->param_offset + p])) {
            /* Memory class: 16 bytes on the caller's stack, 16-byte aligned,
             * copied into this function's `long double` slot. */
            uint32_t qoff = g_cf.body_params[core->body_param_offset + p].quad_offset;
            stack_arg = (stack_arg + 15) & ~15;
            x87_copy80(X_RBP, -(int32_t)s_local_mem_off + (int32_t)qoff, X_RBP, stack_arg);
            stack_arg += 16;
            continue;
        }
        if (core->slots[p].is_fp) {
            if (fp_total >= 8) {
                fp_stack_off[fp_total] = stack_arg;
                stack_arg += 8;
            }
            fp_param_idx[fp_total++] = p;
            continue;
        }
        if (int_arg < 6) {
            x_str_rbp(X64_ARG_GPR[int_arg], s_param_off + int_arg * 8);
        } else {
            rex(true, X_RAX, 0, X_RBP); eb(0x8B);
            modrm_mem(X_RAX, X_RBP, -1, 0, stack_arg);
            stack_arg += 8;
            x_str_rbp(X_RAX, s_param_off + int_arg * 8);
        }
        int_arg++;
    }

    int_arg = 0;
    for (uint8_t p = 0; p < core->num_params; p++) {
        uint8_t phys;
        if (core->slots[p].is_fp) continue;
        if (ty_is_quad(g_cf.param_types[core->param_offset + p])) continue;
        phys = core->slots[p].phys;
        if (phys != REG_SPILLED && phys != REG_NONE) {
            x_ldr_rbp(phys, s_param_off + int_arg * 8);
        } else {
            x_ldr_rbp(X_RAX, s_param_off + int_arg * 8);
            x_str_rbp(X_RAX, s_extra_flop_off + (int32_t)core->slots[p].spill_idx * x64_flop_stride());
        }
        int_arg++;
    }
    int fp_regs = fp_total < 8 ? fp_total : 8;
    typedef struct { uint8_t dst, src; bool is_f32, done; } X64FpParMv;
    X64FpParMv fp_mv[8];
    int n_fp_mv = 0;
    for (int i = 0; i < fp_regs; i++) {
        uint8_t p = fp_param_idx[i];
        uint8_t phys = core->slots[p].phys;
        bool is_f32 = core->slots[p].is_f32 != 0;
        if (phys == REG_SPILLED || phys == REG_NONE) {
            if (phys == REG_SPILLED)
                x_str_xmm_rbp(i, s_extra_flop_off + (int32_t)core->slots[p].spill_idx * x64_flop_stride());
        } else {
            uint8_t dst = (uint8_t)REG_FP_NUM(phys);
            if (dst != (uint8_t)i) fp_mv[n_fp_mv++] = (X64FpParMv){dst, (uint8_t)i, is_f32, false};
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
            x_movsd_rr(fp_mv[k].dst, fp_mv[k].src, fp_mv[k].is_f32);
            fp_mv[k].done = true;
            progressed = true;
        }
        if (!any) break;
        if (!progressed) {
            for (int k = 0; k < n_fp_mv; k++) {
                if (!fp_mv[k].done && fp_mv[k].src != fp_mv[k].dst) {
                    uint8_t old = fp_mv[k].src;
                    x_movsd_rr(15, old, false); /* xmm15 is never in X64_CALLER_FP or args */
                    for (int j = 0; j < n_fp_mv; j++) {
                        if (!fp_mv[j].done && fp_mv[j].src == old) {
                            fp_mv[j].src = 15;
                            fp_mv[j].is_f32 = false;
                        }
                    }
                    break;
                }
            }
        }
    }
    for (int i = fp_regs; i < fp_total; i++) {
        uint8_t p = fp_param_idx[i];
        uint8_t phys = core->slots[p].phys;
        bool spill = phys == REG_SPILLED || phys == REG_NONE;
        int dst = spill ? 0 : REG_FP_NUM(phys);
        x_ldr_xmm_rbp(dst, -fp_stack_off[i]);
        if (phys == REG_SPILLED)
            x_str_xmm_rbp(dst, s_extra_flop_off + (int32_t)core->slots[p].spill_idx * x64_flop_stride());
    }
    }

    s_epi_lbl = cf_new_label(0);
    bool is_bm = (g_cf.cli_flags & CLI_BARE_METAL) != 0;

    uint32_t pending_args[MAX_CALL_ARGS];
    uint32_t n_pending_args = 0;

    /* One use-summary pass over the core, so the integer-constant case below
     * does not rescan the remaining nodes per constant (quadratic on cores
     * made of long CONST + MEM_ST runs, e.g. string-literal writes). */
    uint32_t core_nodes = core->end_node - core->start_node;
    uint8_t *use_flags = s_use_flags;
    memset(use_flags, 0, core_nodes);
    for (uint32_t u = core->start_node; u < core->end_node; u++) {
        const Node *un = &g_cf.nodes[u];
        if (un->flags & FLAG_DEAD) continue;
        if (un->in0 >= core->start_node && un->in0 < core->end_node)
            use_flags[un->in0 - core->start_node] |= X64_USE_OTHER;
        if (un->in1 >= core->start_node && un->in1 < core->end_node)
            use_flags[un->in1 - core->start_node] |= X64_USE_OTHER;
        if (un->in2 >= core->start_node && un->in2 < core->end_node) {
            uint8_t *uf = &use_flags[un->in2 - core->start_node];
            uint8_t mk = MEM_AUX_KIND(un->aux);
            if (un->op == OP_MEM_ST &&
                (mk == MEM_I8 || mk == MEM_U8 || mk == MEM_I32 || mk == MEM_U32))
                *uf |= X64_USE_IMM_ST;
            else
                *uf |= X64_USE_BAD;
        }
    }

    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        uint8_t op = n->op;
        bool is_fp  = (n->flags & FLAG_FLOAT) != 0;
        bool is_f32 = (n->flags & FLAG_F32) != 0;

        /* Collect OP_ARG nodes and flush cleanly when call/tail arrives */
        if (op == OP_ARG) {
            if (n_pending_args >= MAX_CALL_ARGS)
                cf_die(0, "call bundle overflow (%d arguments)", (int)n_pending_args);
            pending_args[n_pending_args++] = i;
            continue;
        }
        if (op == OP_CORE_CALL || op == OP_EXTERN_CALL || op == OP_CORE_TAIL || op == OP_CALL_IND) {
            emit_x64_call_bundle(pending_args, n_pending_args, i, is_bm);
            n_pending_args = 0;
            continue;
        }

        switch (op) {
        case OP_NOP:
            break;

        case OP_CONST: {
            uint64_t val = (uint64_t)g_cf.consts[n->imm];
            if (is_fp) {
                int xd = dst_xfp(n, 0);
                if (val == 0) {
                    /* xorpd xd, xd */
                    eb(0x66); rex(false, xd, 0, xd); eb(0x0F); eb(0x57); modrm_rr(xd, xd);
                } else if (s_fp_pool_cnt < X64_FP_POOL_MAX) {
                    /* 1-insn RIP-relative constant pool load (zero GPR/FP domain crossing!) */
                    x_movsd_rip_pool(xd, val, is_f32);
                } else {
                    x_mov_ri64(X_RAX, val);
                    /* movq xd, rax */
                    eb(0x66); rex(true, xd, 0, X_RAX); eb(0x0F); eb(0x6E); modrm_rr(xd, X_RAX);
                }
                store_xfp(n, xd);
            } else {
                /* Skip materializing small int const if exclusively stored via byte/dword OP_MEM_ST */
                int64_t sval = (int64_t)val;
                if (sval >= -2147483648LL && sval <= 2147483647LL) {
                    uint8_t uf = use_flags[i - core->start_node];
                    if ((uf & (X64_USE_OTHER | X64_USE_BAD)) == 0 && (uf & X64_USE_IMM_ST)) break;
                }
                int rd = dst_xint(n, X_RAX);
                x_mov_ri64(rd, val);
                store_xint(n, rd);
            }
            break;
        }

        case OP_COPY: {
            if (is_fp) {
                int xn = load_xfp(n->in0, 0);
                int xd = dst_xfp(n, 0);
                x_movsd_rr(xd, xn, is_f32);
                store_xfp(n, xd);
            } else {
                int rn = load_xint(n->in0, X_RAX);
                int rd = dst_xint(n, X_RAX);
                x_mov_rr(rd, rn);
                store_xint(n, rd);
            }
            break;
        }

        /* --- 2-Address Integer ALU (with 1-insn 3-address LEA for ADD!) --- */
        case OP_ADD: case OP_SUB: case OP_AND: case OP_OR: case OP_XOR: {
            int rn = load_xint(n->in0, X_RAX);
            int32_t sdisp;
            bool fold = spill_disp(n->in1, &sdisp);
            int rm = fold ? -1 : load_xint(n->in1, X_RDX);
            int rd = dst_xint(n, X_RAX);
            if (fold) {
                /* op rd, [rbp - disp]: the spilled operand is read in place
                 * (two-operand form, OP r64, r/m64). */
                int opc2 = (op == OP_ADD) ? 0x03 : (op == OP_OR) ? 0x0B :
                           (op == OP_AND) ? 0x23 : (op == OP_SUB) ? 0x2B : 0x33;
                x_mov_rr(rd, rn);
                rex(true, rd, 0, 0); eb((uint8_t)opc2); modrm_mem(rd, X_RBP, -1, 0, sdisp);
                store_xint(n, rd);
                break;
            }
            if (op == OP_ADD && rd != rn && rd != rm) {
                /* 3-address 1-cycle AGU add: lea rd, [rn + rm] (rm != rsp) */
                int base = rn, idx = rm;
                if (idx == X_RSP) { base = rm; idx = rn; }
                if (idx != X_RSP) {
                    rex(true, rd, idx, base); eb(0x8D); modrm_mem(rd, base, idx, 0, 0);
                    store_xint(n, rd);
                    break;
                }
            }
            if (rd == rm && rd != rn) {
                if (op == OP_ADD || op == OP_AND || op == OP_OR || op == OP_XOR) {
                    /* Commutative: swap rn and rm so rd == rn (0 moves!) */
                    int tmp = rn; rn = rm; rm = tmp;
                } else {
                    x_mov_rr(X_RCX, rm);
                    rm = X_RCX;
                }
            }
            x_mov_rr(rd, rn);
            uint8_t opc = (op == OP_ADD) ? 0x01 : (op == OP_SUB ? 0x29 :
                          (op == OP_AND ? 0x21 : (op == OP_OR ? 0x09 : 0x31)));
            rex(true, rm, 0, rd); eb(opc); modrm_rr(rm, rd);
            store_xint(n, rd);
            break;
        }

        case OP_MUL: {
            int rn = load_xint(n->in0, X_RAX);
            int32_t sdisp;
            int rm;
            bool fold = spill_disp(n->in1, &sdisp);
            if (fold) rm = -1; else rm = load_xint(n->in1, X_RDX);
            int rd = dst_xint(n, X_RAX);
            if (fold) {
                x_mov_rr(rd, rn);
                rex(true, rd, 0, 0); eb(0x0F); eb(0xAF); modrm_mem(rd, X_RBP, -1, 0, sdisp); /* imul rd, [mem] */
                store_xint(n, rd);
                break;
            }
            if (rd == rm && rd != rn) { x_mov_rr(X_RCX, rm); rm = X_RCX; }
            x_mov_rr(rd, rn);
            rex(true, rd, 0, rm); eb(0x0F); eb(0xAF); modrm_rr(rd, rm); /* imul rd, rm */
            store_xint(n, rd);
            break;
        }

        case OP_SDIV: case OP_SMOD: case OP_UDIV: case OP_UMOD: {
            int rn = load_xint(n->in0, X_RAX);
            int rm = load_xint(n->in1, X_RCX);
            if (rm == X_RAX || rm == X_RDX) { x_mov_rr(X_RCX, rm); rm = X_RCX; }
            x_mov_rr(X_RAX, rn);
            if (op == OP_SDIV || op == OP_SMOD) {
                eb(0x48); eb(0x99);                                /* cqo */
                rex(true, 0, 0, rm); eb(0xF7); modrm_rr(7, rm);    /* idiv rm */
            } else {
                eb(0x31); eb(0xD2);                                /* xor edx, edx */
                rex(true, 0, 0, rm); eb(0xF7); modrm_rr(6, rm);    /* div rm */
            }
            int res = (op == OP_SDIV || op == OP_UDIV) ? X_RAX : X_RDX;
            int rd  = dst_xint(n, X_RAX);
            x_mov_rr(rd, res);
            store_xint(n, rd);
            break;
        }

        case OP_SHL: case OP_ASR: case OP_LSR: {
            int rn = load_xint(n->in0, X_RAX);
            int rm = load_xint(n->in1, X_RCX);
            int rd = dst_xint(n, X_RAX);
            x_mov_rr(X_RCX, rm);
            x_mov_rr(rd, rn);
            int subop = (op == OP_SHL) ? 4 : (op == OP_ASR ? 7 : 5);
            rex(true, 0, 0, rd); eb(0xD3); modrm_rr(subop, rd); /* shl/sar/shr rd, cl */
            store_xint(n, rd);
            break;
        }

        case OP_NEG: case OP_BITNOT: {
            int rn = load_xint(n->in0, X_RAX);
            int rd = dst_xint(n, X_RAX);
            x_mov_rr(rd, rn);
            rex(true, 0, 0, rd); eb(0xF7); modrm_rr(op == OP_NEG ? 3 : 2, rd);
            store_xint(n, rd);
            break;
        }
        case OP_LNOT: {
            int rn = load_xint(n->in0, X_RAX);
            int rd = dst_xint(n, X_RAX);
            rex(true, rn, 0, rn); eb(0x85); modrm_rr(rn, rn); /* test rn, rn */
            eb(0x0F); eb(0x94); modrm_rr(0, X_RAX);           /* sete al */
            rex(false, rd, 0, X_RAX); eb(0x0F); eb(0xB6); modrm_rr(rd, X_RAX); /* movzx rd, al */
            store_xint(n, rd);
            break;
        }
        case OP_ABS: {
            int rn = load_xint(n->in0, X_RAX);
            int rd = dst_xint(n, X_RAX);
            x_mov_rr(X_RDX, rn);
            rex(true, 0, 0, X_RDX); eb(0xF7); modrm_rr(3, X_RDX); /* neg rdx */
            x_mov_rr(rd, rn);
            rex(true, rd, 0, rd); eb(0x85); modrm_rr(rd, rd);     /* test rd, rd */
            rex(true, rd, 0, X_RDX); eb(0x0F); eb(0x48); modrm_rr(rd, X_RDX); /* cmovs rd, rdx */
            store_xint(n, rd);
            break;
        }
        case OP_POPCNT: {
            int rn = load_xint(n->in0, X_RAX);
            int rd = dst_xint(n, X_RAX);
            if (!X64_HAS(POPCNT)) {
                x_popcnt_sse2(rd, rn);
                store_xint(n, rd);
                break;
            }
            if (rd != rn) { rex(false, rd, 0, rd); eb(0x31); modrm_rr(rd, rd); }
            eb(0xF3); rex(true, rd, 0, rn); eb(0x0F); eb(0xB8); modrm_rr(rd, rn); /* popcnt rd, rn */
            store_xint(n, rd);
            break;
        }
        case OP_CTZ: case OP_CLZ: {
            int rn = load_xint(n->in0, X_RAX);
            int rd = dst_xint(n, X_RAX);
            int tmp = (op == OP_CLZ || rd == rn) ? X_RDX : rd;
            rex(true, tmp, 0, rn); eb(0x0F); eb(op == OP_CLZ ? 0xBD : 0xBC); modrm_rr(tmp, rn);
            x_mov_ri64(X_RCX, op == OP_CLZ ? UINT64_MAX : 64);
            rex(true, tmp, 0, X_RCX); eb(0x0F); eb(0x44); modrm_rr(tmp, X_RCX); /* cmove tmp, rcx */
            if (op == OP_CLZ) {
                x_mov_ri64(rd, 63);
                rex(true, tmp, 0, rd); eb(0x29); modrm_rr(tmp, rd); /* sub rd, tmp */
            } else {
                x_mov_rr(rd, tmp);
            }
            store_xint(n, rd);
            break;
        }

        case OP_SXTB: case OP_SXTH: case OP_SXTW: case OP_UXTB: case OP_UXTH: case OP_UXTW: {
            int rn = load_xint(n->in0, X_RAX);
            int rd = dst_xint(n, X_RAX);
            switch (op) {
            case OP_SXTB: rex(true, rd, 0, rn); eb(0x0F); eb(0xBE); modrm_rr(rd, rn); break;
            case OP_SXTH: rex(true, rd, 0, rn); eb(0x0F); eb(0xBF); modrm_rr(rd, rn); break;
            case OP_SXTW: rex(true, rd, 0, rn); eb(0x63);           modrm_rr(rd, rn); break;
            case OP_UXTB: rex_force(false, rd, 0, rn); eb(0x0F); eb(0xB6); modrm_rr(rd, rn); break;
            case OP_UXTH: rex(false, rd, 0, rn); eb(0x0F); eb(0xB7); modrm_rr(rd, rn); break;
            case OP_UXTW: rex(false, rn, 0, rd); eb(0x89); modrm_rr(rn, rd); break; /* mov r32, r32 */
            }
            store_xint(n, rd);
            break;
        }

        case OP_CMP: {
            int rn = load_xint(n->in0, X_RAX);
            int rd = dst_xint(n, X_RAX);
            int32_t sdisp;
            if (spill_disp(n->in1, &sdisp)) {
                /* cmp rn, [rbp - disp] */
                rex(true, rn, 0, 0); eb(0x3B); modrm_mem(rn, X_RBP, -1, 0, sdisp);
            } else {
                int rm = load_xint(n->in1, X_RDX);
                rex(true, rm, 0, rn); eb(0x39); modrm_rr(rm, rn); /* cmp rn, rm */
            }
            eb(0x0F); eb((uint8_t)(0x90 + x64_int_cc(n->aux))); modrm_rr(0, X_RAX); /* setcc al */
            rex(false, rd, 0, X_RAX); eb(0x0F); eb(0xB6); modrm_rr(rd, X_RAX);
            store_xint(n, rd);
            break;
        }
        case OP_CMP_IMM: {
            int rn = load_xint(n->in0, X_RAX);
            int rd = dst_xint(n, X_RAX);
            if (n->imm >= -128 && n->imm <= 127) {
                rex(true, 0, 0, rn); eb(0x83); modrm_rr(7, rn); eb((uint8_t)(int8_t)n->imm);
            } else {
                rex(true, 0, 0, rn); eb(0x81); modrm_rr(7, rn); e32((uint32_t)n->imm);
            }
            eb(0x0F); eb((uint8_t)(0x90 + x64_int_cc(n->aux))); modrm_rr(0, X_RAX);
            rex(false, rd, 0, X_RAX); eb(0x0F); eb(0xB6); modrm_rr(rd, X_RAX);
            store_xint(n, rd);
            break;
        }

        /* --- Immediate ALU & Hardware DSP Slices --- */
        case OP_ADD_IMM: case OP_SUB_IMM: {
            int rn = load_xint(n->in0, X_RAX);
            int rd = dst_xint(n, X_RAX);
            int32_t imm = (op == OP_ADD_IMM) ? n->imm : -n->imm;
            if (rd != rn) {
                /* 1-insn 3-address lea rd, [rn + imm] */
                rex(true, rd, 0, rn); eb(0x8D); modrm_mem(rd, rn, -1, 0, imm);
            } else if (n->imm >= -128 && n->imm <= 127) {
                rex(true, 0, 0, rd); eb(0x83); modrm_rr(op == OP_ADD_IMM ? 0 : 5, rd); eb((uint8_t)(int8_t)n->imm);
            } else {
                rex(true, 0, 0, rd); eb(0x81); modrm_rr(op == OP_ADD_IMM ? 0 : 5, rd); e32((uint32_t)n->imm);
            }
            store_xint(n, rd);
            break;
        }
        case OP_SHL_IMM: case OP_ASR_IMM: case OP_LSR_IMM: {
            int rn = load_xint(n->in0, X_RAX);
            int rd = dst_xint(n, X_RAX);
            x_mov_rr(rd, rn);
            int subop = (op == OP_SHL_IMM) ? 4 : (op == OP_ASR_IMM ? 7 : 5);
            rex(true, 0, 0, rd); eb(0xC1); modrm_rr(subop, rd); eb(n->aux & 63u);
            store_xint(n, rd);
            break;
        }
        case OP_AND_IMM: {
            int rn = load_xint(n->in0, X_RAX);
            int rd = dst_xint(n, X_RAX);
            uint64_t mask = (uint64_t)g_cf.consts[n->imm];
            x_mov_rr(rd, rn);
            if (mask <= 0x7FULL) {
                rex(true, 0, 0, rd); eb(0x83); modrm_rr(4, rd); eb((uint8_t)mask);
            } else if (mask <= 0x7FFFFFFFULL) {
                rex(true, 0, 0, rd); eb(0x81); modrm_rr(4, rd); e32((uint32_t)mask);
            } else {
                x_mov_ri64(X_RDX, mask);
                rex(true, X_RDX, 0, rd); eb(0x21); modrm_rr(X_RDX, rd);
            }
            store_xint(n, rd);
            break;
        }
        case OP_DSP_MADD: case OP_DSP_MSUB: {
            int rn = load_xint(n->in0, X_RAX);
            int rm = load_xint(n->in1, X_RCX);
            int ra = load_xint(n->in2, X_RDX);
            int rd = dst_xint(n, X_RAX);
            /* Compute product in X_RAX (preserving ra if ra == X_RDX) */
            if (ra == X_RAX) { x_mov_rr(X_RDX, ra); ra = X_RDX; }
            x_mov_rr(X_RAX, rn);
            rex(true, X_RAX, 0, rm); eb(0x0F); eb(0xAF); modrm_rr(X_RAX, rm); /* rax = rn * rm */
            if (op == OP_DSP_MADD) {
                /* rd = rax + ra */
                rex(true, ra, 0, X_RAX); eb(0x01); modrm_rr(ra, X_RAX);
                x_mov_rr(rd, X_RAX);
            } else {
                /* rd = ra - rax */
                x_mov_rr(X_RCX, ra);
                rex(true, X_RAX, 0, X_RCX); eb(0x29); modrm_rr(X_RAX, X_RCX);
                x_mov_rr(rd, X_RCX);
            }
            store_xint(n, rd);
            break;
        }
        case OP_DSP_ADD_SHL: {
            int rn = load_xint(n->in0, X_RAX);
            int rm = load_xint(n->in1, X_RDX);
            int rd = dst_xint(n, X_RAX);
            if (n->aux >= 1 && n->aux <= 3 && rm != X_RSP) {
                /* Single 1-cycle 3-address AGU op: lea rd, [rn + rm*(1<<aux)]! */
                rex(true, rd, rm, rn); eb(0x8D); modrm_mem(rd, rn, rm, n->aux, 0);
            } else {
                x_mov_rr(X_RCX, rm);
                rex(true, 0, 0, X_RCX); eb(0xC1); modrm_rr(4, X_RCX); eb(n->aux & 63u);
                x_mov_rr(rd, rn);
                rex(true, X_RCX, 0, rd); eb(0x01); modrm_rr(X_RCX, rd);
            }
            store_xint(n, rd);
            break;
        }
        case OP_SMULH: {
            int rn = load_xint(n->in0, X_RAX);
            int rm = load_xint(n->in1, X_RCX);
            int rd = dst_xint(n, X_RDX);
            if (rm == X_RAX) { x_mov_rr(X_RCX, rm); rm = X_RCX; }
            x_mov_rr(X_RAX, rn);
            rex(true, 0, 0, rm); eb(0xF7); modrm_rr(5, rm); /* imul rm -> rdx:rax */
            x_mov_rr(rd, X_RDX);
            store_xint(n, rd);
            break;
        }

        /* --- Branchless 2:1 FPGA MUX --- */
        case OP_MUX: {
            int rc = load_xint(n->in2, X_RCX);
            if (is_fp) {
                /* Branchless FP select via GPR cmov: bit-exact for f32/f64
                 * (NaN payloads preserved — pure bit select, no FP compare).
                 * xd = cond ? xt : xf  ==  cmove picks xf when cond == 0.
                 * 5 insns, no branch (was movapd + test + jne + movapd). */
                int xt = load_xfp(n->in0, 0);
                int xf = load_xfp(n->in1, 1);
                int xd = dst_xfp(n, 0);
                int s1 = X_RAX, s2 = X_RDX;
                if (rc == s1 || rc == s2) {
                    /* cond lives in a scratch: park it in the other one. */
                    int alt = (rc == s1) ? s2 : s1;
                    x_mov_rr(alt, rc);
                    rc = alt;
                }
                x_movq_xr(s1, xt);
                x_movq_xr(s2, xf);
                rex(true, rc, 0, rc); eb(0x85); modrm_rr(rc, rc); /* test rc, rc */
                rex(true, s1, 0, s2); eb(0x0F); eb(0x44); modrm_rr(s1, s2); /* cmove s1, s2 */
                x_movq_rx(xd, s1);
                store_xfp(n, xd);
            } else {
                int rt = load_xint(n->in0, X_RAX);
                int rf = load_xint(n->in1, X_RDX);
                int rd = dst_xint(n, X_RAX);
                if (rd == rf && rd != rt) { x_mov_rr(X_RDX, rf); rf = X_RDX; }
                if (rd == rc) { x_mov_rr(X_RCX, rc); rc = X_RCX; }
                x_mov_rr(rd, rt);
                rex(true, rc, 0, rc); eb(0x85); modrm_rr(rc, rc);         /* test rc, rc */
                rex(true, rd, 0, rf); eb(0x0F); eb(0x44); modrm_rr(rd, rf); /* cmove rd, rf */
                store_xint(n, rd);
            }
            break;
        }
        case OP_MUX_CMP_IMM: {
            int rt = load_xint(n->in0, X_RAX);
            int rf = load_xint(n->in1, X_RDX);
            int rc = load_xint(n->in2, X_RCX);
            int rd = dst_xint(n, X_RAX);
            uint8_t cc = x64_int_cc(n->aux);
            if (rd == rc) { x_mov_rr(X_RCX, rc); rc = X_RCX; }
            if (n->imm >= -128 && n->imm <= 127) {
                rex(true, 0, 0, rc); eb(0x83); modrm_rr(7, rc); eb((uint8_t)(int8_t)n->imm);
            } else {
                rex(true, 0, 0, rc); eb(0x81); modrm_rr(7, rc); e32((uint32_t)n->imm);
            }
            if (rd == rt) {
                /* The true value already lives in the destination.  Keep it
                 * and select the false value on the opposite condition.  The
                 * old sequence moved rf into rd first, which clobbered rt when
                 * rt == rd == RAX (a spilled true value): the cmov then moved
                 * RAX onto itself and the result was always rf. */
                rex(true, rd, 0, rf); eb(0x0F);
                eb((uint8_t)(0x40 + (cc ^ 1))); modrm_rr(rd, rf);
            } else {
                x_mov_rr(rd, rf);
                rex(true, rd, 0, rt); eb(0x0F); eb((uint8_t)(0x40 + cc));
                modrm_rr(rd, rt);
            }
            store_xint(n, rd);
            break;
        }
        case OP_MUX_TST1: {
            int rt = load_xint(n->in0, X_RAX);
            int rf = load_xint(n->in1, X_RDX);
            int rc = load_xint(n->in2, X_RCX);
            int rd = dst_xint(n, X_RAX);
            if (n->aux == 1) {
                /* Compute rf + 1 into X_RDX via 1-insn lea rdx, [rf + 1] */
                rex(true, X_RDX, 0, rf); eb(0x8D); modrm_mem(X_RDX, rf, -1, 0, 1);
                rf = X_RDX;
            }
            if (rd == rf && rd != rt) { x_mov_rr(X_RDX, rf); rf = X_RDX; }
            if (rd == rc) { x_mov_rr(X_RCX, rc); rc = X_RCX; }
            x_mov_rr(rd, rt);
            /* test rc, 1  (REX.W F7 /0 imm32, or test r8b, 1 -> rex F6 /0 imm8) */
            rex_force(false, 0, 0, rc); eb(0xF6); modrm_rr(0, rc); eb(0x01);
            rex(true, rd, 0, rf); eb(0x0F); eb(0x45); modrm_rr(rd, rf); /* cmovne rd, rf */
            store_xint(n, rd);
            break;
        }

        /* --- Native SSE2 / SSE4.1 Floating-Point Ops (xmm4..xmm15) --- */
        case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: case OP_FMIN: case OP_FMAX: {
            int xn = load_xfp(n->in0, 0);
            int xd = dst_xfp(n, 0);
            int32_t sdisp;
            int xm;
            bool fold = spill_disp(n->in1, &sdisp);
            if (fold) xm = -1; else xm = load_xfp(n->in1, 1);
            if (!fold && xd == xm && xd != xn) { x_movsd_rr(2, xm, is_f32); xm = 2; }
            x_movsd_rr(xd, xn, is_f32);
            uint8_t opc = (op == OP_FADD) ? 0x58 : (op == OP_FSUB ? 0x5C :
                          (op == OP_FMUL ? 0x59 : (op == OP_FDIV ? 0x5E :
                          (op == OP_FMIN ? 0x5D : 0x5F))));
            eb(is_f32 ? 0xF3 : 0xF2);
            if (fold) { rex(false, xd, 0, 0); eb(0x0F); eb(opc); modrm_mem(xd, X_RBP, -1, 0, sdisp); }
            else      { rex(false, xd, 0, xm); eb(0x0F); eb(opc); modrm_rr(xd, xm); }
            store_xfp(n, xd);
            break;
        }
        /* Fused multiply-add on an FMA-less ISA. The IR semantics are
         * DSP_FMADD: xd = in0*in1 + in2, DSP_FMSUB: xd = in2 - in0*in1
         * (matching ARM64 fmsub). With a home register for the result the
         * destructive SSE2 forms let us compute in place instead of the old
         * fixed scratch-xmm0 + copy expansion:
         *   MADD, in2 not in xd:  mov xd, in0; mul xd, in1; add xd, in2  (3 ins, 2 if in0==xd)
         *   MADD, in2 in xd:      mov 0, in0; mul 0, in1; add xd, 0     (3 ins)
         *   MSUB, in2 in xd:      mov 0, in0; mul 0, in1; sub xd, 0     (3 ins)
         *   MSUB, in2 not in xd:  mov 0, in0; mul 0, in1; mov xd, in2; sub xd, 0 (4 ins)
         * The mul's dst==src case (squaring) is safe: SSE ops read operands
         * before writing the destination. Numerically identical to the old
         * expansion (same operations, same order per value). */
        case OP_DSP_FMADD: case OP_DSP_FMSUB: {
            bool is_madd = (op == OP_DSP_FMADD);
            if (n->reg == REG_SPILLED) {
                /* Spilled destination: keep the classic scratch path. */
                int xn = load_xfp(n->in0, 0);
                int32_t sdisp;
                int xm;
                bool fold = spill_disp(n->in1, &sdisp);
                if (fold) xm = -1; else xm = load_xfp(n->in1, 1);
                int xa = load_xfp(n->in2, 2);
                if (xa == 0) { x_movsd_rr(2, xa, is_f32); xa = 2; }
                x_movsd_rr(0, xn, is_f32);
                eb(is_f32 ? 0xF3 : 0xF2);
                if (fold) { rex(false, 0, 0, 0); eb(0x0F); eb(0x59); modrm_mem(0, X_RBP, -1, 0, sdisp); }
                else      { rex(false, 0, 0, xm); eb(0x0F); eb(0x59); modrm_rr(0, xm); }
                if (is_madd) {
                    eb(is_f32 ? 0xF3 : 0xF2); rex(false, 0, 0, xa); eb(0x0F); eb(0x58); modrm_rr(0, xa);
                } else {
                    x_movsd_rr(1, xa, is_f32);
                    eb(is_f32 ? 0xF3 : 0xF2); rex(false, 1, 0, 0); eb(0x0F); eb(0x5C); modrm_rr(1, 0);
                }
                int32_t spill_off = s_spill_off + (int32_t)n->next * x64_spill_stride();
                if (is_madd) x_str_xmm_rbp(0, spill_off);
                else         x_str_xmm_rbp(1, spill_off);
                break;
            }
            int xd = REG_FP_NUM(n->reg);       /* home: xmm3..xmm15 pool */
            int xa = load_xfp(n->in2, 2);      /* stays in its live home (>= 3) */
            int32_t sdisp;
            bool fold = spill_disp(n->in1, &sdisp);
            int xm = fold ? -1 : load_xfp(n->in1, 1);
            /* product t = in0 * in1, never clobbering xa's register */
            if (is_madd && xa != xd) {
                int xn = load_xfp(n->in0, 0);
                if (!fold && xm == xd) {
                    /* in1's home is the destination (in1 dies here): the
                     * copy-then-mul order would destroy in1 first. Multi-
                     * plication is commutative, so read in0 and overwrite
                     * the dying in1 in place: xd = in0 * in1. */
                    eb(is_f32 ? 0xF3 : 0xF2); rex(false, xd, 0, xn); eb(0x0F); eb(0x59); modrm_rr(xd, xn);
                } else {
                    x_movsd_rr(xd, xn, is_f32);    /* no-op when in0 already in xd */
                    eb(is_f32 ? 0xF3 : 0xF2);
                    if (fold) { rex(false, xd, 0, 0); eb(0x0F); eb(0x59); modrm_mem(xd, X_RBP, -1, 0, sdisp); }
                    else      { rex(false, xd, 0, xm); eb(0x0F); eb(0x59); modrm_rr(xd, xm); }
                }
                /* xd = t + in2 */
                eb(is_f32 ? 0xF3 : 0xF2); rex(false, xd, 0, xa); eb(0x0F); eb(0x58); modrm_rr(xd, xa);
            } else {
                /* t in xmm0 (in2 lives in xd, or MSUB needs the reversed sub) */
                int xn = load_xfp(n->in0, 0);
                x_movsd_rr(0, xn, is_f32);
                eb(is_f32 ? 0xF3 : 0xF2);
                if (fold) { rex(false, 0, 0, 0); eb(0x0F); eb(0x59); modrm_mem(0, X_RBP, -1, 0, sdisp); }
                else      { rex(false, 0, 0, xm); eb(0x0F); eb(0x59); modrm_rr(0, xm); }
                if (is_madd) {
                    /* xd currently holds in2: add it as the first operand */
                    eb(is_f32 ? 0xF3 : 0xF2); rex(false, xd, 0, 0); eb(0x0F); eb(0x58); modrm_rr(xd, 0);
                } else {
                    /* xd = in2 - t */
                    if (xa != xd) x_movsd_rr(xd, xa, is_f32);
                    eb(is_f32 ? 0xF3 : 0xF2); rex(false, xd, 0, 0); eb(0x0F); eb(0x5C); modrm_rr(xd, 0);
                }
            }
            break;
        }
        case OP_FNEG: {
            int xn = load_xfp(n->in0, 0);
            int xd = dst_xfp(n, 0);
            uint64_t mask = is_f32 ? 0x80000000ULL : 0x8000000000000000ULL;
            if (s_fp_pool_cnt < X64_FP_POOL_MAX) {
                x_movsd_rip_pool(1, mask, is_f32);
            } else {
                x_mov_ri64(X_RAX, mask);
                eb(0x66); rex(true, 1, 0, X_RAX); eb(0x0F); eb(0x6E); modrm_rr(1, X_RAX);
            }
            x_movsd_rr(xd, xn, is_f32);
            eb(0x66); rex(false, xd, 0, 1); eb(0x0F); eb(0x57); modrm_rr(xd, 1); /* xorpd */
            store_xfp(n, xd);
            break;
        }
        case OP_FABS: {
            int xn = load_xfp(n->in0, 0);
            int xd = dst_xfp(n, 0);
            uint64_t mask = is_f32 ? 0x7FFFFFFFULL : 0x7FFFFFFFFFFFFFFFULL;
            if (s_fp_pool_cnt < X64_FP_POOL_MAX) {
                x_movsd_rip_pool(1, mask, is_f32);
            } else {
                x_mov_ri64(X_RAX, mask);
                eb(0x66); rex(true, 1, 0, X_RAX); eb(0x0F); eb(0x6E); modrm_rr(1, X_RAX);
            }
            x_movsd_rr(xd, xn, is_f32);
            eb(0x66); rex(false, xd, 0, 1); eb(0x0F); eb(0x54); modrm_rr(xd, 1); /* andpd */
            store_xfp(n, xd);
            break;
        }
        case OP_FSQRT: {
            int xn = load_xfp(n->in0, 0);
            int xd = dst_xfp(n, 0);
            eb(is_f32 ? 0xF3 : 0xF2); rex(false, xd, 0, xn); eb(0x0F); eb(0x51); modrm_rr(xd, xn);
            store_xfp(n, xd);
            break;
        }
        case OP_FFLOOR: {
            /* SSE4.1 roundsd/roundss xd, xn, #1 (floor toward -inf; supported on Rosetta 2 & all modern x64) */
            int xn = load_xfp(n->in0, 0);
            int xd = dst_xfp(n, 0);
            if (!X64_HAS(SSE41)) {
                x_floor_sse2(xd, xn, is_f32);
                store_xfp(n, xd);
                break;
            }
            eb(0x66); rex(false, xd, 0, xn); eb(0x0F); eb(0x3A); eb(is_f32 ? 0x0A : 0x0B);
            modrm_rr(xd, xn); eb(0x01);
            store_xfp(n, xd);
            break;
        }
        case OP_FCMP: {
            int xn = load_xfp(n->in0, 0);
            int rd = dst_xint(n, X_RAX);
            int32_t sdisp;
            if (!is_f32) eb(0x66);
            if (spill_disp(n->in1, &sdisp)) {
                rex(false, xn, 0, 0); eb(0x0F); eb(0x2E); modrm_mem(xn, X_RBP, -1, 0, sdisp);
            } else {
                int xm = load_xfp(n->in1, 1);
                rex(false, xn, 0, xm); eb(0x0F); eb(0x2E); modrm_rr(xn, xm); /* ucomisd / ucomiss */
            }
            eb(0x0F); eb((uint8_t)(0x90 + x64_fp_cc(n->aux))); modrm_rr(0, X_RAX);
            rex(false, rd, 0, X_RAX); eb(0x0F); eb(0xB6); modrm_rr(rd, X_RAX);
            store_xint(n, rd);
            break;
        }
        case OP_ITOF: {
            int rn = load_xint(n->in0, X_RAX);
            int xd = dst_xfp(n, 0);
            eb(is_f32 ? 0xF3 : 0xF2); rex(true, xd, 0, rn); eb(0x0F); eb(0x2A); modrm_rr(xd, rn); /* cvtsi2sd/ss */
            store_xfp(n, xd);
            break;
        }
        case OP_UTOF: {
            /* cvtsi2sd/ss is signed.  With the top bit set, convert
             * (x >> 1) | (x & 1) and double it: the low bit keeps the
             * rounding of the halved value the same as that of x. */
            uint8_t prefix = is_f32 ? 0xF3 : 0xF2;
            int rn = load_xint(n->in0, X_RAX);
            int xd = dst_xfp(n, 0);
            rex(true, rn, 0, rn); eb(0x85); modrm_rr(rn, rn);                  /* test rn, rn */
            eb(0x78); uint32_t high = s_off; eb(0);                           /* js high */
            eb(prefix); rex(true, xd, 0, rn); eb(0x0F); eb(0x2A); modrm_rr(xd, rn);
            eb(0xEB); uint32_t done = s_off; eb(0);                           /* jmp done */
            x64_patch_rel8(high, s_off);
            x_mov_rr(X_RCX, rn);
            x_mov_rr(X_RDX, rn);
            x_shr_imm(X_RCX, 1);
            rex(true, 0, 0, X_RDX); eb(0x83); modrm_rr(4, X_RDX); eb(1);       /* and rdx, 1 */
            x_alu_rr(0x09, X_RCX, X_RDX);                                     /* or rcx, rdx */
            eb(prefix); rex(true, xd, 0, X_RCX); eb(0x0F); eb(0x2A); modrm_rr(xd, X_RCX);
            eb(prefix); rex(false, xd, 0, xd); eb(0x0F); eb(0x58); modrm_rr(xd, xd);  /* addsd/ss xd, xd */
            x64_patch_rel8(done, s_off);
            store_xfp(n, xd);
            break;
        }
        case OP_FTOI: {
            int xn = load_xfp(n->in0, 0);
            int rd = dst_xint(n, X_RAX);
            eb(is_f32 ? 0xF3 : 0xF2); rex(true, rd, 0, xn); eb(0x0F); eb(0x2C); modrm_rr(rd, xn); /* cvttsd2si/ss */
            store_xint(n, rd);
            break;
        }
        case OP_FTOU: {
            /* cvttsd2si/ss is signed and gives 0x8000000000000000 from
             * 2^63 up.  There the exponent is 63, so the integer is the
             * significand with its implicit bit, shifted to the top. */
            int xn = load_xfp(n->in0, 0);
            int rd = dst_xint(n, X_RAX);
            x_movq_xr(X_RCX, xn);
            rex(true, 0, 0, X_RCX); eb(0xC1); modrm_rr(4, X_RCX); eb(is_f32 ? 40 : 11);  /* shl rcx */
            rex(true, 0, 0, X_RCX); eb(0x0F); eb(0xBA); modrm_rr(5, X_RCX); eb(63);      /* bts rcx, 63 */
            eb(is_f32 ? 0xF3 : 0xF2); rex(true, rd, 0, xn); eb(0x0F); eb(0x2C); modrm_rr(rd, xn);
            rex(true, 0, 0, rd); eb(0x83); modrm_rr(7, rd); eb(1);            /* cmp rd, 1: OF only for INT64_MIN */
            rex(true, rd, 0, X_RCX); eb(0x0F); eb(0x40); modrm_rr(rd, X_RCX);  /* cmovo rd, rcx */
            store_xint(n, rd);
            break;
        }
        case OP_F32_TO_F64: {
            int xn = load_xfp(n->in0, 0);
            int xd = dst_xfp(n, 0);
            eb(0xF3); rex(false, xd, 0, xn); eb(0x0F); eb(0x5A); modrm_rr(xd, xn); /* cvtss2sd */
            store_xfp(n, xd);
            break;
        }
        case OP_F64_TO_F32: {
            int xn = load_xfp(n->in0, 0);
            int xd = dst_xfp(n, 0);
            eb(0xF2); rex(false, xd, 0, xn); eb(0x0F); eb(0x5A); modrm_rr(xd, xn); /* cvtsd2ss */
            store_xfp(n, xd);
            break;
        }

        /* --- Flip-Flops --- */
        case OP_FFLOP_RD: {
            if (n->flags & FLAG_PINNED) break;
            int slot = n->imm;
            uint8_t phys = core->slots[slot].phys;
            if (core->slots[slot].is_fp) {
                int xd = dst_xfp(n, 0);
                if (phys != REG_SPILLED && phys != REG_NONE) x_movsd_rr(xd, REG_FP_NUM(phys), is_f32);
                else if (core->slots[slot].is_vec)
                    x_ldr_xmm16_rbp(xd, s_extra_flop_off + (int32_t)core->slots[slot].spill_idx * x64_flop_stride());
                else
                    x_ldr_xmm_rbp(xd, s_extra_flop_off + (int32_t)core->slots[slot].spill_idx * x64_flop_stride());
                if (core->slots[slot].is_vec) store_xvec(n, xd);
                else store_xfp(n, xd);
            } else {
                int rd = dst_xint(n, X_RAX);
                if (phys != REG_SPILLED && phys != REG_NONE) x_mov_rr(rd, phys);
                else x_ldr_rbp(rd, s_extra_flop_off + (int32_t)core->slots[slot].spill_idx * x64_flop_stride());
                store_xint(n, rd);
            }
            break;
        }
        case OP_FFLOP_WR: {
            int slot = n->imm;
            uint8_t phys = core->slots[slot].phys;
            if (core->slots[slot].is_fp) {
                int xn = core->slots[slot].is_vec ? load_xvec(n->in0, 0) : load_xfp(n->in0, 0);
                if (phys != REG_SPILLED && phys != REG_NONE) x_movsd_rr(REG_FP_NUM(phys), xn, is_f32);
                else if (core->slots[slot].is_vec)
                    x_str_xmm16_rbp(xn, s_extra_flop_off + (int32_t)core->slots[slot].spill_idx * x64_flop_stride());
                else
                    x_str_xmm_rbp(xn, s_extra_flop_off + (int32_t)core->slots[slot].spill_idx * x64_flop_stride());
            } else {
                int rn = load_xint(n->in0, X_RAX);
                if (phys != REG_SPILLED && phys != REG_NONE) x_mov_rr(phys, rn);
                else x_str_rbp(rn, s_extra_flop_off + (int32_t)core->slots[slot].spill_idx * x64_flop_stride());
            }
            break;
        }

        /* --- Addresses & Typed Memory --- */
        case OP_LABEL_ADDR: {
            int rd = dst_xint(n, X_RAX);
            rex(true, rd, 0, 0); eb(0x8D); eb(0x05u | ((rd & 7) << 3)); /* lea rd, [rip + rel32] */
            add_xfix(XFIX_LBL_REL32, (uint32_t)n->imm);
            store_xint(n, rd);
            break;
        }
        case OP_VA_BASE: {
            int rd = dst_xint(n, X_RAX);
            int32_t disp = (n->aux == VA_STACK)
                         ? 16 + (int32_t)n->imm
                         : (int32_t)(n->aux == VA_VR_TOP ? 48 : 0) - s_va_off;
            rex(true, rd, 0, X_RBP); eb(0x8D); modrm_mem(rd, X_RBP, -1, 0, disp);
            store_xint(n, rd);
            break;
        }
        case OP_TLS_ADDR: {
            int rd = dst_xint(n, X_RAX);
            if (x64_native_object()) {
                /* ELF object: initial-exec TLS.  object.c expands the
                 * reference to `movq sym@gottpoff(%rip), rd`; adding %fs:0
                 * then yields the address of this thread's instance. */
                cf_object_add_ref(s_off,
                                  n->aux ? CF_OBJ_TLS_EXTERN : CF_OBJ_TLS_GLOBAL,
                                  (uint32_t)n->imm, (unsigned)rd);
                rex(true, rd, 0, 0);
                eb(0x8B);                       /* mov rd, [rip + disp32] */
                eb(0x05u | ((rd & 7) << 3));
                e32(0);
                eb(0x64);                       /* %fs segment override */
                rex(true, rd, 0, 0);
                eb(0x03);                       /* add rd, r/m64 */
                eb(0x04u | ((rd & 7) << 3));     /* SIB follows */
                eb(0x25);                       /* no base/index, disp32 */
                e32(0);
                store_xint(n, rd);
                break;
            }
            /* JIT: an extern thread-local is resolved with dlsym for the
             * running thread; a defined one comes from the calling thread's
             * private TLS block (bare metal keeps the shared arena). */
            if (n->aux) {
                x_mov_extern(rd, &g_cf.externs[n->imm]);
            } else if (is_bm) {
                uint64_t base = (uint64_t)(uintptr_t)cf_jit_data_ptr();
                uint32_t id = (uint32_t)n->imm;
                uint32_t off = id < g_cf.global_count ? g_cf.globals[id].data_off : 0u;
                x_mov_ri64(rd, base + off);
            } else {
                const GlobalVar *var = &g_cf.globals[n->imm];
                x_mov_ri64(X_RDI, (uint64_t)(uintptr_t)cf_jit_data_ptr());
                x_mov_ri64(X_RSI, (uint64_t)var->data_off);
                x_mov_ri64(X_RDX, (uint64_t)var->byte_size);
                x_mov_ri64(X_RAX, (uint64_t)(uintptr_t)cf_jit_tls_addr);
                rex(false, 0, 0, X_RAX); eb(0xFF); modrm_rr(2, X_RAX); /* call rax */
                if (rd != X_RAX) x_mov_rr(rd, X_RAX);
            }
            store_xint(n, rd);
            break;
        }
        case OP_ALLOCA: {
            int count = load_xint(n->in0, X_RAX);
            if (count != X_RAX) x_mov_rr(X_RAX, count);
            rex(true, 0, 0, X_RAX); eb(0x83); modrm_rr(0, X_RAX); eb(0x0F); /* add rax, 15 */
            rex(true, 0, 0, X_RAX); eb(0x83); modrm_rr(4, X_RAX); eb(0xF0); /* and rax, -16 */
            /* Calls after the alloca put their stack arguments (and on
             * Windows the shadow space) at rsp: keep that area below the block. */
            if (s_stage_base) { eb(0x48); eb(0x05); e32(s_stage_base); }    /* add rax, stage */
            if (s_win64) {
                /* Windows grows the stack through a guard page: step down one
                 * page at a time, touching each. */
                eb(0x48); eb(0x3D); e32(4096);                              /* cmp rax, 4096 */
                eb(0x72); eb(0x13);                                         /* jb  done */
                eb(0x48); eb(0x81); eb(0xEC); e32(4096);                    /* sub rsp, 4096 */
                eb(0xC6); eb(0x04); eb(0x24); eb(0x00);                     /* mov byte [rsp], 0 */
                eb(0x48); eb(0x2D); e32(4096);                              /* sub rax, 4096 */
                eb(0xEB); eb(0xE5);                                         /* jmp cmp */
            }
            rex(true, X_RAX, 0, X_RSP); eb(0x29); modrm_rr(X_RAX, X_RSP);    /* sub rsp, rax */
            int rd = dst_xint(n, X_RAX);
            rex(true, rd, 0, X_RSP); eb(0x8D);
            modrm_mem(rd, X_RSP, -1, 0, (int32_t)s_stage_base);             /* lea rd, [rsp + stage] */
            store_xint(n, rd);
            break;
        }
        case OP_STACK_ADDR: {
            int rd = dst_xint(n, X_RAX);
            int32_t disp = -(s_local_mem_off) + n->imm;
            rex(true, rd, 0, X_RBP); eb(0x8D); modrm_mem(rd, X_RBP, -1, 0, disp); /* lea rd, [rbp + disp] */
            store_xint(n, rd);
            break;
        }
        case OP_GLOB_ADDR: {
            int rd = dst_xint(n, X_RAX);
            if (s_win64 && !x64_native_object()) {
                uint32_t off = (uint32_t)n->imm + (cf_link_active() ? g_cf.data_base : 0u);
                x_mov_fixup64(rd, XFIX_ABS_DATA, off);
            } else if (x64_native_object()) {
                x_object_addr(rd, CF_OBJ_GLOBAL, (uint32_t)n->imm);
            } else {
                uint64_t base = is_bm ? BM_X64_GLOBALS_ADDR : (uint64_t)(uintptr_t)cf_jit_data_ptr();
                x_mov_ri64(rd, base + (uint32_t)n->imm);
            }
            store_xint(n, rd);
            break;
        }
        case OP_STR_ADDR: {
            int rd = dst_xint(n, X_RAX);
            if (s_win64 && !x64_native_object()) {
                uint32_t off = (uint32_t)n->imm;
                if (cf_link_active())
                    off += g_cf.data_base + ((g_cf.data_used + 15u) & ~15u);
                x_mov_fixup64(rd, XFIX_ABS_STRING, off);
            } else if (x64_native_object()) {
                x_object_addr(rd, CF_OBJ_STRING, (uint32_t)n->imm);
            } else {
                uint64_t base = is_bm ? BM_X64_STR_BASE : (uint64_t)(uintptr_t)cf_jit_strings_ptr();
                x_mov_ri64(rd, base + (uint32_t)n->imm);
            }
            store_xint(n, rd);
            break;
        }
        case OP_CORE_ADDR: {
            int rd = dst_xint(n, X_RAX);
            if (n->aux == 1) {
                x_mov_extern(rd, &g_cf.externs[n->imm]);
            } else if (x64_native_object()) {
                x_object_addr(rd, CF_OBJ_CORE, (uint32_t)n->imm);
            } else {
                x_movabs_opcode(rd);
                if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "x86-64 fixup overflow");
                s_fixups[s_fix_cnt].patch_off = s_off;
                s_fixups[s_fix_cnt].kind      = XFIX_CORE_ABS64;
                s_fixups[s_fix_cnt].target_id = (uint32_t)n->imm;
                s_fix_cnt++;
                e64(0);
            }
            store_xint(n, rd);
            break;
        }
        case OP_MEM_LD: {
            int base = load_xint(n->in0, X_RAX);
            int idx  = (n->in1 != WIRE_NONE) ? load_xint(n->in1, X_RDX) : -1;
            uint8_t mk = MEM_AUX_KIND(n->aux);
            uint8_t sc = MEM_AUX_SCALE(n->aux);
            if (mk == MEM_F32 || mk == MEM_F64) {
                int xd = dst_xfp(n, 0);
                emit_x64_mem_op(false, mk, xd, base, idx, sc, n->imm);
                store_xfp(n, xd);
            } else {
                int rd = dst_xint(n, X_RAX);
                emit_x64_mem_op(false, mk, rd, base, idx, sc, n->imm);
                store_xint(n, rd);
            }
            break;
        }
        case OP_MEM_ST: {
            int base = load_xint(n->in0, X_RAX);
            int idx  = (n->in1 != WIRE_NONE) ? load_xint(n->in1, X_RDX) : -1;
            uint8_t mk = MEM_AUX_KIND(n->aux);
            uint8_t sc = MEM_AUX_SCALE(n->aux);
            if (mk == MEM_F32 || mk == MEM_F64) {
                int xs = load_xfp(n->in2, 0);
                emit_x64_mem_op(true, mk, xs, base, idx, sc, n->imm);
            } else if (!(g_cf.nodes[n->in2].flags & FLAG_FLOAT) &&
                       g_cf.nodes[n->in2].op == OP_CONST &&
                       (mk == MEM_I8 || mk == MEM_U8 || mk == MEM_I32 || mk == MEM_U32 || mk == MEM_I64) &&
                       g_cf.consts[g_cf.nodes[n->in2].imm] >= -2147483648LL &&
                       g_cf.consts[g_cf.nodes[n->in2].imm] <= 2147483647LL) {
                /* Direct immediate store: mov byte/dword/qword ptr [base + idx*sc + disp], imm */
                int64_t val = g_cf.consts[g_cf.nodes[n->in2].imm];
                rex(mk == MEM_I64, 0, idx >= 0 ? idx : 0, base);
                eb((mk == MEM_I8 || mk == MEM_U8) ? 0xC6 : 0xC7);
                modrm_mem(0, base, idx, sc, n->imm);
                if (mk == MEM_I8 || mk == MEM_U8) eb((uint8_t)val);
                else                              e32((uint32_t)val);
            } else {
                int rs = load_xint(n->in2, X_RCX);
                emit_x64_mem_op(true, mk, rs, base, idx, sc, n->imm);
            }
            break;
        }

        case OP_MEM_BLOCK: {
            bool copy = n->in1 != WIRE_NONE;
            uint32_t bytes = (uint32_t)n->imm;
            if (!bytes) break;
            /* Unroll small blocks instead of setting up a rep string op. */
            if (bytes <= 64) {
                int dreg = load_xint(n->in0, X_RAX);
                int sreg = copy ? load_xint(n->in1, X_RDX) : -1;
                if (!copy) { rex(false, 0, 0, X_R11); eb(0x31); modrm_rr(X_R11, X_R11); }
                uint32_t off = 0;
                for (; off + 8 <= bytes; off += 8) {
                    if (copy) emit_x64_mem_op(false, MEM_I64, X_R11, sreg, -1, 0, (int32_t)off);
                    emit_x64_mem_op(true, MEM_I64, X_R11, dreg, -1, 0, (int32_t)off);
                }
                for (; off < bytes;) {
                    uint32_t left = bytes - off;
                    unsigned width = left >= 4 ? 4 : left >= 2 ? 2 : 1;
                    uint8_t kind = width == 4 ? MEM_U32 : width == 2 ? MEM_U16 : MEM_U8;
                    if (copy) emit_x64_mem_op(false, kind, X_R11, sreg, -1, 0, (int32_t)off);
                    emit_x64_mem_op(true, kind, X_R11, dreg, -1, 0, (int32_t)off);
                    off += width;
                }
                break;
            }
            /* Save string registers inside the caller's frame. Pushing them
             * would overwrite data still being copied from a callee's frame
             * when the source is an aggregate returned by value. PnR keeps
             * rax and rcx free of values that live across OP_MEM_BLOCK. */
            if (!s_win64) {
                x_str_rbp(X_RDI, block_save_off + 8);
                if (copy) x_str_rbp(X_RSI, block_save_off + 16);
            }
            int dreg = load_xint(n->in0, X_RAX);
            int sreg = copy ? load_xint(n->in1, X_RDX) : -1;
            if (sreg == X_RDI) {
                x_mov_rr(X_RAX, dreg);
                x_mov_rr(X_RSI, sreg);
                x_mov_rr(X_RDI, X_RAX);
            } else {
                x_mov_rr(X_RDI, dreg);
                if (copy) x_mov_rr(X_RSI, sreg);
            }
            eb(0xFC);                                    /* cld */
            uint32_t qwords = bytes >> 3, tail = bytes & 7u;
            if (qwords) {
                eb(0xB9); e32(qwords);                   /* mov ecx, qwords */
                if (copy) { eb(0xF3); rex_force(true, 0, 0, 0); eb(0xA5); } /* rep movsq */
                else      { eb(0x31); modrm_rr(0, 0);    /* xor eax, eax */
                            eb(0xF3); rex_force(true, 0, 0, 0); eb(0xAB); } /* rep stosq */
            }
            if (tail) {
                eb(0xB9); e32(tail);                     /* mov ecx, tail */
                eb(0xF3); eb(copy ? 0xA4 : 0xAA);        /* rep movsb / stosb */
            }
            if (!s_win64) {
                if (copy) x_ldr_rbp(X_RSI, block_save_off + 16);
                x_ldr_rbp(X_RDI, block_save_off + 8);
            }
            break;
        }

        /* --- Control Flow --- */
        case OP_LABEL:
            if (i < (core->cold_start ? core->cold_start : core->end_node) &&
                cf_pnr_is_loop_header((uint32_t)n->imm, i)) {
                unsigned al = (g_cf.cli_flags & CLI_DENSITY) ? 4u : 16u;
                while ((s_off & (al - 1u)) != 0) eb(0x90); /* nop */
            }
            s_lbl_off[n->imm] = s_off;
            s_lbl_seen[n->imm] = 1;
            break;
        case OP_JMP:
            if (!try_rel8(0xEB, (uint32_t)n->imm)) {
                eb(0xE9);
                add_xfix(XFIX_LBL_REL32, (uint32_t)n->imm);
            }
            break;
        case OP_JMP_IND: {
            int rn = load_xint(n->in0, X_RAX);
            rex(false, 0, 0, rn); eb(0xFF); modrm_rr(4, rn); /* jmp rn */
            break;
        }
        case OP_BRZ: case OP_BRNZ: {
            int rn = load_xint(n->in0, X_RAX);
            rex(true, rn, 0, rn); eb(0x85); modrm_rr(rn, rn); /* test rn, rn */
            if (!try_rel8(op == OP_BRZ ? 0x74 : 0x75, (uint32_t)n->imm)) {
                eb(0x0F); eb(op == OP_BRZ ? 0x84 : 0x85);     /* je / jne rel32 */
                add_xfix(XFIX_LBL_REL32, (uint32_t)n->imm);
            }
            break;
        }
        case OP_BR_CMP: {
            int rn = load_xint(n->in0, X_RAX);
            int32_t sdisp;
            if (spill_disp(n->in1, &sdisp)) {
                rex(true, rn, 0, 0); eb(0x3B); modrm_mem(rn, X_RBP, -1, 0, sdisp); /* cmp rn, [mem] */
            } else {
                int rm = load_xint(n->in1, X_RDX);
                rex(true, rm, 0, rn); eb(0x39); modrm_rr(rm, rn);
            }
            if (!try_rel8((uint8_t)(0x70 + x64_int_cc(n->aux)), (uint32_t)n->imm)) {
                eb(0x0F); eb((uint8_t)(0x80 + x64_int_cc(n->aux)));
                add_xfix(XFIX_LBL_REL32, (uint32_t)n->imm);
            }
            break;
        }
        case OP_BR_CMP_IMM: {
            int rn = load_xint(n->in0, X_RAX);
            if (n->next <= 127u) {
                rex(true, 0, 0, rn); eb(0x83); modrm_rr(7, rn); eb((uint8_t)n->next);
            } else {
                rex(true, 0, 0, rn); eb(0x81); modrm_rr(7, rn); e32((uint32_t)n->next);
            }
            if (!try_rel8((uint8_t)(0x70 + x64_int_cc(n->aux)), (uint32_t)n->imm)) {
                eb(0x0F); eb((uint8_t)(0x80 + x64_int_cc(n->aux)));
                add_xfix(XFIX_LBL_REL32, (uint32_t)n->imm);
            }
            break;
        }
        case OP_BR_FCMP: {
            int xn = load_xfp(n->in0, 0);
            int32_t sdisp;
            if (!is_f32) eb(0x66);
            if (spill_disp(n->in1, &sdisp)) {
                rex(false, xn, 0, 0); eb(0x0F); eb(0x2E); modrm_mem(xn, X_RBP, -1, 0, sdisp); /* ucomis xn, [mem] */
            } else {
                int xm = load_xfp(n->in1, 1);
                rex(false, xn, 0, xm); eb(0x0F); eb(0x2E); modrm_rr(xn, xm);
            }
            if (!try_rel8((uint8_t)(0x70 + x64_fp_cc(n->aux)), (uint32_t)n->imm)) {
                eb(0x0F); eb((uint8_t)(0x80 + x64_fp_cc(n->aux)));
                add_xfix(XFIX_LBL_REL32, (uint32_t)n->imm);
            }
            break;
        }

        case OP_RET: {
            if (n->in0 != WIRE_NONE) {
                if (n->aux & ARG_QUAD) {
                    /* x87 extended result is returned in st(0). */
                    int rn = load_xint(n->in0, X_RAX);
                    x87_fldt(rn, 0);
                } else if (is_fp) {
                    int xn = load_xfp(n->in0, 0);
                    x_movsd_rr(0, xn, is_f32);
                } else {
                    int rn = load_xint(n->in0, X_RAX);
                    x_mov_rr(X_RAX, rn);
                }
            }
            if (i + 1 < core->end_node) {
                if (frameless && s_n_int_saved == 0) {
                    eb(0xC3);
                } else {
                    eb(0xE9);
                    add_xfix(XFIX_LBL_REL32, s_epi_lbl);
                }
            }
            break;
        }

        /* --- 128-bit SSE2 / SSE4.1 SIMD Vector Ops --- */
        case OP_VLOAD: {
            int base = load_xint(n->in0, X_RAX);
            int idx  = (n->in1 != WIRE_NONE) ? load_xint(n->in1, X_RDX) : -1;
            int xd   = dst_xfp(n, 0);
            eb(0xF3); rex(false, xd, idx >= 0 ? idx : 0, base); eb(0x0F); eb(0x6F);
            modrm_mem(xd, base, idx, 0, n->imm); /* movdqu xd, [mem] */
            store_xvec(n, xd);
            break;
        }
        case OP_VSTORE: {
            int base = load_xint(n->in0, X_RAX);
            int idx  = (n->in1 != WIRE_NONE) ? load_xint(n->in1, X_RDX) : -1;
            int xs   = load_xvec(n->in2, 0);
            eb(0xF3); rex(false, xs, idx >= 0 ? idx : 0, base); eb(0x0F); eb(0x7F);
            modrm_mem(xs, base, idx, 0, n->imm); /* movdqu [mem], xs */
            break;
        }
        case OP_VSPLAT: {
            int xd = dst_xfp(n, 0);
            if (n->aux == VEC_F32x4) {
                int xn = load_xfp(n->in0, 0);
                x_movsd_rr(xd, xn, false);
                rex(false, xd, 0, xd); eb(0x0F); eb(0xC6); modrm_rr(xd, xd); eb(0x00); /* shufps xd, xd, 0 */
            } else if (n->aux == VEC_F64x2) {
                int xn = load_xfp(n->in0, 0);
                x_movsd_rr(xd, xn, false);
                eb(0x66); rex(false, xd, 0, xd); eb(0x0F); eb(0x14); modrm_rr(xd, xd); /* unpcklpd xd, xd */
            } else if (n->aux == VEC_I8x16) {
                int rn = load_xint(n->in0, X_RAX);
                rex_force(false, X_RAX, 0, rn); eb(0x0F); eb(0xB6); modrm_rr(X_RAX, rn); /* movzx eax, r8b */
                x_mov_ri64(X_RDX, 0x0101010101010101ULL);
                rex(true, X_RAX, 0, X_RDX); eb(0x0F); eb(0xAF); modrm_rr(X_RAX, X_RDX); /* imul rax, rdx */
                eb(0x66); rex(true, xd, 0, X_RAX); eb(0x0F); eb(0x6E); modrm_rr(xd, X_RAX); /* movq xd, rax */
                eb(0x66); rex(false, xd, 0, xd); eb(0x0F); eb(0x6C); modrm_rr(xd, xd); /* punpcklqdq xd, xd */
            } else if (n->aux == VEC_I32x4) {
                int rn = load_xint(n->in0, X_RAX);
                eb(0x66); rex(false, xd, 0, rn); eb(0x0F); eb(0x6E); modrm_rr(xd, rn); /* movd xd, r32 */
                eb(0x66); rex(false, xd, 0, xd); eb(0x0F); eb(0x70); modrm_rr(xd, xd); eb(0x00); /* pshufd xd, xd, 0 */
            } else { /* VEC_I64x2 */
                int rn = load_xint(n->in0, X_RAX);
                eb(0x66); rex(true, xd, 0, rn); eb(0x0F); eb(0x6E); modrm_rr(xd, rn); /* movq xd, r64 */
                eb(0x66); rex(false, xd, 0, xd); eb(0x0F); eb(0x6C); modrm_rr(xd, xd); /* punpcklqdq xd, xd */
            }
            store_xvec(n, xd);
            break;
        }
        case OP_VADD: case OP_VSUB: case OP_VMUL: case OP_VBIT: case OP_VMIN: case OP_VMAX: {
            int xn = load_xvec(n->in0, 0);
            int xm = load_xvec(n->in1, 1);
            int xd = dst_xfp(n, 0);
            if (xd == xm && xd != xn) { x_movsd_rr(2, xm, false); xm = 2; }
            x_movsd_rr(xd, xn, false);
            if (op == OP_VBIT) {
                uint8_t opc = (n->aux == 0) ? 0xDB : (n->aux == 1 ? 0xEB : 0xEF);
                eb(0x66); rex(false, xd, 0, xm); eb(0x0F); eb(opc); modrm_rr(xd, xm);
            } else if ((op == OP_VMUL || op == OP_VMIN || op == OP_VMAX) && n->aux == VEC_I32x4 &&
                       !X64_HAS(SSE41)) {
                x_i32x4_lanes_sse2(op, xd, xm);
            } else if (op == OP_VMUL && n->aux == VEC_I32x4) {
                eb(0x66); rex(false, xd, 0, xm); eb(0x0F); eb(0x38); eb(0x40); modrm_rr(xd, xm); /* pmulld */
            } else if ((op == OP_VMIN || op == OP_VMAX) && n->aux == VEC_I32x4) {
                uint8_t opc = (op == OP_VMIN) ? 0x39 : 0x3D; /* pminsd / pmaxsd */
                eb(0x66); rex(false, xd, 0, xm); eb(0x0F); eb(0x38); eb(opc); modrm_rr(xd, xm);
            } else {
                bool need_66 = (n->aux != VEC_F32x4);
                uint8_t opc = 0;
                if (op == OP_VADD) {
                    opc = (n->aux == VEC_I8x16) ? 0xFC :   /* paddb */
                          (n->aux == VEC_I32x4) ? 0xFE : (n->aux == VEC_I64x2 ? 0xD4 : 0x58);
                } else if (op == OP_VSUB) {
                    opc = (n->aux == VEC_I8x16) ? 0xF8 :   /* psubb */
                          (n->aux == VEC_I32x4) ? 0xFA : (n->aux == VEC_I64x2 ? 0xFB : 0x5C);
                } else if (op == OP_VMIN) {
                    opc = 0x5D; /* minps / minpd */
                } else if (op == OP_VMAX) {
                    opc = 0x5F; /* maxps / maxpd */
                } else {
                    opc = 0x59; /* mulps / mulpd */
                }
                if (need_66) eb(0x66);
                rex(false, xd, 0, xm); eb(0x0F); eb(opc); modrm_rr(xd, xm);
            }
            store_xvec(n, xd);
            break;
        }
        case OP_VFMA: {
            int xn = load_xvec(n->in0, 0);
            int xm = load_xvec(n->in1, 1);
            int xa = load_xvec(n->in2, 2);
            int xd = dst_xfp(n, 2);
            bool need_66 = (n->aux == VEC_F64x2);
            if (xa == 0) { x_movsd_rr(2, xa, false); xa = 2; }
            x_movsd_rr(0, xn, false);
            if (need_66) eb(0x66);
            rex(false, 0, 0, xm); eb(0x0F); eb(0x59); modrm_rr(0, xm); /* xmm0 = xn * xm */
            if (xd == xa) {
                if (need_66) eb(0x66);
                rex(false, xd, 0, 0); eb(0x0F); eb(0x58); modrm_rr(xd, 0); /* xd += xmm0 */
            } else {
                if (need_66) eb(0x66);
                rex(false, 0, 0, xa); eb(0x0F); eb(0x58); modrm_rr(0, xa); /* xmm0 += xa */
                x_movsd_rr(xd, 0, false);
            }
            store_xvec(n, xd);
            break;
        }
        case OP_VCMPEQZ: {
            int xn = load_xvec(n->in0, 0);
            int xd = dst_xfp(n, 0);
            if (xd == xn) {
                int t = (xd == 0) ? 1 : 0;
                x_movsd_rr(t, xn, false);
                xn = t;
            }
            eb(0x66); rex(false, xd, 0, xd); eb(0x0F); eb(0xEF); modrm_rr(xd, xd); /* pxor xd, xd */
            eb(0x66); rex(false, xd, 0, xn); eb(0x0F); eb(0x74); modrm_rr(xd, xn); /* pcmpeqb xd, xn */
            store_xvec(n, xd);
            break;
        }
        case OP_VHSUM: {
            int xn = load_xvec(n->in0, 0);
            if (n->aux == VEC_F64x2) {
                int xd = dst_xfp(n, 0);
                rex(false, 1, 0, xn); eb(0x0F); eb(0x12); modrm_rr(1, xn); /* movhlps xmm1, xn */
                x_movsd_rr(xd, xn, false);
                eb(0xF2); rex(false, xd, 0, 1); eb(0x0F); eb(0x58); modrm_rr(xd, 1); /* addsd xd, xmm1 */
                store_xfp(n, xd);
            } else if (n->aux == VEC_F32x4) {
                int xd = dst_xfp(n, 0);
                rex(false, 1, 0, xn); eb(0x0F); eb(0x12); modrm_rr(1, xn); /* movhlps xmm1, xn */
                x_movsd_rr(xd, xn, false);
                rex(false, xd, 0, 1); eb(0x0F); eb(0x58); modrm_rr(xd, 1); /* addps xd, xmm1 */
                eb(0x66); rex(false, 1, 0, xd); eb(0x0F); eb(0x70); modrm_rr(1, xd); eb(0x01); /* pshufd xmm1, xd, 1 */
                eb(0xF3); rex(false, xd, 0, 1); eb(0x0F); eb(0x58); modrm_rr(xd, 1); /* addss xd, xmm1 */
                store_xfp(n, xd);
            } else if (n->aux == VEC_I32x4) {
                int rd = dst_xint(n, X_RAX);
                eb(0x66); rex(false, 1, 0, xn); eb(0x0F); eb(0x70); modrm_rr(1, xn); eb(0xEE); /* pshufd xmm1, xn, 0xEE */
                x_movsd_rr(0, xn, false);
                eb(0x66); eb(0x0F); eb(0xFE); modrm_rr(0, 1); /* paddd xmm0, xmm1 */
                eb(0x66); eb(0x0F); eb(0x70); modrm_rr(1, 0); eb(0x55); /* pshufd xmm1, xmm0, 0x55 */
                eb(0x66); eb(0x0F); eb(0xFE); modrm_rr(0, 1); /* paddd xmm0, xmm1 */
                eb(0x66); eb(0x0F); eb(0x7E); modrm_rr(0, X_RAX); /* movd eax, xmm0 */
                rex(true, rd, 0, X_RAX); eb(0x63); modrm_rr(rd, X_RAX); /* movsxd rd, eax */
                store_xint(n, rd);
            } else { /* VEC_I64x2 */
                int rd = dst_xint(n, X_RAX);
                eb(0x66); rex(false, 1, 0, xn); eb(0x0F); eb(0x70); modrm_rr(1, xn); eb(0xEE); /* pshufd xmm1, xn, 0xEE */
                x_movsd_rr(0, xn, false);
                eb(0x66); eb(0x0F); eb(0xD4); modrm_rr(0, 1); /* paddq xmm0, xmm1 */
                eb(0x66); rex(true, 0, 0, rd); eb(0x0F); eb(0x7E); modrm_rr(0, rd); /* movq rd, xmm0 */
                store_xint(n, rd);
            }
            break;
        }

        /* --- Bare-Metal x86-64 MMIO, Port I/O & CPU Intrinsics --- */
        case OP_PEEK8: case OP_PEEK32: case OP_PEEK64: {
            int rn = load_xint(n->in0, X_RAX);
            int rd = dst_xint(n, X_RAX);
            uint8_t mk = (op == OP_PEEK8) ? MEM_U8 : (op == OP_PEEK32 ? MEM_U32 : MEM_I64);
            emit_x64_mem_op(false, mk, rd, rn, -1, 0, 0);
            store_xint(n, rd);
            break;
        }
        case OP_POKE8: case OP_POKE32: case OP_POKE64: {
            int rn = load_xint(n->in0, X_RAX);
            int rm = load_xint(n->in1, X_RDX);
            uint8_t mk = (op == OP_POKE8) ? MEM_U8 : (op == OP_POKE32 ? MEM_U32 : MEM_I64);
            emit_x64_mem_op(true, mk, rm, rn, -1, 0, 0);
            break;
        }
        case OP_INB: {
            int port = load_xint(n->in0, X_RDX);
            int rd   = dst_xint(n, X_RAX);
            x_mov_rr(X_RDX, port);
            eb(0x31); eb(0xC0); /* xor eax, eax */
            eb(0xEC);           /* in al, dx */
            x_mov_rr(rd, X_RAX);
            store_xint(n, rd);
            break;
        }
        case OP_OUTB: {
            int port = load_xint(n->in0, X_RDX);
            int val  = load_xint(n->in1, X_RAX);
            if (val == X_RDX) { x_mov_rr(X_RCX, val); val = X_RCX; }
            x_mov_rr(X_RDX, port);
            x_mov_rr(X_RAX, val);
            eb(0xEE); /* out dx, al */
            break;
        }
        case OP_OUTW: {
            int port = load_xint(n->in0, X_RDX);
            int val  = load_xint(n->in1, X_RAX);
            if (val == X_RDX) { x_mov_rr(X_RCX, val); val = X_RCX; }
            x_mov_rr(X_RDX, port);
            x_mov_rr(X_RAX, val);
            eb(0x66); eb(0xEF); /* out dx, ax */
            break;
        }
        case OP_TIMER_TICKS: {
            int rd = dst_xint(n, X_RAX);
            eb(0x0F); eb(0x31); /* rdtsc -> edx:eax */
            rex(true, 0, 0, X_RDX); eb(0xC1); modrm_rr(4, X_RDX); eb(32); /* shl rdx, 32 */
            rex(true, X_RDX, 0, X_RAX); eb(0x09); modrm_rr(X_RDX, X_RAX); /* or rax, rdx */
            x_mov_rr(rd, X_RAX);
            store_xint(n, rd);
            break;
        }
        case OP_TIMER_FREQ: {
            int rd = dst_xint(n, X_RAX);
            x_mov_ri64(rd, 1000000000ULL);
            store_xint(n, rd);
            break;
        }
        case OP_ASM_FIXED:
            for (unsigned byte = 0; byte < n->aux; byte++)
                eb((uint8_t)((uint32_t)n->imm >> (byte * 8)));
            break;
        case OP_COMPILER_BARRIER:
            break;
        case OP_BREAKPOINT:
#ifdef CF_EMBED
            eb(0x0F); /* ud2: images trap, not stop at a debugger breakpoint */
            eb(0x0B);
#else
            eb(0xCC);
#endif
            break;
        case OP_WFI:
            eb(0xF4); /* hlt */
            break;
        case OP_POWEROFF:
            /* QEMU ACPI shutdown: outw(0x604, 0x2000) + fallback Bochs/QEMU 0xB004 + hlt */
            x_mov_ri64(X_RDX, 0x604);
            x_mov_ri64(X_RAX, 0x2000);
            eb(0x66); eb(0xEF);
            x_mov_ri64(X_RDX, 0xB004);
            eb(0x66); eb(0xEF);
            eb(0xFA); eb(0xF4); /* cli; hlt */
            break;
        case OP_ATOMIC_FENCE:
        case OP_ATOMIC_LD: case OP_ATOMIC_ST: case OP_ATOMIC_ADD:
        case OP_ATOMIC_RMW: case OP_ATOMIC_CAS:
            emit_x64_atomic(n);
            break;
        case OP_X87:
            emit_x64_x87(n);
            break;
        default:
            /* See the equivalent arm in bitstream_arm64.c: an unhandled node silently
             * produces no code and miscompiles its consumers. Currently no synthesized
             * opcode reaches this (OP_DSP_ADD_ASR is ARM64-gated in opt.c), but a future
             * optimizer pass must not be able to turn that into silent corruption. */
            cf_die(0, "x86-64 backend: unsupported opcode %u in core '%s'",
                   (unsigned)op, core->name);
        }
    }

    /* ---- Epilogue ---- */
    s_lbl_off[s_epi_lbl] = s_off;
    s_lbl_seen[s_epi_lbl] = 1;
    if (!frameless) {
        if (s_dynamic_stack) {
            rex(true, X_RSP, 0, X_RBP); eb(0x8D);
            modrm_mem(X_RSP, X_RBP, -1, 0, -(int32_t)(s_n_int_saved * 8));
        } else if (s_sub_rsp > 0) {
            x64_add_rsp(s_sub_rsp);
        }
    }
    for (int i = s_n_int_saved - 1; i >= 0; i--) {
        int r = s_saved_gprs[i];
        rex(false, 0, 0, r); eb((uint8_t)(0x58 + (r & 7))); /* pop r */
    }
    if (!frameless) eb(0x5D); /* pop rbp */
    eb(0xC3); /* ret */
#ifdef CF_EMBED
    unwind.end = s_off;
    if (s_win64) cf_embed_x64_frame(&unwind);
#endif
}

/* Begin an emit run.  Batched object output calls batch() once per IR batch
 * and finish() after the last one, so the run's state (fixups, labels,
 * object references) must persist across batches. */
void cf_x64_emit_start(void) {
    bool link = cf_link_active();
    s_x64_fix_start = link ? s_fix_cnt : 0;
    s_off         = link ? g_cf.jit_base_off : 0;
    s_end         = cf_jit_capacity();
    if (!link) s_fix_cnt = 0;
    s_fp_pool_cnt = 0;
    s_win64       = cf_target_windows();
#ifdef CF_EMBED
    cf_embed_x64_frames_reset();
#endif
    memset(s_lbl_seen, 0, MAX_LABELS * sizeof(*s_lbl_seen));
    cf_object_reset_refs();
    /* Batches are emitted in body order, which need not match core-id order.
     * Mark unemitted cores so consumers can tell them apart. */
    for (uint32_t c = 0; c < g_cf.core_count; c++) g_cf.cores[c].jit_offset = UINT32_MAX;
}

void cf_x64_emit_batch(void) {
    bool split = x64_native_object() ||
                 (s_win64 && (g_cf.cli_flags & (CLI_HOSTED_OBJ | CLI_GC_FUNCTIONS)) ==
                             (CLI_HOSTED_OBJ | CLI_GC_FUNCTIONS));
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (!g_cf.cores[c].is_defined) continue;
        /* Batched IR only holds the functions loaded for this batch; the
         * others have an empty range until their own batch runs. */
        if (g_cf.object_ir_batched &&
            g_cf.cores[c].start_node == g_cf.cores[c].end_node) continue;
        /* Align each function entry to 16 bytes; 4 is enough for --density. */
        unsigned fentry = (g_cf.cli_flags & CLI_DENSITY) ? 4u : 16u;
        while (s_off & (fentry - 1u)) eb(0x90);
        uint32_t first_fixup = s_fix_cnt;
        emit_one_core_x64(&g_cf.cores[c]);
        if (split && s_fp_pool_cnt) {
            while (s_off & 7u) eb(0x90);
            uint32_t base = s_off, next = first_fixup;
            for (uint32_t k = 0; k < s_fp_pool_cnt; k++) e64(s_fp_pool[k]);
            for (uint32_t k = first_fixup; k < s_fix_cnt; k++) {
                X64Fixup *fixup = &s_fixups[k];
                if (fixup->kind == XFIX_FP_POOL32) {
                    uint32_t disp = base + fixup->target_id * 8u - (fixup->patch_off + 4u);
                    memcpy(g_cf.jit_buf + fixup->patch_off, &disp, 4);
                } else {
                    s_fixups[next++] = *fixup;
                }
            }
            s_fix_cnt = next;
            s_fp_pool_cnt = 0;
        }
    }
}

void cf_x64_emit_finish(void) {
    bool link = cf_link_active();
    /* Emit 8-byte aligned read-only FP constant pool right after executable code */
    uint32_t fp_pool_base = 0;
    if (s_fp_pool_cnt > 0) {
        while (s_off & 7u) eb(0x90);
        fp_pool_base = s_off;
        for (uint32_t k = 0; k < s_fp_pool_cnt; k++) e64(s_fp_pool[k]);
    }

    /* Patch uniform rel32 branches, calls, FP pool loads & abs64 core addresses */
    for (uint32_t i = s_x64_fix_start; i < s_fix_cnt; i++) {
        uint32_t poff = s_fixups[i].patch_off;
        if (link && s_win64 && s_fixups[i].kind == XFIX_CORE_ABS64) {
            s_fixups[i].kind = XFIX_IMAGE_CODE64;
            s_fixups[i].target_id = g_cf.cores[s_fixups[i].target_id].jit_offset;
            continue;
        }
        if (s_win64 && !x64_native_object() && (s_fixups[i].kind == XFIX_CORE_ABS64 ||
                        s_fixups[i].kind == XFIX_ABS_DATA ||
                        s_fixups[i].kind == XFIX_ABS_STRING ||
                        s_fixups[i].kind == XFIX_ABS_EXTERN ||
                        s_fixups[i].kind == XFIX_PC_DATA ||
                        s_fixups[i].kind == XFIX_PC_STRING ||
                        s_fixups[i].kind == XFIX_GOT_GLOBAL ||
                        s_fixups[i].kind == XFIX_GOT_CORE ||
                        s_fixups[i].kind == XFIX_GOT_EXTERN ||
                        s_fixups[i].kind == XFIX_PLT_CORE))
            continue;   /* resolved by the linker (PE image layout or ELF relocations) */
        if (s_fixups[i].kind == XFIX_CORE_ABS64) {
            uint64_t addr = ((g_cf.cli_flags & CLI_BARE_METAL) ? 0x00100200ULL : (uint64_t)(uintptr_t)g_cf.jit_buf) +
                            (uint64_t)g_cf.cores[s_fixups[i].target_id].jit_offset;
            memcpy(g_cf.jit_buf + poff, &addr, 8);
            continue;
        }
        if (s_fixups[i].kind == XFIX_ABS_DATA) {
            uint64_t addr = (uint64_t)(uintptr_t)cf_jit_data_ptr() + s_fixups[i].target_id;
            memcpy(g_cf.jit_buf + poff, &addr, 8);
            continue;
        }
        if (s_fixups[i].kind == XFIX_ABS_STRING) {
            uint64_t addr = (uint64_t)(uintptr_t)cf_jit_strings_ptr() + s_fixups[i].target_id;
            memcpy(g_cf.jit_buf + poff, &addr, 8);
            continue;
        }
        uint32_t target = 0;
        switch (s_fixups[i].kind) {
        case XFIX_LBL_REL32:  target = s_lbl_off[s_fixups[i].target_id]; break;
        case XFIX_CORE_REL32: target = g_cf.cores[s_fixups[i].target_id].jit_offset; break;
        case XFIX_TAIL_REL32: target = g_cf.cores[s_fixups[i].target_id].body_offset; break;
        case XFIX_FP_POOL32:  target = fp_pool_base + s_fixups[i].target_id * 8u; break;
        default: continue;
        }
        int32_t rel = (int32_t)target - (int32_t)(poff + 4u);
        memcpy(g_cf.jit_buf + poff, &rel, 4);
    }

    g_cf.jit_len = s_off;
}

void cf_bitstream_emit_x64(void) {
    cf_x64_emit_start();
    cf_x64_emit_batch();
    cf_x64_emit_finish();
}

/* Resolve the absolute addresses that a Windows image layout determines.  The
 * caller supplies the virtual addresses of the text/data/string sections and a
 * resolver for imported symbols (the address of their import thunk). */
void cf_x64_patch_image(uint64_t text_va, uint64_t data_va, uint64_t string_va,
                        bool strings_in_data, uint64_t (*import_va)(const char *)) {
    for (uint32_t i = 0; i < s_fix_cnt; i++) {
        uint32_t poff = s_fixups[i].patch_off;
        uint64_t addr = 0;
        switch (s_fixups[i].kind) {
        case XFIX_ABS_DATA:
            addr = data_va + s_fixups[i].target_id;
            break;
        case XFIX_ABS_STRING:
            addr = strings_in_data ? data_va + s_fixups[i].target_id
                                   : string_va + s_fixups[i].target_id;
            break;
        case XFIX_ABS_EXTERN: {
            const char *name = x64_fix_extern_name(i);
            int is_code = 0;
            uint32_t off = 0;
            if (cf_link_lookup_off(name, &is_code, &off))
                addr = (is_code ? text_va : data_va) + off;
            else {
                if (!import_va) cf_die(0, "Windows image: no import resolver");
                addr = import_va(name);
            }
            break;
        }
        case XFIX_CORE_ABS64:
            addr = text_va + g_cf.cores[s_fixups[i].target_id].jit_offset;
            break;
        case XFIX_IMAGE_CODE64:
            addr = text_va + s_fixups[i].target_id;
            break;
        default:
            continue;
        }
        memcpy(g_cf.jit_buf + poff, &addr, 8);
    }
}

const char *cf_x64_import_name(uint32_t index) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < s_fix_cnt; i++) {
        if (s_fixups[i].kind != XFIX_ABS_EXTERN) continue;
        const char *name = x64_fix_extern_name(i);
        if (cf_link_lookup_off(name, NULL, NULL)) continue;
        if (s_fixups[i].extern_is_var)
            cf_die(0, "Windows image: extern data symbol '%s' is not supported yet", name);
        bool seen = false;
        for (uint32_t j = 0; j < i; j++)
            if (s_fixups[j].kind == XFIX_ABS_EXTERN &&
                !strcmp(x64_fix_extern_name(j), name)) { seen = true; break; }
        if (seen) continue;
        if (count++ == index) return name;
    }
    return NULL;
}

/* Unique externs referenced by the emitted code, for the Windows import
 * directory.  The order is stable (first reference wins). */
uint32_t cf_x64_fixup_count(void) { return s_fix_cnt; }

uint32_t cf_x64_label_offset(uint32_t id) {
    return id < MAX_LABELS ? s_lbl_off[id] : 0u;
}

void cf_x64_fixup_get(uint32_t i, uint32_t *patch_off, uint32_t *kind, uint32_t *target_id) {
    if (i >= s_fix_cnt) {
        if (patch_off) *patch_off = 0;
        if (kind) *kind = 0;
        if (target_id) *target_id = 0;
        return;
    }
    if (patch_off) *patch_off = s_fixups[i].patch_off;
    if (kind) *kind = s_fixups[i].kind;
    if (target_id) *target_id = s_fixups[i].target_id;
}

uint32_t cf_x64_import_count(void) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < s_fix_cnt; i++) {
        if (s_fixups[i].kind != XFIX_ABS_EXTERN) continue;
        const char *name = x64_fix_extern_name(i);
        int is_code = 0; uint32_t off = 0;
        if (cf_link_lookup_off(name, &is_code, &off)) continue;
        bool seen = false;
        for (uint32_t j = 0; j < i; j++)
            if (s_fixups[j].kind == XFIX_ABS_EXTERN &&
                !strcmp(x64_fix_extern_name(j), name)) { seen = true; break; }
        if (!seen) count++;
    }
    return count;
}

#ifdef CF_EMBED
const CfScratch cf_scratch_x64[] = {
    CF_SCRATCH_ENTRY(s_fixups),
    CF_SCRATCH_ENTRY(s_lbl_off),
    CF_SCRATCH_ENTRY(s_lbl_seen),
    CF_SCRATCH_ENTRY(s_use_flags),
    {NULL, 0}
};
#endif
