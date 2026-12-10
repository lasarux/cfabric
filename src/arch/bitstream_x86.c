/* ============================================================================
 * CFabric - Direct IA-32 (i386 / i686) Machine-Code Bitstream Generator
 *
 * First milestone: the 32-bit integer subset with the SysV i386 (cdecl)
 * calling convention and a flat bare-metal image.  Encodings are emitted
 * directly; there is no textual assembly step.
 *
 * Register model:
 *   esp        stack pointer (reserved)
 *   ebp        frame pointer (reserved; locals are ebp-relative)
 *   eax/ecx/edx  emitter scratch and combinational wires
 *   ebx/esi/edi  callee-saved Flip-Flops
 *
 * The x86 instruction set is two-address, so every operation computes into
 * either the destination's home register or a scratch register that no
 * operand occupies.  Operations with fixed register constraints (mul/div,
 * variable shifts) save and restore the scratch registers around the
 * sequence instead of trying to colour around them.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "object.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* IA-32 GPR indices */
enum X86Reg {
    X_EAX = 0, X_ECX = 1, X_EDX = 2, X_EBX = 3,
    X_ESP = 4, X_EBP = 5, X_ESI = 6, X_EDI = 7
};

enum X86FixKind {
    XF_LBL_REL32    = CF_X86_FIX_LBL_REL32,
    XF_CORE_REL32   = CF_X86_FIX_CORE_REL32,
    XF_EXTERN_REL32 = CF_X86_FIX_EXTERN_REL32,
    XF_ABS_DATA     = CF_X86_FIX_ABS_DATA,
    XF_ABS_STRING   = CF_X86_FIX_ABS_STRING,
    XF_ABS_CORE     = CF_X86_FIX_ABS_CORE,
    XF_ABS_EXTERN   = CF_X86_FIX_ABS_EXTERN,
    XF_LBL_ABS32    = CF_X86_FIX_LBL_ABS32
};

/* Relocatable ELF32 output: absolute references and cross-symbol calls become
 * relocations for the linker instead of being patched to runtime addresses. */
