/* ============================================================================
 * CFabric — Shared Constants, 16-Byte FPGA Circuit Netlist IR & Static State
 * Zero heap allocation inside the entire compiler pipeline.
 * ============================================================================ */
#ifndef CFABRIC_IR_H
#define CFABRIC_IR_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <setjmp.h>
#include <stdio.h>   /* FILE: cf_netlist_dump() */

#include "cf_str.h"

/* --- Static Table Capacities --- */
#define SRC_BUF_SIZE      1048576   /* 1 MB source / preprocessed buffer */
#define MAX_TOKENS        131072    /* 128K tokens * 16B = 2 MB */
#define MAX_NODES         65534     /* 64K-2 netlist nodes (u16 before WIRE_NONE) */
#define MAX_CONSTS        32768     /* 32K 64-bit constants (int64 / f64 / f32) */
#define STR_POOL_SIZE     131072    /* 128 KB string literals */
#define MAX_CORES         1024       /* Up to 1024 C functions (IP Cores) */
#define MAX_LABELS        16384     /* Control-flow labels */
#define MAX_FIXUPS        16384     /* Forward branch/call patch entries */
#define MAX_LOCALS        512       /* Up to 512 scalar variables per function */
#define PNR_WORDS         ((MAX_LOCALS + 63) / 64)  /* 64-bit words per Flip-Flop
                                     * liveness/def bitset.  These used to be a
                                     * hard-coded [2] (128 slots) while
                                     * MAX_LOCALS was 512, so any function with
                                     * >=128 live flip-flops indexed one word
                                     * past the end and corrupted the adjacent
                                     * basic block's row. */
#define MAX_GLOBALS       1024       /* Up to 1024 global/static variables */
#define MAX_GLOB_INITS    65536
#define MAX_EXTERNS       1024       /* Up to 1024 external libc/host functions */
#define MAX_USER_SYMS     256       /* Up to 256 cf_add_symbol() host bindings */
#define MAX_STRUCTS       256       /* Up to 256 struct/union definitions */
#define MAX_STRUCT_FIELDS 64        /* Up to 64 fields per struct/union */
#define MAX_TYPEDEFS      1024       /* Up to 1024 typedef aliases */
#define MAX_CALL_ARGS     64        /* Arguments per call.  The emitters place
                                     * args past the 8th in the caller's outgoing
                                     * stack area, so the ceiling is the synth-side
                                     * scratch arrays, not the ABI.  (C99's minimum
                                     * translation limit is 127; function *parameter*
                                     * lists remain capped at 16 -- see below.) */
#define MAX_FN_SIGS       128       /* Up to 128 function pointer signatures
                                     * (fn_sig is a uint8_t, so 254 is the ceiling;
                                     * a program with many distinct fn-pointer
                                     * types hit 64 surprisingly easily, and the
                                     * FFI audit -- which takes the address of
                                     * every declared function -- found it). */
#define MAX_ENUMS         2048       /* Up to 2048 enum constants */
#define MAX_SWITCH_CASES  512        /* Cases per switch statement (per nesting level) */
#define MAX_MACROS        4096       /* Up to 4096 #define object-like macros */
#define MAX_INC_DIRS      8         /* Up to 8 -I include search paths */

/* Is the *host ABI* Darwin?  Emitted code follows the host it will run on, and
 * CFabric only ever emits for the machine it was built on, so this is a
 * build-time decision.  It cannot key on __APPLE__ alone: a self-hosted CFabric
 * (compiled BY CFabric) does not get __APPLE__ defined, because CFabric
 * deliberately does not define it -- third-party code would then take its Apple
 * paths and want SDK headers CFabric cannot virtualise (TIGR asks for
 * TargetConditionals.h).  __CFABRIC__ implies the host ABI, and a CFabric built
 * on another OS needs its own branch here.
 *
 * This is load-bearing, not cosmetic: the arm64 varargs convention differs.
 * Darwin passes them on the stack, Linux in registers -- keyed wrongly, a
 * variadic call silently passes its arguments in the wrong place (the JIT'd
 * compiler printed "hi 1868884960" for "hi %d" with 42). */
#if defined(__APPLE__) || defined(__CFABRIC__)
#define CF_ABI_DARWIN 1
#else
#define CF_ABI_DARWIN 0
#endif
/* RV64 bare-metal fixed layout (see src/bm_rv64.c) */
#define BM_RV64_BASE        0x80000000ULL  /* 512-byte M-mode boot stub */
#define BM_RV64_DISPATCH    0x80000200ULL  /* SMP dispatcher window (512 B) */
#define BM_RV64_SYNC        0x80000400ULL  /* SMP handshake block (128 B) */
#define BM_RV64_CODE_BASE   0x80000480ULL  /* compiled code + literal pool */
#define BM_RV64_STR_BASE    0x80180000ULL  /* string literal pool */
#define BM_RV64_DATA_BASE   0x80200000ULL  /* global/static data arena */
#define BM_RV64_STACK_TOP   0x81000000ULL
#define BM_RV64_MAX_HARTS   8

#define JIT_BUF_SIZE      4194304   /* 4 MB executable JIT fabric slab */
#define DATA_ARENA_SIZE   67108864  /* 64 MB lazy-paged global/static data arena
                                     * (address space only: untouched pages are
                                     * never faulted in, and it is zero-filled by
                                     * mmap).  A Doom link uses ~460 KB; 16 MB was
                                     * too small for a program that is itself a
                                     * compiler -- CFabric's own 16 TUs need 19.2 MB,
                                     * most of it g_cf. */

#define WIRE_NONE         0xFFFFu
#define REG_NONE          0xFFu
#define REG_SPILLED       0xFEu

/* Target Architectures */
#define ARCH_ARM64        0
#define ARCH_X64          1
#define ARCH_RV64         2
#define ARCH_WASM         3

#if defined(__aarch64__) || defined(_M_ARM64)
#define HOST_ARCH         ARCH_ARM64
#elif defined(__x86_64__) || defined(_M_X64)
#define HOST_ARCH         ARCH_X64
#elif defined(__riscv) && (__riscv_xlen == 64)
#define HOST_ARCH         ARCH_RV64
#else
#error "CFabric requires an ARM64 (AArch64), x86-64, or RISC-V 64-bit host"
#endif

/* CLI Flags */
#define CLI_DUMP_NETLIST  (1u << 0)
#define CLI_DUMP_DISASM   (1u << 1)
#define CLI_DUMP_STATS    (1u << 2)
#define CLI_INLINE_CODE   (1u << 3)
#define CLI_BARE_METAL    (1u << 4)
#define CLI_VERILOG       (1u << 5)
#define CLI_ZBB           (1u << 6)   /* RV64 only: use Zbb (cpop/ctz) instead of SWAR */
#define CLI_WASM_NAMES    (1u << 7)   /* emit the wasm "name" custom section */
#define CLI_EMIT_ONLY     (1u << 8)   /* native: emit but do not execute (tooling/triage) */
#define CLI_LINK          (1u << 9)   /* multiple sources: separate compilation + link */
#define CLI_HOSTED_EXE    (1u << 10)  /* write a native user-space executable */
#define CLI_HOSTED_OBJ    (1u << 11)  /* write a native relocatable object */
#define CLI_PIC           (1u << 12)  /* expose -fPIC preprocessor macros */
#define CLI_HOSTED        (CLI_HOSTED_EXE | CLI_HOSTED_OBJ)

/* ============================================================================
 * Token Struct (16 bytes)
 * ============================================================================ */
typedef struct {
    uint16_t kind;
    uint16_t len;
    uint32_t line;
    int64_t  val;     /* int64 / f64 bit-pattern / ptr-offset into src_buf or str_pool */
} Token;

enum TokKind {
    TOK_EOF = 0,
    TOK_INT,          /* val = int64 value, len = suffix flags (1=U, 2=L/LL) */
    TOK_FLOAT,        /* val = f64 bits, len = 1 if 'f' suffix (f32) else 0 */
    TOK_CHAR,         /* val = char byte */
    TOK_STR,          /* val = offset into g_cf.str_pool, len = byte length (excl NUL) */
    TOK_IDENT,        /* val = offset into g_cf.pp_buf, len = ident len */

    /* Keywords */
    TOK_KW_VOID = 10,
    TOK_KW_BOOL,
    TOK_KW_CHAR,
    TOK_KW_SHORT,
    TOK_KW_INT,
    TOK_KW_LONG,
    TOK_KW_SIGNED,
    TOK_KW_UNSIGNED,
    TOK_KW_FLOAT,
    TOK_KW_DOUBLE,
    TOK_KW_STRUCT,
    TOK_KW_UNION,
    TOK_KW_ENUM,
    TOK_KW_TYPEDEF,
    TOK_KW_CONST,
    TOK_KW_STATIC,
    TOK_KW_EXTERN,
    TOK_KW_INLINE,
    TOK_KW_RESTRICT,
    TOK_KW_VOLATILE,
    TOK_KW_REGISTER,
    TOK_KW_IF,
    TOK_KW_ELSE,
    TOK_KW_WHILE,
    TOK_KW_DO,
    TOK_KW_FOR,
    TOK_KW_SWITCH,
    TOK_KW_CASE,
    TOK_KW_DEFAULT,
    TOK_KW_BREAK,
    TOK_KW_CONTINUE,
    TOK_KW_GOTO,
    TOK_KW_RETURN,
    TOK_KW_SIZEOF,
    TOK_KW_TRUE,
    TOK_KW_FALSE,
    TOK_KW_NULL,