static bool x86_object_mode(void) {
    return (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0;
}

typedef struct {
    uint32_t patch_off;
    uint32_t kind;
    uint32_t target_id;
    char     extern_name[CF_IDENT_SIZE];
} X86Fixup;

static uint32_t s_off;
static uint32_t s_end = JIT_BUF_SIZE;
static X86Fixup s_fix[MAX_FIXUPS];
static uint32_t s_fix_cnt;
static uint32_t s_lbl[MAX_LABELS];
static uint8_t  s_lbl_seen[MAX_LABELS];

/* Frame geometry for the core being emitted, all distances below ebp. */
static int32_t  s_frame;
static uint32_t s_extra_base;
static uint32_t s_spill_base;
static uint32_t s_local_base;
static uint32_t s_local_top;   /* local_base + local_mem_bytes: the region's low end */

typedef struct {
    uint16_t wire;
    uint8_t  idx;
    bool     wide;      /* 64-bit integer or double: the value is 8 bytes */
    bool     f32;       /* 4-byte float */
    bool     fp;        /* floating point: read from its spill home */
    uint32_t bytes;     /* struct passed by value: size in bytes */
} X86Arg;
static X86Arg s_args[MAX_CALL_ARGS];
static int    s_argc;

/* --- Low-level byte emitters ------------------------------------------------ */
static inline void eb(uint8_t b) {
    if (s_off + 1 > s_end) cf_die(0, "IA-32 JIT buffer overflow");
    g_cf.jit_buf[s_off++] = b;
}

static inline void e16(uint16_t v) {
    if (s_off + 2 > s_end) cf_die(0, "IA-32 JIT buffer overflow");
    memcpy(g_cf.jit_buf + s_off, &v, 2);
    s_off += 2;
}

static inline void e32(uint32_t v) {
    if (s_off + 4 > s_end) cf_die(0, "IA-32 JIT buffer overflow");
    memcpy(g_cf.jit_buf + s_off, &v, 4);
    s_off += 4;
}

static inline bool is_gpr(uint32_t r) { return r < 8u; }

static uint32_t s_cur_node;

/* Pick one of the scratch registers eax/ecx/edx that none of a, b, c occupy.
 * Values >= 8 (not a GPR) never collide. */
static uint32_t pick_scratch(uint32_t a, uint32_t b, uint32_t c) {
    static const uint32_t cand[3] = { X_EAX, X_ECX, X_EDX };
    for (int i = 0; i < 3; i++)
        if (cand[i] != a && cand[i] != b && cand[i] != c) return cand[i];
    cf_die(0, "IA-32: no free scratch register (a=%u b=%u c=%u node=%u op=%s)", a, b, c,
           s_cur_node, cf_op_name(g_cf.nodes[s_cur_node].op));
    return X_EAX;
}


/* ebx/esi/edi are the only allocatable variable homes on IA-32; eax/ecx/edx
 * are emitter scratch.  A value living in a home register may be read again
 * later, so a lowering that wants to reuse its register as a result must not. */
static bool x86_reg_is_home(uint32_t r) {
    return r == X_EBX || r == X_ESI || r == X_EDI;
}

/* --- ModRM / SIB ------------------------------------------------------------ */
static void modrm_rr(uint8_t reg, uint8_t rm) {
    eb((uint8_t)(0xC0u | ((reg & 7u) << 3) | (rm & 7u)));
}

static void modrm_mem(uint8_t reg, int base, int index, int scale, int32_t disp) {
    if (base < 0) {
        if (index < 0) {
            eb((uint8_t)(((reg & 7u) << 3) | 5u)); /* mod=00 rm=101: disp32 */
            e32((uint32_t)disp);
        } else {
            eb((uint8_t)(((reg & 7u) << 3) | 4u));
            eb((uint8_t)(((scale & 3) << 6) | ((index & 7) << 3) | 5u));
            e32((uint32_t)disp);
        }
        return;
    }
    bool sib = index >= 0 || base == X_ESP;
    uint8_t mod;
    if (disp == 0 && base != X_EBP)      mod = 0;
    else if (disp >= -128 && disp <= 127) mod = 1;
    else                                 mod = 2;
    eb((uint8_t)((mod << 6) | ((reg & 7u) << 3) | (sib ? 4u : (uint8_t)base)));
    if (sib)
        eb((uint8_t)(((scale & 3) << 6) | (((index >= 0) ? index : 4) << 3) | (base & 7)));
    if (mod == 1) eb((uint8_t)(int8_t)disp);
    else if (mod == 2) e32((uint32_t)disp);
}

/* --- Instruction primitives ------------------------------------------------- */
static void mov_rr(uint8_t d, uint8_t s) { eb(0x89); modrm_rr(s, d); }
static void mov_ri(uint8_t d, uint32_t v) { eb((uint8_t)(0xB8u + (d & 7u))); e32(v); }
static void mov_rm(uint8_t d, int base, int index, int scale, int32_t disp) {
    eb(0x8B); modrm_mem(d, base, index, scale, disp);
}
static void mov_mr(int base, int index, int scale, int32_t disp, uint8_t s) {
    eb(0x89); modrm_mem(s, base, index, scale, disp);
}

static void alu_rr(unsigned idx, uint8_t d, uint8_t s) {
    /* 0=add 1=or 4=and 5=sub 6=xor 7=cmp */
    eb((uint8_t)(0x01u | (idx << 3))); modrm_rr(s, d);
}
static void alu_ri(unsigned idx, uint8_t d, int32_t imm) {
    if (imm >= -128 && imm <= 127) {
        eb(0x83); modrm_rr((uint8_t)idx, d); eb((uint8_t)(int8_t)imm);
    } else {
        eb(0x81); modrm_rr((uint8_t)idx, d); e32((uint32_t)imm);
    }
}

static void push_r(uint8_t r) { eb((uint8_t)(0x50u + (r & 7u))); }
static void pop_r(uint8_t r)  { eb((uint8_t)(0x58u + (r & 7u))); }

static void test_rr(uint8_t a, uint8_t b) { eb(0x85); modrm_rr(b, a); }

static void imul_rr(uint8_t d, uint8_t s) { eb(0x0F); eb(0xAF); modrm_rr(d, s); }

static void setcc_r8(uint8_t cc, uint8_t r) {
    eb(0x0F); eb((uint8_t)(0x90u + cc)); modrm_rr(0, r);
}

static uint8_t x86_cc(uint8_t cc) {
    switch (cc) {
    case CC_EQ: return 0x4;  /* e  */
    case CC_NE: return 0x5;  /* ne */
    case CC_LT: return 0xC;  /* l  */
    case CC_LE: return 0xE;  /* le */
    case CC_GT: return 0xF;  /* g  */
    case CC_GE: return 0xD;  /* ge */
    case CC_LO: return 0x2;  /* b  */
    case CC_LS: return 0x6;  /* be */
    case CC_HI: return 0x7;  /* a  */
    case CC_HS: return 0x3;  /* ae */
    default: cf_die(0, "IA-32: bad condition code %u", cc); return 0;
    }
}

static void add_fixup(uint32_t kind, uint32_t target_id) {
    if (s_fix_cnt >= MAX_FIXUPS) cf_die(0, "IA-32 fixup table overflow");
    X86Fixup *f = &s_fix[s_fix_cnt++];
    f->patch_off = s_off;
    f->kind = kind;
    f->target_id = target_id;
    f->extern_name[0] = '\0';
    e32(0);
}

/* mov r32, imm32 where the immediate is resolved by a fixup. */
static void mov_fix32(uint8_t rd, uint32_t kind, uint32_t target_id) {
    eb((uint8_t)(0xB8u + (rd & 7u)));
    add_fixup(kind, target_id);
}

/* --- Frame slots ------------------------------------------------------------ */
/* Extra Flip-Flop slots are 8 bytes apart: a spilled double needs a full
 * 8-byte home and the integer slots simply waste the upper half. */
static int32_t extra_disp(uint32_t slot) {
    return -(int32_t)(s_extra_base + slot * 8u);
}
static int32_t spill_disp(uint32_t slot) {
    /* One 8-byte slot per spilled wire: x87 values are up to 8 bytes and the
     * frame accounts for num_spills * 8. */
    return -(int32_t)(s_spill_base + slot * 8u);
}
/* Local objects are laid out upward from the low end of the local region, so
 * the object at `off` starts at [ebp - local_top + off].  Addressing them from
 * the high end instead would let an 8-byte object overlap the slot above it. */
static int32_t local_disp(uint32_t off) {
    return (int32_t)off - (int32_t)s_local_top;
}

/* --- Operand loading / result storing --------------------------------------- */
static uint32_t load_int_op(uint16_t w, uint32_t scratch) {
    if (w == WIRE_NONE) cf_die(0, "IA-32: missing operand");
    const Node *m = &g_cf.nodes[w];
    if (m->op == OP_CONST && !(m->flags & FLAG_FLOAT)) {
        mov_ri((uint8_t)scratch, (uint32_t)g_cf.consts[m->imm]);
        return scratch;
    }
    if (m->flags & FLAG_FLOAT)
        cf_die(0, "IA-32: floating-point operand used as an integer (wire=%u op=%s reg=%u consumer=%u %s aux=%u)",
               w, cf_op_name(m->op), m->reg, s_cur_node,
               cf_op_name(g_cf.nodes[s_cur_node].op), g_cf.nodes[s_cur_node].aux);
    if (is_gpr(m->reg)) return m->reg;
    if (m->reg == REG_SPILLED) {
        mov_rm((uint8_t)scratch, X_EBP, -1, 0, spill_disp(m->next));
        return scratch;
    }
    cf_die(0, "IA-32: unallocated operand (wire=%u op=%s reg=%u flags=%02x imm=%d)",
           w, cf_op_name(m->op), m->reg, m->flags, m->imm);
    return scratch;
}

static uint32_t dst_int_reg(const Node *n, uint32_t scratch) {
    return is_gpr(n->reg) ? n->reg : scratch;
}

static void store_int_dst(const Node *n, uint32_t r) {
    if (is_gpr(n->reg)) {
        if (n->reg != r) mov_rr((uint8_t)n->reg, (uint8_t)r);
    } else if (n->reg == REG_SPILLED) {
        mov_mr(X_EBP, -1, 0, spill_disp(n->next), (uint8_t)r);
    }
}

/* --- Branches --------------------------------------------------------------- */
static void jmp_rel32(uint32_t label) {
    eb(0xE9);
    add_fixup(XF_LBL_REL32, label);
}

static void jcc_rel32(uint8_t cc, uint32_t label) {
    eb(0x0F); eb((uint8_t)(0x80u + cc));
    add_fixup(XF_LBL_REL32, label);
}

/* Short forward branch used inside a single lowering sequence. */
static uint32_t short_jcc(uint8_t cc) {
    eb((uint8_t)(0x70u + cc));
    uint32_t at = s_off;
    eb(0);
    return at;
}
static uint32_t short_jmp(void) {
    eb(0xEB);
    uint32_t at = s_off;
    eb(0);
    return at;
}
static void patch_short(uint32_t at) {
    int32_t rel = (int32_t)s_off - (int32_t)(at + 1);
    if (rel < -128 || rel > 127) cf_die(0, "IA-32: short branch out of range");
    g_cf.jit_buf[at] = (uint8_t)(int8_t)rel;
}

/* --- Prologue / epilogue ---------------------------------------------------- */
/* Stack bytes a cdecl argument occupies. */
static int32_t x86_arg_bytes(CType t) {
    if (ty_is_wide_int(t)) return 8;
    if (ty_is_quad(t)) return 12;
    if (ty_is_float(t)) return ty_is_f32(t) ? 4 : 8;
    if (ty_is_struct(t)) return (int32_t)((cf_type_size(t) + 3u) & ~3u); /* by value */
    return 4;
}

static void emit_prologue(IPCore *core) {
    /* [ebp-4..-12] hold ebx/esi/edi, so frame slots start below them. */
    uint32_t raw = 16u + (uint32_t)core->num_extra_flops * 8u +
                   (uint32_t)core->num_spills * 8u + core->local_mem_bytes;
    /* After `push ebp` esp is 8 mod 16.  A frame of 8 mod 16 bytes leaves
     * esp 16-byte aligned in the body, which is what call sites need. */
    s_frame = (int32_t)((raw + 8u + 15u) & ~15u);

    eb(0x55);              /* push ebp */
    eb(0x89); eb(0xE5);    /* mov ebp, esp */
    if (s_frame) { eb(0x81); eb(0xEC); e32((uint32_t)s_frame); } /* sub esp, frame */

    mov_mr(X_EBP, -1, 0, -4,  X_EBX);
    mov_mr(X_EBP, -1, 0, -8,  X_ESI);
    mov_mr(X_EBP, -1, 0, -12, X_EDI);

    s_extra_base = 16u;
    s_spill_base = s_extra_base + (uint32_t)core->num_extra_flops * 8u;
    s_local_base = s_spill_base + (uint32_t)core->num_spills * 8u;
    s_local_top  = s_local_base + core->local_mem_bytes;

    if (getenv("CF_PNR_CHECK") != NULL &&
        s_local_base + core->local_mem_bytes > (uint32_t)s_frame)
        cf_die(0, "IA-32 core '%s': locals end at %u but the frame is only %d bytes",
               core->name, s_local_base + core->local_mem_bytes, s_frame);

    /* Incoming arguments: [ebp+8], [ebp+12], ... (cdecl).  Each argument
     * occupies its ABI size rounded to 4 bytes. */
    int32_t src = 8;
    for (uint8_t p = 0; p < core->num_params; p++) {
        CType pty = g_cf.param_types[core->param_offset + p];
        if (ty_is_wide_int(pty)) {
            /* 64-bit integers arrive as two words and live in their own frame
             * object, exactly like `long double`. */
            uint32_t qoff = g_cf.body_params[core->body_param_offset + p].quad_offset;
            int32_t d = local_disp(qoff);
            mov_rm(X_EAX, X_EBP, -1, 0, src);
            mov_mr(X_EBP, -1, 0, d, X_EAX);
            mov_rm(X_EAX, X_EBP, -1, 0, src + 4);
            mov_mr(X_EBP, -1, 0, d + 4, X_EAX);
            src += 8;
            continue;
        }
        uint8_t phys = core->slots[p].phys;
        if (ty_is_struct(pty)) {
            /* Struct by value occupies its padded size in the arg area.  The
             * callee's struct-param code expects an address to copy from, so
             * hand it the address of the incoming bytes. */
            uint32_t sz = (cf_type_size(pty) + 3u) & ~3u;
            eb(0x8D); modrm_mem(X_EAX, X_EBP, -1, 0, src); /* lea eax, [ebp+src] */
            if (phys == REG_SPILLED)
                mov_mr(X_EBP, -1, 0, extra_disp(core->slots[p].spill_idx), X_EAX);
            else if (phys != REG_NONE) {
                mov_rr(phys, X_EAX);                       /* mov phys, eax */
            }
            src += (int32_t)sz;
            continue;
        }
        if (phys == REG_SPILLED) {
            mov_rm(X_EAX, X_EBP, -1, 0, src);
            mov_mr(X_EBP, -1, 0, extra_disp(core->slots[p].spill_idx), X_EAX);
        } else if (phys != REG_NONE) {
            mov_rm(phys, X_EBP, -1, 0, src);
        }
        src += (int32_t)x86_arg_bytes(pty);
    }
}

static void emit_epilogue(void) {
    mov_rm(X_EBX, X_EBP, -1, 0, -4);
    mov_rm(X_ESI, X_EBP, -1, 0, -8);
    mov_rm(X_EDI, X_EBP, -1, 0, -12);
    eb(0xC9); /* leave */
    eb(0xC3); /* ret */
}

/* --- Memory operands -------------------------------------------------------- */
/* Byte stores can only name al/cl/dl/bl directly; a value living in esi/edi
 * is swapped through eax.  The address is first materialised in ecx if it
 * uses eax, so the swap cannot corrupt it. */
static void byte_store(int base, int index, int scale, int32_t disp, uint8_t value) {
    int b = base, idx = index, sc = scale;
    int32_t d = disp;
    if (value > 3) {
        if (b == X_EAX || idx == X_EAX) {
            eb(0x8D); modrm_mem(X_ECX, b, idx, sc, d); /* lea ecx, [addr] */
            b = X_ECX; idx = -1; sc = 0; d = 0;
        }
        eb((uint8_t)(0x90u + value)); /* xchg eax, value */
        eb(0x88); modrm_mem(X_EAX, b, idx, sc, d);
        eb((uint8_t)(0x90u + value));
    } else {
        eb(0x88); modrm_mem(value, b, idx, sc, d);
    }
}

/* --- x87 floating point -----------------------------------------------------
 * Every FP value is spilled by PnR, so operands are memory operands and each
 * operation is a short x87 sequence: load, compute, store.  The x87 stack is
 * never relied on across IR nodes.
 */
static int32_t fp_disp(const Node *m) {
    if (m->reg == REG_SPILLED) return spill_disp(m->next);
    cf_die(0, "IA-32: floating-point value is not in a spill slot (reg=%u)", m->reg);
    return 0;
}

static int32_t dst_fp_disp(const Node *n) {
    if (n->reg == REG_SPILLED) return spill_disp(n->next);
    if (n->reg == REG_NONE) return INT32_MIN;
    cf_die(0, "IA-32: floating-point result is not in a spill slot (reg=%u)", n->reg);
    return INT32_MIN;
}

static bool node_f32(const Node *n) { return (n->flags & FLAG_F32) != 0; }

static void x87_mem(uint8_t opcode, uint8_t reg, int32_t disp) {
    eb(opcode); modrm_mem(reg, X_EBP, -1, 0, disp);
}
static void fp_load(int32_t disp, bool f32)  { x87_mem(f32 ? 0xD9 : 0xDD, 0, disp); } /* fld  */
static void fp_store(int32_t disp, bool f32) { x87_mem(f32 ? 0xD9 : 0xDD, 3, disp); } /* fstp */
static void fp_arith(uint8_t sub, int32_t disp, bool f32) {
    /* sub: 0 add, 1 mul, 4 sub, 6 div */
    eb(f32 ? 0xD8 : 0xDC); modrm_mem(sub, X_EBP, -1, 0, disp);
}

/* Load `kind` from [base + index*scale + disp] into `dst`. */
static void emit_load_mem(uint32_t dst, uint8_t kind, uint16_t base_w,
                          uint16_t index_w, uint8_t scale, int32_t disp) {
    uint32_t base = load_int_op(base_w, pick_scratch(dst, 8, 8));
    int index = -1;
    if (index_w != WIRE_NONE)
        index = (int)load_int_op(index_w, pick_scratch(base, dst, 8));

    switch (kind) {
    case MEM_U8:  eb(0x0F); eb(0xB6); break;
    case MEM_I8:  eb(0x0F); eb(0xBE); break;
    case MEM_U16: eb(0x0F); eb(0xB7); break;
    case MEM_I16: eb(0x0F); eb(0xBF); break;
    case MEM_I32: case MEM_U32: eb(0x8B); break;
    default: cf_die(0, "IA-32: unsupported memory kind %u for a scalar load", kind);
    }
    modrm_mem((uint8_t)dst, (int)base, index, scale, disp);
}

/* Store `value_w` to [base + index*scale + disp].  Base and index are
 * materialised first so the value load cannot clobber them. */
static void emit_store_mem(uint8_t kind, uint16_t value_w, uint16_t base_w,
                           uint16_t index_w, uint8_t scale, int32_t disp) {
    const Node *vn = &g_cf.nodes[value_w];
    uint32_t vhome = is_gpr(vn->reg) ? vn->reg : 8;
    uint32_t base = load_int_op(base_w, pick_scratch(vhome, 8, 8));
    int index = -1;
    if (index_w != WIRE_NONE)
        index = (int)load_int_op(index_w, pick_scratch(vhome, base, 8));
    uint32_t value = load_int_op(value_w, pick_scratch(base, index >= 0 ? (uint32_t)index : 8, 8));

    switch (kind) {
    case MEM_U8: case MEM_I8:
        byte_store((int)base, index, scale, disp, (uint8_t)value);
        break;
    case MEM_U16: case MEM_I16:
        eb(0x66); eb(0x89); modrm_mem((uint8_t)value, (int)base, index, scale, disp);
        break;
    case MEM_I32: case MEM_U32:
        eb(0x89); modrm_mem((uint8_t)value, (int)base, index, scale, disp);
        break;
    default:
        cf_die(0, "IA-32: unsupported memory kind %u for a scalar store", kind);
    }
}

/* Opcodes whose FLAG_FLOAT form this backend lowers. */
static bool x86_handles_fp(uint8_t op) {
    switch (op) {
    case OP_CONST: case OP_FFLOP_RD: case OP_FFLOP_WR: case OP_RET:
    case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV:
    case OP_FNEG: case OP_FABS: case OP_FSQRT: case OP_FCMP:
    case OP_ITOF: case OP_UTOF: case OP_FTOI: case OP_FTOU:
    case OP_F32_TO_F64: case OP_F64_TO_F32:
    case OP_MUX: case OP_DSP_FMADD: case OP_DSP_FMSUB:
    case OP_MEM_LD: case OP_MEM_ST:
    case OP_CORE_CALL: case OP_CALL_IND: case OP_EXTERN_CALL:
        return true;
    default:
        return false;
    }
}

/* --- Per-core emission ------------------------------------------------------ */
static void emit_core_code(IPCore *core) {
    emit_prologue(core);
    core->body_offset = s_off;

    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        s_cur_node = i;
        if (n->flags & FLAG_DEAD) continue;
        uint8_t op = n->op;
        if ((n->flags & FLAG_FLOAT) && op != OP_ARG && !x86_handles_fp(op))
            cf_die(0, "IA-32: floating point op %s is not implemented yet (core=%s node=%u)",
                   cf_op_name(op), core->name, i);

        switch (op) {
        case OP_NOP: break;

        case OP_CONST: {
            if (n->flags & FLAG_FLOAT) {
                int32_t d = fp_disp(n);
                uint64_t bits = (uint64_t)g_cf.consts[n->imm];
                if (node_f32(n)) {
                    eb(0xC7); modrm_mem(0, X_EBP, -1, 0, d); e32((uint32_t)bits);
                } else {
                    eb(0xC7); modrm_mem(0, X_EBP, -1, 0, d);     e32((uint32_t)bits);
                    eb(0xC7); modrm_mem(0, X_EBP, -1, 0, d + 4); e32((uint32_t)(bits >> 32));
                }
                break;
            }
            uint32_t rd = dst_int_reg(n, X_EAX);
            mov_ri((uint8_t)rd, (uint32_t)g_cf.consts[n->imm]);
            store_int_dst(n, rd);
            break;
        }
        case OP_COPY: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, pick_scratch(rd, 8, 8));
            if (rd != rs) mov_rr((uint8_t)rd, (uint8_t)rs);
            store_int_dst(n, rd);
            break;
        }

        case OP_ADD: case OP_SUB: case OP_AND: case OP_OR: case OP_XOR: case OP_MUL: {
            uint32_t rd = dst_int_reg(n, pick_scratch(8, 8, 8));
            uint32_t a = load_int_op(n->in0, pick_scratch(rd, 8, 8));
            uint32_t b = load_int_op(n->in1, pick_scratch(rd, a, 8));
            unsigned idx = op == OP_ADD ? 0u : op == OP_OR ? 1u : op == OP_AND ? 4u :
                           op == OP_SUB ? 5u : op == OP_XOR ? 6u : 0u;
            if (op == OP_MUL) {
                if (rd == b && rd != a) { uint32_t t = a; a = b; b = t; }
                if (rd != a) mov_rr((uint8_t)rd, (uint8_t)a);
                imul_rr((uint8_t)rd, (uint8_t)b);
            } else if (op == OP_SUB && rd == b && rd != a) {
                /* rd = a - rd: negate rd then add a. */
                eb(0xF7); modrm_rr(3, (uint8_t)rd); /* neg rd */
                alu_rr(0, (uint8_t)rd, (uint8_t)a);
            } else if (rd == b && rd != a) {
                /* Commutative: rd already holds one operand. */
                alu_rr(idx, (uint8_t)rd, (uint8_t)a);
            } else {
                if (rd != a) mov_rr((uint8_t)rd, (uint8_t)a);
                alu_rr(idx, (uint8_t)rd, (uint8_t)b);
            }
            store_int_dst(n, rd);
            break;
        }

        case OP_SDIV: case OP_SMOD: case OP_UDIV: case OP_UMOD: {
            /* Fixed registers: dividend in edx:eax, divisor in ecx.
             * ecx/edx are never live homes, and the divisor is staged before
             * eax is touched, so the only value that needs saving is eax. */
            push_r(X_EAX);
            uint32_t b = load_int_op(n->in1, X_ECX);
            if (b != X_ECX) mov_rr(X_ECX, (uint8_t)b);
            uint32_t a = load_int_op(n->in0, X_EAX);
            if (a != X_EAX) mov_rr(X_EAX, (uint8_t)a);
            if (op == OP_SDIV || op == OP_SMOD) { eb(0x99); eb(0xF7); modrm_rr(7, X_ECX); }
            else { eb(0x31); modrm_rr(X_EDX, X_EDX); eb(0xF7); modrm_rr(6, X_ECX); }
            uint32_t res = (op == OP_SDIV || op == OP_UDIV) ? X_EAX : X_EDX;
            mov_rr(X_ECX, (uint8_t)res);
            pop_r(X_EAX);
            store_int_dst(n, X_ECX);
            break;
        }

        case OP_SHL: case OP_ASR: case OP_LSR: {
            push_r(X_EAX);
            uint32_t amt = load_int_op(n->in1, X_ECX);
            if (amt != X_ECX) mov_rr(X_ECX, (uint8_t)amt);
            uint32_t v = load_int_op(n->in0, X_EAX);
            if (v != X_EAX) mov_rr(X_EAX, (uint8_t)v);
            eb(0xD3); modrm_rr(op == OP_SHL ? 4u : op == OP_LSR ? 5u : 7u, X_EAX);
            mov_rr(X_ECX, X_EAX);
            pop_r(X_EAX);
            store_int_dst(n, X_ECX);
            break;
        }
        case OP_SHL_IMM: case OP_ASR_IMM: case OP_LSR_IMM: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, pick_scratch(rd, 8, 8));
            unsigned cnt = n->aux & 31u;
            /* Shift destroys its operand.  When the input is a live home in a
             * different register, shifting it in place would corrupt that
             * variable's home (a loop whose counter is shifted for indexing
             * then re-read from its register: `bitmap[f>>5]` followed by
             * `f++` spun forever).  Copy first, then shift the destination. */
            if (rd != rs) { mov_rr((uint8_t)rd, (uint8_t)rs); rs = rd; }
            if (cnt) { eb(0xC1); modrm_rr(op == OP_SHL_IMM ? 4u : op == OP_LSR_IMM ? 5u : 7u, (uint8_t)rs);
                       eb((uint8_t)cnt); }
            store_int_dst(n, rd);
            break;
        }

        case OP_ADD_IMM: case OP_SUB_IMM: case OP_AND_IMM: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, pick_scratch(rd, 8, 8));
            unsigned idx = op == OP_ADD_IMM ? 0u : op == OP_SUB_IMM ? 5u : 4u;
            if (rd != rs) mov_rr((uint8_t)rd, (uint8_t)rs);
            /* AND_IMM keeps its mask in the constant pool; the arithmetic
             * immediate ops carry the value in `imm` directly. */
            int32_t imm = op == OP_AND_IMM ? (int32_t)g_cf.consts[n->imm] : n->imm;
            alu_ri(idx, (uint8_t)rd, imm);
            store_int_dst(n, rd);
            break;
        }

        case OP_NEG: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, pick_scratch(rd, 8, 8));
            if (rd != rs) mov_rr((uint8_t)rd, (uint8_t)rs);
            eb(0xF7); modrm_rr(3, (uint8_t)rd);
            store_int_dst(n, rd);
            break;
        }
        case OP_BITNOT: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, pick_scratch(rd, 8, 8));
            if (rd != rs) mov_rr((uint8_t)rd, (uint8_t)rs);
            eb(0xF7); modrm_rr(2, (uint8_t)rd);
            store_int_dst(n, rd);
            break;
        }
        case OP_ABS: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, pick_scratch(rd, 8, 8));
            if (rd != rs) mov_rr((uint8_t)rd, (uint8_t)rs);
            uint32_t t = pick_scratch(rd, 8, 8);
            mov_rr((uint8_t)t, (uint8_t)rd);
            eb(0xC1); modrm_rr(7, (uint8_t)t); eb(31);   /* sar t, 31 */
            eb(0x31); modrm_rr((uint8_t)t, (uint8_t)rd); /* xor rd, t */
            alu_rr(5, (uint8_t)rd, (uint8_t)t);           /* sub rd, t */
            store_int_dst(n, rd);
            break;
        }
        case OP_CLZ: {
            /* bsr gives the index of the highest set bit; the IR contract is
             * the 64-bit leading-zero count (64 if 0), so on a 32-bit word
             * the answer is 63 - bsr, or 64 when the value is zero. */
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, pick_scratch(rd, 8, 8));
            uint32_t t = pick_scratch(rd, rs, 8);
            eb(0x0F); eb(0xBD); modrm_rr((uint8_t)t, (uint8_t)rs); /* bsr t, rs */
            uint32_t at = short_jcc(0x5);                          /* jnz found */
            mov_ri((uint8_t)t, 0xFFFFFFFFu);                       /* 63 - (-1) = 64 */
            patch_short(at);
            mov_ri((uint8_t)rd, 63);
            alu_rr(5, (uint8_t)rd, (uint8_t)t);                    /* sub rd, t */
            store_int_dst(n, rd);
            break;
        }
        case OP_CTZ: {
            /* bsf gives the index of the lowest set bit; the IR contract is
             * the 64-bit trailing-zero count (64 if 0). */
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, pick_scratch(rd, 8, 8));
            uint32_t t = pick_scratch(rd, rs, 8);
            eb(0x0F); eb(0xBC); modrm_rr((uint8_t)t, (uint8_t)rs); /* bsf t, rs */
            uint32_t at = short_jcc(0x5);                          /* jnz found */
            mov_ri((uint8_t)t, 64);
            patch_short(at);
            if (rd != t) mov_rr((uint8_t)rd, (uint8_t)t);
            store_int_dst(n, rd);
            break;
        }
        case OP_POPCNT: {
            /* Baseline IA-32 has no popcnt instruction: SWAR, needing only
             * the destination register plus one emitter scratch. */
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t x = load_int_op(n->in0, pick_scratch(rd, 8, 8));
            if (rd != x) mov_rr((uint8_t)rd, (uint8_t)x);
            uint32_t t = pick_scratch(rd, 8, 8);
            /* x -= (x >> 1) & 0x55555555 */
            mov_rr((uint8_t)t, (uint8_t)rd);
            eb(0xC1); modrm_rr(5, (uint8_t)t); eb(1);          /* shr t, 1 */
            alu_ri(4, (uint8_t)t, (int32_t)0x55555555u);       /* and t, 0x55555555 */
            alu_rr(5, (uint8_t)rd, (uint8_t)t);                /* sub rd, t */
            /* x = (x & 0x33333333) + ((x >> 2) & 0x33333333) */
            mov_rr((uint8_t)t, (uint8_t)rd);
            eb(0xC1); modrm_rr(5, (uint8_t)t); eb(2);          /* shr t, 2 */
            alu_ri(4, (uint8_t)t, (int32_t)0x33333333u);
            alu_ri(4, (uint8_t)rd, (int32_t)0x33333333u);
            alu_rr(0, (uint8_t)rd, (uint8_t)t);                /* add rd, t */
            /* x = (x + (x >> 4)) & 0x0F0F0F0F */
            mov_rr((uint8_t)t, (uint8_t)rd);
            eb(0xC1); modrm_rr(5, (uint8_t)t); eb(4);
            alu_rr(0, (uint8_t)rd, (uint8_t)t);
            alu_ri(4, (uint8_t)rd, (int32_t)0x0F0F0F0Fu);
            /* x += x >> 8 */
            mov_rr((uint8_t)t, (uint8_t)rd);
            eb(0xC1); modrm_rr(5, (uint8_t)t); eb(8);
            alu_rr(0, (uint8_t)rd, (uint8_t)t);
            /* x += x >> 16 */
            mov_rr((uint8_t)t, (uint8_t)rd);
            eb(0xC1); modrm_rr(5, (uint8_t)t); eb(16);
            alu_rr(0, (uint8_t)rd, (uint8_t)t);
            alu_ri(4, (uint8_t)rd, 63);                        /* x &= 63 */
            store_int_dst(n, rd);
            break;
        }
        case OP_SXTB: case OP_SXTH: case OP_UXTB: case OP_UXTH: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, pick_scratch(rd, 8, 8));
            bool sgn = op == OP_SXTB || op == OP_SXTH;
            bool byte = op == OP_SXTB || op == OP_UXTB;
            /* In 32-bit encodings the byte forms of registers 4..7 are
             * AH/CH/DH/BH, not the low bytes of ESP/EBP/ESI/EDI, and those
             * low bytes are only nameable with a REX prefix.  A char living
             * in esi/edi (two of the three allocatable homes) must therefore
             * be copied to a legacy byte register before the extension. */
            if (byte && rs > X_EBX) {
                uint32_t t = pick_scratch(rd, 8, 8);
                mov_rr((uint8_t)t, (uint8_t)rs);
                rs = t;
            }
            eb(0x0F); eb((uint8_t)(byte ? (sgn ? 0xBE : 0xB6) : (sgn ? 0xBF : 0xB7)));
            modrm_rr((uint8_t)rd, (uint8_t)rs);
            store_int_dst(n, rd);
            break;
        }
        case OP_SXTW: case OP_UXTW: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, pick_scratch(rd, 8, 8));
            if (rd != rs) mov_rr((uint8_t)rd, (uint8_t)rs);
            store_int_dst(n, rd);
            break;
        }
        case OP_LNOT: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t rs = load_int_op(n->in0, pick_scratch(rd, 8, 8));
            uint32_t t = pick_scratch(rd, rs, 8);
            /* Zeroing must not touch the flags that `test` sets below: `xor`
             * would clear ZF and CF and make sete/setne meaningless. */
            mov_ri((uint8_t)t, 0);
            test_rr((uint8_t)rs, (uint8_t)rs);
            setcc_r8(0x4, (uint8_t)t);                  /* sete t */
            if (rd != t) mov_rr((uint8_t)rd, (uint8_t)t);
            store_int_dst(n, rd);
            break;
        }

        case OP_CMP: case OP_CMP_IMM: {
            uint32_t a = load_int_op(n->in0, pick_scratch(8, 8, 8));
            if (op == OP_CMP_IMM) {
                alu_ri(7, (uint8_t)a, n->imm);
            } else {
                uint32_t b = load_int_op(n->in1, pick_scratch(a, 8, 8));
                alu_rr(7, (uint8_t)a, (uint8_t)b);
            }
            uint32_t rd = dst_int_reg(n, pick_scratch(a, 8, 8));
            if (rd < 4) {
                /* MOV (not XOR) so the comparison flags survive to setcc. */
                mov_ri((uint8_t)rd, 0);
                setcc_r8(x86_cc(n->aux), (uint8_t)rd);
            } else {
                push_r(X_EAX);
                mov_ri(X_EAX, 0);
                setcc_r8(x86_cc(n->aux), X_EAX);
                eb(0x0F); eb(0xB6); modrm_rr((uint8_t)rd, X_EAX); /* movzx rd, al */
                pop_r(X_EAX);
            }
            store_int_dst(n, rd);
            break;
        }


        case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: {
            bool f32 = node_f32(n);
            uint8_t sub = op == OP_FADD ? 0 : op == OP_FMUL ? 1 : op == OP_FSUB ? 4 : 6;
            fp_load(fp_disp(&g_cf.nodes[n->in0]), f32);
            fp_arith(sub, fp_disp(&g_cf.nodes[n->in1]), f32);
            int32_t dd = dst_fp_disp(n);
            if (dd != INT32_MIN) fp_store(dd, f32);
            break;
        }
        case OP_DSP_FMADD: case OP_DSP_FMSUB: {
            bool f32 = node_f32(n);
            fp_load(fp_disp(&g_cf.nodes[n->in0]), f32);
            fp_arith(1, fp_disp(&g_cf.nodes[n->in1]), f32);        /* fmul */
            if (op == OP_DSP_FMADD) {
                fp_arith(0, fp_disp(&g_cf.nodes[n->in2]), f32);    /* fadd */
            } else {
                fp_load(fp_disp(&g_cf.nodes[n->in2]), f32);        /* st0 = c, st1 = a*b */
                eb(0xDE); eb(0xE1);                                /* fsubrp st(1), st */
            }
            int32_t dd = dst_fp_disp(n);
            if (dd != INT32_MIN) fp_store(dd, f32);
            break;
        }
        case OP_MUX: {
            if (n->flags & FLAG_FLOAT) {
            bool f32 = node_f32(n);
            uint32_t cond = load_int_op(n->in2, pick_scratch(8, 8, 8));
            uint32_t cslot = pick_scratch(cond, 8, 8);
            (void)cslot;
            int32_t dst = dst_fp_disp(n);
            int32_t srct = fp_disp(&g_cf.nodes[n->in0]);
            int32_t srcf = fp_disp(&g_cf.nodes[n->in1]);
            test_rr((uint8_t)cond, (uint8_t)cond);
            uint32_t at = short_jcc(0x4); /* jz take-false */
            if (dst != INT32_MIN) {
                mov_rm(X_EAX, X_EBP, -1, 0, srct);
                mov_mr(X_EBP, -1, 0, dst, X_EAX);
                if (!f32) {
                    mov_rm(X_EAX, X_EBP, -1, 0, srct + 4);
                    mov_mr(X_EBP, -1, 0, dst + 4, X_EAX);
                }
            }
            uint32_t done = short_jmp();
            patch_short(at);
            if (dst != INT32_MIN) {
                mov_rm(X_EAX, X_EBP, -1, 0, srcf);
                mov_mr(X_EBP, -1, 0, dst, X_EAX);
                if (!f32) {
                    mov_rm(X_EAX, X_EBP, -1, 0, srcf + 4);
                    mov_mr(X_EBP, -1, 0, dst + 4, X_EAX);
                }
            }
            patch_short(done);
            break;
            }
            /* (in2 ? in0 : in1) */
            uint32_t t = load_int_op(n->in0, X_EAX);   /* true  */
            uint32_t u = load_int_op(n->in1, pick_scratch(t, 8, 8)); /* false */
            uint32_t c = load_int_op(n->in2, pick_scratch(t, u, 8));
            /* A conditional chain shares one condition wire across several
             * selects, and that wire may live in a home register: computing
             * the select in place would destroy it for the next select.
             * Only reuse the condition's register when it is emitter scratch. */
            uint32_t r = x86_reg_is_home(c) ? pick_scratch(t, u, c) : c;
            test_rr((uint8_t)c, (uint8_t)c);
            mov_rr((uint8_t)r, (uint8_t)u);
            if (cf_x86_686()) {
                eb(0x0F); eb(0x45); modrm_rr((uint8_t)r, (uint8_t)t); /* cmovnz */
            } else {
                uint32_t at = short_jcc(0x4); /* jz done */
                mov_rr((uint8_t)r, (uint8_t)t);
                patch_short(at);
            }
            store_int_dst(n, r);
            break;
        }
        case OP_FNEG: case OP_FABS: case OP_FSQRT: {
            bool f32 = node_f32(n);
            fp_load(fp_disp(&g_cf.nodes[n->in0]), f32);
            eb(0xD9);
            eb(op == OP_FNEG ? 0xE0 : op == OP_FABS ? 0xE1 : 0xFA);
            int32_t dd = dst_fp_disp(n);
            if (dd != INT32_MIN) fp_store(dd, f32);
            break;
        }
        case OP_BR_FCMP: {
            /* Compare, materialise the boolean, then branch on it. */
            bool f32 = node_f32(n);
            push_r(X_EAX);
            fp_load(fp_disp(&g_cf.nodes[n->in0]), f32);
            x87_mem(f32 ? 0xD8 : 0xDC, 3, fp_disp(&g_cf.nodes[n->in1]));
            eb(0xDF); eb(0xE0); eb(0x9E);
            switch (n->aux) {
            case CC_EQ:
                eb(0x0F); eb(0x94); modrm_rr(0, X_EAX);
                eb(0x0F); eb(0x9B); modrm_rr(0, X_EDX);
                eb(0x20); modrm_rr(X_EDX, X_EAX);
                break;
            case CC_NE:
                eb(0x0F); eb(0x95); modrm_rr(0, X_EAX);
                eb(0x0F); eb(0x9A); modrm_rr(0, X_EDX);
                eb(0x08); modrm_rr(X_EDX, X_EAX);
                break;
            case CC_LT:
                eb(0x0F); eb(0x92); modrm_rr(0, X_EAX);
                eb(0x0F); eb(0x9B); modrm_rr(0, X_EDX);
                eb(0x20); modrm_rr(X_EDX, X_EAX);
                break;
            case CC_LE:
                eb(0x0F); eb(0x96); modrm_rr(0, X_EAX);
                eb(0x0F); eb(0x9B); modrm_rr(0, X_EDX);
                eb(0x20); modrm_rr(X_EDX, X_EAX);
                break;
            case CC_GT: eb(0x0F); eb(0x97); modrm_rr(0, X_EAX); break;
            case CC_GE: eb(0x0F); eb(0x93); modrm_rr(0, X_EAX); break;
            default: cf_die(0, "IA-32: bad FP condition %u", n->aux);
            }
            eb(0x0F); eb(0xB6); modrm_rr(X_ECX, X_EAX);  /* movzx ecx, al */
            pop_r(X_EAX);
            test_rr(X_ECX, X_ECX);
            jcc_rel32(0x5, (uint32_t)n->imm);            /* jnz target */
            break;
        }
        case OP_FCMP: {
            bool f32 = node_f32(n);
            uint32_t rd = dst_int_reg(n, X_EAX);
            push_r(X_EAX);
            fp_load(fp_disp(&g_cf.nodes[n->in0]), f32);
            x87_mem(f32 ? 0xD8 : 0xDC, 3, fp_disp(&g_cf.nodes[n->in1])); /* fcomp */
            eb(0xDF); eb(0xE0); /* fnstsw ax */
            eb(0x9E);           /* sahf */
            switch (n->aux) {
            case CC_EQ:
                eb(0x0F); eb(0x94); modrm_rr(0, X_ECX); /* sete cl */
                eb(0x0F); eb(0x9B); modrm_rr(0, X_EDX); /* setnp dl */
                eb(0x20); modrm_rr(X_EDX, X_ECX);       /* and cl, dl */
                break;
            case CC_NE:
                eb(0x0F); eb(0x95); modrm_rr(0, X_ECX); /* setne cl */
                eb(0x0F); eb(0x9A); modrm_rr(0, X_EDX); /* setp dl */
                eb(0x08); modrm_rr(X_EDX, X_ECX);       /* or cl, dl */
                break;
            case CC_LT:
                eb(0x0F); eb(0x92); modrm_rr(0, X_ECX); /* setb cl */
                eb(0x0F); eb(0x9B); modrm_rr(0, X_EDX); /* setnp dl */
                eb(0x20); modrm_rr(X_EDX, X_ECX);
                break;
            case CC_LE:
                eb(0x0F); eb(0x96); modrm_rr(0, X_ECX); /* setbe cl */
                eb(0x0F); eb(0x9B); modrm_rr(0, X_EDX); /* setnp dl */
                eb(0x20); modrm_rr(X_EDX, X_ECX);
                break;
            case CC_GT:
                eb(0x0F); eb(0x97); modrm_rr(0, X_ECX); /* seta cl */
                break;
            case CC_GE:
                eb(0x0F); eb(0x93); modrm_rr(0, X_ECX); /* setae cl */
                break;
            default: cf_die(0, "IA-32: bad FP condition %u", n->aux);
            }
            eb(0x0F); eb(0xB6); modrm_rr((uint8_t)rd, X_ECX); /* movzx rd, cl */
            pop_r(X_EAX);
            store_int_dst(n, rd);
            break;
        }
        case OP_F32_TO_F64: case OP_F64_TO_F32: {
            int32_t src = fp_disp(&g_cf.nodes[n->in0]);
            int32_t dst = dst_fp_disp(n);
            bool to_f32 = op == OP_F64_TO_F32;
            if (dst == INT32_MIN) { x87_mem(to_f32 ? 0xDD : 0xD9, 0, src); eb(0xDD); eb(0xD8); break; }
            x87_mem(to_f32 ? 0xDD : 0xD9, 0, src); /* fld */
            x87_mem(to_f32 ? 0xD9 : 0xDD, 3, dst); /* fstp */
            break;
        }
        case OP_ITOF: case OP_UTOF: {
            bool f32 = node_f32(n);
            uint32_t r = load_int_op(n->in0, X_EAX);
            if (op == OP_ITOF) {
                push_r((uint8_t)r);
                eb(0xDB); modrm_mem(0, X_ESP, -1, 0, 0); /* fild dword [esp] */
                eb(0x83); eb(0xC4); eb(4);
            } else {
                eb(0x6A); eb(0);                          /* push 0 (high word) */
                push_r((uint8_t)r);
                eb(0xDF); modrm_mem(5, X_ESP, -1, 0, 0);  /* fild qword [esp] */
                eb(0x83); eb(0xC4); eb(8);
            }
            int32_t dd = dst_fp_disp(n);
            if (dd != INT32_MIN) fp_store(dd, f32);
            else { eb(0xDD); eb(0xD8); }                  /* fstp st(0) */
            break;
        }
        case OP_FTOI: case OP_FTOU: {
            /* C casts truncate; x87 rounds by default, so switch the control
             * word to round-toward-zero around the store. */
            bool f32 = node_f32(n);
            int32_t src = fp_disp(&g_cf.nodes[n->in0]);
            push_r(X_EAX);
            eb(0x83); eb(0xEC); eb(12);                       /* sub esp, 12 */
            eb(0xD9); modrm_mem(7, X_ESP, -1, 0, 4);          /* fnstcw [esp+4] */
            eb(0x66); eb(0x8B); modrm_mem(0, X_ESP, -1, 0, 4);/* mov ax, [esp+4] */
            eb(0x66); eb(0x0D); e16(0x0C00);                  /* or ax, 0x0C00 */
            eb(0x66); eb(0x89); modrm_mem(0, X_ESP, -1, 0, 0);/* mov [esp], ax */
            eb(0xD9); modrm_mem(5, X_ESP, -1, 0, 0);          /* fldcw [esp] */
            x87_mem(f32 ? 0xD9 : 0xDD, 0, src);               /* fld */
            if (op == OP_FTOI) { eb(0xDB); modrm_mem(3, X_ESP, -1, 0, 8); } /* fistp dword */
            else               { eb(0xDF); modrm_mem(7, X_ESP, -1, 0, 8); } /* fistp qword */
            eb(0xD9); modrm_mem(5, X_ESP, -1, 0, 4);          /* fldcw [esp+4] */
            eb(0x8B); modrm_mem(X_ECX, X_ESP, -1, 0, 8);      /* mov ecx, [esp+8] */
            eb(0x83); eb(0xC4); eb(12);                       /* add esp, 12 */
            pop_r(X_EAX);
            store_int_dst(n, X_ECX);
            break;
        }

        case OP_FFLOP_RD: {
            int slot = n->imm;
            if (n->flags & FLAG_FLOAT) {
                int32_t src = extra_disp(core->slots[slot].spill_idx);
                int32_t dst = dst_fp_disp(n);
                if (dst != INT32_MIN) {
                    mov_rm(X_EAX, X_EBP, -1, 0, src);
                    mov_mr(X_EBP, -1, 0, dst, X_EAX);
                    mov_rm(X_EAX, X_EBP, -1, 0, src + 4);
                    mov_mr(X_EBP, -1, 0, dst + 4, X_EAX);
                }
                break;
            }
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint8_t phys = core->slots[slot].phys;
            if (!(n->flags & FLAG_PINNED)) {
                if (is_gpr(phys)) {
                    if (rd != phys) mov_rr((uint8_t)rd, phys);
                } else if (phys == REG_SPILLED) {
                    mov_rm((uint8_t)rd, X_EBP, -1, 0, extra_disp(core->slots[slot].spill_idx));
                }
            }
            store_int_dst(n, rd);
            break;
        }
        case OP_FFLOP_WR: {
            int slot = n->imm;
            if (n->flags & FLAG_FLOAT) {
                int32_t src = fp_disp(&g_cf.nodes[n->in0]);
                int32_t dst = extra_disp(core->slots[slot].spill_idx);
                mov_rm(X_EAX, X_EBP, -1, 0, src);
                mov_mr(X_EBP, -1, 0, dst, X_EAX);
                mov_rm(X_EAX, X_EBP, -1, 0, src + 4);
                mov_mr(X_EBP, -1, 0, dst + 4, X_EAX);
                break;
            }
            uint32_t rs = load_int_op(n->in0, X_EAX);
            uint8_t phys = core->slots[slot].phys;
            if (is_gpr(phys)) {
                if (rs != phys) mov_rr(phys, (uint8_t)rs);
            } else if (phys == REG_SPILLED) {
                mov_mr(X_EBP, -1, 0, extra_disp(core->slots[slot].spill_idx), (uint8_t)rs);
            }
            break;
        }

        case OP_STACK_ADDR: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            eb(0x8D); modrm_mem((uint8_t)rd, X_EBP, -1, 0, local_disp((uint32_t)n->imm));
            store_int_dst(n, rd);
            break;
        }
        case OP_GLOB_ADDR: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            mov_fix32((uint8_t)rd, XF_ABS_DATA, (uint32_t)n->imm);
            store_int_dst(n, rd);
            break;
        }
        case OP_STR_ADDR: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            mov_fix32((uint8_t)rd, XF_ABS_STRING, (uint32_t)n->imm);
            store_int_dst(n, rd);
            break;
        }
        case OP_CORE_ADDR: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            if (n->aux == 1) {
                if (!x86_object_mode())
                    cf_die(0, "IA-32: external function addresses are not available in bare-metal images");
                mov_fix32((uint8_t)rd, XF_ABS_EXTERN, (uint32_t)n->imm);
            } else {
                mov_fix32((uint8_t)rd, XF_ABS_CORE, (uint32_t)n->imm);
            }
            store_int_dst(n, rd);
            break;
        }

        case OP_MEM_LD: {
            uint8_t kind = MEM_AUX_KIND(n->aux);
            if (kind == MEM_F32 || kind == MEM_F64) {
                bool f32 = kind == MEM_F32;
                uint32_t base = load_int_op(n->in0, pick_scratch(8, 8, 8));
                int idx = -1;
                if (n->in1 != WIRE_NONE)
                    idx = (int)load_int_op(n->in1, pick_scratch(base, 8, 8));
                eb(f32 ? 0xD9 : 0xDD);
                modrm_mem(0, (int)base, idx, MEM_AUX_SCALE(n->aux), n->imm); /* fld */
                int32_t dd = dst_fp_disp(n);
                if (dd != INT32_MIN) fp_store(dd, f32);
                else { eb(0xDD); eb(0xD8); }
                break;
            }
            uint32_t rd = dst_int_reg(n, pick_scratch(8, 8, 8));
            emit_load_mem(rd, MEM_AUX_KIND(n->aux), n->in0, n->in1,
                          MEM_AUX_SCALE(n->aux), n->imm);
            store_int_dst(n, rd);
            break;
        }
        case OP_MEM_ST: {
            uint8_t kind = MEM_AUX_KIND(n->aux);
            if (kind == MEM_F32 || kind == MEM_F64) {
                bool f32 = kind == MEM_F32;
                uint32_t base = load_int_op(n->in0, pick_scratch(8, 8, 8));
                int idx = -1;
                if (n->in1 != WIRE_NONE)
                    idx = (int)load_int_op(n->in1, pick_scratch(base, 8, 8));
                fp_load(fp_disp(&g_cf.nodes[n->in2]), f32);
                /* fstp [base + idx*scale + disp].  fp_store only encodes an
                 * ebp base, so the store is emitted by hand - and it must be
                 * the only thing emitted: a placeholder that is rewound by
                 * the wrong length leaves a stray opcode byte in the stream. */
                eb(f32 ? 0xD9 : 0xDD);
                modrm_mem(3, (int)base, idx, MEM_AUX_SCALE(n->aux), n->imm);
                break;
            }
            emit_store_mem(kind, n->in2, n->in0, n->in1,
                           MEM_AUX_SCALE(n->aux), n->imm);
            break;
        }

        case OP_LABEL:
            s_lbl[n->imm] = s_off;
            s_lbl_seen[n->imm] = 1;
            break;
        case OP_JMP:
            jmp_rel32((uint32_t)n->imm);
            break;
        case OP_BRZ: case OP_BRNZ: {
            uint32_t rs = load_int_op(n->in0, pick_scratch(8, 8, 8));
            test_rr((uint8_t)rs, (uint8_t)rs);
            jcc_rel32(op == OP_BRZ ? 0x4 : 0x5, (uint32_t)n->imm);
            break;
        }
        case OP_BR_CMP: {
            uint32_t a = load_int_op(n->in0, pick_scratch(8, 8, 8));
            uint32_t b = load_int_op(n->in1, pick_scratch(a, 8, 8));
            alu_rr(7, (uint8_t)a, (uint8_t)b);
            jcc_rel32(x86_cc(n->aux), (uint32_t)n->imm);
            break;
        }
        case OP_BR_CMP_IMM: {
            uint32_t a = load_int_op(n->in0, pick_scratch(8, 8, 8));
            alu_ri(7, (uint8_t)a, (int32_t)n->next);
            jcc_rel32(x86_cc(n->aux), (uint32_t)n->imm);
            break;
        }

        case OP_ARG:
            if (s_argc >= MAX_CALL_ARGS) cf_die(0, "IA-32: too many call arguments");
            s_args[s_argc++] = (X86Arg){
                .wire = n->in0,
                .idx  = n->aux,
                .wide = n->imm == 8,   /* 64-bit integer: two words on the stack */
                .bytes = n->imm < 0 ? (uint32_t)(-n->imm) : 0,  /* struct by value */
            };
            break;

        case OP_CORE_CALL: case OP_CORE_TAIL: case OP_CALL_IND: case OP_EXTERN_CALL: {
            if (op == OP_EXTERN_CALL && !x86_object_mode())
                cf_die(0, "IA-32: extern call '%s' is not available in bare-metal mode",
                       g_cf.externs[n->imm].name);
            /* cdecl: push the padding first (higher addresses), then the
             * arguments in reverse order so arg0 ends up at [esp]. */
            /* Resolve each argument's stack width first: cdecl alignment
             * depends on the total, including 8-byte floats and longs. */
            uint32_t words = 0;
            for (int k = 0; k < s_argc; k++) {
                const Node *av = &g_cf.nodes[s_args[k].wire];
                if (!s_args[k].bytes && (av->flags & FLAG_FLOAT)) {
                    s_args[k].fp = true;
                    s_args[k].f32 = (av->flags & FLAG_F32) != 0;
                    s_args[k].wide = !s_args[k].f32;
                }
                words += s_args[k].bytes ? (s_args[k].bytes + 3u) / 4u
                       : (s_args[k].wide ? 2u : 1u);
            }
            uint32_t pad = (4u - (words & 3u)) & 3u;
            for (uint32_t k = 0; k < pad; k++) eb(0x6A), eb(0); /* push 0 */
            for (int k = s_argc - 1; k >= 0; k--) {
                if (s_args[k].bytes) {
                    /* Struct by value: push its bytes (highest word first) so
                     * byte 0 lands at [esp], exactly as the cdecl ABI wants. */
                    uint32_t r = load_int_op(s_args[k].wire, pick_scratch(8, 8, 8));
                    uint32_t nw = (s_args[k].bytes + 3u) / 4u;
                    uint32_t tmp = (r == X_EAX) ? X_ECX : X_EAX;
                    for (int w = (int)nw - 1; w >= 0; w--) {
                        mov_rm((uint8_t)tmp, (int)r, -1, 0, (int32_t)((uint32_t)w * 4u));
                        push_r((uint8_t)tmp);
                    }
                    continue;
                }
                if (s_args[k].fp) {
                    /* Doubles/floats travel on the stack from their spill home. */
                    int32_t d = fp_disp(&g_cf.nodes[s_args[k].wire]);
                    if (s_args[k].f32) {
                        eb(0xFF); modrm_mem(6, X_EBP, -1, 0, d);   /* push [ebp+d] */
                    } else {
                        eb(0xFF); modrm_mem(6, X_EBP, -1, 0, d + 4); /* push [ebp+d+4] */
                        eb(0xFF); modrm_mem(6, X_EBP, -1, 0, d);     /* push [ebp+d]   */
                    }
                    continue;
                }
                uint32_t r = load_int_op(s_args[k].wire, pick_scratch(8, 8, 8));
                if (s_args[k].wide) {
                    eb(0xFF); modrm_mem(6, (int)r, -1, 0, 4);
                    eb(0xFF); modrm_mem(6, (int)r, -1, 0, 0);
                } else {
                    push_r((uint8_t)r);
                }
            }
            /* Count the words actually pushed: a 64-bit integer argument
             * occupies two, so `(s_argc + pad)` under-cleans the stack. */
            uint32_t cleanup = (words + pad) * 4u;
            s_argc = 0;
            if (op == OP_CALL_IND) {
                uint32_t fn = load_int_op(n->in0, pick_scratch(8, 8, 8));
                eb(0xFF); modrm_rr(2, (uint8_t)fn);
            } else {
                eb(0xE8);
                add_fixup(op == OP_EXTERN_CALL ? XF_EXTERN_REL32 : XF_CORE_REL32,
                          (uint32_t)n->imm);
            }
            if (cleanup) { eb(0x81); eb(0xC4); e32(cleanup); } /* add esp, cleanup */
            if (n->in2 != WIRE_NONE) {
                /* 64-bit integer result in edx:eax, stored into its slot. */
                uint32_t slot = load_int_op(n->in2, X_ECX);
                if (slot != X_ECX) mov_rr(X_ECX, (uint8_t)slot);
                eb(0x89); modrm_mem(X_EAX, X_ECX, -1, 0, 0);
                eb(0x89); modrm_mem(X_EDX, X_ECX, -1, 0, 4);
            } else if (n->flags & FLAG_FLOAT) {
                /* Floating-point results come back in st(0); park them in the
                 * wire's spill home (float/double only exist as spilled). */
                if (n->reg == REG_SPILLED) fp_store(spill_disp(n->next), (n->flags & FLAG_F32) != 0);
                else { eb(0xDD); eb(0xD8); } /* fstp st(0) */
            } else if (op != OP_CORE_TAIL && n->reg != REG_NONE) {
                /* Direct, indirect and external calls all return in eax. */
                store_int_dst(n, X_EAX);
            }
            if (op == OP_CORE_TAIL) { emit_epilogue(); }
            break;
        }

        case OP_RET:
            if (n->in0 != WIRE_NONE && n->imm == 8) {
                /* 64-bit integer result: low word in eax, high word in edx. */
                uint32_t base = load_int_op(n->in0, X_ECX);
                eb(0x8B); modrm_mem(X_EAX, (int)base, -1, 0, 0);
                eb(0x8B); modrm_mem(X_EDX, (int)base, -1, 0, 4);
                emit_epilogue();
                break;
            }
            if (n->in0 != WIRE_NONE) {
                if (n->flags & FLAG_FLOAT) {
                    fp_load(fp_disp(&g_cf.nodes[n->in0]), node_f32(n));
                } else {
                    uint32_t r = load_int_op(n->in0, X_EAX);
                    if (r != X_EAX) mov_rr(X_EAX, (uint8_t)r);
                }
            }
            emit_epilogue();
            break;

        case OP_MUX_CMP_IMM: {
            uint32_t t = load_int_op(n->in0, X_EAX);
            uint32_t u = load_int_op(n->in1, pick_scratch(t, 8, 8));
            uint32_t c = load_int_op(n->in2, pick_scratch(t, u, 8));
            alu_ri(7, (uint8_t)c, n->imm); /* cmp c, imm */
            /* See OP_MUX: never select into a home register that still holds
             * the condition, it is read again by the next select. */
            uint32_t r = x86_reg_is_home(c) ? pick_scratch(t, u, c) : c;
            mov_rr((uint8_t)r, (uint8_t)u);
            if (cf_x86_686()) {
                eb(0x0F); eb((uint8_t)(0x40u + x86_cc(n->aux))); modrm_rr((uint8_t)r, (uint8_t)t);
            } else {
                uint32_t at = short_jcc((uint8_t)(x86_cc(n->aux) ^ 1u));
                mov_rr((uint8_t)r, (uint8_t)t);
                patch_short(at);
            }
            store_int_dst(n, r);
            break;
        }
        case OP_MUX_TST1: {
            uint32_t t = load_int_op(n->in0, X_EAX);
            uint32_t u = load_int_op(n->in1, pick_scratch(t, 8, 8));
            uint32_t c = load_int_op(n->in2, pick_scratch(t, u, 8));
            eb(0xF7); modrm_rr(0, (uint8_t)c); e32(1); /* test c, 1 */
            /* See OP_MUX: never select into a home register that still holds
             * the condition. */
            uint32_t r = x86_reg_is_home(c) ? pick_scratch(t, u, c) : c;
            mov_rr((uint8_t)r, (uint8_t)u);
            if (n->aux) alu_ri(0, (uint8_t)r, (int32_t)n->aux);
            if (cf_x86_686()) {
                eb(0x0F); eb(0x44); modrm_rr((uint8_t)r, (uint8_t)t); /* cmovz */
            } else {
                uint32_t at = short_jcc(0x5); /* jnz done */
                mov_rr((uint8_t)r, (uint8_t)t);
                patch_short(at);
            }
            store_int_dst(n, r);
            break;
        }

        case OP_DSP_ADD_SHL: case OP_DSP_ADD_ASR: {
            uint32_t rd = dst_int_reg(n, X_EAX);
            uint32_t a = load_int_op(n->in0, pick_scratch(rd, 8, 8));
            uint32_t b = load_int_op(n->in1, pick_scratch(rd, a, 8));
            uint32_t t = X_EAX;
            if (rd == X_EAX || a == X_EAX || b == X_EAX) {
                t = X_ECX;
                if (rd == X_ECX || a == X_ECX || b == X_ECX) t = X_EDX;
                if (rd == X_EDX || a == X_EDX || b == X_EDX) t = b; /* b is a scratch */
            }
            if (t != b) mov_rr((uint8_t)t, (uint8_t)b);
            eb(0xC1); modrm_rr(op == OP_DSP_ADD_SHL ? 4u : 7u, (uint8_t)t); eb(n->aux & 31u);
            alu_rr(0, (uint8_t)t, (uint8_t)a);
            store_int_dst(n, t);
            break;
        }
        case OP_DSP_MADD: case OP_DSP_MSUB: {
            /* Load the addend straight into the destination so the product only
             * needs two scratch registers, not three. */
            uint32_t rd = dst_int_reg(n, pick_scratch(8, 8, 8));
            uint32_t c = load_int_op(n->in2, rd == X_EAX ? X_ECX : X_EAX);
            if (rd != c) mov_rr((uint8_t)rd, (uint8_t)c);
            uint32_t a = load_int_op(n->in0, pick_scratch(rd, 8, 8));
            uint32_t b = load_int_op(n->in1, pick_scratch(rd, a, 8));
            /* imul is two-address: it writes its first operand.  A home
             * register can still be read by a later use of the same wire,
             * so copy it to a scratch first. */
            if (x86_reg_is_home(a)) {
                uint32_t t = pick_scratch(rd, b, 8);
                mov_rr((uint8_t)t, (uint8_t)a);
                a = t;
            }
            imul_rr((uint8_t)a, (uint8_t)b);
            if (op == OP_DSP_MADD) alu_rr(0, (uint8_t)rd, (uint8_t)a);
            else alu_rr(5, (uint8_t)rd, (uint8_t)a); /* rd -= product */
            store_int_dst(n, rd);
            break;
        }
        case OP_MULHI32: {
            /* unsigned high 32 bits of a 32x32 product */
            push_r(X_EAX); push_r(X_EDX);
            uint32_t a = load_int_op(n->in0, X_EAX);
            if (a != X_EAX) mov_rr(X_EAX, (uint8_t)a);
            uint32_t b = load_int_op(n->in1, X_ECX);
            if (b != X_ECX) mov_rr(X_ECX, (uint8_t)b);
            eb(0xF7); modrm_rr(4, X_ECX); /* mul ecx: edx:eax */
            mov_rr(X_ECX, X_EDX);
            pop_r(X_EDX); pop_r(X_EAX);
            store_int_dst(n, X_ECX);
            break;
        }
        case OP_SMULH: {
            push_r(X_EAX); push_r(X_EDX);
            uint32_t a = load_int_op(n->in0, X_EAX);
            if (a != X_EAX) mov_rr(X_EAX, (uint8_t)a);
            uint32_t b = load_int_op(n->in1, X_ECX);
            if (b != X_ECX) mov_rr(X_ECX, (uint8_t)b);
            eb(0xF7); modrm_rr(5, X_ECX); /* imul ecx: edx:eax */
            mov_rr(X_ECX, X_EDX);
            pop_r(X_EDX); pop_r(X_EAX);
            store_int_dst(n, X_ECX);
            break;
        }

        case OP_ASM_FIXED: {
            uint32_t bits = (uint32_t)n->imm;
            for (uint8_t k = 0; k < n->aux; k++) eb((uint8_t)(bits >> (8 * k)));
            break;
        }
        case OP_RET_ADDR: {
            if (n->aux != 0)
                cf_die(0, "IA-32: __builtin_return_address() only supports level 0");
            uint32_t rd = dst_int_reg(n, X_EAX);
            mov_rm((uint8_t)rd, X_EBP, -1, 0, 4); /* return address sits at [ebp+4] */
            store_int_dst(n, rd);
            break;
        }
        case OP_ASM_BYTES: {
            /* Literal instruction bytes parked in the string pool. */
            const uint8_t *bytes = (const uint8_t *)g_cf.str_pool + (uint32_t)n->imm;
            for (uint8_t k = 0; k < n->aux; k++) eb(bytes[k]);
            break;
        }
        case OP_X86_ASM_STAGE: {
            /* Load a wire directly into the operand's physical register.  Each
             * form is a single instruction, so no scratch register is used and
             * already-staged operands cannot be clobbered. */
            uint8_t dst = (uint8_t)n->imm;
            const Node *m = &g_cf.nodes[n->in0];
            if (m->op == OP_CONST && !(m->flags & FLAG_FLOAT)) {
                mov_ri(dst, (uint32_t)g_cf.consts[m->imm]);
            } else if (m->flags & FLAG_FLOAT) {
                cf_die(0, "IA-32: floating-point inline assembly operands are not supported yet");
            } else if (is_gpr(m->reg)) {
                if (m->reg != dst) mov_rr(dst, (uint8_t)m->reg);
            } else if (m->reg == REG_SPILLED) {
                mov_rm(dst, X_EBP, -1, 0, spill_disp(m->next));
            } else {
                cf_die(0, "IA-32: cannot stage asm operand (op=%s reg=%u)", cf_op_name(m->op), m->reg);
            }
            break;
        }
        case OP_X86_ASM_STORE: {
            /* Store the operand's physical register (aux) to its frame home. */
            mov_mr(X_EBP, -1, 0, local_disp((uint32_t)n->imm), n->aux);
            break;
        }
        case OP_COMPILER_BARRIER:
            break;
        case OP_BREAKPOINT:
            eb(0xCC);
            break;

        case OP_INB: {
            uint32_t port = load_int_op(n->in0, X_EDX);
            if (port != X_EDX) mov_rr(X_EDX, (uint8_t)port);
            push_r(X_EAX);
            eb(0xEC); /* in al, dx */
            eb(0x0F); eb(0xB6); modrm_rr(X_ECX, X_EAX); /* movzx ecx, al */
            pop_r(X_EAX);
            store_int_dst(n, X_ECX);
            break;
        }
        case OP_OUTB: case OP_OUTW: {
            uint32_t port = load_int_op(n->in0, X_EDX);
            if (port != X_EDX) mov_rr(X_EDX, (uint8_t)port);
            uint32_t val = load_int_op(n->in1, X_EAX);
            push_r(X_EAX);
            if (val != X_EAX) mov_rr(X_EAX, (uint8_t)val);
            if (op == OP_OUTB) eb(0xEE);              /* out dx, al */
            else { eb(0x66); eb(0xEF); }              /* out dx, ax */
            pop_r(X_EAX);
            break;
        }
        case OP_WFI:
            eb(0xF4); /* hlt */
            break;
        case OP_POWEROFF: {
            /* QEMU: ACPI PM1a control at 0x604, value 0x2000. */
            eb(0x66); eb(0xBA); eb(0x04); eb(0x06); /* mov dx, 0x604 */
            eb(0x66); eb(0xB8); eb(0x00); eb(0x20); /* mov ax, 0x2000 */
            eb(0x66); eb(0xEF);                    /* out dx, ax */
            eb(0xFA); eb(0xF4);                    /* cli; hlt */
            break;
        }

        case OP_ATOMIC_LD: {
            uint8_t kind = (uint8_t)n->aux;
            uint32_t base = load_int_op(n->in0, pick_scratch(8, 8, 8));
            uint32_t rd = dst_int_reg(n, pick_scratch(base, 8, 8));
            /* n->imm is the memory order here, not a displacement. */
            emit_load_mem(rd, kind, n->in0, n->in1, 0, 0);
            store_int_dst(n, rd);
            break;
        }
        case OP_ATOMIC_ST: {
            uint32_t value = load_int_op(n->in1, pick_scratch(8, 8, 8));
            /* n->imm is the memory order here, not a displacement. */
            emit_store_mem((uint8_t)n->aux, n->in1, n->in0, WIRE_NONE, 0, 0);
            (void)value;
            break;
        }
        case OP_ATOMIC_ADD: {
            /* lock xadd [addr], reg returns the old value in reg. */
            uint8_t kind = (uint8_t)n->aux;
            if (kind != MEM_I32 && kind != MEM_U32 && kind != MEM_U16 &&
                kind != MEM_U8 && kind != MEM_I8 && kind != MEM_I16)
                cf_die(0, "IA-32: atomic arithmetic on this width is not implemented yet");
            unsigned width = cf_mem_width(kind);
            uint32_t base = load_int_op(n->in0, pick_scratch(8, 8, 8));
            uint32_t val = load_int_op(n->in1, pick_scratch(base, 8, 8));
            eb(0xF0); /* lock */
            if (width == 2) eb(0x66);
            eb(0x0F); eb(0xC1);
            uint8_t vreg = (uint8_t)val;
            if (width == 1 && vreg > 3) cf_die(0, "IA-32: byte atomic add needs al/cl/dl/bl");
            modrm_mem(vreg, (int)base, -1, 0, 0);
            store_int_dst(n, val);
            break;
        }
        case OP_ATOMIC_FENCE:
            if (n->imm == ATOMIC_SEQ_CST) { eb(0x0F); eb(0xAE); eb(0xF0); } /* mfence */
            break;
        case OP_ATOMIC_RMW: {
            int rmw = (n->imm >> ATOMIC_ORDER_BITS) & 7;
            uint8_t kind = (uint8_t)n->aux;
            unsigned width = cf_mem_width(kind);
            if (rmw != ATOMIC_RMW_EXCHANGE)
                cf_die(0, "IA-32: this atomic read-modify-write is not implemented yet");
            if (width != 4 && width != 2 && width != 1)
                cf_die(0, "IA-32: atomic exchange on this width is not implemented yet");
            uint32_t base = load_int_op(n->in0, pick_scratch(8, 8, 8));
            uint32_t val = load_int_op(n->in1, pick_scratch(base, 8, 8));
            if (width == 2) eb(0x66);
            eb(0x87); modrm_mem((uint8_t)val, (int)base, -1, 0, 0); /* xchg (implicitly locked) */
            store_int_dst(n, val);
            break;
        }
        case OP_ATOMIC_CAS:
            cf_die(0, "IA-32: atomic compare-exchange is not implemented yet");

        case OP_VA_BASE: {
            if (n->aux != VA_STACK)
                cf_die(0, "IA-32: only the stack va_list area is supported");
            uint32_t rd = dst_int_reg(n, X_EAX);
            /* First variadic argument: right after the named ones. */
            eb(0x8D); modrm_mem((uint8_t)rd, X_EBP, -1, 0, 8 + n->imm);
            store_int_dst(n, rd);
            break;
        }
        case OP_X87:
            cf_die(0, "IA-32: x87 lowering is not implemented yet");
            break;

        default:
            cf_die(0, "IA-32: op %s is not implemented yet", cf_op_name(op));
        }
    }
}