    /* Single-char punctuation & operators */
    TOK_LPAREN = 60,
    TOK_RPAREN,
    TOK_LBRACE,
    TOK_RBRACE,
    TOK_LBRACK,
    TOK_RBRACK,
    TOK_SEMI,
    TOK_COMMA,
    TOK_DOT,
    TOK_COLON,
    TOK_QUEST,
    TOK_PLUS,
    TOK_MINUS,
    TOK_STAR,
    TOK_SLASH,
    TOK_PERCENT,
    TOK_AMP,
    TOK_PIPE,
    TOK_CARET,
    TOK_TILDE,
    TOK_BANG,
    TOK_ASSIGN,
    TOK_LT,
    TOK_GT,

    /* Multi-char operators */
    TOK_ARROW = 90,   /* -> */
    TOK_INC,          /* ++ */
    TOK_DEC,          /* -- */
    TOK_LSHIFT,       /* << */
    TOK_RSHIFT,       /* >> */
    TOK_LE,           /* <= */
    TOK_GE,           /* >= */
    TOK_EQ,           /* == */
    TOK_NE,           /* != */
    TOK_LAND,         /* && */
    TOK_LOR,          /* || */
    TOK_PLUSEQ,       /* += */
    TOK_MINUSEQ,      /* -= */
    TOK_STAREQ,       /* *= */
    TOK_SLASHEQ,      /* /= */
    TOK_PERCENTEQ,    /* %= */
    TOK_AMPEQ,        /* &= */
    TOK_PIPEEQ,       /* |= */
    TOK_CARETEQ,      /* ^= */
    TOK_LSHIFTEQ,     /* <<= */
    TOK_RSHIFTEQ,     /* >>= */
    TOK_ELLIPSIS      /* ... */
};

/* ============================================================================
 * 16-Byte Flat FPGA Circuit Netlist Node
 * ============================================================================ */
#define FLAG_LIVE    0x01u
#define FLAG_PURE    0x02u
#define FLAG_NONNEG  0x04u
#define FLAG_BOOL    0x08u
#define FLAG_PINNED  0x10u
#define FLAG_DEAD    0x20u
#define FLAG_FLOAT   0x40u   /* Wire carries FP value (d-reg/xmm-reg) */
#define FLAG_F32     0x80u   /* Combined with FLAG_FLOAT: 32-bit float (else f64) */

typedef struct {
    uint8_t  op;
    uint8_t  flags;
    uint8_t  reg;     /* 0..31 GPR, 32..63 FP/XMM, REG_SPILLED, REG_NONE */
    uint8_t  aux;     /* CC_*, shift/scale, mem_kind|scale, arg_reg_idx */
    uint16_t in0;
    uint16_t in1;
    uint16_t in2;
    uint16_t next;    /* spill slot, imm2, vararg_slot, or extra count */
    int32_t  imm;     /* const_pool idx, byte offset, label_id, slot, core/extern id */
} Node;

/* Physical register encoding helpers */
#define REG_IS_FP(r)     ((r) >= 32 && (r) < 64)
#define REG_FP_NUM(r)    ((r) - 32)
#define REG_MAKE_FP(n)   ((uint8_t)(32 + (n)))

/* Condition Codes (portable across ARM64, x86-64, Verilog) */
enum CondCode {
    CC_EQ = 0,        /* == */
    CC_NE = 1,        /* != */
    CC_LT = 2,        /* <  (signed) */
    CC_LE = 3,        /* <= (signed) */
    CC_GT = 4,        /* >  (signed) */
    CC_GE = 5,        /* >= (signed) */
    CC_LO = 6,        /* <  (unsigned) */
    CC_LS = 7,        /* <= (unsigned) */
    CC_HI = 8,        /* >  (unsigned) */
    CC_HS = 9         /* >= (unsigned) */
};

/* 128-bit SIMD Vector Lane Kinds (stored in aux of OP_V*) */
enum VecKind {
    VEC_I8x16 = 0,
    VEC_I32x4 = 1,
    VEC_F32x4 = 2,
    VEC_F64x2 = 3,
    VEC_I64x2 = 4
};

/* Memory width & signedness kinds (stored in aux & 0x0F of OP_MEM_LD/ST) */
enum MemKind {
    MEM_I8  = 0,
    MEM_U8  = 1,
    MEM_I16 = 2,
    MEM_U16 = 3,
    MEM_I32 = 4,
    MEM_U32 = 5,
    MEM_I64 = 6,
    MEM_F32 = 7,
    MEM_F64 = 8
};

#define MEM_AUX(kind, scale)  ((uint8_t)(((kind) & 0x0F) | (((scale) & 0x03) << 4)))
#define MEM_AUX_KIND(aux)     ((aux) & 0x0F)
#define MEM_AUX_SCALE(aux)    (((aux) >> 4) & 0x03)

/* Netlist Opcodes */
enum NetOp {
    OP_NOP = 0,
    OP_CONST,         /* imm = const_pool idx */
    OP_COPY,          /* in0 */

    /* Combinational Integer LUT Ops (pure) */
    OP_ADD,
    OP_SUB,
    OP_MUL,
    OP_SDIV,          /* C signed truncating division */
    OP_SMOD,          /* C signed remainder */
    OP_UDIV,          /* C unsigned division */
    OP_UMOD,          /* C unsigned remainder */
    OP_AND,
    OP_OR,
    OP_XOR,
    OP_SHL,
    OP_ASR,           /* signed arithmetic right shift */
    OP_LSR,           /* unsigned logical right shift */
    OP_NEG,
    OP_BITNOT,
    OP_LNOT,
    OP_ABS,
    OP_POPCNT,        /* 64-bit population count */
    OP_CTZ,           /* 64-bit count trailing zeros (64 if 0) */
    OP_CMP,           /* in0 <aux:CC> in1 -> 0/1 */

    /* Width Sign / Zero Extensions (pure) */
    OP_SXTB,
    OP_SXTH,
    OP_SXTW,
    OP_UXTB,
    OP_UXTH,
    OP_UXTW,

    /* FPGA Branchless MUX, DSP Slices & Immediate Peepholes (pure) */
    OP_MUX,           /* in2 ? in0 : in1 (int, f32, or f64) */
    OP_MUX_CMP_IMM,   /* (in2 <aux:CC> imm) ? in0 : in1 */
    OP_MUX_TST1,      /* (in2 & 1) == 0 ? in0 : (in1 + aux)  (aux=0: csel, aux=1: csinc!) */
    OP_DSP_MADD,      /* in0 * in1 + in2 */
    OP_DSP_MSUB,      /* in2 - in0 * in1 */
    OP_DSP_ADD_SHL,   /* in0 + (in1 << aux) */
    OP_DSP_ADD_ASR,   /* in0 + (in1 >>s aux) */
    OP_SMULH,         /* signed high 64 bits of (in0 * in1) */
    OP_SHL_IMM,       /* in0 << aux */
    OP_ASR_IMM,       /* in0 >>s aux */
    OP_LSR_IMM,       /* in0 >>u aux */
    OP_AND_IMM,       /* in0 & const[imm] */
    OP_ADD_IMM,       /* in0 + imm */
    OP_SUB_IMM,       /* in0 - imm */
    OP_CMP_IMM,       /* in0 <aux:CC> imm -> 0/1 */

    /* IEEE-754 Floating-Point Hardware Ops (pure; FLAG_FLOAT [+ FLAG_F32]) */
    OP_FADD,
    OP_FSUB,
    OP_FMUL,
    OP_FDIV,
    OP_FNEG,
    OP_FABS,
    OP_FSQRT,
    OP_FFLOOR,
    OP_FMIN,          /* IEEE-754 min (in0 < in1 ? in0 : in1) */
    OP_FMAX,          /* IEEE-754 max (in0 > in1 ? in0 : in1) */
    OP_FCMP,          /* in0 <aux:CC> in1 -> int 0/1 */
    OP_DSP_FMADD,     /* in0 * in1 + in2 */
    OP_DSP_FMSUB,     /* in2 - in0 * in1 */
    OP_ITOF,          /* signed int64 -> f64/f32 */
    OP_UTOF,          /* unsigned uint64 -> f64/f32 */
    OP_FTOI,          /* f64/f32 -> signed int64 (trunc) */
    OP_FTOU,          /* f64/f32 -> unsigned uint64 (trunc) */
    OP_F32_TO_F64,
    OP_F64_TO_F32,

    /* Flip-Flops (Local Variables) */
    OP_FFLOP_RD,      /* imm = local_slot */
    OP_FFLOP_WR,      /* imm = local_slot, in0 = wire */

    /* Addresses & Typed Memory */
    OP_STACK_ADDR,    /* imm = offset within core's local_mem frame */
    OP_GLOB_ADDR,     /* imm = byte offset within g_cf.data_arena */
    OP_STR_ADDR,      /* imm = byte offset within g_cf.str_pool */
    OP_CORE_ADDR,     /* imm = core_id -> runtime JIT code pointer */
    OP_MEM_LD,        /* in0 = base, in1 = idx/WIRE_NONE, imm = off, aux = MEM_AUX */
    OP_MEM_ST,        /* in0 = base, in1 = idx/WIRE_NONE, in2 = val, imm = off, aux = MEM_AUX */