/* --- Driver ---------------------------------------------------------------- */
static void emit_one_core(IPCore *core) {
    core->jit_offset = s_off;
    s_argc = 0;
    emit_core_code(core);
}

static void patch_fixups(void) {
    for (uint32_t f = 0; f < s_fix_cnt; f++) {
        X86Fixup *fx = &s_fix[f];
        int32_t rel = 0;
        uint32_t abs = 0;
        /* In object mode the linker owns everything except intra-core labels. */
        if (x86_object_mode() && fx->kind != XF_LBL_REL32) continue;
        switch (fx->kind) {
        case XF_LBL_REL32:
            if (!s_lbl_seen[fx->target_id]) cf_die(0, "IA-32: unresolved label %u", fx->target_id);
            rel = (int32_t)s_lbl[fx->target_id] - (int32_t)(fx->patch_off + 4);
            memcpy(g_cf.jit_buf + fx->patch_off, &rel, 4);
            break;
        case XF_CORE_REL32:
            rel = (int32_t)g_cf.cores[fx->target_id].jit_offset - (int32_t)(fx->patch_off + 4);
            memcpy(g_cf.jit_buf + fx->patch_off, &rel, 4);
            break;
        case XF_ABS_DATA:
            abs = (uint32_t)(BM_X86_DATA_BASE + fx->target_id);
            memcpy(g_cf.jit_buf + fx->patch_off, &abs, 4);
            break;
        case XF_ABS_STRING:
            abs = (uint32_t)(BM_X86_STR_BASE + fx->target_id);
            memcpy(g_cf.jit_buf + fx->patch_off, &abs, 4);
            break;
        case XF_ABS_CORE:
            /* jit_offset is relative to the code blob; the bare-metal image
             * puts a 0x23-byte multiboot stub in front of it. */
            abs = (uint32_t)(BM_X86_CODE_BASE + 0x23u +
                             g_cf.cores[fx->target_id].jit_offset);
            memcpy(g_cf.jit_buf + fx->patch_off, &abs, 4);
            break;
        case XF_LBL_ABS32:
            abs = (uint32_t)(BM_X86_CODE_BASE + 0x23u + s_lbl[fx->target_id]);
            memcpy(g_cf.jit_buf + fx->patch_off, &abs, 4);
            break;
        default:
            cf_die(0, "IA-32: bad fixup %u", fx->kind);
        }
    }
}