    /* Control Flow & IP Cores */
    OP_LABEL,         /* imm = label_id */
    OP_JMP,           /* imm = label_id */
    OP_BRZ,           /* if in0 == 0 goto label[imm] */
    OP_BRNZ,          /* if in0 != 0 goto label[imm] */
    OP_BR_CMP,        /* if (in0 <aux:CC> in1) goto label[imm] */
    OP_BR_CMP_IMM,    /* if (in0 <aux:CC> (int16_t)next) goto label[imm] */
    OP_BR_FCMP,       /* if (fp in0 <aux:CC> in1) goto label[imm] */
    OP_ARG,           /* in0 = val, aux = reg_idx, next = vararg_slot(0xFFFF if fixed), flags = FLOAT/F32 */
    OP_CORE_CALL,     /* imm = core_id, aux = (nfp<<4)|nint, next = nvarargs */
    OP_CORE_TAIL,     /* imm = core_id, aux = (nfp<<4)|nint */
    OP_EXTERN_CALL,   /* imm = extern_id, aux = (nfp<<4)|nint, next = nvarargs */
    OP_CALL_IND,      /* in0 = fn ptr wire, aux = (nfp<<4)|nint, next = nvarargs */
    OP_RET,           /* in0 = return wire or WIRE_NONE */
    OP_VA_BASE,       /* address of the first variadic argument (imm = named stack bytes) */

    /* 128-bit SIMD Vector Ops (NEON on ARM64 / SSE2+SSE4.1 on x86-64; FLAG_FLOAT) */
    OP_VLOAD,         /* 128-bit load: in0=base, in1=idx/WIRE_NONE, imm=off */
    OP_VSTORE,        /* 128-bit store: in0=base, in1=idx/WIRE_NONE, in2=val, imm=off */
    OP_VSPLAT,        /* broadcast scalar in0 to 128-bit lane kind aux=VEC_* */
    OP_VADD,          /* 128-bit lane add (aux=VEC_*) */
    OP_VSUB,          /* 128-bit lane sub (aux=VEC_*) */
    OP_VMUL,          /* 128-bit lane mul (aux=VEC_*) */
    OP_VFMA,          /* 128-bit in2 + in0 * in1 (aux=VEC_F32x4/VEC_F64x2) */
    OP_VBIT,          /* 128-bit bitwise: aux=0:AND, 1:OR, 2:XOR */
    OP_VHSUM,         /* horizontal sum of 128-bit in0 (aux=VEC_*) -> scalar */

    /* Bare-Metal MMIO & CPU Intrinsics */
    OP_PEEK8,
    OP_PEEK32,
    OP_PEEK64,
    OP_POKE8,
    OP_POKE32,
    OP_POKE64,
    OP_INB,
    OP_OUTB,
    OP_OUTW,
    OP_TIMER_TICKS,
    OP_TIMER_FREQ,
    OP_WFI,
    OP_POWEROFF,

    OP_COUNT
};

/* ============================================================================
 * Compact C99 Type System Representation
 * ============================================================================ */
enum BaseType {
    TY_VOID = 0,
    TY_BOOL,
    TY_I8,
    TY_U8,
    TY_I16,
    TY_U16,
    TY_I32,
    TY_U32,
    TY_I64,
    TY_U64,
    TY_F32,
    TY_F64,
    TY_STRUCT_BASE = 16   /* 16 .. 16 + MAX_STRUCTS - 1 */
};

typedef struct {
    uint8_t  base;        /* enum BaseType or TY_STRUCT_BASE + struct_id */
    uint8_t  ptr_depth;   /* 0 = value, 1 = T*, 2 = T**, ... */
    uint8_t  is_array;    /* 1 if array type (decays to pointer in rvalue) */
    uint8_t  ptr_to_arr;  /* 1 for T(*)[N]: deref peels the pointer, not a level
                           * of the array (disambiguates `int (*p)[4]` from
                           * `int *p[4]`, both `{pd=1,is_array=1,array_len=4}`) */
    uint8_t  fn_sig;      /* 0 = normal type, 1..MAX_FN_SIGS = fn-ptr sig id + 1 */
    uint32_t array_len;   /* element count when is_array == 1 (supports multi-dim via elem_stride) */
    uint32_t inner_len;   /* 2nd dim length for 2D arrays T[M][N] (0 for 1D) */
} CType;

typedef struct {
    CType   ret_type;
    CType   param_types[16];
    uint8_t num_params;
    uint8_t is_variadic;
} FnSig;

static inline bool ty_is_float(CType t) {
    return t.ptr_depth == 0 && !t.is_array && (t.base == TY_F32 || t.base == TY_F64);
}
static inline bool ty_is_f32(CType t) {
    return t.ptr_depth == 0 && !t.is_array && t.base == TY_F32;
}
static inline bool ty_is_ptr_or_arr(CType t) {
    return t.ptr_depth > 0 || t.is_array != 0;
}
static inline bool ty_is_unsigned(CType t) {
    if (t.ptr_depth > 0 || t.is_array) return true;
    return t.base == TY_BOOL || t.base == TY_U8 || t.base == TY_U16 ||
           t.base == TY_U32  || t.base == TY_U64;
}
static inline bool ty_is_struct(CType t) {
    return t.ptr_depth == 0 && !t.is_array && t.base >= TY_STRUCT_BASE;
}

/* ============================================================================
 * Metadata Structs (Struct, Global, Extern, IP Core)
 * ============================================================================ */
typedef struct {
    CfStr    name;       /* borrows the current translation unit's pp_buf */
    CType    type;
    uint32_t offset;
} StructField;

typedef struct {
    char        name[48];
    uint32_t    size;
    uint32_t    align;
    uint16_t    num_fields;
    uint16_t    defined;
    StructField fields[MAX_STRUCT_FIELDS];
} StructDef;

typedef struct {
    char     name[48];
    CType    type;
    uint32_t data_off;
    uint32_t byte_size;
    uint8_t  has_init;
    uint8_t  is_static;    /* file-scope `static`: not a link-visible symbol */
    uint16_t replacement; /* object mode: canonical definition index + 1 */
} GlobalVar;

enum GlobalInitKind { INIT_VALUE, INIT_CORE, INIT_EXTERN, INIT_STRING, INIT_GLOBAL };

typedef struct {
    uint32_t data_off;
    uint8_t  mem_kind;
    uint8_t  sym_kind;
    uint16_t sym_id;
    int64_t  val;
} GlobalInit;

typedef struct {
    char     name[64];
    CType    ret_type;          /* is_var: the variable's type */
    CType    param_types[16];
    uint8_t  num_params;
    uint8_t  is_variadic;
    uint8_t  is_var;            /* 1 = extern *variable*, 0 = function */
    void    *resolved_addr;     /* dlsym(name); for a var, the object's address */
} ExternFn;

typedef struct {
    char     name[64];
    void    *addr;
} UserSym;

typedef struct {
    char     name[64];
    CType    ret_type;
    CType    param_types[16];
    uint8_t  num_params;
    uint8_t  is_defined;
    uint8_t  has_calls;
    uint8_t  is_static;
    uint32_t start_node;
    uint32_t end_node;
    uint32_t cold_start;       /* Start of outlined cold loop-exit blocks (0 if none) */
    uint16_t num_int_flops;    /* Integer Flip-Flop slots used */
    uint16_t num_fp_flops;     /* FP Flip-Flop slots used */
    uint16_t num_spills;       /* Spilled combinational wires */
    uint8_t  is_variadic;      /* 1 if defined with `...` (va_start is legal) */
    uint8_t  pad8;
    uint16_t pad;
    uint32_t local_mem_bytes;  /* Stack bytes for &local, local arrays & structs */
    uint32_t jit_offset;       /* Byte offset of prologue in jit_buf */
    uint32_t body_offset;      /* Byte offset right after prologue for tail-call */
    /* Per-slot FP/F32 metadata & PnR-assigned Flip-Flop physical locations */
    uint8_t  flop_is_fp[MAX_LOCALS];
    uint8_t  flop_is_f32[MAX_LOCALS];
    uint8_t  flop_is_vec[MAX_LOCALS];    /* 1 if 128-bit SIMD vector Flip-Flop */
    uint8_t  flop_phys[MAX_LOCALS];      /* Assigned physical reg (or REG_SPILLED) */
    uint16_t flop_spill_idx[MAX_LOCALS]; /* Overflow stack slot idx if flop_phys == REG_SPILLED */
    uint16_t num_extra_flops;            /* Count of spilled Flip-Flop slots */
    uint16_t num_locals;
    uint32_t used_callee_mask;           /* Bitmask of callee-saved GPRs used by this core */
    uint8_t  par_unrolled;               /* Spatial unroll factor applied (0 = none) */
    uint32_t par_unroll_start;           /* Node range of the unrolled region */
    uint32_t par_unroll_end;
} IPCore;

/* Count a freshly allocated Flip-Flop.  `flop_bank_slot[]` used to record a bank
 * index alongside these counters, but nothing ever read it back -- PnR colours
 * slots by live interval, not by bank -- so the array was 2 KB of write-only
 * state per core.  This helper keeps the increment at each allocation point
 * explicit instead of hiding it in a dead store. */
static inline void cf_flop_count(IPCore *core, int is_fp) {
    if (is_fp) core->num_fp_flops++;
    else       core->num_int_flops++;
}