void cf_bitstream_emit_x86(void) {
    cf_fabric_write_enable();
    s_off = 0;
    s_end = cf_jit_capacity();
    s_fix_cnt = 0;
    memset((void *)s_lbl, 0, sizeof(s_lbl));
    memset((void *)s_lbl_seen, 0, sizeof(s_lbl_seen));
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (cf_core_has_body(core)) emit_one_core(core);
    }
    if (getenv("CF_FIXUP_TRACE"))
        for (uint32_t f = 0; f < s_fix_cnt; f++)
            fprintf(stderr, "[fixup] off=%u kind=%u target=%u\n",
                    s_fix[f].patch_off, s_fix[f].kind, s_fix[f].target_id);
    patch_fixups();
    g_cf.jit_len = s_off;
}

/* --- Object-writer interface ------------------------------------------------ */
uint32_t cf_x86_fixup_count(void) { return s_fix_cnt; }

void cf_x86_fixup_get(uint32_t index, uint32_t *patch_off, uint32_t *kind, uint32_t *target) {
    if (index >= s_fix_cnt) cf_die(0, "IA-32 fixup index out of range");
    *patch_off = s_fix[index].patch_off;
    *kind     = s_fix[index].kind;
    *target   = s_fix[index].target_id;
}

uint32_t cf_x86_label_offset(uint32_t id) {
    if (id >= MAX_LABELS || !s_lbl_seen[id]) cf_die(0, "IA-32: unknown label %u", id);
    return s_lbl[id];
}