/* ============================================================================
 * Master Static Compiler State (Zero Malloc!)
 * ============================================================================ */
typedef struct {
    /* Source & Preprocessed Buffer */
    char     src_buf[SRC_BUF_SIZE];
    char     pp_buf[SRC_BUF_SIZE];
    uint32_t pp_len;

    /* Tokens */
    Token    tokens[MAX_TOKENS];
    uint32_t tok_count;

    /* Flat 16-Byte Circuit Netlist */
    Node     nodes[MAX_NODES];
    uint32_t node_count;
    int64_t  consts[MAX_CONSTS];
    uint32_t const_count;
    char     str_pool[STR_POOL_SIZE];
    uint32_t str_used;
    uint32_t label_count;

    /* Program Symbol & Type Tables */
    StructDef structs[MAX_STRUCTS];
    uint32_t  struct_count;
    FnSig     fn_sigs[MAX_FN_SIGS];
    uint32_t  fn_sig_count;
    GlobalVar globals[MAX_GLOBALS];
    uint32_t  global_count;
    uint32_t  data_used;
    ExternFn  externs[MAX_EXTERNS];
    uint32_t  extern_count;
    IPCore    cores[MAX_CORES];
    uint32_t  core_count;
    int32_t   init_core_id;    /* Core initializing non-zero globals, or -1 */
    int32_t   main_core_id;    /* Entry core (`main` or `kmain`), or -1 */

    /* Persistent Host Bindings (survive across cf_compile calls) */
    UserSym   user_syms[MAX_USER_SYMS];
    uint32_t  user_sym_count;

    /* Include search paths & CLI -D macros */
    char      inc_dirs[MAX_INC_DIRS][256];
    uint32_t  inc_dir_count;
    char      base_dir[256];
    char      cli_defs_name[64][64];
    char      cli_defs_val[64][128];
    uint32_t  cli_def_count;

    /* JIT & Data Fabric Arenas */
    uint8_t  *jit_slab_base;
    uint8_t  *jit_slab_cur;
    uint8_t  *jit_buf;
    uint32_t  jit_len;
    uint32_t  jit_base_off;    /* link mode: where this TU's code starts in jit_buf */
    uint32_t  data_base;       /* link mode: where this TU's data starts in data_arena */
    uint8_t  *data_arena;

    /* Compilation Config & Telemetry */
    uint32_t  cli_flags;
    int       target_arch;
    int       par_threads;     /* >0: auto-parallelize loops (0 = off) */
    int       par_unroll;      /* 1: force spatial unroll on native targets (testing) */
    int64_t   compile_ns;
    int64_t   exec_ns;
    uint32_t  stat_const_fold;
    uint32_t  stat_dsp_fusions;
    uint32_t  stat_mux_gates;
    uint32_t  stat_tail_calls;
    uint32_t  stat_dead_pruned;
    uint32_t  stat_nodes_live;

    /* Error Trapping for libcfabric */
    int       lib_mode;
    jmp_buf   err_jmpbuf;
    char      last_err[512];
} CFState;

extern CFState g_cf;

static inline uint32_t cf_global_definition(uint32_t id) {
    while (g_cf.globals[id].replacement) id = g_cf.globals[id].replacement - 1;
    return id;
}

static inline bool cf_preemptible_function(const IPCore *core) {
    return (g_cf.cli_flags & CLI_HOSTED_OBJ) && !core->is_static;
}

/* --- Cross-Module Pipeline Entry Points --- */
int      cf_fabric_init(void);
void     cf_fabric_write_enable(void);
void     cf_fabric_exec_enable(void);
void     cf_fabric_flush_icache(void *ptr, size_t len);
/* Bytes still available at g_cf.jit_buf.  The emitters bound against this
 * rather than JIT_BUF_SIZE because in library mode jit_buf is an *advanced*
 * cursor into the slab, not its base: checking against the full slab size let
 * a second cf_compile() write up to 4 MB past the end of the mmap. */
uint32_t cf_jit_capacity(void);

/* --- Separate compilation / link mode (CLI_LINK) --- */
void     cf_link_begin(void);
void     cf_link_end(void);
int      cf_link_active(void);
/* 1 while cf_link_finalize() is patching: emit-time resolution defers to a
 * relocation, but the finalizer must still be able to bind host libc. */
int      cf_link_resolving(void);
uint32_t cf_link_data_end(void);
uint32_t cf_link_reloc_count(void);
void     cf_link_set_data_end(uint32_t end);
void     cf_link_add_sym(const char *name, int is_code, uint32_t value, uint32_t body_value);

/* Multi-TU link as a library call (src/link_api.c; public via cfabric.h). */
int      cf_link_files(const char *const *paths, int n,
                       const char *const *inc_dirs, int n_include_dirs,
                       const char *const *defs, int n_defines,
                       int emit_only);
void    *cf_link_entry(void);
void    *cf_link_get_fn(const char *name);
void     cf_link_run_initializers(void);
uint32_t cf_link_code_size(void);
uint32_t cf_link_data_size(void);
uint32_t cf_link_relocation_count(void);
void    *cf_link_lookup(const char *name);
void    *cf_link_lookup_body(const char *name);
void     cf_link_record_reloc(uint32_t patch_off, const char *name);
void     cf_link_note_init(uint32_t jit_off);
int      cf_link_finalize(void);
void     cf_link_run_inits(void);
void    *cf_resolve_extern_quiet(const char *name);
int64_t  cf_now_ns(void);
void     cf_die(int line, const char *fmt, ...);
void    *cf_resolve_extern(const char *name);

/* --- Parallel-region safety predicates (shared by c_synth.c and opt.c) ---
 * c_synth.c uses them to skip a call site it would have to abort on later;
 * opt.c re-checks the emitted netlist as the authority. */
static inline bool cf_par_op_stores(uint8_t op) {
    switch (op) {
    case OP_MEM_ST: case OP_VSTORE:
    case OP_POKE8:  case OP_POKE32: case OP_POKE64:
    case OP_OUTB:   case OP_OUTW:
        return true;
    default:
        return false;
    }
}

static inline bool cf_par_extern_pure(const char *name) {
    static const char *const k_pure[] = {
        "sqrt", "fabs", "floor", "ceil", "fmin", "fmax", "fmod", "pow",
        "exp", "exp2", "log", "log2", "log10", "sin", "cos", "tan",
        "asin", "acos", "atan", "atan2", "sinh", "cosh", "tanh",
        "round", "trunc", "nearbyint", "rint", "hypot", "cbrt",
        "memcpy", "memmove", "memset", "memcmp", "strlen", "strcmp", "strncmp",
        "abs", "labs", NULL
    };
    for (int i = 0; k_pure[i]; i++) {
        if (strcmp(name, k_pure[i]) == 0) return true;
    }
    return false;
}

/* Does this address expression reach global or string-pool memory? */
static inline bool cf_par_addr_shared(uint16_t w, uint32_t depth) {
    if (w == WIRE_NONE || w >= g_cf.node_count || depth > 24) return false;
    const Node *n = &g_cf.nodes[w];
    switch (n->op) {
    case OP_GLOB_ADDR:
    case OP_STR_ADDR:   return true;
    case OP_STACK_ADDR:
    case OP_FFLOP_RD:
    case OP_CONST:      return false;
    case OP_MEM_LD:     return cf_par_addr_shared(n->in0, depth + 1);
    default:            break;
    }
    return cf_par_addr_shared(n->in0, depth + 1) ||
           cf_par_addr_shared(n->in1, depth + 1) ||
           cf_par_addr_shared(n->in2, depth + 1);
}

/* --- Fork-Join Parallel Loop Runtime (runtime.c) --- */
typedef void (*cf_par_fn)(int64_t chunk, int64_t nchunks, void *ctx);
void     cf_run_parallel(cf_par_fn fn, int nchunks, void *ctx, int64_t trips);
void     cf_set_par_threads(int n);
int      cf_hw_threads(void);

void     cf_lex_and_preprocess(const char *src);
void     cf_synth_program(void);
uint32_t cf_type_size(CType t);
uint32_t cf_type_align(CType t);
void     cf_opt_netlist(void);
void     cf_pnr_allocate(int target_arch);

void     cf_bitstream_emit_arm64(void);
bool     cf_arm64_write_hosted_asm(FILE *out);
const GlobalInit *cf_global_initializers(uint32_t *count);
void     cf_bitstream_emit_x64(void);
void     cf_bitstream_emit_rv64(void);
void     cf_bitstream_emit_wasm(void);
uint32_t cf_bm_arm64_emit_stub(uint8_t *buf, uint32_t *main_bl_off, uint32_t *str_off_patch);
void     cf_bm_x64_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                             uint32_t entry_off, const uint8_t *str_pool, uint32_t str_len);
void     cf_bm_rv64_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                              uint32_t entry_off, uint32_t init_off, bool has_init,
                              const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
void     cf_verilog_emit(int out_fd);

/* Debug netlist dump (netlist_dump.c).  Shared by `--netlist` and by the
 * linker's per-TU hook (CF_LINK_NETLIST). */
const char *cf_op_name(uint8_t op);
void     cf_fmt_reg(uint8_t reg, int arch, char *buf);
void     cf_netlist_dump(FILE *f, const char *tu_label);

int      cf_compile_pipeline(const char *src);

#endif /* CFABRIC_IR_H */
