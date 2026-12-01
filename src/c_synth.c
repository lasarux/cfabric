/* ============================================================================
 * CFabric — Synthesizable C99 Type System & FPGA HLS Netlist Synthesizer
 * Lowers g_cf.tokens[] -> flat 16-byte Circuit Netlist in g_cf.nodes[].
 * Features:
 *   - Full C99 scalar types (i8..u64, f32, f64, bool, void), pointers, arrays
 *   - struct layout & alignment, enum constants, typedef table
 *   - Automatic addr_taken prescan: non-escaped locals -> pinned Flip-Flops;
 *     &local, local arrays, and structs -> aligned stack-frame memory
 *   - Straight-line SSA wire tracking & automatic branchless OP_MUX synthesis
 *   - Tail-call optimization (OP_CORE_TAIL), libc FFI (OP_EXTERN_CALL),
 *     hardware math (sqrt/fabs/floor/abs) & bare-metal MMIO intrinsics
 * ============================================================================ */
#include "cfabric_ir.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Synthesizer Static Tables (Zero Malloc)
 * ============================================================================ */
typedef struct {
    CfStr    name;
    CType    type;
    uint16_t slot;         /* Flip-Flop slot (if !on_stack && global_idx < 0) */
    uint32_t stack_off;    /* Stack offset in local_mem (if on_stack) */
    uint8_t  on_stack;     /* 1 if &local taken, local array, or struct */
    uint8_t  scope_depth;
    int16_t  global_idx;   /* >= 0 if static local lowered to GlobalVar, else -1 */
} LocalVar;

typedef struct {
    CfStr    name;
    uint32_t lbl_id;
    uint8_t  defined;
} UserLabel;

typedef struct {
    int      core_id;
    uint32_t body_tok;     /* Token index of '{' */
    CfStr    param_names[16];
} FuncBodyInfo;

typedef struct {
    uint16_t wire;
    CType    type;
} ExprVal;

enum LValKind { LV_NONE = 0, LV_FLOP, LV_MEM };

typedef struct {
    int      kind;
    int      slot;         /* LV_FLOP: local Flip-Flop slot */
    uint16_t addr_wire;    /* LV_MEM: base address wire */
    uint16_t idx_wire;     /* LV_MEM: optional index wire or WIRE_NONE */
    int32_t  offset;       /* LV_MEM: constant byte offset */
    uint8_t  scale;        /* LV_MEM: 0..3 shift on idx_wire */
    CType    type;
} LVal;

static CType       s_typedefs[MAX_TYPEDEFS];
static uint32_t     s_typedef_count;
static int64_t     s_enums[MAX_ENUMS];
static uint32_t     s_enum_count;
static FuncBodyInfo s_func_bodies[MAX_CORES];
static uint32_t     s_func_body_count;

/* Per-function synthesis state */
static uint32_t s_pos;
static int      s_cur_core_id;
static IPCore  *s_cur_core;
static LocalVar s_locals[MAX_LOCALS];
static uint32_t s_local_count;
static uint8_t  s_scope_depth;
static CfStr    s_escaped_names[64];
static uint32_t s_escaped_count;

/* Straight-line SSA wire cache for Flip-Flops */
static uint16_t s_var_wire[MAX_LOCALS];
static uint8_t  s_var_dirty[MAX_LOCALS];

/* Loop / switch break & continue stacks */
static uint32_t s_break_lbl[32];
static uint32_t s_cont_lbl[32];
static uint8_t  s_loop_is_switch[32];
static int      s_loop_sp;

/* Per-function user goto labels */
static UserLabel s_user_lbls[64];
static uint32_t  s_user_lbl_count;
static uint32_t  s_static_local_seq;

static GlobalInit s_glob_inits[MAX_GLOB_INITS];
static uint32_t s_glob_init_count;

const GlobalInit *cf_global_initializers(uint32_t *count) {
    *count = s_glob_init_count;
    return s_glob_inits;
}

/* ============================================================================
 * Token & Type Utilities
 * ============================================================================ */
static inline Token *cur_tok(void) { return &g_cf.tokens[s_pos]; }
static inline uint16_t peek_kind(void) { return g_cf.tokens[s_pos].kind; }
static inline uint32_t cur_line(void) { return g_cf.tokens[s_pos].line; }

/* Preserve the name widths used by parser lookups and exported symbols. */
enum {
    SHORT_NAME_MAX = sizeof(g_cf.globals[0].name) - 1,
    LINK_NAME_MAX = sizeof(g_cf.cores[0].name) - 1
};

static inline CfStr tok_text(const Token *t) {
    return cf_str(g_cf.pp_buf + t->val, t->len);
}

static inline CfStr tok_name(const Token *t) {
    return cf_str_clip(tok_text(t), SHORT_NAME_MAX);
}

static inline CfStr tok_link_name(const Token *t) {
    return cf_str_clip(tok_text(t), LINK_NAME_MAX);
}

static bool tok_is_ident_eq(const Token *t, CfStr name) {
    return t->kind == TOK_IDENT && cf_str_eq(tok_text(t), name);
}

static void expect_tok(uint16_t kind, const char *what) {
    if (peek_kind() != kind) {
        cf_die((int)cur_line(), "expected %s", what);
    }
    s_pos++;
}

static CType make_type(uint8_t base) {
    CType t;
    memset(&t, 0, sizeof(t));
    t.base = base;
    return t;
}

static CType ptr_to(CType t) {
    if (t.is_array) {
        if (t.ptr_to_arr) {
            /* T(**)[N]: one more pointer over the same shape */
            t.ptr_depth++;
            return t;
        }
        t.is_array = 0;
        t.array_len = 0;
        t.ptr_to_arr = 0;
        if (t.inner_len > 0) {
            /* Decaying T[M][N] yields the row pointer T(*)[N], not T*: the
             * row shape survives so a second subscript can chain through it. */
            t.is_array = 1;
            t.array_len = t.inner_len;
            t.inner_len = 0;
            t.ptr_to_arr = 1;
        }
    }
    t.ptr_depth++;
    return t;
}

static CType deref_type(CType t) {
    if (t.is_array) {
        /* Pointer-to-array T(*)[M][N]: the pointer level peels off and the
         * array shape survives (deref(int(*)[4]) == int[4]). */
        if (t.ptr_to_arr && t.ptr_depth > 0) {
            t.ptr_depth--;
            t.ptr_to_arr = 0;
            return t;
        }
        /* Plain array object T[M][N] -> element T[N]; T[M] -> T. The pointer
         * depth belongs to the element (array of fn ptrs, array of T*). */
        t.is_array = 0;
        t.array_len = 0;
        t.ptr_to_arr = 0;
        if (t.inner_len > 0) {
            t.is_array = 1;
            t.array_len = t.inner_len;
            t.inner_len = 0;
        }
        return t;
    }
    if (t.ptr_depth > 0) {
        t.ptr_depth--;
        return t;
    }
    cf_die((int)cur_line(), "cannot dereference non-pointer type");
    return t;
}

/* &arr yields pointer-to-array (T(*)[N]), &scalar is T*. */
static CType addr_of_type(CType t) {
    if (t.is_array && t.ptr_depth == 0) {
        t.ptr_depth++;
        t.ptr_to_arr = 1;
        return t;
    }
    if (t.is_array) {          /* &rowptr: one more pointer over the shape */
        t.ptr_depth++;
        return t;
    }
    return ptr_to(t);
}

/* Apply `name[len][inner]` to a declared type. For a plain base the first dim
 * is array_len and the second becomes inner_len (T[M][N]); for a typedef'd
 * array base (Row m[3], Row == int[4]) the new dim wraps the existing shape. */
static void decl_apply_dims(CType *ty, uint32_t alen) {
    if (ty->is_array && ty->array_len > 0) {
        if (ty->inner_len > 0) cf_die((int)cur_line(), "more than two array dimensions");
        ty->inner_len = ty->array_len;
        ty->array_len = alen;
        return;
    }
    ty->is_array = 1;
    ty->array_len = alen;
}

static void decl_apply_inner(CType *ty, uint32_t ilen) {
    if (ty->inner_len > 0) cf_die((int)cur_line(), "more than two array dimensions");
    ty->inner_len = ilen;
}

uint32_t cf_type_align(CType t) {
    if (t.is_array && t.ptr_to_arr) return 8;   /* T(*)[N] is a pointer */
    if (t.is_array) {
        CType elem = deref_type(t);
        return cf_type_align(elem);
    }
    if (t.ptr_depth > 0) return 8;
    switch (t.base) {
    case TY_VOID: case TY_BOOL: case TY_I8: case TY_U8: return 1;
    case TY_I16:  case TY_U16: return 2;
    case TY_I32:  case TY_U32: case TY_F32: return 4;
    case TY_I64:  case TY_U64: case TY_F64: return 8;
    default:
        if (t.base >= TY_STRUCT_BASE) {
            uint32_t sid = (uint32_t)(t.base - TY_STRUCT_BASE);
            if (sid < g_cf.struct_count && g_cf.structs[sid].align > 0) {
                return g_cf.structs[sid].align;
            }
        }
        return 8;
    }
}

uint32_t cf_type_size(CType t) {
    if (t.is_array && t.ptr_to_arr) return 8;   /* T(*)[N] is a pointer */
    if (t.is_array) {
        CType elem = deref_type(t);
        /* 64-bit intermediate: `int big[0x40000000]` used to wrap to 0 in
         * uint32_t arithmetic, which then passed the data-arena check and the
         * stack-frame sizing, and the JIT'd program wrote straight past both. */
        uint64_t total = (uint64_t)t.array_len * (uint64_t)cf_type_size(elem);
        if (total > 0xFFFFFFFFu)
            cf_die(0, "type is too large (%llu bytes)", (unsigned long long)total);
        return (uint32_t)total;
    }
    if (t.ptr_depth > 0) return 8;
    switch (t.base) {
    case TY_VOID: return 1;
    case TY_BOOL: case TY_I8: case TY_U8: return 1;
    case TY_I16:  case TY_U16: return 2;
    case TY_I32:  case TY_U32: case TY_F32: return 4;
    case TY_I64:  case TY_U64: case TY_F64: return 8;
    default:
        if (t.base >= TY_STRUCT_BASE) {
            uint32_t sid = (uint32_t)(t.base - TY_STRUCT_BASE);
            if (sid < g_cf.struct_count) return g_cf.structs[sid].size;
        }
        return 8;
    }
}

static uint8_t type_to_mem_kind(CType t) {
    if (t.ptr_depth > 0) return MEM_I64;
    switch (t.base) {
    case TY_BOOL: case TY_U8: return MEM_U8;
    case TY_I8:   return MEM_I8;
    case TY_I16:  return MEM_I16;
    case TY_U16:  return MEM_U16;
    case TY_I32:  return MEM_I32;
    case TY_U32:  return MEM_U32;
    case TY_I64:  case TY_U64: return MEM_I64;
    case TY_F32:  return MEM_F32;
    case TY_F64:  return MEM_F64;
    default:      return MEM_I64;
    }
}

static uint8_t type_wire_flags(CType t) {
    if (ty_is_f32(t))   return FLAG_FLOAT | FLAG_F32;
    if (ty_is_float(t)) return FLAG_FLOAT;
    return 0;
}

static uint8_t size_to_scale(uint32_t sz) {
    if (sz == 1) return 0;
    if (sz == 2) return 1;
    if (sz == 4) return 2;
    if (sz == 8) return 3;
    return 0xFF;
}

/* Names live in pp_buf, static literals, or stable metadata for this TU.
 * Buckets list entries newest first. The last match preserves the first
 * declaration when a name occurs twice (as with some enum constants).
 */
#define SYM_HASH_BUCKETS 4096
#define SYM_HASH_MAX     MAX_ENUMS

typedef struct {
    uint16_t head[SYM_HASH_BUCKETS]; /* entry index + 1, or zero */
    uint16_t next[SYM_HASH_MAX];
    CfStr    names[SYM_HASH_MAX];
} SymIndex;

typedef enum {
    SYM_TYPEDEF, SYM_STRUCT, SYM_ENUM, SYM_GLOBAL, SYM_CORE, SYM_EXTERN, SYM_COUNT
} SymKind;

static SymIndex s_symbols[SYM_COUNT];

static void sym_index_clear_all(void) {
    for (int i = 0; i < SYM_COUNT; i++)
        memset(s_symbols[i].head, 0, sizeof(s_symbols[i].head));
}

static void sym_index_add(SymKind kind, uint32_t id, CfStr name) {
    if (id >= SYM_HASH_MAX) cf_die(0, "symbol index overflow");
    SymIndex *ix = &s_symbols[kind];
    uint32_t b = cf_str_hash(name) & (SYM_HASH_BUCKETS - 1);
    ix->names[id] = name;
    ix->next[id] = ix->head[b];
    ix->head[b] = (uint16_t)(id + 1);
}

static int find_symbol(SymKind kind, CfStr name) {
    const SymIndex *ix = &s_symbols[kind];
    int found = -1;
    for (uint16_t e = ix->head[cf_str_hash(name) & (SYM_HASH_BUCKETS - 1)];
         e; e = ix->next[e - 1]) {
        if (cf_str_eq(ix->names[e - 1], name)) found = e - 1;
    }
    if (kind == SYM_GLOBAL && found >= 0) return (int)cf_global_definition((uint32_t)found);
    return found;
}

static CfStr symbol_name(SymKind kind, uint32_t id) {
    return s_symbols[kind].names[id];
}

static void add_typedef(CfStr name, CType t) {
    int idx = find_symbol(SYM_TYPEDEF, name);
    if (idx < 0) {
        if (s_typedef_count >= MAX_TYPEDEFS) cf_die((int)cur_line(), "too many typedefs");
        idx = (int)s_typedef_count++;
        sym_index_add(SYM_TYPEDEF, idx, name);
    }
    s_typedefs[idx] = t;
}

static int find_field(const StructDef *sd, CfStr name) {
    for (uint16_t i = 0; i < sd->num_fields; i++) {
        if (cf_str_eq(sd->fields[i].name, name)) return i;
    }
    return -1;
}

static int find_local(CfStr name) {
    for (int i = (int)s_local_count - 1; i >= 0; i--) {
        if (cf_str_eq(s_locals[i].name, name)) return i;
    }
    return -1;
}

static bool is_escaped_name(CfStr name) {
    for (uint32_t i = 0; i < s_escaped_count; i++) {
        if (cf_str_eq(s_escaped_names[i], name)) return true;
    }
    return false;
}

/* ============================================================================
 * Netlist Node Emission Helpers
 * ============================================================================ */
static uint16_t emit_node(uint8_t op, uint8_t flags, uint8_t aux,
                          uint16_t in0, uint16_t in1, uint16_t in2, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES) {
        cf_die((int)cur_line(), "netlist node overflow (max %d)", MAX_NODES);
    }
    uint16_t id = (uint16_t)g_cf.node_count++;
    Node *n = &g_cf.nodes[id];
    n->op    = op;
    n->flags = flags;
    n->reg   = REG_NONE;
    n->aux   = aux;
    n->in0   = in0;
    n->in1   = in1;
    n->in2   = in2;
    n->next  = 0;
    n->imm   = imm;
    return id;
}

static uint32_t add_const_val(int64_t val) {
    if (g_cf.const_count >= MAX_CONSTS) {
        cf_die((int)cur_line(), "constant pool overflow (max %d)", MAX_CONSTS);
    }
    uint32_t idx = g_cf.const_count++;
    g_cf.consts[idx] = val;
    return idx;
}

static uint16_t emit_const_int(int64_t val) {
    uint8_t fl = FLAG_PURE | (val >= 0 ? FLAG_NONNEG : 0);
    return emit_node(OP_CONST, fl, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)add_const_val(val));
}

static uint16_t emit_const_f64(int64_t bits) {
    return emit_node(OP_CONST, FLAG_PURE | FLAG_FLOAT, 0,
                     WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)add_const_val(bits));
}

static uint16_t emit_const_f32(float f) {
    uint32_t bits = 0;
    memcpy(&bits, &f, 4);
    return emit_node(OP_CONST, FLAG_PURE | FLAG_FLOAT | FLAG_F32, 0,
                     WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)add_const_val((int64_t)(uint64_t)bits));
}

static uint32_t alloc_label(void) {
    if (g_cf.label_count >= MAX_LABELS) {
        cf_die((int)cur_line(), "label table overflow");
    }
    return g_cf.label_count++;
}

static void emit_label(uint32_t lbl) {
    emit_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl);
}

/* ============================================================================
 * Flip-Flop SSA Wire Tracking (Latch & Invalidate at CFG Boundaries)
 * ============================================================================ */
static void flush_dirty_flops(void) {
    for (uint32_t i = 0; i < s_local_count; i++) {
        if (!s_locals[i].on_stack) {
            uint16_t slot = s_locals[i].slot;
            if (s_var_dirty[slot] && s_var_wire[slot] != WIRE_NONE) {
                uint8_t fl = s_cur_core->flop_is_fp[slot]
                           ? (FLAG_FLOAT | (s_cur_core->flop_is_f32[slot] ? FLAG_F32 : 0))
                           : 0;
                emit_node(OP_FFLOP_WR, fl, 0, s_var_wire[slot], WIRE_NONE, WIRE_NONE, (int32_t)slot);
                s_var_dirty[slot] = 0;
            }
        }
    }
}

static void flush_and_invalidate_flops(void) {
    flush_dirty_flops();
    for (uint32_t i = 0; i < MAX_LOCALS; i++) {
        s_var_wire[i]  = WIRE_NONE;
        s_var_dirty[i] = 0;
    }
}

static uint16_t read_flop(uint16_t slot) {
    if (s_var_wire[slot] != WIRE_NONE) {
        return s_var_wire[slot];
    }
    uint8_t fl = FLAG_PURE;
    if (s_cur_core->flop_is_fp[slot]) {
        fl |= FLAG_FLOAT;
        if (s_cur_core->flop_is_f32[slot]) fl |= FLAG_F32;
    }
    uint16_t w = emit_node(OP_FFLOP_RD, fl, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)slot);
    s_var_wire[slot] = w;
    return w;
}

static void write_flop(uint16_t slot, uint16_t wire) {
    s_var_wire[slot]  = wire;
    s_var_dirty[slot] = 1;
}

/* ============================================================================
 * Type Conversion / Coercion Helpers
 * ============================================================================ */
static uint16_t coerce_wire(uint16_t w, CType from, CType to) {
    if (from.ptr_depth > 0 || from.is_array) {
        if (to.ptr_depth > 0 || to.is_array) return w;
        if (to.base == TY_BOOL) {
            uint16_t z = emit_const_int(0);
            return emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, w, z, WIRE_NONE, 0);
        }
        if (ty_is_float(to)) {
            return emit_node(OP_UTOF, FLAG_PURE | type_wire_flags(to), 0, w, WIRE_NONE, WIRE_NONE, 0);
        }
        return w;
    }
    if (to.ptr_depth > 0 || to.is_array) {
        if (ty_is_float(from)) {
            return emit_node(OP_FTOU, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
        }
        return w;
    }

    bool f_flt = ty_is_float(from);
    bool t_flt = ty_is_float(to);

    if (f_flt && t_flt) {
        if (from.base == TY_F32 && to.base == TY_F64) {
            return emit_node(OP_F32_TO_F64, FLAG_PURE | FLAG_FLOAT, 0, w, WIRE_NONE, WIRE_NONE, 0);
        }
        if (from.base == TY_F64 && to.base == TY_F32) {
            return emit_node(OP_F64_TO_F32, FLAG_PURE | FLAG_FLOAT | FLAG_F32, 0, w, WIRE_NONE, WIRE_NONE, 0);
        }
        return w;
    }
    if (!f_flt && t_flt) {
        uint8_t op = ty_is_unsigned(from) ? OP_UTOF : OP_ITOF;
        return emit_node(op, FLAG_PURE | type_wire_flags(to), 0, w, WIRE_NONE, WIRE_NONE, 0);
    }
    if (f_flt && !t_flt) {
        if (to.base == TY_BOOL) {
            uint16_t z = ty_is_f32(from) ? emit_const_f32(0.0f) : emit_const_f64(0);
            return emit_node(OP_FCMP, FLAG_PURE | FLAG_BOOL | (ty_is_f32(from) ? FLAG_F32 : 0),
                             CC_NE, w, z, WIRE_NONE, 0);
        }
        uint8_t op = ty_is_unsigned(to) ? OP_FTOU : OP_FTOI;
        uint16_t iw = emit_node(op, FLAG_PURE | (ty_is_f32(from) ? FLAG_F32 : 0), 0, w, WIRE_NONE, WIRE_NONE, 0);
        if (to.base == TY_I8)  return emit_node(OP_SXTB, FLAG_PURE, 0, iw, WIRE_NONE, WIRE_NONE, 0);
        if (to.base == TY_U8)  return emit_node(OP_UXTB, FLAG_PURE | FLAG_NONNEG, 0, iw, WIRE_NONE, WIRE_NONE, 0);
        if (to.base == TY_I16) return emit_node(OP_SXTH, FLAG_PURE, 0, iw, WIRE_NONE, WIRE_NONE, 0);
        if (to.base == TY_U16) return emit_node(OP_UXTH, FLAG_PURE | FLAG_NONNEG, 0, iw, WIRE_NONE, WIRE_NONE, 0);
        if (to.base == TY_I32) return emit_node(OP_SXTW, FLAG_PURE, 0, iw, WIRE_NONE, WIRE_NONE, 0);
        if (to.base == TY_U32) return emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, iw, WIRE_NONE, WIRE_NONE, 0);
        return iw;
    }

    /* Int -> Int conversions */
    if (from.base == to.base) return w;
    if (to.base == TY_BOOL) {
        uint16_t z = emit_const_int(0);
        return emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, w, z, WIRE_NONE, 0);
    }
    switch (to.base) {
    case TY_I8:  return emit_node(OP_SXTB, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
    case TY_U8:  return emit_node(OP_UXTB, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
    case TY_I16: return emit_node(OP_SXTH, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
    case TY_U16: return emit_node(OP_UXTH, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
    case TY_I32: return emit_node(OP_SXTW, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
    case TY_U32: return emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
    case TY_I64:
    case TY_U64:
        /* Ensure 32-bit unsigned promoted properly if coming from narrow/signed */
        if (from.base == TY_U32) return emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        if (from.base == TY_I32) return emit_node(OP_SXTW, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
        if (from.base == TY_U16) return emit_node(OP_UXTH, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        if (from.base == TY_I16) return emit_node(OP_SXTH, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
        if (from.base == TY_U8)  return emit_node(OP_UXTB, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        if (from.base == TY_I8)  return emit_node(OP_SXTB, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
        return w;
    default:
        return w;
    }
}

static CType usual_arith_type(CType a, CType b) {
    if (a.base == TY_F64 || b.base == TY_F64) return make_type(TY_F64);
    if (a.base == TY_F32 || b.base == TY_F32) return make_type(TY_F32);
    if (a.base == TY_U64 || b.base == TY_U64) return make_type(TY_U64);
    if (a.base == TY_I64 || b.base == TY_I64) return make_type(TY_I64);
    if (a.base == TY_U32 || b.base == TY_U32) return make_type(TY_U32);
    return make_type(TY_I32);
}

/* ============================================================================
 * Constant Expression Parser (Array Sizes, Enum Values, Case Labels, Globals)
 * ============================================================================ */
static bool is_type_start(uint32_t pos);
static void parse_typedef_decl(void);
static CType parse_type_name(void);
static int64_t parse_const_expr(void);

static int64_t parse_const_primary(void) {
    Token *t = cur_tok();
    if (t->kind == TOK_INT || t->kind == TOK_CHAR) { s_pos++; return t->val; }
    if (t->kind == TOK_KW_TRUE)  { s_pos++; return 1; }
    if (t->kind == TOK_KW_FALSE || t->kind == TOK_KW_NULL) { s_pos++; return 0; }
    if (t->kind == TOK_FLOAT) {
        s_pos++;
        double dv = 0.0;
        memcpy(&dv, &t->val, 8);
        return (int64_t)dv;
    }
    if (t->kind == TOK_IDENT) {
        CfStr name = tok_name(t);
        int e = find_symbol(SYM_ENUM, name);
        if (e >= 0) { s_pos++; return s_enums[e]; }
        cf_die((int)t->line, "non-constant identifier '%.*s' in constant expression", CF_STR_FMT(name));
    }
    if (t->kind == TOK_KW_SIZEOF) {
        s_pos++;
        bool paren = (peek_kind() == TOK_LPAREN);
        if (paren) s_pos++;
        int64_t sz;
        if (is_type_start(s_pos)) {
            CType ty = parse_type_name();
            sz = (int64_t)cf_type_size(ty);
        } else if (peek_kind() == TOK_STR) {
            /* sizeof("literal") == bytes including the NUL */
            Token *st = cur_tok();
            s_pos++;
            sz = (int64_t)st->len + 1;
        } else if (peek_kind() == TOK_STAR) {
            s_pos++;
            if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected identifier after sizeof *");
            CfStr nm = tok_name(cur_tok());
            s_pos++;
            int gi = find_symbol(SYM_GLOBAL, nm);
            if (gi < 0) cf_die((int)cur_line(), "non-constant identifier '%.*s' in sizeof", CF_STR_FMT(nm));
            sz = (int64_t)cf_type_size(deref_type(g_cf.globals[gi].type));
        } else if (peek_kind() == TOK_IDENT) {
            /* sizeof(global array) is the classic arrlen idiom in constant
             * initializers, e.g. Doom's menu tables. */
            CfStr nm = tok_name(cur_tok());
            s_pos++;
            int gi = find_symbol(SYM_GLOBAL, nm);
            if (gi < 0) cf_die((int)cur_line(), "non-constant identifier '%.*s' in sizeof", CF_STR_FMT(nm));
            sz = (int64_t)cf_type_size(g_cf.globals[gi].type);
        } else {
            cf_die((int)cur_line(), "expected expression after sizeof");
            return 0;
        }
        if (paren) expect_tok(TOK_RPAREN, "')' after sizeof");
        return sz;
    }
    if (t->kind == TOK_LPAREN) {
        s_pos++;
        if (is_type_start(s_pos)) {
            CType ty = parse_type_name();
            expect_tok(TOK_RPAREN, "')'");
            int64_t v = parse_const_primary();
            if (ty.base == TY_U32) return (int64_t)(uint32_t)v;
            if (ty.base == TY_I32) return (int64_t)(int32_t)v;
            return v;
        }
        int64_t v = parse_const_expr();
        expect_tok(TOK_RPAREN, "')'");
        return v;
    }
    if (t->kind == TOK_MINUS) { s_pos++; return -parse_const_primary(); }
    if (t->kind == TOK_PLUS)  { s_pos++; return +parse_const_primary(); }
    if (t->kind == TOK_TILDE) { s_pos++; return ~parse_const_primary(); }
    if (t->kind == TOK_BANG)  { s_pos++; return !parse_const_primary(); }
    cf_die((int)t->line, "expected constant expression");
    return 0;
}

static int64_t parse_const_mul(void) {
    int64_t v = parse_const_primary();
    while (peek_kind() == TOK_STAR || peek_kind() == TOK_SLASH || peek_kind() == TOK_PERCENT) {
        uint16_t op = peek_kind(); s_pos++;
        int64_t r = parse_const_primary();
        if (op == TOK_STAR) v *= r;
        else if (op == TOK_SLASH) v = (r != 0) ? (v / r) : 0;
        else v = (r != 0) ? (v % r) : 0;
    }
    return v;
}

static int64_t parse_const_add(void) {
    int64_t v = parse_const_mul();
    while (peek_kind() == TOK_PLUS || peek_kind() == TOK_MINUS) {
        uint16_t op = peek_kind(); s_pos++;
        int64_t r = parse_const_mul();
        v = (op == TOK_PLUS) ? (v + r) : (v - r);
    }
    return v;
}

static int64_t parse_const_shift(void) {
    int64_t v = parse_const_add();
    while (peek_kind() == TOK_LSHIFT || peek_kind() == TOK_RSHIFT) {
        uint16_t op = peek_kind(); s_pos++;
        int64_t r = parse_const_add();
        v = (op == TOK_LSHIFT) ? (v << r) : (v >> r);
    }
    return v;
}

static int64_t parse_const_bit(void) {
    int64_t v = parse_const_shift();
    while (peek_kind() == TOK_AMP || peek_kind() == TOK_CARET || peek_kind() == TOK_PIPE) {
        uint16_t op = peek_kind(); s_pos++;
        int64_t r = parse_const_shift();
        if (op == TOK_AMP) v &= r;
        else if (op == TOK_CARET) v ^= r;
        else v |= r;
    }
    return v;
}

static int64_t parse_const_expr(void) {
    return parse_const_bit();
}

/* ============================================================================
 * Type Specifier & Declarator Parsing
 * ============================================================================ */
static bool is_type_start(uint32_t pos) {
    uint16_t k = g_cf.tokens[pos].kind;
    switch (k) {
    case TOK_KW_VOID: case TOK_KW_BOOL: case TOK_KW_CHAR: case TOK_KW_SHORT:
    case TOK_KW_INT: case TOK_KW_LONG: case TOK_KW_SIGNED: case TOK_KW_UNSIGNED:
    case TOK_KW_FLOAT: case TOK_KW_DOUBLE: case TOK_KW_STRUCT: case TOK_KW_UNION:
    case TOK_KW_ENUM: case TOK_KW_CONST: case TOK_KW_STATIC: case TOK_KW_EXTERN:
    case TOK_KW_INLINE: case TOK_KW_RESTRICT: case TOK_KW_VOLATILE:
    case TOK_KW_REGISTER:
        return true;
    case TOK_IDENT: {
        CfStr name = tok_name(&g_cf.tokens[pos]);
        return find_symbol(SYM_TYPEDEF, name) >= 0;
    }
    default:
        return false;
    }
}

static CType parse_type_spec(bool *out_is_extern, bool *out_is_static);

static uint8_t register_fn_sig(FnSig sig) {
    for (uint32_t i = 0; i < g_cf.fn_sig_count; i++) {
        if (memcmp(&g_cf.fn_sigs[i], &sig, sizeof(FnSig)) == 0) {
            return (uint8_t)(i + 1);
        }
    }
    if (g_cf.fn_sig_count >= MAX_FN_SIGS) cf_die((int)cur_line(), "too many function pointer signatures");
    uint32_t id = g_cf.fn_sig_count++;
    g_cf.fn_sigs[id] = sig;
    return (uint8_t)(id + 1);
}

static bool is_fn_ptr_declarator(void) {
    return peek_kind() == TOK_LPAREN && g_cf.tokens[s_pos + 1].kind == TOK_STAR;
}

/* Parses `(*[name][ [N] ])(param_types...)` after return type specifier + return stars */
static bool try_parse_fn_ptr_decl(CType ret_ty, CfStr *out_name, size_t max_len, CType *out_ty) {
    if (!is_fn_ptr_declarator()) return false;
    s_pos += 2; /* skip '(' '*' */
    while (peek_kind() == TOK_KW_CONST || peek_kind() == TOK_KW_RESTRICT || peek_kind() == TOK_STAR) {
        s_pos++;
    }
    if (out_name) *out_name = (CfStr){0};
    if (peek_kind() == TOK_IDENT) {
        if (out_name) *out_name = cf_str_clip(tok_text(cur_tok()), max_len);
        s_pos++;
    }
    uint8_t  is_arr = 0;
    uint32_t arr_len = 0;
    if (peek_kind() == TOK_LBRACK) {
        s_pos++;
        arr_len = (peek_kind() == TOK_RBRACK) ? 0 : (uint32_t)parse_const_expr();
        expect_tok(TOK_RBRACK, "']' in function pointer array");
        is_arr = 1;
    }
    expect_tok(TOK_RPAREN, "')' in function pointer declarator");
    if (!is_arr && peek_kind() == TOK_LBRACK) {
        /* int (*p)[4]  or  int (*p)[3][4]: pointer-to-array declarator. */
        s_pos++;
        uint32_t n1 = (peek_kind() == TOK_RBRACK) ? 0 : (uint32_t)parse_const_expr();
        expect_tok(TOK_RBRACK, "']' in pointer-to-array declarator");
        uint32_t n2 = 0;
        if (peek_kind() == TOK_LBRACK) {
            s_pos++;
            n2 = (peek_kind() == TOK_RBRACK) ? 0 : (uint32_t)parse_const_expr();
            expect_tok(TOK_RBRACK, "']' in pointer-to-array declarator");
        }
        if (n1 == 0)
            cf_die((int)cur_line(), "pointer to array needs a size: int (*p)[4]");
        CType at = ret_ty;
        at.is_array   = 1;
        at.ptr_to_arr = 1;
        at.array_len  = n1;
        at.inner_len  = n2;
        at.ptr_depth  = (uint8_t)(ret_ty.ptr_depth + 1);
        at.fn_sig     = 0;
        *out_ty = at;
        return true;
    }
    expect_tok(TOK_LPAREN, "'(' for function pointer parameters");

    FnSig sig;
    memset(&sig, 0, sizeof(sig));
    sig.ret_type = ret_ty;
    if (peek_kind() == TOK_KW_VOID && g_cf.tokens[s_pos + 1].kind == TOK_RPAREN) {
        s_pos++;
    } else if (peek_kind() != TOK_RPAREN) {
        for (;;) {
            if (peek_kind() == TOK_ELLIPSIS) { sig.is_variadic = 1; s_pos++; break; }
            CType pt = parse_type_spec(NULL, NULL);
            while (peek_kind() == TOK_STAR) {
                s_pos++;
                pt.ptr_depth++;
                while (peek_kind() == TOK_KW_CONST || peek_kind() == TOK_KW_RESTRICT) s_pos++;
            }
            if (is_fn_ptr_declarator()) {
                CType fpt;
                try_parse_fn_ptr_decl(pt, NULL, 0, &fpt);
                pt = fpt;
            } else {
                if (peek_kind() == TOK_IDENT) s_pos++;
                if (peek_kind() == TOK_LBRACK) {
                    s_pos++;
                    if (peek_kind() != TOK_RBRACK) (void)parse_const_expr();
                    expect_tok(TOK_RBRACK, "']'");
                    if (peek_kind() == TOK_LBRACK) {
                        s_pos++;
                        uint32_t n2 = (peek_kind() == TOK_RBRACK)
                                      ? 0 : (uint32_t)parse_const_expr();
                        expect_tok(TOK_RBRACK, "']'");
                        if (n2 == 0)
                            cf_die((int)cur_line(),
                                   "array parameter needs an inner size: int m[][4]");
                        pt.is_array  = 1;
                        pt.array_len = n2;
                        pt.inner_len = 0;
                    }
                    pt.ptr_depth++;
                }
            }
            if (sig.num_params < 16) sig.param_types[sig.num_params++] = pt;
            if (peek_kind() == TOK_COMMA) { s_pos++; continue; }
            break;
        }
    }
    expect_tok(TOK_RPAREN, "')' after function pointer parameters");

    CType ft;
    memset(&ft, 0, sizeof(ft));
    ft.base      = TY_VOID;
    ft.ptr_depth = 1;
    ft.is_array  = is_arr;
    ft.array_len = arr_len;
    ft.fn_sig    = register_fn_sig(sig);
    *out_ty = ft;
    return true;
}

static void parse_struct_body(int sid, bool is_union) {
    StructDef *sd = &g_cf.structs[sid];
    sd->num_fields = 0;
    sd->size  = 0;
    sd->align = 1;
    uint32_t off = 0;
    uint32_t max_sz = 0;

    expect_tok(TOK_LBRACE, "'{' in struct/union");
    while (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
        CType fbase = parse_type_spec(NULL, NULL);
        for (;;) {
            CType ft = fbase;
            while (peek_kind() == TOK_STAR) {
                s_pos++;
                ft.ptr_depth++;
                while (peek_kind() == TOK_KW_CONST || peek_kind() == TOK_KW_RESTRICT) s_pos++;
            }
            CfStr fname;
            if (is_fn_ptr_declarator()) {
                CType fpt;
                try_parse_fn_ptr_decl(ft, &fname, SHORT_NAME_MAX, &fpt);
                ft = fpt;
            } else {
                if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected struct/union field name");
                fname = tok_name(cur_tok());
                s_pos++;
                if (peek_kind() == TOK_LBRACK) {
                    s_pos++;
                    uint32_t alen = (uint32_t)parse_const_expr();
                    expect_tok(TOK_RBRACK, "']'");
                    decl_apply_dims(&ft, alen);
                    if (peek_kind() == TOK_LBRACK) {
                        s_pos++;
                        decl_apply_inner(&ft, (uint32_t)parse_const_expr());
                        expect_tok(TOK_RBRACK, "']'");
                    }
                }
            }
            if (sd->num_fields >= MAX_STRUCT_FIELDS) cf_die((int)cur_line(), "too many struct/union fields");
            uint32_t fa = cf_type_align(ft);
            uint32_t fs = cf_type_size(ft);
            if (fa > sd->align) sd->align = fa;
            StructField *sf = &sd->fields[sd->num_fields++];
            sf->name = fname;
            sf->type = ft;
            if (is_union) {
                sf->offset = 0;
                if (fs > max_sz) max_sz = fs;
            } else {
                off = (off + fa - 1) & ~(fa - 1);
                sf->offset = off;
                off += fs;
            }

            if (peek_kind() == TOK_COMMA) { s_pos++; continue; }
            break;
        }
        expect_tok(TOK_SEMI, "';' after struct/union field");
    }
    expect_tok(TOK_RBRACE, "'}' after struct/union body");
    uint32_t raw_sz = is_union ? max_sz : off;
    sd->size = (raw_sz + sd->align - 1) & ~(sd->align - 1);
    if (sd->size == 0) sd->size = 1;
    sd->defined = 1;
}

static void parse_enum_body(void) {
    expect_tok(TOK_LBRACE, "'{' in enum");
    int64_t next_val = 0;
    while (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
        /* `true`, `false` and `NULL` are lexed as keywords, but C allows them
         * as ordinary identifiers -- real code does `enum { false, true }`
         * (Doom's doomtype.h does exactly that). Accept them as constant
         * names; the keyword's val/len still point at the source text. */
        uint16_t nk = peek_kind();
        if (nk != TOK_IDENT && nk != TOK_KW_TRUE && nk != TOK_KW_FALSE && nk != TOK_KW_NULL)
            cf_die((int)cur_line(), "expected enum constant");
        CfStr ename = tok_name(cur_tok());
        s_pos++;
        if (peek_kind() == TOK_ASSIGN) {
            s_pos++;
            next_val = parse_const_expr();
        }
        if (s_enum_count >= MAX_ENUMS) cf_die((int)cur_line(), "too many enum constants");
        sym_index_add(SYM_ENUM, s_enum_count, ename);
        s_enums[s_enum_count++] = next_val++;
        if (peek_kind() == TOK_COMMA) s_pos++;
    }
    expect_tok(TOK_RBRACE, "'}' after enum");
}

static CType parse_type_spec(bool *out_is_extern, bool *out_is_static) {
    if (out_is_extern) *out_is_extern = false;
    if (out_is_static) *out_is_static = false;

    bool is_unsigned = false, is_signed = false;
    int  long_cnt = 0;
    bool is_short = false, is_char = false, is_int = false;
    bool is_void = false, is_bool = false, is_float = false, is_double = false;
    bool got_base = false;
    CType res = make_type(TY_I32);

    for (;;) {
        uint16_t k = peek_kind();
        if (k == TOK_KW_CONST || k == TOK_KW_INLINE || k == TOK_KW_RESTRICT || k == TOK_KW_VOLATILE ||
            k == TOK_KW_REGISTER) {
            s_pos++;
            continue;
        }
        if (k == TOK_KW_EXTERN) { if (out_is_extern) *out_is_extern = true; s_pos++; continue; }
        if (k == TOK_KW_STATIC) { if (out_is_static) *out_is_static = true; s_pos++; continue; }
        if (k == TOK_KW_UNSIGNED) { is_unsigned = true; got_base = true; s_pos++; continue; }
        if (k == TOK_KW_SIGNED)   { is_signed   = true; got_base = true; s_pos++; continue; }
        if (k == TOK_KW_SHORT)    { is_short    = true; got_base = true; s_pos++; continue; }
        if (k == TOK_KW_LONG)     { long_cnt++;         got_base = true; s_pos++; continue; }
        if (k == TOK_KW_CHAR)     { is_char     = true; got_base = true; s_pos++; continue; }
        if (k == TOK_KW_INT)      { is_int      = true; got_base = true; s_pos++; continue; }
        if (k == TOK_KW_VOID)     { is_void     = true; got_base = true; s_pos++; continue; }
        if (k == TOK_KW_BOOL)     { is_bool     = true; got_base = true; s_pos++; continue; }
        if (k == TOK_KW_FLOAT)    { is_float    = true; got_base = true; s_pos++; continue; }
        if (k == TOK_KW_DOUBLE)   { is_double   = true; got_base = true; s_pos++; continue; }

        if ((k == TOK_KW_STRUCT || k == TOK_KW_UNION) && !got_base) {
            bool is_union = (k == TOK_KW_UNION);
            s_pos++;
            char anon_name[48];
            CfStr sname;
            if (peek_kind() == TOK_IDENT) {
                sname = tok_name(cur_tok());
                s_pos++;
            } else {
                int len = snprintf(anon_name, sizeof(anon_name),
                                   is_union ? "__anon_union_%u" : "__anon_struct_%u", g_cf.struct_count);
                sname = cf_str(anon_name, (size_t)len);
            }
            int sid = find_symbol(SYM_STRUCT, sname);
            if (sid < 0) {
                if (g_cf.struct_count >= MAX_STRUCTS) cf_die((int)cur_line(), "too many structs/unions");
                sid = (int)g_cf.struct_count++;
                memset(&g_cf.structs[sid], 0, sizeof(StructDef));
                sym_index_add(SYM_STRUCT, sid, cf_str_terminate(g_cf.structs[sid].name, sname));
            }
            if (peek_kind() == TOK_LBRACE) {
                parse_struct_body(sid, is_union);
            }
            return make_type((uint8_t)(TY_STRUCT_BASE + sid));
        }

        if (k == TOK_KW_ENUM && !got_base) {
            s_pos++;
            if (peek_kind() == TOK_IDENT) s_pos++;
            if (peek_kind() == TOK_LBRACE) parse_enum_body();
            return make_type(TY_I32);
        }

        if (k == TOK_IDENT && !got_base) {
            CfStr name = tok_name(cur_tok());
            int td = find_symbol(SYM_TYPEDEF, name);
            if (td >= 0) {
                s_pos++;
                return s_typedefs[td];
            }
        }
        break;
    }

    (void)is_signed; (void)is_int;
    if (!got_base) {
        cf_die((int)cur_line(), "expected type specifier");
    }
    if (is_void)        res = make_type(TY_VOID);
    else if (is_bool)   res = make_type(TY_BOOL);
    else if (is_float)  res = make_type(TY_F32);
    else if (is_double) res = make_type(TY_F64);
    else if (is_char)   res = make_type(is_unsigned ? TY_U8 : TY_I8);
    else if (is_short)  res = make_type(is_unsigned ? TY_U16 : TY_I16);
    else if (long_cnt >= 1) res = make_type(is_unsigned ? TY_U64 : TY_I64);
    else                res = make_type(is_unsigned ? TY_U32 : TY_I32);
    return res;
}

static CType parse_type_name(void) {
    CType t = parse_type_spec(NULL, NULL);
    while (peek_kind() == TOK_STAR) {
        s_pos++;
        t.ptr_depth++;
        while (peek_kind() == TOK_KW_CONST || peek_kind() == TOK_KW_RESTRICT) s_pos++;
    }
    if (is_fn_ptr_declarator()) {
        CType fpt;
        try_parse_fn_ptr_decl(t, NULL, 0, &fpt);
        return fpt;
    }
    return t;
}

/* ============================================================================
 * Expression & LValue Synthesis
 * ============================================================================ */
static ExprVal synth_expr(void);
static ExprVal synth_assign(void);
static ExprVal synth_cond(void);
static ExprVal synth_unary(void);
static void    synth_stmt(void);

static uint16_t emit_mem_load(LVal lv) {
    uint8_t mk = type_to_mem_kind(lv.type);
    uint8_t fl = FLAG_PURE | type_wire_flags(lv.type);
    if (mk == MEM_U8 || mk == MEM_U16 || mk == MEM_U32) fl |= FLAG_NONNEG;
    return emit_node(OP_MEM_LD, fl, MEM_AUX(mk, lv.scale),
                     lv.addr_wire, lv.idx_wire, WIRE_NONE, lv.offset);
}

static void emit_mem_store(LVal lv, uint16_t val_wire) {
    uint8_t mk = type_to_mem_kind(lv.type);
    uint8_t fl = type_wire_flags(lv.type);
    emit_node(OP_MEM_ST, fl, MEM_AUX(mk, lv.scale),
              lv.addr_wire, lv.idx_wire, val_wire, lv.offset);
}

static uint16_t lval_address(LVal lv) {
    if (lv.kind != LV_MEM) {
        cf_die((int)cur_line(), "cannot take address of non-memory expression");
    }
    uint16_t addr = lv.addr_wire;
    if (lv.idx_wire != WIRE_NONE) {
        uint16_t scaled = lv.idx_wire;
        if (lv.scale > 0) {
            scaled = emit_node(OP_SHL_IMM, FLAG_PURE, lv.scale, lv.idx_wire, WIRE_NONE, WIRE_NONE, 0);
        }
        addr = emit_node(OP_ADD, FLAG_PURE, 0, addr, scaled, WIRE_NONE, 0);
    }
    if (lv.offset != 0) {
        uint16_t c = emit_const_int(lv.offset);
        addr = emit_node(OP_ADD, FLAG_PURE, 0, addr, c, WIRE_NONE, 0);
    }
    return addr;
}

static void emit_struct_copy(uint16_t dst_addr, uint16_t src_addr, uint32_t bytes) {
    uint32_t off = 0;
    while (off + 8 <= bytes) {
        uint16_t v = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_I64, 0),
                               src_addr, WIRE_NONE, WIRE_NONE, (int32_t)off);
        emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0),
                  dst_addr, WIRE_NONE, v, (int32_t)off);
        off += 8;
    }
    while (off + 4 <= bytes) {
        uint16_t v = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_U32, 0),
                               src_addr, WIRE_NONE, WIRE_NONE, (int32_t)off);
        emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U32, 0),
                  dst_addr, WIRE_NONE, v, (int32_t)off);
        off += 4;
    }
    while (off < bytes) {
        uint16_t v = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_U8, 0),
                               src_addr, WIRE_NONE, WIRE_NONE, (int32_t)off);
        emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0),
                  dst_addr, WIRE_NONE, v, (int32_t)off);
        off += 1;
    }
}

static ExprVal lval_to_rval(LVal lv) {
    ExprVal ev;
    ev.type = lv.type;
    if (lv.kind == LV_FLOP) {
        ev.wire = read_flop((uint16_t)lv.slot);
        return ev;
    }
    if ((lv.type.is_array && !lv.type.ptr_to_arr) || ty_is_struct(lv.type)) {
        /* Array objects decay to address (ptr_to keeps the row shape for 2-D
         * arrays: T[M][N] decays to T(*)[N], so a second subscript chains
         * through it); structs pass around by address internally. A pointer to
         * array (ptr_to_arr) is an ordinary 8-byte pointer value, loaded. */
        ev.wire = lval_address(lv);
        if (lv.type.is_array) {
            ev.type = ptr_to(lv.type);
        }
        return ev;
    }
    ev.wire = emit_mem_load(lv);
    return ev;
}

static ExprVal synth_call_by_name(CfStr name, uint32_t line);

/* Parse postfix / primary returning either LVal (if out_lv != NULL and lvalue) or ExprVal */
static CType fn_ptr_type_for_core(int cid) {
    const IPCore *c = &g_cf.cores[cid];
    FnSig sig;
    memset(&sig, 0, sizeof(sig));
    sig.ret_type    = c->ret_type;
    sig.num_params  = c->num_params;
    sig.is_variadic = c->is_variadic;
    for (uint8_t i = 0; i < c->num_params; i++) sig.param_types[i] = c->param_types[i];
    CType ft;
    memset(&ft, 0, sizeof(ft));
    ft.base      = TY_VOID;
    ft.ptr_depth = 1;
    ft.fn_sig    = register_fn_sig(sig);
    return ft;
}

static CType fn_ptr_type_for_extern(int eid) {
    const ExternFn *ef = &g_cf.externs[eid];
    FnSig sig;
    memset(&sig, 0, sizeof(sig));
    sig.ret_type    = ef->ret_type;
    sig.num_params  = ef->num_params;
    sig.is_variadic = ef->is_variadic;
    for (uint8_t i = 0; i < ef->num_params; i++) sig.param_types[i] = ef->param_types[i];
    CType ft;
    memset(&ft, 0, sizeof(ft));
    ft.base      = TY_VOID;
    ft.ptr_depth = 1;
    ft.fn_sig    = register_fn_sig(sig);
    return ft;
}

/* C99 requires an argument count that exactly matches the prototype.  A
 * mismatch used to pass silently: the missing register kept whatever the caller
 * last left there, so `f(1)` for `int f(int, int)` read a garbage second
 * argument, and an extra argument was simply dropped.
 *
 * `num_params == 0` is deliberately left alone: `int f()` is an *unspecified*
 * parameter list in C99 (not a zero-argument one) and calling it with arguments
 * is legal, so we cannot tell a prototype from an old-style declaration.
 * Variadic callees only get the lower-bound check. */
static void check_call_arity(int line, CfStr name, unsigned nargs,
                             uint8_t num_params, bool variadic) {
    if (num_params == 0) return;
    if (variadic) {
        if (nargs < (unsigned)num_params)
            cf_die(line, "'%.*s' expects at least %u argument(s), got %u",
                   CF_STR_FMT(name), (unsigned)num_params, nargs);
        return;
    }
    if (nargs != (unsigned)num_params)
        cf_die(line, "'%.*s' expects %u argument(s), got %u",
               CF_STR_FMT(name), (unsigned)num_params, nargs);
}

/* An extern or indirect call's result is only defined in the low bits of x0 for
 * types narrower than 64 bits -- the AAPCS64/SysV upper bits are unspecified,
 * and real callees genuinely differ: Darwin's strcmp returns -1 as a full
 * 64-bit -1 while ASan's interceptor zero-extends it, so `strcmp("abc","abd")
 * < 0` used to answer differently depending only on which strcmp got bound.
 * CFabric compared the raw wire, so normalise it to the declared width.
 * 64-bit integers, pointers, floats, void and struct returns are left alone. */
static uint16_t normalize_call_result(uint16_t w, CType t) {
    if (t.base == TY_VOID && t.ptr_depth == 0) return w;
    if (ty_is_float(t) || ty_is_struct(t)) return w;
    if (t.ptr_depth > 0 || t.is_array) return w;
    if (cf_type_size(t) >= 8) return w;
    return emit_node(ty_is_unsigned(t) ? OP_UXTW : OP_SXTW,
                     FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
}

static ExprVal synth_indirect_call(ExprVal fn_ev, uint32_t line) {
    expect_tok(TOK_LPAREN, "'('");
    if (fn_ev.type.fn_sig == 0) {
        cf_die((int)line, "called object is not a function or function pointer");
    }
    const FnSig *sig = &g_cf.fn_sigs[fn_ev.type.fn_sig - 1];
    ExprVal args[MAX_CALL_ARGS];
    uint16_t nargs = 0;
    if (peek_kind() != TOK_RPAREN) {
        for (;;) {
            if (nargs >= MAX_CALL_ARGS) cf_die((int)line, "too many call arguments (max %d)", MAX_CALL_ARGS);
            args[nargs++] = synth_assign();
            if (peek_kind() == TOK_COMMA) { s_pos++; continue; }
            break;
        }
    }
    expect_tok(TOK_RPAREN, "')'");
    check_call_arity((int)line, CF_STR_LIT("indirect call"), (unsigned)nargs,
                     sig->num_params, sig->is_variadic != 0);
    uint16_t coerced[MAX_CALL_ARGS];
    CType    ptys[MAX_CALL_ARGS];
    bool     is_vas[MAX_CALL_ARGS];
    for (uint8_t i = 0; i < nargs; i++) {
        is_vas[i] = sig->is_variadic && (i >= sig->num_params);
        if (!is_vas[i] && i < sig->num_params) {
            ptys[i] = sig->param_types[i];
        } else {
            ptys[i] = args[i].type;
            if (ty_is_f32(ptys[i])) ptys[i] = make_type(TY_F64);
            else if (!ty_is_float(ptys[i]) && !ty_is_ptr_or_arr(ptys[i]) && cf_type_size(ptys[i]) < 4) {
                ptys[i] = make_type(TY_I32);
            }
        }
        coerced[i] = coerce_wire(args[i].wire, args[i].type, ptys[i]);
    }
    uint8_t int_idx = 0, fp_idx = 0;
    uint16_t vararg_cnt = 0;
    for (uint8_t i = 0; i < nargs; i++) {
        uint8_t fl = type_wire_flags(ptys[i]);
        uint8_t ridx = (fl & FLAG_FLOAT) ? fp_idx++ : int_idx++;
        uint16_t an = emit_node(OP_ARG, fl, ridx, coerced[i], WIRE_NONE, WIRE_NONE, 0);
        g_cf.nodes[an].next = is_vas[i] ? vararg_cnt++ : 0xFFFFu;
    }
    uint8_t rfl = type_wire_flags(sig->ret_type);
    uint16_t call_w = emit_node(OP_CALL_IND, rfl, (uint8_t)((fp_idx << 4) | (int_idx & 0xF)),
                                fn_ev.wire, WIRE_NONE, WIRE_NONE, 0);
    g_cf.nodes[call_w].next = vararg_cnt;
    /* imm: declared return kind (0 void, 1 int/ptr, 2 f64, 3 f32). Backends
     * that need an exact callee signature (Wasm call_indirect) use it; the
     * fixed-register backends ignore it. */
    g_cf.nodes[call_w].imm = (sig->ret_type.base == TY_VOID) ? 0
                           : ty_is_f32(sig->ret_type) ? 3
                           : ty_is_float(sig->ret_type) ? 2 : 1;
    ExprVal r = { normalize_call_result(call_w, sig->ret_type), sig->ret_type };
    return r;
}

static ExprVal synth_postfix(LVal *out_lv);

/* Index of the ')' that closes the '(' at `lp`, or 0 if unbalanced. */
static uint32_t paren_group_close(uint32_t lp) {
    int depth = 0;
    for (uint32_t q = lp; q < g_cf.tok_count; q++) {
        uint16_t tk = g_cf.tokens[q].kind;
        if (tk == TOK_LPAREN) depth++;
        else if (tk == TOK_RPAREN && --depth == 0) return q;
    }
    return 0;
}

/* Is the parenthesised group at `lp` a lone lvalue chain -- `(*p)`, `(s.f)`,
 * `(a[i])`?  C99 6.3.2.1: parentheses do not change an expression's value
 * category, so `(*p)++` is legal even though CFabric only reports lvalue-ness
 * for unparenthesised postfix forms.
 *
 * Deliberately narrow: casts (`(T)x`) and anything that is not a single postfix
 * chain are rejected, which keeps them on the ordinary expression path they have
 * always used.  Inside `[...]` any tokens are fine. */
static bool paren_group_is_lvalue(uint32_t lp) {
    /* `(T)x` is a cast: keep the ordinary expression reading. */
    if (lp + 1 >= g_cf.tok_count) return false;
    if (is_type_start(lp + 1)) return false;

    /* Accept exactly one postfix chain: `*`s, a name, then `.`/`->`/`[...]`.
     * An allow-list rather than a list of operators to reject -- the first
     * attempt enumerated operators and promptly missed `<<`, which made
     * `(1 << 10)` look like an lvalue.  Inside `[...]` anything goes. */
    bool expect_operand = true;    /* at the start of the chain, or after '*' */
    int  bracket = 0;
    for (uint32_t q = lp + 1; q < g_cf.tok_count; q++) {
        uint16_t tk = g_cf.tokens[q].kind;
        if (bracket > 0) {
            if (tk == TOK_LBRACK) bracket++;
            else if (tk == TOK_RBRACK) bracket--;
            else if (tk == TOK_LPAREN || tk == TOK_RPAREN) return false;
            continue;
        }
        if (tk == TOK_RPAREN) return !expect_operand;
        if (expect_operand) {
            if (tk == TOK_STAR) continue;              /* dereference */
            if (tk == TOK_IDENT) { expect_operand = false; continue; }
            return false;
        }
        if (tk == TOK_DOT || tk == TOK_ARROW) { expect_operand = true; continue; }
        if (tk == TOK_LBRACK) { bracket = 1; continue; }
        return false;
    }
    return false;
}

/* Parse `( <postfix chain> )` and return its value, reporting the lvalue when
 * the group really is one (out_lv->kind stays LV_NONE otherwise).  The caller
 * checks paren_group_is_lvalue() first, so this never re-parses.
 *
 * The dereference case has to mirror what the ordinary `*` operator does rather
 * than invent a memory lvalue: `(*fp)` on a function pointer is still a function
 * designator (C99 6.3.2.3), and for struct/array operands `*p` yields the
 * *address*, not a load.  Fabricating an LV_MEM there emitted a wild load
 * (SIGBUS on tests/programs/13) and an extra address node elsewhere. */
static ExprVal synth_paren_lvalue(LVal *out_lv) {
    expect_tok(TOK_LPAREN, "'('");
    out_lv->kind     = LV_NONE;
    out_lv->idx_wire = WIRE_NONE;

    ExprVal ev;
    if (peek_kind() == TOK_STAR) {
        s_pos++;
        ExprVal p = synth_unary();
        CType dt = deref_type(p.type);
        if (p.type.fn_sig > 0 && !p.type.is_array) {
            ev = p;                                  /* (*fp) == fp */
        } else {
            out_lv->kind      = LV_MEM;
            out_lv->addr_wire = p.wire;
            out_lv->idx_wire  = WIRE_NONE;
            out_lv->offset    = 0;
            out_lv->scale     = 0;
            out_lv->type      = dt;
            if (ty_is_struct(dt) || dt.is_array) {
                ev.wire = p.wire;                    /* address, as `*` does */
                ev.type = dt;
            } else {
                ev = lval_to_rval(*out_lv);
            }
        }
    } else {
        ev = synth_postfix(out_lv);
    }

    expect_tok(TOK_RPAREN, "')'");
    return ev;
}

static ExprVal synth_postfix(LVal *out_lv) {
    if (out_lv) out_lv->kind = LV_NONE;
    Token *t = cur_tok();
    ExprVal ev = { WIRE_NONE, make_type(TY_I32) };
    LVal lv;
    memset(&lv, 0, sizeof(lv));
    lv.kind = LV_NONE;
    lv.idx_wire = WIRE_NONE;

    if (t->kind == TOK_INT) {
        s_pos++;
        ev.wire = emit_const_int(t->val);
        bool u = (t->len & 1) != 0;
        bool l = (t->len & 2) != 0;
        if (l || t->val > 2147483647LL || t->val < -2147483648LL) {
            ev.type = make_type(u ? TY_U64 : TY_I64);
        } else {
            ev.type = make_type(u ? TY_U32 : TY_I32);
        }
    } else if (t->kind == TOK_CHAR) {
        s_pos++;
        ev.wire = emit_const_int(t->val);
        ev.type = make_type(TY_I32);
    } else if (t->kind == TOK_KW_TRUE) {
        s_pos++;
        ev.wire = emit_const_int(1);
        ev.type = make_type(TY_BOOL);
    } else if (t->kind == TOK_KW_FALSE) {
        s_pos++;
        ev.wire = emit_const_int(0);
        ev.type = make_type(TY_BOOL);
    } else if (t->kind == TOK_KW_NULL) {
        s_pos++;
        ev.wire = emit_const_int(0);
        ev.type = ptr_to(make_type(TY_VOID));
    } else if (t->kind == TOK_FLOAT) {
        s_pos++;
        if (t->len == 1) {
            double dv = 0.0;
            memcpy(&dv, &t->val, 8);
            ev.wire = emit_const_f32((float)dv);
            ev.type = make_type(TY_F32);
        } else {
            ev.wire = emit_const_f64(t->val);
            ev.type = make_type(TY_F64);
        }
    } else if (t->kind == TOK_STR) {
        s_pos++;
        ev.wire = emit_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)t->val);
        ev.type = ptr_to(make_type(TY_I8));
    } else if (t->kind == TOK_LPAREN) {
        /* `(*p)++` / `(a[i])--`: C99 6.3.2.1 says parentheses do not change the
         * value category, but only re-read the group as an lvalue when an
         * increment follows it -- a general "keep the lvalue" reading changes the
         * node stream for ordinary `(x) |= y` code (+64 B on the Doom link), and
         * the operators that need an lvalue handle the other cases themselves. */
        uint32_t close = paren_group_close(s_pos);
        if (close && paren_group_is_lvalue(s_pos) &&
            (g_cf.tokens[close + 1].kind == TOK_INC ||
             g_cf.tokens[close + 1].kind == TOK_DEC)) {
            ev = synth_paren_lvalue(&lv);
        } else {
            s_pos++;
            ev = synth_expr();
            expect_tok(TOK_RPAREN, "')'");
        }
    } else if (t->kind == TOK_IDENT) {
        CfStr name = tok_link_name(t);
        uint32_t line = t->line;
        s_pos++;

        int li = find_local(name);
        int gi = (li < 0) ? find_symbol(SYM_GLOBAL, name) : -1;
        /* An `extern` *variable* of function-pointer type is not a function:
         * `colfunc()` must load the pointer and call through it (indirect),
         * not emit a direct call to the symbol.  In link mode the symbol
         * exists as a data symbol, so a direct call would jump into .data. */
        int xe = (li < 0 && gi < 0) ? find_symbol(SYM_EXTERN, name) : -1;
        bool name_is_extern_var = (xe >= 0 && g_cf.externs[xe].is_var);
        if (peek_kind() == TOK_LPAREN && li < 0 && gi < 0 && !name_is_extern_var) {
            ev = synth_call_by_name(name, line);
        } else {
            if (li >= 0) {
                LocalVar *v = &s_locals[li];
                if (v->global_idx >= 0) {
                    GlobalVar *g = &g_cf.globals[v->global_idx];
                    lv.kind      = LV_MEM;
                    lv.addr_wire = emit_node(OP_GLOB_ADDR, FLAG_PURE, 0,
                                             WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)g->data_off);
                    lv.idx_wire  = WIRE_NONE;
                    lv.offset    = 0;
                    lv.scale     = 0;
                    lv.type      = g->type;
                } else if (v->on_stack) {
                    lv.kind      = LV_MEM;
                    lv.addr_wire = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                             WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)v->stack_off);
                    lv.idx_wire  = WIRE_NONE;
                    lv.offset    = 0;
                    lv.scale     = 0;
                    lv.type      = v->type;
                } else {
                    lv.kind = LV_FLOP;
                    lv.slot = v->slot;
                    lv.type = v->type;
                }
            } else if (gi >= 0) {
                GlobalVar *g = &g_cf.globals[gi];
                lv.kind      = LV_MEM;
                lv.addr_wire = emit_node(OP_GLOB_ADDR, FLAG_PURE, 0,
                                         WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)g->data_off);
                lv.idx_wire  = WIRE_NONE;
                lv.offset    = 0;
                lv.scale     = 0;
                lv.type      = g->type;
            } else {
                int ei = find_symbol(SYM_ENUM, name);
                if (ei >= 0) {
                    ev.wire = emit_const_int(s_enums[ei]);
                    ev.type = make_type(TY_I32);
                } else {
                    int cid = find_symbol(SYM_CORE, name);
                    if (cid >= 0) {
                        ev.wire = emit_node(OP_CORE_ADDR, FLAG_PURE, 0,
                                            WIRE_NONE, WIRE_NONE, WIRE_NONE, cid);
                        ev.type = fn_ptr_type_for_core(cid);
                    } else {
                        int xid = find_symbol(SYM_EXTERN, name);
                        if (xid >= 0 && g_cf.externs[xid].is_var) {
                            /* extern object: its address comes from dlsym, and
                             * it is a real lvalue, so `x = 1` works too. */
                            CType vt = g_cf.externs[xid].ret_type;
                            lv.kind      = LV_MEM;
                            lv.addr_wire = emit_node(OP_CORE_ADDR, FLAG_PURE, 1,
                                                     WIRE_NONE, WIRE_NONE, WIRE_NONE, xid);
                            lv.idx_wire  = WIRE_NONE;
                            lv.offset    = 0;
                            lv.scale     = 0;
                            lv.type      = vt;
                        } else if (xid >= 0) {
                            ev.wire = emit_node(OP_CORE_ADDR, FLAG_PURE, 1,
                                                WIRE_NONE, WIRE_NONE, WIRE_NONE, xid);
                            ev.type = fn_ptr_type_for_extern(xid);
                        } else {
                            cf_die((int)line, "undeclared identifier '%.*s'", CF_STR_FMT(name));
                        }
                    }
                }
            }
        }
    } else {
        cf_die((int)t->line, "unexpected token in expression");
    }

    /* Postfix suffixes: [idx], .field, ->field, ++, -- */
    for (;;) {
        uint16_t k = peek_kind();
        if (k == TOK_LBRACK) {
            s_pos++;
            ExprVal base_ev = (lv.kind != LV_NONE) ? lval_to_rval(lv) : ev;
            if (!ty_is_ptr_or_arr(base_ev.type)) {
                cf_die((int)cur_line(), "subscripted value is not a pointer or array");
            }
            CType elem_ty = deref_type(base_ev.type);
            ExprVal idx_ev = synth_expr();
            expect_tok(TOK_RBRACK, "']'");
            uint16_t idx_w = (idx_ev.type.ptr_depth == 0 && !idx_ev.type.is_array &&
                              (idx_ev.type.base == TY_I32 || idx_ev.type.base == TY_I64))
                             ? idx_ev.wire
                             : coerce_wire(idx_ev.wire, idx_ev.type, make_type(TY_I64));

            uint32_t esz = cf_type_size(elem_ty);
            uint8_t sc = size_to_scale(esz);
            lv.kind   = LV_MEM;
            lv.offset = 0;
            lv.type   = elem_ty;
            if (sc != 0xFF) {
                lv.addr_wire = base_ev.wire;
                lv.idx_wire  = idx_w;
                lv.scale     = sc;
            } else {
                uint16_t sc_c = emit_const_int((int64_t)esz);
                uint16_t boff = emit_node(OP_MUL, FLAG_PURE, 0, idx_w, sc_c, WIRE_NONE, 0);
                lv.addr_wire = emit_node(OP_ADD, FLAG_PURE, 0, base_ev.wire, boff, WIRE_NONE, 0);
                lv.idx_wire  = WIRE_NONE;
                lv.scale     = 0;
            }
            ev.wire = WIRE_NONE;
            continue;
        }
        if (k == TOK_DOT || k == TOK_ARROW) {
            s_pos++;
            uint16_t base_addr;
            CType st_ty;
            if (k == TOK_DOT) {
                if (lv.kind == LV_MEM) {
                    base_addr = lval_address(lv);
                    st_ty = lv.type;
                } else {
                    base_addr = ev.wire;
                    st_ty = ev.type;
                }
            } else {
                ExprVal pev = (lv.kind != LV_NONE) ? lval_to_rval(lv) : ev;
                base_addr = pev.wire;
                st_ty = deref_type(pev.type);
            }
            if (!ty_is_struct(st_ty)) {
                cf_die((int)cur_line(), "member access on non-struct type");
            }
            if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected field name");
            CfStr fname = tok_name(cur_tok());
            s_pos++;

            StructDef *sd = &g_cf.structs[st_ty.base - TY_STRUCT_BASE];
            int fi = find_field(sd, fname);
            if (fi < 0) {
                if (getenv("CF_JIT_TRACE")) {
                    fprintf(stderr, "[field] sid=%u name=%s num_fields=%u:",
                            (unsigned)(st_ty.base - TY_STRUCT_BASE), sd->name,
                            (unsigned)sd->num_fields);
                    for (uint16_t i = 0; i < sd->num_fields; i++)
                        fprintf(stderr, " %.*s@%u", CF_STR_FMT(sd->fields[i].name),
                                (unsigned)sd->fields[i].offset);
                    fprintf(stderr, "\n");
                }
                cf_die((int)cur_line(), "struct '%s' has no field '%.*s'", sd->name, CF_STR_FMT(fname));
            }

            lv.kind      = LV_MEM;
            lv.addr_wire = base_addr;
            lv.idx_wire  = WIRE_NONE;
            lv.offset    = (int32_t)sd->fields[fi].offset;
            lv.scale     = 0;
            lv.type      = sd->fields[fi].type;
            ev.wire      = WIRE_NONE;
            continue;
        }
        if (k == TOK_INC || k == TOK_DEC) {
            s_pos++;
            if (lv.kind == LV_NONE) cf_die((int)cur_line(), "lvalue required for postfix ++/--");
            ExprVal old_v = lval_to_rval(lv);
            uint16_t next_w;
            if (ty_is_float(lv.type)) {
                uint16_t one = ty_is_f32(lv.type) ? emit_const_f32(1.0f) : emit_const_f64(0x3FF0000000000000LL);
                next_w = emit_node(k == TOK_INC ? OP_FADD : OP_FSUB, FLAG_PURE | type_wire_flags(lv.type),
                                   0, old_v.wire, one, WIRE_NONE, 0);
            } else {
                int64_t step = (lv.type.ptr_depth > 0) ? (int64_t)cf_type_size(deref_type(lv.type)) : 1;
                uint16_t one = emit_const_int(step);
                next_w = emit_node(k == TOK_INC ? OP_ADD : OP_SUB, FLAG_PURE, 0, old_v.wire, one, WIRE_NONE, 0);
                if (lv.type.ptr_depth == 0 && lv.type.base != TY_I32 && lv.type.base != TY_I64 && lv.type.base != TY_U64) {
                    next_w = coerce_wire(next_w, make_type(TY_I64), lv.type);
                }
            }
            if (lv.kind == LV_FLOP) write_flop((uint16_t)lv.slot, next_w);
            else emit_mem_store(lv, next_w);
            lv.kind = LV_NONE;
            ev = old_v;
            continue;
        }
        if (k == TOK_LPAREN) {
            ExprVal fn_ev = (lv.kind != LV_NONE) ? lval_to_rval(lv) : ev;
            lv.kind = LV_NONE;
            ev = synth_indirect_call(fn_ev, cur_line());
            continue;
        }
        break;
    }

    if (out_lv && lv.kind != LV_NONE) {
        *out_lv = lv;
        ev.type = lv.type;
        return ev;
    }
    if (lv.kind != LV_NONE) {
        return lval_to_rval(lv);
    }
    return ev;
}

static ExprVal synth_call_by_name(CfStr name, uint32_t line) {
    expect_tok(TOK_LPAREN, "'('");

    /* ---- C99 varargs (ARM64/Darwin: variadic args live contiguously on the
     * caller's stack, and va_list is a pointer that walks them) ---- */
    if (cf_str_eq(name, CF_STR_LIT("va_start")) || cf_str_eq(name, CF_STR_LIT("va_arg")) ||
        cf_str_eq(name, CF_STR_LIT("va_end")) || cf_str_eq(name, CF_STR_LIT("va_copy"))) {
        if (!s_cur_core || !s_cur_core->is_variadic) {
            cf_die((int)line, "'%.*s' used in a non-variadic function", CF_STR_FMT(name));
        }
        LVal ap_lv;
        ap_lv.kind = LV_NONE;
        synth_postfix(&ap_lv);
        if (ap_lv.kind == LV_NONE || !ty_is_ptr_or_arr(ap_lv.type)) {
            cf_die((int)line, "%.*s: first argument must be a va_list", CF_STR_FMT(name));
        }

        if (cf_str_eq(name, CF_STR_LIT("va_start"))) {
            /* Skip the last named parameter; the ABI base is what matters. */
            if (peek_kind() == TOK_COMMA) {
                s_pos++;
                (void)synth_assign();
            }
            expect_tok(TOK_RPAREN, "')' after va_start");
            uint32_t named_gp = 0;
            for (uint8_t i = 0; i < s_cur_core->num_params; i++) {
                if (!ty_is_float(s_cur_core->param_types[i])) named_gp++;
            }
            int32_t named_stack = (named_gp > 8) ? (int32_t)((named_gp - 8) * 8) : 0;
            uint16_t base = emit_node(OP_VA_BASE, FLAG_PURE, 0,
                                      WIRE_NONE, WIRE_NONE, WIRE_NONE, named_stack);
            if (ap_lv.kind == LV_FLOP) write_flop((uint16_t)ap_lv.slot, base);
            else emit_mem_store(ap_lv, base);
            ExprVal r = { emit_const_int(0), make_type(TY_VOID) };
            return r;
        }
        if (cf_str_eq(name, CF_STR_LIT("va_end"))) {
            expect_tok(TOK_RPAREN, "')' after va_end");
            ExprVal r = { emit_const_int(0), make_type(TY_VOID) };
            return r;
        }
        if (cf_str_eq(name, CF_STR_LIT("va_copy"))) {
            /* va_copy(dest, src): the first argument is the destination. */
            expect_tok(TOK_COMMA, "','");
            LVal src_lv;
            src_lv.kind = LV_NONE;
            synth_postfix(&src_lv);
            if (src_lv.kind == LV_NONE) cf_die((int)line, "va_copy: second argument must be a va_list");
            ExprVal src = lval_to_rval(src_lv);
            if (ap_lv.kind == LV_FLOP) write_flop((uint16_t)ap_lv.slot, src.wire);
            else emit_mem_store(ap_lv, src.wire);
            expect_tok(TOK_RPAREN, "')' after va_copy");
            ExprVal r = { emit_const_int(0), make_type(TY_VOID) };
            return r;
        }
        /* va_arg(ap, T): load T at ap, then advance by one 8-byte slot. */
        expect_tok(TOK_COMMA, "',' before the va_arg type");
        CType ty = parse_type_name();
        while (peek_kind() == TOK_STAR) { s_pos++; ty.ptr_depth++; }
        expect_tok(TOK_RPAREN, "')' after va_arg");
        ExprVal cur = lval_to_rval(ap_lv);
        LVal val_lv = { LV_MEM, 0, cur.wire, WIRE_NONE, 0, 0, ty };
        uint16_t val = emit_mem_load(val_lv);
        uint16_t eight = emit_const_int(8);
        uint16_t next = emit_node(OP_ADD, FLAG_PURE, 0, cur.wire, eight, WIRE_NONE, 0);
        if (ap_lv.kind == LV_FLOP) write_flop((uint16_t)ap_lv.slot, next);
        else emit_mem_store(ap_lv, next);
        ExprVal r = { val, ty };
        return r;
    }

    /* Hardware Math & Bare-Metal Built-in Intrinsics */
    if (cf_str_eq(name, CF_STR_LIT("sqrt")) || cf_str_eq(name, CF_STR_LIT("sqrtf"))) {
        bool f32 = name.len == sizeof("sqrtf") - 1;
        CType ty = make_type(f32 ? TY_F32 : TY_F64);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, ty);
        ExprVal r = { emit_node(OP_FSQRT, FLAG_PURE | type_wire_flags(ty), 0, w, WIRE_NONE, WIRE_NONE, 0), ty };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("fabs")) || cf_str_eq(name, CF_STR_LIT("fabsf"))) {
        bool f32 = name.len == sizeof("fabsf") - 1;
        CType ty = make_type(f32 ? TY_F32 : TY_F64);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, ty);
        ExprVal r = { emit_node(OP_FABS, FLAG_PURE | type_wire_flags(ty), 0, w, WIRE_NONE, WIRE_NONE, 0), ty };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("floor")) || cf_str_eq(name, CF_STR_LIT("floorf"))) {
        bool f32 = name.len == sizeof("floorf") - 1;
        CType ty = make_type(f32 ? TY_F32 : TY_F64);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, ty);
        ExprVal r = { emit_node(OP_FFLOOR, FLAG_PURE | type_wire_flags(ty), 0, w, WIRE_NONE, WIRE_NONE, 0), ty };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("fmin")) || cf_str_eq(name, CF_STR_LIT("fminf")) ||
        cf_str_eq(name, CF_STR_LIT("fmax")) || cf_str_eq(name, CF_STR_LIT("fmaxf"))) {
        bool f32 = name.len == sizeof("fminf") - 1;
        bool is_max = (name.ptr[2] == 'a');
        CType ty = make_type(f32 ? TY_F32 : TY_F64);
        ExprVal a = synth_assign(); expect_tok(TOK_COMMA, "','");
        ExprVal b = synth_assign(); expect_tok(TOK_RPAREN, "')'");
        uint16_t wa = coerce_wire(a.wire, a.type, ty);
        uint16_t wb = coerce_wire(b.wire, b.type, ty);
        ExprVal r = { emit_node(is_max ? OP_FMAX : OP_FMIN, FLAG_PURE | type_wire_flags(ty), 0,
                                wa, wb, WIRE_NONE, 0), ty };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_popcount")) || cf_str_eq(name, CF_STR_LIT("__builtin_popcountl")) ||
        cf_str_eq(name, CF_STR_LIT("__builtin_popcountll"))) {
        bool is32 = (name.len == sizeof("__builtin_popcount") - 1);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, make_type(is32 ? TY_U32 : TY_U64));
        if (is32) w = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        ExprVal r = { emit_node(OP_POPCNT, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0),
                      make_type(TY_I32) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_ctz")) || cf_str_eq(name, CF_STR_LIT("__builtin_ctzl")) ||
        cf_str_eq(name, CF_STR_LIT("__builtin_ctzll"))) {
        bool is32 = (name.len == sizeof("__builtin_ctz") - 1);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, make_type(is32 ? TY_U32 : TY_U64));
        if (is32) w = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        ExprVal r = { emit_node(OP_CTZ, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0),
                      make_type(TY_I32) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("abs")) || cf_str_eq(name, CF_STR_LIT("llabs"))) {
        CType ty = make_type(name.ptr[0] == 'l' ? TY_I64 : TY_I32);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, ty);
        ExprVal r = { emit_node(OP_ABS, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0), ty };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("mmio_read8")) || cf_str_eq(name, CF_STR_LIT("mmio_read32")) || cf_str_eq(name, CF_STR_LIT("mmio_read64"))) {
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint8_t op = (name.ptr[9] == '8') ? OP_PEEK8 : (name.ptr[9] == '3' ? OP_PEEK32 : OP_PEEK64);
        CType ty   = make_type((name.ptr[9] == '8') ? TY_U8 : (name.ptr[9] == '3' ? TY_U32 : TY_U64));
        ExprVal r  = { emit_node(op, FLAG_NONNEG, 0, a.wire, WIRE_NONE, WIRE_NONE, 0), ty };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("mmio_write8")) || cf_str_eq(name, CF_STR_LIT("mmio_write32")) || cf_str_eq(name, CF_STR_LIT("mmio_write64"))) {
        ExprVal a = synth_assign(); expect_tok(TOK_COMMA, "','");
        ExprVal v = synth_assign(); expect_tok(TOK_RPAREN, "')'");
        uint8_t op = (name.ptr[10] == '8') ? OP_POKE8 : (name.ptr[10] == '3' ? OP_POKE32 : OP_POKE64);
        emit_node(op, 0, 0, a.wire, v.wire, WIRE_NONE, 0);
        ExprVal r = { emit_const_int(0), make_type(TY_VOID) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("io_inb"))) {
        ExprVal p = synth_assign(); expect_tok(TOK_RPAREN, "')'");
        ExprVal r = { emit_node(OP_INB, FLAG_NONNEG, 0, p.wire, WIRE_NONE, WIRE_NONE, 0), make_type(TY_U8) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("io_outb")) || cf_str_eq(name, CF_STR_LIT("io_outw"))) {
        ExprVal p = synth_assign(); expect_tok(TOK_COMMA, "','");
        ExprVal v = synth_assign(); expect_tok(TOK_RPAREN, "')'");
        emit_node(name.ptr[6] == 'b' ? OP_OUTB : OP_OUTW, 0, 0, p.wire, v.wire, WIRE_NONE, 0);
        ExprVal r = { emit_const_int(0), make_type(TY_VOID) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("timer_ticks"))) {
        expect_tok(TOK_RPAREN, "')'");
        ExprVal r = { emit_node(OP_TIMER_TICKS, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0), make_type(TY_U64) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("timer_freq"))) {
        expect_tok(TOK_RPAREN, "')'");
        ExprVal r = { emit_node(OP_TIMER_FREQ, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0), make_type(TY_U64) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("cpu_wfi"))) {
        expect_tok(TOK_RPAREN, "')'");
        emit_node(OP_WFI, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        ExprVal r = { emit_const_int(0), make_type(TY_VOID) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("cpu_poweroff"))) {
        expect_tok(TOK_RPAREN, "')'");
        emit_node(OP_POWEROFF, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        ExprVal r = { emit_const_int(0), make_type(TY_VOID) };
        return r;
    }

    /* Evaluate argument expressions first (so all OP_ARG nodes are contiguous!) */
    ExprVal args[MAX_CALL_ARGS];
    uint8_t nargs = 0;
    if (peek_kind() != TOK_RPAREN) {
        for (;;) {
            if (nargs >= MAX_CALL_ARGS) cf_die((int)line, "too many call arguments (max %d)", MAX_CALL_ARGS);
            args[nargs++] = synth_assign();
            if (peek_kind() == TOK_COMMA) { s_pos++; continue; }
            break;
        }
    }
    expect_tok(TOK_RPAREN, "')'");

    /* Check internal IP Core first, then Extern C FFI */
    int cid = find_symbol(SYM_CORE, name);
    if (cid >= 0) {
        IPCore *cal = &g_cf.cores[cid];
        check_call_arity((int)line, name, (unsigned)nargs,
                         cal->num_params, cal->is_variadic != 0);
        uint16_t coerced[MAX_CALL_ARGS];
        CType    ptys[MAX_CALL_ARGS];
        for (uint8_t i = 0; i < nargs; i++) {
            ptys[i]    = (i < cal->num_params) ? cal->param_types[i] : args[i].type;
            coerced[i] = coerce_wire(args[i].wire, args[i].type, ptys[i]);
        }
        uint8_t int_idx = 0, fp_idx = 0;
        uint16_t vararg_cnt = 0;
        for (uint8_t i = 0; i < nargs; i++) {
            uint8_t fl = type_wire_flags(ptys[i]);
            uint8_t ridx = (fl & FLAG_FLOAT) ? fp_idx++ : int_idx++;
            bool is_va = cal->is_variadic && (i >= cal->num_params);
            uint16_t an = emit_node(OP_ARG, fl, ridx, coerced[i], WIRE_NONE, WIRE_NONE, 0);
            g_cf.nodes[an].next = is_va ? vararg_cnt++ : 0xFFFFu;
        }
        uint8_t rfl = type_wire_flags(cal->ret_type);
        uint16_t call_w = emit_node(OP_CORE_CALL, rfl, (uint8_t)((fp_idx << 4) | (int_idx & 0xF)),
                                    WIRE_NONE, WIRE_NONE, WIRE_NONE, cid);
        g_cf.nodes[call_w].next = vararg_cnt;   /* nvarargs, not an operand */
        ExprVal r = { call_w, cal->ret_type };
        if (ty_is_struct(cal->ret_type)) {
            /* The callee returns the address of its own frame object. Copy it into a
             * caller temp immediately: the next callee's prologue reuses that memory,
             * so passing the address straight through would read clobbered bytes
             * (e.g. f(g()) where both take/return a struct by value). */
            uint32_t al = cf_type_align(cal->ret_type);
            uint32_t sz = cf_type_size(cal->ret_type);
            s_cur_core->local_mem_bytes = (s_cur_core->local_mem_bytes + al - 1) & ~(al - 1);
            int32_t off = (int32_t)s_cur_core->local_mem_bytes;
            s_cur_core->local_mem_bytes += sz;
            uint16_t dst = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                     WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
            emit_struct_copy(dst, call_w, sz);
            r.wire = dst;
        }
        return r;
    }

    int eid = find_symbol(SYM_EXTERN, name);
    if (eid < 0) {
        /* Implicit declarations are invalid in C99 and cannot be lowered
         * correctly: the ABI needs the fixed/variadic split to know which
         * arguments go in registers and which on the stack. Guessing produced
         * a call whose callee read a garbage register and segfaulted. */
        cf_die((int)line, "implicit declaration of function '%.*s' "
                          "(add its header or a prototype)", CF_STR_FMT(name));
    }
    ExternFn *ef = &g_cf.externs[eid];
    if (ef->is_var) cf_die((int)line, "'%.*s' is a variable, not a function", CF_STR_FMT(name));
    check_call_arity((int)line, name, (unsigned)nargs,
                     ef->num_params, ef->is_variadic != 0);
    uint16_t coerced[MAX_CALL_ARGS];
    CType    ptys[MAX_CALL_ARGS];
    bool     is_vas[MAX_CALL_ARGS];
    for (uint8_t i = 0; i < nargs; i++) {
        is_vas[i] = ef->is_variadic && (i >= ef->num_params);
        if (!is_vas[i] && i < ef->num_params) {
            ptys[i] = ef->param_types[i];
        } else {
            ptys[i] = args[i].type;
            if (ty_is_f32(ptys[i])) ptys[i] = make_type(TY_F64);
            else if (!ty_is_float(ptys[i]) && !ty_is_ptr_or_arr(ptys[i]) && cf_type_size(ptys[i]) < 4) {
                ptys[i] = make_type(TY_I32);
            }
        }
        coerced[i] = coerce_wire(args[i].wire, args[i].type, ptys[i]);
    }
    uint8_t int_idx = 0, fp_idx = 0;
    uint16_t vararg_cnt = 0;
    for (uint8_t i = 0; i < nargs; i++) {
        uint8_t fl = type_wire_flags(ptys[i]);
        uint8_t ridx = (fl & FLAG_FLOAT) ? fp_idx++ : int_idx++;
        uint16_t an = emit_node(OP_ARG, fl, ridx, coerced[i], WIRE_NONE, WIRE_NONE, 0);
        g_cf.nodes[an].next = is_vas[i] ? vararg_cnt++ : 0xFFFFu;
    }
    uint8_t rfl = type_wire_flags(ef->ret_type);
    uint16_t call_w = emit_node(OP_EXTERN_CALL, rfl, (uint8_t)((fp_idx << 4) | (int_idx & 0xF)),
                                WIRE_NONE, WIRE_NONE, WIRE_NONE, eid);
    g_cf.nodes[call_w].next = vararg_cnt;
    ExprVal r = { normalize_call_result(call_w, ef->ret_type), ef->ret_type };
    return r;
}

static ExprVal synth_unary(void) {
    uint16_t k = peek_kind();

    /* Cast: (Type)expr */
    if (k == TOK_LPAREN && is_type_start(s_pos + 1)) {
        s_pos++;
        CType target = parse_type_name();
        expect_tok(TOK_RPAREN, "')' after cast");
        ExprVal v = synth_unary();
        if (target.base == TY_VOID && target.ptr_depth == 0 && target.fn_sig == 0) {
            /* `(void)expr;` discards the value but keeps its side effects. */
            ExprVal r = { emit_const_int(0), make_type(TY_I32) };
            return r;
        }
        ExprVal r = { coerce_wire(v.wire, v.type, target), target };
        return r;
    }

    if (k == TOK_KW_SIZEOF) {
        s_pos++;
        if (peek_kind() == TOK_LPAREN && is_type_start(s_pos + 1)) {
            s_pos++;
            CType ty = parse_type_name();
            expect_tok(TOK_RPAREN, "')' after sizeof");
            ExprVal r = { emit_const_int((int64_t)cf_type_size(ty)), make_type(TY_U64) };
            return r;
        }
        /* sizeof(expr): evaluate type without side effects by parsing or matching ident */
        bool has_lp = (peek_kind() == TOK_LPAREN);
        if (has_lp) s_pos++;
        /* The operand is parsed speculatively and then discarded, so EVERYTHING
         * it allocated has to be rolled back -- not just the nodes.  Restoring
         * only node_count left s_var_wire[] pointing at a node id that the next
         * emit_node() reused, so `sizeof(a[i++])` made a later read of `i`
         * silently yield an unrelated value (the sizeof constant itself).
         * Same snapshot/restore shape as synth_assign(). */
        uint32_t saved_nodes   = g_cf.node_count;
        uint32_t saved_consts  = g_cf.const_count;
        uint32_t saved_labels  = g_cf.label_count;
        uint16_t saved_locals  = s_cur_core ? s_cur_core->num_locals : 0;
        uint16_t save_vw[MAX_LOCALS];
        uint8_t  save_vd[MAX_LOCALS];
        memcpy(save_vw, s_var_wire, sizeof(save_vw));
        memcpy(save_vd, s_var_dirty, sizeof(save_vd));
        CType ty;
        if (peek_kind() == TOK_STAR || peek_kind() == TOK_AMP) {
            /* sizeof(*p) / sizeof(&x): the operand is a unary expression, and
             * synth_postfix() cannot see a leading operator.  Doom's arrlen
             * idiom is sizeof(*tbl). */
            ExprVal ev = synth_unary();
            ty = ev.type;
        } else {
            LVal lv;
            ExprVal ev = synth_postfix(&lv);
            ty = (lv.kind != LV_NONE) ? lv.type : ev.type;
        }
        if (has_lp) expect_tok(TOK_RPAREN, "')'");
        g_cf.node_count  = saved_nodes;   /* discard speculative nodes */
        g_cf.const_count = saved_consts;
        g_cf.label_count = saved_labels;
        if (s_cur_core) s_cur_core->num_locals = saved_locals;
        memcpy(s_var_wire, save_vw, sizeof(save_vw));
        memcpy(s_var_dirty, save_vd, sizeof(save_vd));
        ExprVal r = { emit_const_int((int64_t)cf_type_size(ty)), make_type(TY_U64) };
        return r;
    }

    if (k == TOK_PLUS) {
        s_pos++;
        return synth_unary();
    }
    if (k == TOK_MINUS) {
        s_pos++;
        ExprVal v = synth_unary();
        if (ty_is_float(v.type)) {
            ExprVal r = { emit_node(OP_FNEG, FLAG_PURE | type_wire_flags(v.type), 0,
                                    v.wire, WIRE_NONE, WIRE_NONE, 0), v.type };
            return r;
        }
        CType rt = (cf_type_size(v.type) < 4) ? make_type(TY_I32) : v.type;
        uint16_t w = emit_node(OP_NEG, FLAG_PURE, 0, v.wire, WIRE_NONE, WIRE_NONE, 0);
        if (rt.base == TY_U32) w = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        else if (rt.base == TY_I32) w = emit_node(OP_SXTW, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
        ExprVal r = { w, rt };
        return r;
    }
    if (k == TOK_TILDE) {
        s_pos++;
        ExprVal v = synth_unary();
        CType rt = (cf_type_size(v.type) < 4) ? make_type(TY_I32) : v.type;
        uint16_t w = emit_node(OP_BITNOT, FLAG_PURE, 0, v.wire, WIRE_NONE, WIRE_NONE, 0);
        if (rt.base == TY_U32) w = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        else if (rt.base == TY_I32) w = emit_node(OP_SXTW, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
        ExprVal r = { w, rt };
        return r;
    }
    if (k == TOK_BANG) {
        s_pos++;
        ExprVal v = synth_unary();
        if (ty_is_float(v.type)) {
            uint16_t z = ty_is_f32(v.type) ? emit_const_f32(0.0f) : emit_const_f64(0);
            ExprVal r = { emit_node(OP_FCMP, FLAG_PURE | FLAG_BOOL | (ty_is_f32(v.type) ? FLAG_F32 : 0),
                                    CC_EQ, v.wire, z, WIRE_NONE, 0), make_type(TY_I32) };
            return r;
        }
        ExprVal r = { emit_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, v.wire, WIRE_NONE, WIRE_NONE, 0),
                      make_type(TY_I32) };
        return r;
    }
    if (k == TOK_AMP) {
        s_pos++;
        if (peek_kind() == TOK_IDENT) {
            CfStr fname = tok_link_name(cur_tok());
            /* `&name` is the function's address; `&name(...)` is not -- that is
             * the address of a call result, e.g. Doom-style
             * `&cur_tok()->val`, which is an ordinary member lvalue. */
            bool followed_by_call = (g_cf.tokens[s_pos + 1].kind == TOK_LPAREN);
            if (!followed_by_call && find_local(fname) < 0 && find_symbol(SYM_GLOBAL, fname) < 0) {
                int cid = find_symbol(SYM_CORE, fname);
                if (cid >= 0) {
                    s_pos++;
                    ExprVal r = { emit_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cid),
                                  fn_ptr_type_for_core(cid) };
                    return r;
                }
                int xid = find_symbol(SYM_EXTERN, fname);
                if (xid >= 0 && !g_cf.externs[xid].is_var) {
                    s_pos++;
                    ExprVal r = { emit_node(OP_CORE_ADDR, FLAG_PURE, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, xid),
                                  fn_ptr_type_for_extern(xid) };
                    return r;
                }
            }
        }
        LVal lv;
        synth_postfix(&lv);
        if (lv.kind != LV_MEM) cf_die((int)cur_line(), "cannot take address of non-lvalue");
        ExprVal r = { lval_address(lv), addr_of_type(lv.type) };
        return r;
    }
    if (k == TOK_STAR) {
        s_pos++;
        ExprVal p = synth_unary();
        if (p.type.fn_sig > 0 && !p.type.is_array) {
            return p; /* C99: *fp yields same function pointer */
        }
        CType dt = deref_type(p.type);
        if (ty_is_struct(dt) || dt.is_array) {
            ExprVal r = { p.wire, dt };
            return r;
        }
        LVal lv = { LV_MEM, 0, p.wire, WIRE_NONE, 0, 0, dt };
        ExprVal r = { emit_mem_load(lv), dt };
        return r;
    }
    if (k == TOK_INC || k == TOK_DEC) {
        s_pos++;
        LVal lv;
        /* `++(*p)` / `--(a[i])`: parentheses keep the value category. */
        if (peek_kind() == TOK_LPAREN && paren_group_is_lvalue(s_pos)) {
            (void)synth_paren_lvalue(&lv);
        } else {
            synth_postfix(&lv);
        }
        if (lv.kind == LV_NONE) cf_die((int)cur_line(), "lvalue required for prefix ++/--");
        ExprVal old_v = lval_to_rval(lv);
        uint16_t next_w;
        if (ty_is_float(lv.type)) {
            uint16_t one = ty_is_f32(lv.type) ? emit_const_f32(1.0f) : emit_const_f64(0x3FF0000000000000LL);
            next_w = emit_node(k == TOK_INC ? OP_FADD : OP_FSUB, FLAG_PURE | type_wire_flags(lv.type),
                               0, old_v.wire, one, WIRE_NONE, 0);
        } else {
            int64_t step = (lv.type.ptr_depth > 0) ? (int64_t)cf_type_size(deref_type(lv.type)) : 1;
            uint16_t one = emit_const_int(step);
            next_w = emit_node(k == TOK_INC ? OP_ADD : OP_SUB, FLAG_PURE, 0, old_v.wire, one, WIRE_NONE, 0);
            if (lv.type.ptr_depth == 0 && lv.type.base != TY_I32 && lv.type.base != TY_I64 && lv.type.base != TY_U64) {
                next_w = coerce_wire(next_w, make_type(TY_I64), lv.type);
            }
        }
        if (lv.kind == LV_FLOP) write_flop((uint16_t)lv.slot, next_w);
        else emit_mem_store(lv, next_w);
        ExprVal r = { next_w, lv.type };
        return r;
    }

    return synth_postfix(NULL);
}

static ExprVal synth_binary_op(uint16_t op, ExprVal lhs, ExprVal rhs) {
    /* Pointer arithmetic */
    if ((op == TOK_PLUS || op == TOK_MINUS) && (ty_is_ptr_or_arr(lhs.type) || ty_is_ptr_or_arr(rhs.type))) {
        if (op == TOK_MINUS && ty_is_ptr_or_arr(lhs.type) && ty_is_ptr_or_arr(rhs.type)) {
            uint32_t esz = cf_type_size(deref_type(lhs.type));
            uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, lhs.wire, rhs.wire, WIRE_NONE, 0);
            if (esz > 1) {
                uint16_t c = emit_const_int((int64_t)esz);
                diff = emit_node(OP_SDIV, FLAG_PURE, 0, diff, c, WIRE_NONE, 0);
            }
            ExprVal r = { diff, make_type(TY_I64) };
            return r;
        }
        ExprVal ptr = ty_is_ptr_or_arr(lhs.type) ? lhs : rhs;
        ExprVal idx = ty_is_ptr_or_arr(lhs.type) ? rhs : lhs;
        uint32_t esz = cf_type_size(deref_type(ptr.type));
        uint16_t iw = coerce_wire(idx.wire, idx.type, make_type(TY_I64));
        if (esz > 1) {
            uint16_t c = emit_const_int((int64_t)esz);
            iw = emit_node(OP_MUL, FLAG_PURE, 0, iw, c, WIRE_NONE, 0);
        }
        uint16_t w = emit_node(op == TOK_PLUS ? OP_ADD : OP_SUB, FLAG_PURE, 0, ptr.wire, iw, WIRE_NONE, 0);
        ExprVal r = { w, ptr.type };
        return r;
    }

    /* Comparison operators */
    if (op == TOK_EQ || op == TOK_NE || op == TOK_LT || op == TOK_LE || op == TOK_GT || op == TOK_GE) {
        if (ty_is_float(lhs.type) || ty_is_float(rhs.type)) {
            CType ct = usual_arith_type(lhs.type, rhs.type);
            uint16_t lw = coerce_wire(lhs.wire, lhs.type, ct);
            uint16_t rw = coerce_wire(rhs.wire, rhs.type, ct);
            uint8_t cc = CC_EQ;
            if (op == TOK_EQ) cc = CC_EQ;
            else if (op == TOK_NE) cc = CC_NE;
            else if (op == TOK_LT) cc = CC_LT;
            else if (op == TOK_LE) cc = CC_LE;
            else if (op == TOK_GT) cc = CC_GT;
            else if (op == TOK_GE) cc = CC_GE;
            uint16_t w = emit_node(OP_FCMP, FLAG_PURE | FLAG_BOOL | (ty_is_f32(ct) ? FLAG_F32 : 0),
                                   cc, lw, rw, WIRE_NONE, 0);
            ExprVal r = { w, make_type(TY_I32) };
            return r;
        }
        CType ct = (ty_is_ptr_or_arr(lhs.type) || ty_is_ptr_or_arr(rhs.type))
                   ? make_type(TY_U64) : usual_arith_type(lhs.type, rhs.type);
        uint16_t lw = coerce_wire(lhs.wire, lhs.type, ct);
        uint16_t rw = coerce_wire(rhs.wire, rhs.type, ct);
        bool u = ty_is_unsigned(ct);
        uint8_t cc = CC_EQ;
        if (op == TOK_EQ) cc = CC_EQ;
        else if (op == TOK_NE) cc = CC_NE;
        else if (op == TOK_LT) cc = u ? CC_LO : CC_LT;
        else if (op == TOK_LE) cc = u ? CC_LS : CC_LE;
        else if (op == TOK_GT) cc = u ? CC_HI : CC_GT;
        else if (op == TOK_GE) cc = u ? CC_HS : CC_GE;
        ExprVal r = { emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, lw, rw, WIRE_NONE, 0), make_type(TY_I32) };
        return r;
    }

    /* Arithmetic & Bitwise */
    CType ct = usual_arith_type(lhs.type, rhs.type);
    uint16_t lw = coerce_wire(lhs.wire, lhs.type, ct);
    uint16_t rw = coerce_wire(rhs.wire, rhs.type, ct);

    if (ty_is_float(ct)) {
        uint8_t nop = OP_FADD;
        if (op == TOK_PLUS)  nop = OP_FADD;
        else if (op == TOK_MINUS) nop = OP_FSUB;
        else if (op == TOK_STAR)  nop = OP_FMUL;
        else if (op == TOK_SLASH) nop = OP_FDIV;
        else cf_die((int)cur_line(), "invalid floating-point operator");
        ExprVal r = { emit_node(nop, FLAG_PURE | type_wire_flags(ct), 0, lw, rw, WIRE_NONE, 0), ct };
        return r;
    }

    bool u = ty_is_unsigned(ct);
    uint8_t nop = OP_ADD;
    switch (op) {
    case TOK_PLUS:    nop = OP_ADD; break;
    case TOK_MINUS:   nop = OP_SUB; break;
    case TOK_STAR:    nop = OP_MUL; break;
    case TOK_SLASH:   nop = u ? OP_UDIV : OP_SDIV; break;
    case TOK_PERCENT: nop = u ? OP_UMOD : OP_SMOD; break;
    case TOK_AMP:     nop = OP_AND; break;
    case TOK_PIPE:    nop = OP_OR;  break;
    case TOK_CARET:   nop = OP_XOR; break;
    case TOK_LSHIFT:  nop = OP_SHL; break;
    case TOK_RSHIFT:  nop = u ? OP_LSR : OP_ASR; break;
    default: cf_die((int)cur_line(), "invalid binary operator");
    }
    uint16_t w = emit_node(nop, FLAG_PURE, 0, lw, rw, WIRE_NONE, 0);
    if (ct.base == TY_U32 && (nop == OP_ADD || nop == OP_SUB || nop == OP_MUL || nop == OP_SHL)) {
        w = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
    } else if (ct.base == TY_I32 && (nop == OP_SHL)) {
        w = emit_node(OP_SXTW, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
    }
    ExprVal r = { w, ct };
    return r;
}

static int binop_prec(uint16_t k) {
    switch (k) {
    case TOK_STAR: case TOK_SLASH: case TOK_PERCENT: return 10;
    case TOK_PLUS: case TOK_MINUS: return 9;
    case TOK_LSHIFT: case TOK_RSHIFT: return 8;
    case TOK_LT: case TOK_LE: case TOK_GT: case TOK_GE: return 7;
    case TOK_EQ: case TOK_NE: return 6;
    case TOK_AMP: return 5;
    case TOK_CARET: return 4;
    case TOK_PIPE: return 3;
    case TOK_LAND: return 2;
    case TOK_LOR: return 1;
    default: return 0;
    }
}

static uint16_t to_bool_wire(ExprVal v) {
    if (ty_is_float(v.type)) {
        uint16_t z = ty_is_f32(v.type) ? emit_const_f32(0.0f) : emit_const_f64(0);
        return emit_node(OP_FCMP, FLAG_PURE | FLAG_BOOL | (ty_is_f32(v.type) ? FLAG_F32 : 0),
                         CC_NE, v.wire, z, WIRE_NONE, 0);
    }
    return v.wire;
}

static ExprVal synth_prec(int min_prec) {
    ExprVal lhs = synth_unary();
    for (;;) {
        uint16_t op = peek_kind();
        int prec = binop_prec(op);
        if (prec < min_prec) break;
        s_pos++;

        if (op == TOK_LAND || op == TOK_LOR) {
            /* Short-circuit && / || */
            uint32_t lbl_short = alloc_label();
            uint32_t lbl_end   = alloc_label();
            /* Allocate a temporary Flip-Flop slot? Even cleaner: evaluate via local temp slot */
            int tmp_slot = s_cur_core->num_locals;
            if (tmp_slot >= MAX_LOCALS) cf_die((int)cur_line(), "too many locals for &&/||");
            s_cur_core->num_locals++;
            s_cur_core->flop_is_fp[tmp_slot] = 0;
            s_cur_core->flop_is_f32[tmp_slot] = 0;
            cf_flop_count(s_cur_core, 0);

            uint16_t lc = to_bool_wire(lhs);
            flush_dirty_flops();
            if (op == TOK_LAND) {
                emit_node(OP_BRZ, 0, 0, lc, WIRE_NONE, WIRE_NONE, (int32_t)lbl_short);
            } else {
                emit_node(OP_BRNZ, 0, 0, lc, WIRE_NONE, WIRE_NONE, (int32_t)lbl_short);
            }
            flush_and_invalidate_flops();
            ExprVal rhs = synth_prec(prec + 1);
            uint16_t rb = coerce_wire(rhs.wire, rhs.type, make_type(TY_BOOL));
            emit_node(OP_FFLOP_WR, 0, 0, rb, WIRE_NONE, WIRE_NONE, tmp_slot);
            flush_and_invalidate_flops();
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);

            emit_label(lbl_short);
            uint16_t sc = emit_const_int(op == TOK_LAND ? 0 : 1);
            emit_node(OP_FFLOP_WR, 0, 0, sc, WIRE_NONE, WIRE_NONE, tmp_slot);
            flush_and_invalidate_flops();

            emit_label(lbl_end);
            lhs.wire = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_BOOL, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, tmp_slot);
            lhs.type = make_type(TY_I32);
            continue;
        }

        ExprVal rhs = synth_prec(prec + 1);
        lhs = synth_binary_op(op, lhs, rhs);
    }
    return lhs;
}

static bool expr_tokens_are_pure(uint32_t start, uint32_t end) {
    for (uint32_t i = start; i < end; i++) {
        uint16_t k = g_cf.tokens[i].kind;
        if (k == TOK_INC || k == TOK_DEC || k == TOK_ASSIGN ||
            (k >= TOK_PLUSEQ && k <= TOK_RSHIFTEQ) ||
            k == TOK_LAND || k == TOK_LOR || k == TOK_LBRACK || k == TOK_ARROW) {
            return false;
        }
        if (k == TOK_STAR) {
            /* Allow binary multiply (preceded by value), reject unary pointer dereference *p */
            if (i == start) return false;
            uint16_t prev = g_cf.tokens[i - 1].kind;
            if (prev != TOK_IDENT && prev != TOK_INT && prev != TOK_FLOAT &&
                prev != TOK_CHAR && prev != TOK_RPAREN) {
                return false;
            }
        }
        if (k == TOK_IDENT && i + 1 < end && g_cf.tokens[i + 1].kind == TOK_LPAREN) {
            return false; /* function call */
        }
    }
    return true;
}

static ExprVal synth_cond(void) {
    ExprVal c = synth_prec(1);
    if (peek_kind() != TOK_QUEST) return c;
    s_pos++;

    /* Scan to find ':' and end of ternary to test if pure -> Branchless OP_MUX! */
    uint32_t t_start = s_pos;
    int depth = 0, qdepth = 0;
    uint32_t colon_pos = 0;
    uint32_t p = s_pos;
    while (g_cf.tokens[p].kind != TOK_EOF) {
        uint16_t k = g_cf.tokens[p].kind;
        if (k == TOK_LPAREN || k == TOK_LBRACK) depth++;
        else if (k == TOK_RPAREN || k == TOK_RBRACK) { if (depth == 0) break; depth--; }
        else if (k == TOK_QUEST && depth == 0) qdepth++;
        else if (k == TOK_COLON && depth == 0) {
            if (qdepth == 0) { colon_pos = p; break; }
            qdepth--;
        } else if ((k == TOK_SEMI || k == TOK_COMMA || k == TOK_RBRACE) && depth == 0) break;
        p++;
    }
    uint32_t f_start = colon_pos + 1;
    p = f_start; depth = 0;
    while (g_cf.tokens[p].kind != TOK_EOF) {
        uint16_t k = g_cf.tokens[p].kind;
        if (k == TOK_LPAREN || k == TOK_LBRACK) depth++;
        else if (k == TOK_RPAREN || k == TOK_RBRACK) { if (depth == 0) break; depth--; }
        else if ((k == TOK_SEMI || k == TOK_COMMA || k == TOK_RBRACE || k == TOK_COLON) && depth == 0) break;
        p++;
    }
    uint32_t f_end = p;

    if (colon_pos > t_start && expr_tokens_are_pure(t_start, colon_pos) && expr_tokens_are_pure(f_start, f_end)) {
        /* Pure branchless FPGA 2:1 MUX! */
        uint16_t cw = to_bool_wire(c);
        ExprVal tv = synth_expr();
        expect_tok(TOK_COLON, "':' in ternary");
        ExprVal fv = synth_cond();
        /* A struct value is an address, and OP_MUX produces one wire, so a
         * struct ternary cannot be branchless: copy whichever arm was taken
         * into one temp object in the frame.  Both arms are already
         * synthesised here (they are pure, so evaluating both is harmless).
         * Without this a struct CType reached coerce_wire(), which looked up a
         * bogus struct id and crashed the compiler on `S r = c ? x : y;`. */
        if (ty_is_struct(tv.type) || ty_is_struct(fv.type)) {
            CType    st    = ty_is_struct(tv.type) ? tv.type : fv.type;
            uint32_t al    = cf_type_align(st);
            uint32_t bytes = cf_type_size(st);
            s_cur_core->local_mem_bytes = (s_cur_core->local_mem_bytes + al - 1) & ~(al - 1);
            uint16_t tmp = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                                     WIRE_NONE, (int32_t)s_cur_core->local_mem_bytes);
            s_cur_core->local_mem_bytes += bytes;

            uint32_t lbl_else = alloc_label();
            uint32_t lbl_end  = alloc_label();
            emit_node(OP_BRZ, 0, 0, cw, WIRE_NONE, WIRE_NONE, (int32_t)lbl_else);
            emit_struct_copy(tmp, tv.wire, bytes);
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
            emit_label(lbl_else);
            emit_struct_copy(tmp, fv.wire, bytes);
            emit_label(lbl_end);

            ExprVal rs = { tmp, st };
            return rs;
        }
        CType rt = (ty_is_ptr_or_arr(tv.type)) ? tv.type : usual_arith_type(tv.type, fv.type);
        uint16_t tw = coerce_wire(tv.wire, tv.type, rt);
        uint16_t fw = coerce_wire(fv.wire, fv.type, rt);
        g_cf.stat_mux_gates++;
        ExprVal r = { emit_node(OP_MUX, FLAG_PURE | type_wire_flags(rt), 0, tw, fw, cw, 0), rt };
        return r;
    }

    /* General branching ternary (supports calls / memory loads / side effects) */
    uint32_t lbl_else = alloc_label();
    uint32_t lbl_end  = alloc_label();
    uint16_t cw = to_bool_wire(c);
    flush_dirty_flops();
    emit_node(OP_BRZ, 0, 0, cw, WIRE_NONE, WIRE_NONE, (int32_t)lbl_else);
    flush_and_invalidate_flops();

    ExprVal tv = synth_expr();
    expect_tok(TOK_COLON, "':' in ternary");

    int tmp_slot = s_cur_core->num_locals++;
    if (tmp_slot >= MAX_LOCALS) cf_die((int)cur_line(), "too many locals for ternary");
    bool is_fp = ty_is_float(tv.type);
    s_cur_core->flop_is_fp[tmp_slot]  = is_fp ? 1 : 0;
    s_cur_core->flop_is_f32[tmp_slot] = ty_is_f32(tv.type) ? 1 : 0;
    cf_flop_count(s_cur_core, is_fp);

    emit_node(OP_FFLOP_WR, type_wire_flags(tv.type), 0, tv.wire, WIRE_NONE, WIRE_NONE, tmp_slot);
    flush_and_invalidate_flops();
    emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);

    emit_label(lbl_else);
    ExprVal fv = synth_cond();
    uint16_t fw = coerce_wire(fv.wire, fv.type, tv.type);
    emit_node(OP_FFLOP_WR, type_wire_flags(tv.type), 0, fw, WIRE_NONE, WIRE_NONE, tmp_slot);
    flush_and_invalidate_flops();

    emit_label(lbl_end);
    ExprVal r = { emit_node(OP_FFLOP_RD, FLAG_PURE | type_wire_flags(tv.type), 0,
                            WIRE_NONE, WIRE_NONE, WIRE_NONE, tmp_slot), tv.type };
    return r;
}

static bool is_assign_op(uint16_t k) {
    return k == TOK_ASSIGN || (k >= TOK_PLUSEQ && k <= TOK_RSHIFTEQ);
}

static uint16_t compound_to_binop(uint16_t k) {
    switch (k) {
    case TOK_PLUSEQ:    return TOK_PLUS;
    case TOK_MINUSEQ:   return TOK_MINUS;
    case TOK_STAREQ:    return TOK_STAR;
    case TOK_SLASHEQ:   return TOK_SLASH;
    case TOK_PERCENTEQ: return TOK_PERCENT;
    case TOK_AMPEQ:     return TOK_AMP;
    case TOK_PIPEEQ:    return TOK_PIPE;
    case TOK_CARETEQ:   return TOK_CARET;
    case TOK_LSHIFTEQ:  return TOK_LSHIFT;
    case TOK_RSHIFTEQ:  return TOK_RSHIFT;
    default: return TOK_PLUS;
    }
}

static ExprVal synth_assign(void) {
    /* Speculatively try parsing an lvalue if followed by assignment op */
    uint32_t save_pos   = s_pos;
    uint32_t save_nodes = g_cf.node_count;
    uint32_t save_consts = g_cf.const_count;
    uint16_t save_vw[MAX_LOCALS];
    uint8_t  save_vd[MAX_LOCALS];
    memcpy(save_vw, s_var_wire, sizeof(save_vw));
    memcpy(save_vd, s_var_dirty, sizeof(save_vd));

    LVal lv;
    lv.kind = LV_NONE;
    if (peek_kind() == TOK_STAR) {
        s_pos++;
        ExprVal p = synth_unary();
        if (is_assign_op(peek_kind())) {
            lv.kind      = LV_MEM;
            lv.addr_wire = p.wire;
            lv.idx_wire  = WIRE_NONE;
            lv.offset    = 0;
            lv.scale     = 0;
            lv.type      = deref_type(p.type);
        }
    } else if (peek_kind() == TOK_LPAREN && !is_type_start(s_pos + 1)) {
        /* Parenthesised postfix expression as an assignment target:
         * (a).f = v; / (*pp)->f = v; / (p-1)->v = v;  The generic postfix
         * parser already yields an lvalue for these, but a bare (*p) = v does
         * not, so fall back to the dereference form when it does not. */
        uint32_t p0 = s_pos, n0 = g_cf.node_count;
        synth_postfix(&lv);
        if (lv.kind == LV_NONE) {
            s_pos = p0;
            g_cf.node_count = n0;
            if (g_cf.tokens[s_pos + 1].kind == TOK_STAR) {
                s_pos += 2;
                ExprVal p = synth_unary();
                if (peek_kind() == TOK_RPAREN) s_pos++;
                if (is_assign_op(peek_kind())) {
                    lv.kind      = LV_MEM;
                    lv.addr_wire = p.wire;
                    lv.idx_wire  = WIRE_NONE;
                    lv.offset    = 0;
                    lv.scale     = 0;
                    lv.type      = deref_type(p.type);
                }
            } else if (g_cf.tokens[s_pos + 1].kind == TOK_IDENT) {
                /* (var) = v: keep the inner lvalue instead of its rvalue.
                 * Only speculate when the parenthesised group is actually
                 * followed by an assignment, so ordinary `(a + b) * c` never
                 * enters the lvalue parser. */
                int depth = 0;
                uint32_t q = s_pos;
                for (; q < g_cf.tok_count; q++) {
                    if (g_cf.tokens[q].kind == TOK_LPAREN) depth++;
                    else if (g_cf.tokens[q].kind == TOK_RPAREN && --depth == 0) break;
                }
                if (q < g_cf.tok_count && is_assign_op(g_cf.tokens[q + 1].kind)) {
                    s_pos = p0 + 1;
                    LVal il;
                    il.kind = LV_NONE;
                    synth_postfix(&il);
                    if (peek_kind() == TOK_RPAREN) {
                        s_pos++;
                        lv = il;
                    }
                }
            }
        }
        if (!is_assign_op(peek_kind())) {
            lv.kind = LV_NONE;
        }
    } else if (peek_kind() == TOK_IDENT) {
        synth_postfix(&lv);
        if (!is_assign_op(peek_kind())) {
            lv.kind = LV_NONE;
        }
    }

    if (lv.kind != LV_NONE && is_assign_op(peek_kind())) {
        uint16_t aop = peek_kind();
        s_pos++;
        ExprVal rhs = synth_assign();
        if (aop == TOK_ASSIGN && ty_is_struct(lv.type)) {
            emit_struct_copy(lval_address(lv), rhs.wire, cf_type_size(lv.type));
            ExprVal r = { lval_address(lv), lv.type };
            return r;
        }
        uint16_t val_w;
        if (aop == TOK_ASSIGN) {
            val_w = coerce_wire(rhs.wire, rhs.type, lv.type);
        } else {
            ExprVal cur = lval_to_rval(lv);
            ExprVal res = synth_binary_op(compound_to_binop(aop), cur, rhs);
            val_w = coerce_wire(res.wire, res.type, lv.type);
        }
        if (lv.kind == LV_FLOP) write_flop((uint16_t)lv.slot, val_w);
        else emit_mem_store(lv, val_w);
        ExprVal r = { val_w, lv.type };
        return r;
    }

    /* Rollback and parse conditional expression */
    s_pos            = save_pos;
    g_cf.node_count  = save_nodes;
    g_cf.const_count = save_consts;
    memcpy(s_var_wire, save_vw, sizeof(save_vw));
    memcpy(s_var_dirty, save_vd, sizeof(save_vd));
    return synth_cond();
}

static ExprVal synth_expr(void) {
    ExprVal v = synth_assign();
    while (peek_kind() == TOK_COMMA) {
        s_pos++;
        v = synth_assign();
    }
    return v;
}

/* ============================================================================
 * Automatic Branchless MUX Lookahead for `if (cond) { ... } else { ... }`
 * ============================================================================ */
static bool can_mux_branch(uint32_t *ppos) {
    uint32_t p = *ppos;
    bool braced = (g_cf.tokens[p].kind == TOK_LBRACE);
    if (braced) p++;
    int stmts = 0;
    for (;;) {
        if (braced && g_cf.tokens[p].kind == TOK_RBRACE) { p++; break; }
        if (!braced && stmts >= 1) break;
        if (stmts >= 4) return false;
        /* Must be simple `local = pure_expr;` or `local op= pure_expr;` */
        if (g_cf.tokens[p].kind != TOK_IDENT) return false;
        CfStr name = tok_name(&g_cf.tokens[p]);
        int li = find_local(name);
        if (li < 0 || s_locals[li].on_stack) return false;
        p++;
        if (!is_assign_op(g_cf.tokens[p].kind)) return false;
        p++;
        uint32_t estart = p;
        while (g_cf.tokens[p].kind != TOK_SEMI && g_cf.tokens[p].kind != TOK_EOF) {
            uint16_t k = g_cf.tokens[p].kind;
            if (k == TOK_LBRACE || k == TOK_RBRACE) return false;
            p++;
        }
        if (g_cf.tokens[p].kind != TOK_SEMI) return false;
        if (!expr_tokens_are_pure(estart, p)) return false;
        p++; /* skip ';' */
        stmts++;
    }
    if (stmts == 0) return false;
    *ppos = p;
    return true;
}

/* ============================================================================
 * Statement & Local Declaration Synthesis
 * ============================================================================ */
static void parse_glob_init_into(uint32_t data_off, CType *ty);

static void emit_zero_stack_bytes(uint32_t stack_off, uint32_t sz) {
    uint16_t base = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                              WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)stack_off);
    uint16_t z = emit_const_int(0);
    uint32_t off = 0;
    while (off + 8 <= sz) {
        emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), base, WIRE_NONE, z, (int32_t)off);
        off += 8;
    }
    while (off + 4 <= sz) {
        emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I32, 0), base, WIRE_NONE, z, (int32_t)off);
        off += 4;
    }
    while (off < sz) {
        emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0), base, WIRE_NONE, z, (int32_t)off);
        off++;
    }
}


/* Brace initializer for a struct living at `stack_off` (a local aggregate or a
 * struct element of a local array).  The caller zeroes the object first. */
static void parse_local_struct_init(uint32_t stack_off, CType ty);

/* Nested-brace initializer for stack arrays (2-D arrays, arrays of structs).
 * `stack_off` is where this array lives; the caller zeroes the whole object
 * up front, so omitted elements (here and in subranges) stay zero. */
static void parse_local_arr_init(uint32_t stack_off, CType ty) {
    CType ety = deref_type(ty);
    uint32_t esz = cf_type_size(ety);
    uint32_t idx = 0;
    expect_tok(TOK_LBRACE, "'{' in array initializer");
    while (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
        if (peek_kind() == TOK_LBRACK) {
            s_pos++;
            int64_t des = parse_const_expr();
            expect_tok(TOK_RBRACK, "']' in array designator");
            expect_tok(TOK_ASSIGN, "'=' after array designator");
            if (des < 0)
                cf_die((int)cur_line(), "negative array designator [%lld]", (long long)des);
            idx = (uint32_t)des;
        }
        /* Bound EVERY element write, not just the scalar one: the struct-row and
         * array-row branches below used `idx` unguarded, so
         * `int a[2][3] = {{1},{2},{3}}` wrote the third row past the array and
         * into the neighbouring stack object. */
        if (ty.array_len && idx >= ty.array_len)
            cf_die((int)cur_line(), "excess elements in array initializer (%u > %u)",
                   (unsigned)(idx + 1), (unsigned)ty.array_len);
        if (ty_is_struct(ety) && peek_kind() == TOK_LBRACE) {
            /* Element is a struct: its own brace list. */
            emit_zero_stack_bytes(stack_off + idx * esz, cf_type_size(ety));
            parse_local_struct_init(stack_off + idx * esz, ety);
        } else if (ety.is_array && peek_kind() == TOK_LBRACE) {
            /* Row of rows: zero the subrange and recurse. */
            emit_zero_stack_bytes(stack_off + idx * esz, cf_type_size(ety));
            parse_local_arr_init(stack_off + idx * esz, ety);
        } else if (ety.is_array && (ety.base == TY_I8 || ety.base == TY_U8) &&
                   peek_kind() == TOK_STR) {
            /* Row of a char matrix given as a string: char n[3][8] = {"a","b"}; */
            Token *st = cur_tok();
            s_pos++;
            const char *str = g_cf.str_pool + st->val;
            uint32_t n = st->len + 1;
            if (ety.array_len && n > ety.array_len) n = ety.array_len;
            uint16_t base = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                                      WIRE_NONE, (int32_t)(stack_off + idx * esz));
            for (uint32_t i2 = 0; i2 < n; i2++) {
                LVal clv = { LV_MEM, 0, base, WIRE_NONE, (int32_t)i2, 0, make_type(TY_U8) };
                emit_mem_store(clv, emit_const_int((unsigned char)str[i2]));
            }
        } else if (ety.is_array) {
            cf_die((int)cur_line(),
                   "flat initializer for a multi-dimensional array; use nested braces");
        } else {
            ExprVal iv = synth_assign();
            uint16_t w = coerce_wire(iv.wire, iv.type, ety);
            uint16_t base = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                                      WIRE_NONE, (int32_t)(stack_off + idx * esz));
            LVal lv2 = { LV_MEM, 0, base, WIRE_NONE, 0, 0, ety };
            emit_mem_store(lv2, w);
        }
        idx++;
        if (peek_kind() == TOK_COMMA) s_pos++;
    }
    expect_tok(TOK_RBRACE, "'}'");
}

/* Number of elements an `int a[] = { ... }` initializer declares, without
 * consuming tokens.  An unsized local array used to be sized before its
 * initializer was seen, so cf_type_size() returned 0 and the frame reserved
 * nothing: the initializer then wrote straight past the frame into the
 * caller's saved registers (Doom's S_Start does exactly this with its
 * `int spmus[] = { mus_e3m4, ... }`).  */
static uint32_t count_brace_elements(void) {
    if (peek_kind() != TOK_LBRACE) return 0;
    uint32_t depth = 0, commas = 0;
    bool any = false, last_comma = false;
    for (uint32_t i = s_pos; i < g_cf.tok_count; i++) {
        uint16_t k = g_cf.tokens[i].kind;
        if (k == TOK_LBRACE) {
            depth++;
            if (depth > 1) { any = true; last_comma = false; }
            continue;
        }
        if (k == TOK_RBRACE) {
            if (depth == 1) break;
            depth--;
            continue;
        }
        if (depth != 1) continue;
        if (k == TOK_COMMA) { commas++; last_comma = true; }
        else { any = true; last_comma = false; }
    }
    if (!any && commas == 0) return 0;
    return last_comma ? commas : commas + 1;
}


static void parse_local_struct_init(uint32_t stack_off, CType ty) {
    StructDef *sd = &g_cf.structs[ty.base - TY_STRUCT_BASE];
    uint16_t base = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                              WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)stack_off);
    expect_tok(TOK_LBRACE, "'{' in struct initializer");
    uint16_t fi = 0;
    while (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
        if (peek_kind() == TOK_DOT) {
            s_pos++;
            if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected field name after '.'");
            CfStr fname = tok_name(cur_tok());
            s_pos++;
            expect_tok(TOK_ASSIGN, "'=' after field designator");
            int found = find_field(sd, fname);
            if (found < 0) cf_die((int)cur_line(), "struct/union '%s' has no field '%.*s'", sd->name, CF_STR_FMT(fname));
            fi = (uint16_t)found;
        }
        if (fi >= sd->num_fields) cf_die((int)cur_line(), "excess elements in struct initializer");
        CType fty = sd->fields[fi].type;
        if ((fty.is_array || ty_is_struct(fty)) && peek_kind() == TOK_LBRACE) {
            uint32_t foff = stack_off + sd->fields[fi].offset;
            emit_zero_stack_bytes(foff, cf_type_size(fty));
            if (fty.is_array) parse_local_arr_init(foff, fty);
            else              parse_local_struct_init(foff, fty);
            fi++;
            if (peek_kind() == TOK_COMMA) s_pos++;
            continue;
        }
        ExprVal iv = synth_assign();
        if (ty_is_struct(fty)) {
            uint16_t faddr = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                       (int32_t)(stack_off + sd->fields[fi].offset));
            emit_struct_copy(faddr, iv.wire, cf_type_size(fty));
        } else {
            uint16_t w = coerce_wire(iv.wire, iv.type, fty);
            LVal lv = { LV_MEM, 0, base, WIRE_NONE, (int32_t)sd->fields[fi].offset, 0, fty };
            emit_mem_store(lv, w);
        }
        fi++;
        if (peek_kind() == TOK_COMMA) s_pos++;
    }
    expect_tok(TOK_RBRACE, "'}'");
}

static void add_local_var(CfStr name, CType ty, bool has_init) {
    if (s_local_count >= MAX_LOCALS) cf_die((int)cur_line(), "too many local variables");

    /* `T a[] = {...}` / `char a[] = "..."`: the declarator has no length, so
     * take it from the initializer before deciding how much stack to reserve. */
    if (has_init && ty.is_array && ty.array_len == 0) {
        if (peek_kind() == TOK_LBRACE) {
            ty.array_len = count_brace_elements();
        } else if (peek_kind() == TOK_STR) {
            ty.array_len = (uint32_t)cur_tok()->len + 1u;
        }
    }

    LocalVar *v = &s_locals[s_local_count++];
    v->name = name;
    v->type        = ty;
    v->scope_depth = s_scope_depth;
    v->global_idx  = -1;

    bool stack_needed = ty.is_array || ty_is_struct(ty) || is_escaped_name(name);
    if (stack_needed) {
        uint32_t al = cf_type_align(ty);
        uint32_t sz = cf_type_size(ty);
        s_cur_core->local_mem_bytes = (s_cur_core->local_mem_bytes + al - 1) & ~(al - 1);
        v->on_stack  = 1;
        v->stack_off = s_cur_core->local_mem_bytes;
        s_cur_core->local_mem_bytes += sz;
    } else {
        uint16_t slot = s_cur_core->num_locals++;
        if (slot >= MAX_LOCALS) cf_die((int)cur_line(), "Flip-Flop slot overflow");
        bool is_fp = ty_is_float(ty);
        s_cur_core->flop_is_fp[slot]     = is_fp ? 1 : 0;
        s_cur_core->flop_is_f32[slot]    = ty_is_f32(ty) ? 1 : 0;
        cf_flop_count(s_cur_core, is_fp);
        v->on_stack = 0;
        v->slot     = slot;
        s_var_wire[slot]  = WIRE_NONE;
        s_var_dirty[slot] = 0;
    }

    if (has_init) {
        if (peek_kind() == TOK_LBRACE && (ty.is_array || ty_is_struct(ty))) {
            /* Zero-initialize aggregate up front so designated/partial initializers leave omitted elements 0! */
            emit_zero_stack_bytes(v->stack_off, cf_type_size(ty));
            if (ty.is_array) {
                parse_local_arr_init(v->stack_off, ty);   /* consumes '{' */
            } else {
                parse_local_struct_init(v->stack_off, ty);
            }
        } else if (ty.is_array && (ty.base == TY_I8 || ty.base == TY_U8) &&
                   peek_kind() == TOK_STR) {
            /* `char s[] = "..."` copies the bytes; it used to store the
             * pointer value into the array. */
            emit_zero_stack_bytes(v->stack_off, cf_type_size(ty));
            Token *st = cur_tok();
            s_pos++;
            const char *str = g_cf.str_pool + st->val;
            uint32_t n = (uint32_t)st->len + 1u;
            if (ty.array_len && n > ty.array_len) n = ty.array_len;
            uint16_t sbase = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                       WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)v->stack_off);
            for (uint32_t i2 = 0; i2 < n; i2++) {
                LVal clv = { LV_MEM, 0, sbase, WIRE_NONE, (int32_t)i2, 0, make_type(TY_U8) };
                emit_mem_store(clv, emit_const_int((unsigned char)str[i2]));
            }
        } else {
            ExprVal iv = synth_assign();
            if (v->on_stack) {
                uint16_t base = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                          WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)v->stack_off);
                if (ty_is_struct(ty)) {
                    emit_struct_copy(base, iv.wire, cf_type_size(ty));
                } else {
                    uint16_t w = coerce_wire(iv.wire, iv.type, ty);
                    LVal lv = { LV_MEM, 0, base, WIRE_NONE, 0, 0, ty };
                    emit_mem_store(lv, w);
                }
            } else {
                uint16_t w = coerce_wire(iv.wire, iv.type, ty);
                write_flop(v->slot, w);
            }
        }
    }
}


/* Register (or refresh) an extern *object*: `extern int x;`.  Its address
 * comes from dlsym at run time (or from the link symbol table), and uses of the
 * name load/store at the object's real type. */
static void register_extern_var(CfStr name, CType ty) {
    int eid = find_symbol(SYM_EXTERN, name);
    if (eid < 0) {
        if (g_cf.extern_count >= MAX_EXTERNS) cf_die((int)cur_line(), "too many externs");
        eid = (int)g_cf.extern_count++;
        memset(&g_cf.externs[eid], 0, sizeof(g_cf.externs[eid]));
        cf_str_terminate(g_cf.externs[eid].name, name);
        sym_index_add(SYM_EXTERN, eid, name);
    }
    g_cf.externs[eid].is_var   = 1;
    g_cf.externs[eid].ret_type = ty;
}

static void synth_local_decl(void) {
    bool is_stat = false;
    bool is_ext  = false;
    CType base = parse_type_spec(&is_ext, &is_stat);
    if (peek_kind() == TOK_SEMI) {
        s_pos++;   /* enum { ... }; / struct S { ... }; declares no object */
        return;
    }
    for (;;) {
        CType ty = base;
        while (peek_kind() == TOK_STAR) {
            s_pos++;
            ty.ptr_depth++;
            while (peek_kind() == TOK_KW_CONST || peek_kind() == TOK_KW_RESTRICT) s_pos++;
        }
        CfStr name;
        if (is_fn_ptr_declarator()) {
            CType fpt;
            try_parse_fn_ptr_decl(ty, &name, SHORT_NAME_MAX, &fpt);
            ty = fpt;
        } else {
            if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected variable name");
            name = tok_name(cur_tok());
            s_pos++;
            if (is_ext && peek_kind() != TOK_LPAREN) {
                /* `extern int x;` at block scope declares an object that lives
                 * somewhere else.  It must NOT become a fresh local: Doom's
                 * `RunTic` has `extern boolean advancedemo;` and an
                 * uninitialised local there restarted the demo every tic.
                 * Arrays are common here too (`extern int forwardmove[2];`). */
                for (;;) {
                    if (peek_kind() == TOK_LBRACK) {
                        s_pos++;
                        uint32_t alen = (peek_kind() == TOK_RBRACK)
                                        ? 0 : (uint32_t)parse_const_expr();
                        expect_tok(TOK_RBRACK, "']'");
                        decl_apply_dims(&ty, alen);
                        if (peek_kind() == TOK_LBRACK) {
                            s_pos++;
                            decl_apply_inner(&ty, (peek_kind() == TOK_RBRACK)
                                                     ? 0 : (uint32_t)parse_const_expr());
                            expect_tok(TOK_RBRACK, "']'");
                        }
                    }
                    register_extern_var(name, ty);
                    if (peek_kind() != TOK_COMMA) break;
                    s_pos++;
                    ty = base;
                    while (peek_kind() == TOK_STAR) { s_pos++; ty.ptr_depth++; }
                    if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected extern name");
                    name = tok_name(cur_tok());
                    s_pos++;
                }
                expect_tok(TOK_SEMI, "';' after extern declaration");
                return;
            }
            /* Block-scope function prototype: `extern void f(void);` or a
             * plain `void f(void);`. A declaration, not an object -- register
             * it in the extern table so calls resolve by name. */
            if ((is_ext || peek_kind() == TOK_LPAREN) && peek_kind() == TOK_LPAREN) {
                s_pos++;
                CType ptys[16];
                uint8_t np = 0;
                bool va = false;
                if (peek_kind() == TOK_KW_VOID && g_cf.tokens[s_pos + 1].kind == TOK_RPAREN) {
                    s_pos++;
                } else if (peek_kind() != TOK_RPAREN) {
                    for (;;) {
                        if (peek_kind() == TOK_ELLIPSIS) { va = true; s_pos++; break; }
                        CType pt = parse_type_spec(NULL, NULL);
                        while (peek_kind() == TOK_STAR) { s_pos++; pt.ptr_depth++; }
                        if (np < 16) ptys[np++] = pt;
                        if (peek_kind() == TOK_COMMA) { s_pos++; continue; }
                        break;
                    }
                }
                expect_tok(TOK_RPAREN, "')' after parameter list");
                expect_tok(TOK_SEMI, "';' after extern declaration");
                int eid = find_symbol(SYM_EXTERN, name);
                if (eid < 0) {
                    if (g_cf.extern_count >= MAX_EXTERNS) cf_die((int)cur_line(), "too many externs");
                    eid = (int)g_cf.extern_count++;
                    memset(&g_cf.externs[eid], 0, sizeof(g_cf.externs[eid]));
                    cf_str_terminate(g_cf.externs[eid].name, name);
                    sym_index_add(SYM_EXTERN, eid, name);
                }
                g_cf.externs[eid].ret_type   = ty;
                g_cf.externs[eid].num_params = np;
                g_cf.externs[eid].is_variadic = va ? 1 : 0;
                for (uint8_t i = 0; i < np; i++) g_cf.externs[eid].param_types[i] = ptys[i];
                return;
            }
            if (peek_kind() == TOK_LBRACK) {
                s_pos++;
                uint32_t alen = (peek_kind() == TOK_RBRACK) ? 0 : (uint32_t)parse_const_expr();
                expect_tok(TOK_RBRACK, "']'");
                decl_apply_dims(&ty, alen);
                if (peek_kind() == TOK_LBRACK) {
                    s_pos++;
                    decl_apply_inner(&ty, (uint32_t)parse_const_expr());
                    expect_tok(TOK_RBRACK, "']'");
                }
            }
        }
        bool has_init = false;
        if (peek_kind() == TOK_ASSIGN) {
            s_pos++;
            has_init = true;
        }
        if (is_stat) {
            if (g_cf.global_count >= MAX_GLOBALS) cf_die((int)cur_line(), "too many static/global variables");
            int gi = (int)g_cf.global_count++;
            GlobalVar *gv = &g_cf.globals[gi];
            memset(gv, 0, sizeof(*gv));
            gv->is_static = 1;
            snprintf(gv->name, sizeof(gv->name), "__sl_%u_%.*s",
                     s_static_local_seq++, CF_STR_FMT(name));
            sym_index_add(SYM_GLOBAL, gi, cf_str_cstr(gv->name));
            uint32_t al = cf_type_align(ty);
            g_cf.data_used = (g_cf.data_used + al - 1) & ~(al - 1);
            gv->data_off = g_cf.data_used;
            if (has_init) parse_glob_init_into(gv->data_off, &ty);
            gv->type      = ty;
            gv->byte_size = cf_type_size(ty);
            if (gv->byte_size > DATA_ARENA_SIZE - g_cf.data_used)
                cf_die((int)cur_line(), "global data arena overflow");
            g_cf.data_used += gv->byte_size;
            if (s_local_count >= MAX_LOCALS) cf_die((int)cur_line(), "too many local variables");
            LocalVar *lv = &s_locals[s_local_count++];
            memset(lv, 0, sizeof(*lv));
            lv->name = name;
            lv->type        = ty;
            lv->scope_depth = s_scope_depth;
            lv->global_idx  = (int16_t)gi;
        } else {
            add_local_var(name, ty, has_init);
        }
        if (peek_kind() == TOK_COMMA) { s_pos++; continue; }
        break;
    }
    expect_tok(TOK_SEMI, "';' after declaration");
}

static void synth_block(void) {
    expect_tok(TOK_LBRACE, "'{'");
    uint32_t prev_locals = s_local_count;
    s_scope_depth++;
    while (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
        if (peek_kind() == TOK_KW_TYPEDEF) {
            parse_typedef_decl();
        } else if (is_type_start(s_pos)) {
            synth_local_decl();
        } else {
            synth_stmt();
        }
    }
    expect_tok(TOK_RBRACE, "'}'");
    flush_dirty_flops();
    s_scope_depth--;
    s_local_count = prev_locals;
}

/* ============================================================================
 * General Counted `for`-Loop Unroller Helpers
 * Supports:
 *   A. Full unrolling for tiny constant-trip loops (1..4 trips, e.g. 3D/4D loops)
 *   B. 2x unrolling for constant even-trip inner loops (e.g. for (i=0; i<64; i++))
 *   C. 4x unrolling + 1x remainder for tight branch-free strided inner loops
 * ============================================================================ */
static uint32_t skip_for_body_stmt(uint32_t pos) {
    uint16_t k = g_cf.tokens[pos].kind;
    if (k == TOK_LBRACE) {
        int depth = 0;
        uint32_t p = pos;
        while (g_cf.tokens[p].kind != TOK_EOF) {
            if (g_cf.tokens[p].kind == TOK_LBRACE) depth++;
            else if (g_cf.tokens[p].kind == TOK_RBRACE) {
                depth--;
                if (depth == 0) return p + 1;
            }
            p++;
        }
        return 0;
    }
    if (k == TOK_KW_IF || k == TOK_KW_FOR || k == TOK_KW_WHILE ||
        k == TOK_KW_DO || k == TOK_KW_SWITCH || k == TOK_EOF) {
        return 0;
    }
    int pdepth = 0;
    uint32_t p = pos;
    while (g_cf.tokens[p].kind != TOK_EOF) {
        uint16_t tk = g_cf.tokens[p].kind;
        if (tk == TOK_LPAREN || tk == TOK_LBRACK) pdepth++;
        else if (tk == TOK_RPAREN || tk == TOK_RBRACK) { if (pdepth > 0) pdepth--; }
        else if (tk == TOK_SEMI && pdepth == 0) return p + 1;
        else if (tk == TOK_LBRACE || tk == TOK_RBRACE) return 0;
        p++;
    }
    return 0;
}

static bool ident_modified_in_tokens(uint32_t start, uint32_t end, CfStr name) {
    for (uint32_t p = start; p < end; p++) {
        if (!tok_is_ident_eq(&g_cf.tokens[p], name)) continue;
        if (p > start) {
            uint16_t prev = g_cf.tokens[p - 1].kind;
            if (prev == TOK_INC || prev == TOK_DEC || prev == TOK_AMP) return true;
        }
        if (p + 1 < end) {
            uint16_t next = g_cf.tokens[p + 1].kind;
            if (next == TOK_ASSIGN || (next >= TOK_PLUSEQ && next <= TOK_RSHIFTEQ) ||
                next == TOK_INC || next == TOK_DEC) return true;
        }
    }
    return false;
}

static void scan_for_body_features(uint32_t start, uint32_t end,
                                   bool *has_nested, bool *has_ctrl, bool *has_cont,
                                   bool *has_branch, bool *has_call, bool *has_decl) {
    *has_nested = *has_ctrl = *has_cont = *has_branch = *has_call = *has_decl = false;
    for (uint32_t p = start; p < end; p++) {
        uint16_t tk = g_cf.tokens[p].kind;
        if (tk == TOK_KW_FOR || tk == TOK_KW_WHILE || tk == TOK_KW_DO || tk == TOK_KW_SWITCH) {
            *has_nested = true;
        } else if (tk == TOK_KW_BREAK || tk == TOK_KW_RETURN) {
            *has_ctrl = true;
        } else if (tk == TOK_KW_CONTINUE) {
            *has_ctrl = true;
            *has_cont = true;
        } else if (tk == TOK_KW_IF || tk == TOK_KW_ELSE || tk == TOK_QUEST ||
                   tk == TOK_LAND || tk == TOK_LOR) {
            *has_branch = true;
        } else if (tk == TOK_IDENT && p + 1 < end && g_cf.tokens[p + 1].kind == TOK_LPAREN) {
            /* Hardware math builtins (sqrt/fabs/floor/abs) are 1-insn pure ops, not calls */
            if (!tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("sqrt")) &&
                !tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("sqrtf")) &&
                !tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("fabs")) &&
                !tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("fabsf")) &&
                !tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("floor")) &&
                !tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("floorf")) &&
                !tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("abs"))) {
                *has_call = true;
            }
        } else if (is_type_start(p)) {
            *has_decl = true;
        }
    }
}

static bool is_unroll_int_var(const LocalVar *lv) {
    return lv && !lv->on_stack && lv->type.ptr_depth == 0 && !lv->type.is_array &&
           (lv->type.base == TY_I32 || lv->type.base == TY_I64);
}

static int alloc_temp_int_slot(void) {
    int sl = s_cur_core->num_locals++;
    if (sl >= MAX_LOCALS) cf_die((int)cur_line(), "too many locals");
    s_cur_core->flop_is_fp[sl]     = 0;
    s_cur_core->flop_is_f32[sl]    = 0;
    s_cur_core->flop_is_vec[sl]    = 0;
    cf_flop_count(s_cur_core, 0);
    return sl;
}

static int alloc_temp_vec_slot(void) {
    int sl = s_cur_core->num_locals++;
    if (sl >= MAX_LOCALS) cf_die((int)cur_line(), "too many locals");
    s_cur_core->flop_is_fp[sl]     = 1;
    s_cur_core->flop_is_f32[sl]    = 0;
    s_cur_core->flop_is_vec[sl]    = 1;
    cf_flop_count(s_cur_core, 1);
    return sl;
}

/* ============================================================================
 * General 128-bit SIMD Auto-Vectorizer (NEON on ARM64 / SSE2+SSE4.1 on x86-64)
 * Vectorizes unit-stride counted loops (local pointers, stack & global arrays):
 *   V1. 64B/iter SIMD fill:            dst[i] = val;
 *   V2. 64B/iter SIMD array copy:      dst[i] = src[i];
 *   V3. 64B/iter SIMD in-place op:     dst[i] |= / &= / ^= / += / -= / *= src[i];
 *   V4. 32B/iter SIMD SAXPY & binop:   y[i] += a * x[i];  dst[i] = a[i] op b[i];
 *   V5. 32B/iter SIMD sum & dot:       acc += a[i];  acc += a[i] * b[i];
 * Includes runtime overlap checks and exact 1x scalar remainder loops.
 * ============================================================================ */
typedef struct {
    bool    is_glob;
    bool    on_stack;
    int     id;       /* local slot, stack offset, or global idx */
    uint8_t base_ty;
    uint8_t elem_sz;
    uint8_t elem_sh;
    uint8_t vec_kind;
    uint8_t lanes;
} SimdArr;

static bool resolve_simd_arr(CfStr name, const LocalVar *iv_loc,
                             const LocalVar *bound_loc, SimdArr *out) {
    CType ty;
    int li = find_local(name);
    if (li >= 0) {
        LocalVar *lv = &s_locals[li];
        if (lv == iv_loc || lv == bound_loc) return false;
        ty = lv->type;
        if (!lv->on_stack && ty.ptr_depth == 1 && !ty.is_array) {
            out->is_glob = false; out->on_stack = false; out->id = lv->slot;
        } else if (lv->on_stack && ty.is_array && ty.ptr_depth == 0 && ty.inner_len == 0) {
            out->is_glob = false; out->on_stack = true; out->id = (int)lv->stack_off;
        } else {
            return false;
        }
    } else {
        int gi = find_symbol(SYM_GLOBAL, name);
        if (gi < 0) return false;
        ty = g_cf.globals[gi].type;
        if (!ty.is_array || ty.ptr_depth != 0 || ty.inner_len != 0) return false;
        out->is_glob = true; out->on_stack = false; out->id = gi;
    }
    out->base_ty = ty.base;
    switch (ty.base) {
    case TY_U8:  case TY_I8:  out->elem_sz = 1; out->elem_sh = 0; out->vec_kind = VEC_I8x16; out->lanes = 16; return true;
    case TY_I32: case TY_U32: out->elem_sz = 4; out->elem_sh = 2; out->vec_kind = VEC_I32x4; out->lanes = 4;  return true;
    case TY_I64: case TY_U64: out->elem_sz = 8; out->elem_sh = 3; out->vec_kind = VEC_I64x2; out->lanes = 2;  return true;
    case TY_F32:              out->elem_sz = 4; out->elem_sh = 2; out->vec_kind = VEC_F32x4; out->lanes = 4;  return true;
    case TY_F64:              out->elem_sz = 8; out->elem_sh = 3; out->vec_kind = VEC_F64x2; out->lanes = 2;  return true;
    default: return false;
    }
}

static uint16_t emit_simd_arr_base(const SimdArr *a) {
    if (a->is_glob)  return emit_node(OP_GLOB_ADDR,  FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)g_cf.globals[a->id].data_off);
    if (a->on_stack) return emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)a->id);
    return read_flop(a->id);
}

static uint16_t emit_simd_scaled_iv(uint16_t iv_w, uint8_t sh) {
    if (sh == 0) return iv_w;
    return emit_node(OP_SHL_IMM, FLAG_PURE, sh, iv_w, WIRE_NONE, WIRE_NONE, 0);
}

static void emit_simd_alias_guard(uint16_t dst_b, uint16_t src_b, int64_t min_gap, uint32_t lbl_fallback) {
    /* Fall back to scalar if dst != src AND (uintptr_t)(dst - src) < min_gap (overlapping forward copy!) */
    uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, dst_b, src_b, WIRE_NONE, 0);
    uint16_t k0   = emit_const_int(0);
    uint16_t kgap = emit_const_int(min_gap);
    uint16_t is_eq  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, diff, k0, WIRE_NONE, 0);
    uint16_t is_far = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, diff, kgap, WIRE_NONE, 0);
    uint16_t safe   = emit_node(OP_OR,  FLAG_PURE | FLAG_BOOL, 0, is_eq, is_far, WIRE_NONE, 0);
    flush_dirty_flops();
    emit_node(OP_BRZ, 0, 0, safe, WIRE_NONE, WIRE_NONE, (int32_t)lbl_fallback);
}

static void emit_simd_tail_loop(uint32_t body_pos, LocalVar *iv_loc,
                                bool bound_is_const, int64_t bound_c, LocalVar *bound_loc,
                                uint32_t lbl_rem_check, uint32_t lbl_end) {
    uint32_t lbl_rem = alloc_label();
    emit_label(lbl_rem_check);
    {
        uint16_t iv_r = read_flop(iv_loc->slot);
        uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
        uint16_t cr   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv_r, bw_r, WIRE_NONE, 0);
        flush_dirty_flops();
        emit_node(OP_BRZ, 0, 0, cr, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
    }
    flush_and_invalidate_flops();
    emit_label(lbl_rem);
    s_pos = body_pos;
    synth_stmt();
    {
        uint16_t cur  = read_flop(iv_loc->slot);
        uint16_t k1   = emit_const_int(1);
        uint16_t nxt  = emit_node(OP_ADD, FLAG_PURE, 0, cur, k1, WIRE_NONE, 0);
        write_flop(iv_loc->slot, nxt);
        uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
        uint16_t cr2  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nxt, bw_r, WIRE_NONE, 0);
        flush_dirty_flops();
        emit_node(OP_BRNZ, 0, 0, cr2, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem);
        flush_and_invalidate_flops();
    }
    emit_label(lbl_end);
}

static bool tok_is_arr_iv(uint32_t pos, CfStr iv_name, CfStr *out_name) {
    if (g_cf.tokens[pos].kind != TOK_IDENT ||
        g_cf.tokens[pos + 1].kind != TOK_LBRACK ||
        !tok_is_ident_eq(&g_cf.tokens[pos + 2], iv_name) ||
        g_cf.tokens[pos + 3].kind != TOK_RBRACK) return false;
    *out_name = tok_name(&g_cf.tokens[pos]);
    return true;
}

/* ============================================================================
 * Automatic Loop Parallelization (--parallel)
 *
 * A counted `for` loop whose body writes nothing shared is outlined into
 *     void __cf_par_N(int64 chunk, int64 nchunks, void *ctx)
 * and driven by cf_run_parallel(). Out-of-loop locals the body reads are
 * captured by value into a context struct on the CALLER's stack, so regions are
 * re-entrant and need no global state. The split is cyclic over CF_PAR_CHUNKS
 * chunks; per-chunk reduction partials are folded back in chunk order, which
 * keeps integer results bit-identical to the serial loop.
 *
 * Safety is enforced after synthesis (cf_opt_netlist): a parallel core may not
 * store to a global, call a non-pure core, or call an impure extern, and every
 * store must be indexed by the parallel induction variable or target its own
 * frame. Anything unproven is rejected, never silently raced.
 * ============================================================================ */
#define CF_PAR_MAX_SITES 16
#define CF_PAR_MAX_CAPS  12
#define CF_PAR_CHUNKS    32

typedef struct {
    CfStr    name;
    CType    type;
    uint32_t ctx_off;
    uint8_t  is_red;
} ParCap;

typedef struct {
    int      used;
    int      core_id;
    uint32_t body_pos, body_end;
    CfStr    iv_name;
    CType    iv_type;
    int64_t  init_c, step_c;
    uint8_t  bound_is_const;
    int64_t  bound_c;
    CfStr    bound_name;
    uint32_t ncaps;
    ParCap   caps[CF_PAR_MAX_CAPS];
    uint32_t ctx_size;
    int32_t  red_cap;
    uint8_t  red_op;          /* OP_ADD / OP_XOR / OP_OR */
} ParSite;

static ParSite  s_par_sites[CF_PAR_MAX_SITES];
static uint32_t s_par_site_count;
static bool     s_in_par_synth;      /* synthesizing an outlined body: no nesting */

/* Calls that cannot appear in a parallel body: shared state, or a scheduler/
 * allocator the runtime must not enter from several threads at once. */
static const CfStr k_par_impure_call[] = {
    CF_STR_INIT("printf"), CF_STR_INIT("fprintf"), CF_STR_INIT("sprintf"), CF_STR_INIT("snprintf"),
    CF_STR_INIT("puts"), CF_STR_INIT("putchar"), CF_STR_INIT("fputc"), CF_STR_INIT("fputs"),
    CF_STR_INIT("fwrite"), CF_STR_INIT("fopen"), CF_STR_INIT("fclose"), CF_STR_INIT("fread"),
    CF_STR_INIT("fseek"), CF_STR_INIT("ftell"), CF_STR_INIT("fflush"), CF_STR_INIT("exit"),
    CF_STR_INIT("abort"), CF_STR_INIT("malloc"), CF_STR_INIT("calloc"), CF_STR_INIT("realloc"),
    CF_STR_INIT("free"), CF_STR_INIT("rand"), CF_STR_INIT("srand"), CF_STR_INIT("time"),
    CF_STR_INIT("clock"), CF_STR_INIT("getenv"), CF_STR_INIT("system"), CF_STR_INIT("strtok"),
    CF_STR_INIT("localtime"), CF_STR_INIT("scanf"), CF_STR_INIT("fscanf"), CF_STR_INIT("sscanf"),
};

static bool par_body_calls_impure(uint32_t s, uint32_t e) {
    for (uint32_t p = s; p + 1 < e; p++) {
        if (g_cf.tokens[p].kind != TOK_IDENT) continue;
        if (g_cf.tokens[p + 1].kind != TOK_LPAREN) continue;
        CfStr nm = tok_name(&g_cf.tokens[p]);
        for (size_t i = 0; i < sizeof(k_par_impure_call) / sizeof(k_par_impure_call[0]); i++) {
            if (cf_str_eq(nm, k_par_impure_call[i])) return true;
        }
    }
    return false;
}

/* Cheap pre-filter for "this body writes a global": skips a call site we would
 * have to abort on later. The netlist validator is still the authority (it also
 * catches writes through pointers); this only keeps the common case silent. */static bool par_body_writes_global(uint32_t s, uint32_t e) {
    for (uint32_t g = 0; g < g_cf.global_count; g++) {
        CfStr gname = symbol_name(SYM_GLOBAL, g);
        for (uint32_t p = s; p < e; p++) {
            if (!tok_is_ident_eq(&g_cf.tokens[p], gname)) continue;
            if (p > s) {
                uint16_t prev = g_cf.tokens[p - 1].kind;
                if (prev == TOK_DOT || prev == TOK_ARROW) continue;   /* field access */
            }
            uint32_t q = p + 1;
            for (;;) {                                  /* skip g[...] and g.f / g->f */
                if (q < e && g_cf.tokens[q].kind == TOK_LBRACK) {
                    int depth = 0;
                    while (q < e) {
                        if (g_cf.tokens[q].kind == TOK_LBRACK) depth++;
                        else if (g_cf.tokens[q].kind == TOK_RBRACK && --depth == 0) { q++; break; }
                        q++;
                    }
                } else if (q + 1 < e && (g_cf.tokens[q].kind == TOK_DOT ||
                                         g_cf.tokens[q].kind == TOK_ARROW) &&
                           g_cf.tokens[q + 1].kind == TOK_IDENT) {
                    q += 2;
                } else {
                    break;
                }
            }
            if (q >= e) continue;
            uint16_t nx = g_cf.tokens[q].kind;
            if (nx == TOK_ASSIGN || nx == TOK_INC || nx == TOK_DEC ||
                nx == TOK_PLUSEQ || nx == TOK_MINUSEQ || nx == TOK_STAREQ ||
                nx == TOK_SLASHEQ || nx == TOK_PERCENTEQ || nx == TOK_AMPEQ ||
                nx == TOK_PIPEEQ || nx == TOK_CARETEQ ||
                nx == TOK_LSHIFTEQ || nx == TOK_RSHIFTEQ) return true;
        }
    }
    return false;
}

static bool par_decls_name(uint32_t s, uint32_t e, CfStr name) {
    for (uint32_t p = s; p + 1 < e; p++) {
        uint16_t tk = g_cf.tokens[p].kind;
        bool is_ty = (tk == TOK_IDENT) || (tk >= TOK_KW_VOID && tk <= TOK_KW_VOLATILE);
        if (!is_ty) continue;
        uint32_t q = p + 1;
        while (q < e && g_cf.tokens[q].kind == TOK_STAR) q++;
        if (q >= e || g_cf.tokens[q].kind != TOK_IDENT) continue;
        uint16_t after = (q + 1 < e) ? g_cf.tokens[q + 1].kind : TOK_SEMI;
        if (after != TOK_ASSIGN && after != TOK_SEMI && after != TOK_COMMA &&
            after != TOK_LBRACK && after != TOK_RPAREN) continue;
        if (tok_is_ident_eq(&g_cf.tokens[q], name)) return true;
    }
    return false;
}

/* Every occurrence of `name` must be the target of the same compound
 * assignment, and only order-independent ops are supported. */
static bool par_reduction_only(uint32_t s, uint32_t e, CfStr name,
                               bool *seen, uint8_t *op_out) {
    *seen = false;
    uint16_t first = 0;
    for (uint32_t p = s; p < e; p++) {
        if (!tok_is_ident_eq(&g_cf.tokens[p], name)) continue;
        if (p > s) {
            uint16_t prev = g_cf.tokens[p - 1].kind;
            if (prev == TOK_INC || prev == TOK_DEC || prev == TOK_AMP) return false;
        }
        if (p + 1 >= e) return false;
        uint16_t next = g_cf.tokens[p + 1].kind;
        if (next != TOK_PLUSEQ && next != TOK_MINUSEQ && next != TOK_STAREQ &&
            next != TOK_PIPEEQ && next != TOK_AMPEQ && next != TOK_CARETEQ &&
            next != TOK_LSHIFTEQ && next != TOK_RSHIFTEQ) return false;
        if (!*seen) { first = next; *seen = true; }
        else if (next != first) return false;
    }
    /* Only ops whose neutral per-chunk accumulator is 0 fold correctly here. */
    if      (first == TOK_PLUSEQ)  *op_out = OP_ADD;
    else if (first == TOK_CARETEQ) *op_out = OP_XOR;
    else if (first == TOK_PIPEEQ)  *op_out = OP_OR;
    else return false;
    return true;
}

/* Reject control flow that would cross the parallel split. */
static bool par_body_has_escaping_flow(uint32_t s, uint32_t e) {
    int depth = 0;
    for (uint32_t p = s; p < e; p++) {
        uint16_t tk = g_cf.tokens[p].kind;
        if (tk == TOK_LBRACE) { depth++; continue; }
        if (tk == TOK_RBRACE) { depth--; continue; }
        if (tk == TOK_KW_RETURN || tk == TOK_KW_GOTO) return true;
        if ((tk == TOK_KW_BREAK || tk == TOK_KW_CONTINUE) && depth <= 1) return true;
    }
    return false;
}

static int par_get_extern_id(void) {
    CfStr name = CF_STR_LIT("cf_run_parallel");
    int eid = find_symbol(SYM_EXTERN, name);
    if (eid >= 0) return eid;
    if (g_cf.extern_count >= MAX_EXTERNS) cf_die(0, "too many externs for parallel runtime");
    eid = (int)g_cf.extern_count++;
    ExternFn *ef = &g_cf.externs[eid];
    memset(ef, 0, sizeof(*ef));
    cf_str_terminate(ef->name, name);
    sym_index_add(SYM_EXTERN, eid, name);
    ef->ret_type    = make_type(TY_VOID);
    ef->num_params  = 4;
    ef->is_variadic = 0;
    ef->param_types[0] = make_type(TY_I64);            /* body code pointer */
    ef->param_types[1] = make_type(TY_I32);            /* nchunks */
    ef->param_types[2] = make_type(TY_VOID);           /* ctx pointer */
    ef->param_types[2].ptr_depth = 1;
    ef->param_types[3] = make_type(TY_I64);            /* trip estimate */
    ef->resolved_addr  = NULL;
    return eid;
}

static uint8_t par_mem_kind(CType t) {
    if (t.ptr_depth > 0 || t.is_array) return MEM_I64;
    switch (t.base) {
    case TY_F64: return MEM_F64;
    case TY_I8:  return MEM_I8;
    case TY_U8:  return MEM_U8;
    case TY_I16: return MEM_I16;
    case TY_U16: return MEM_U16;
    case TY_I64:
    case TY_U64: return MEM_I64;
    default:     return MEM_I32;
    }
}

static bool par_cap_ok(CType t) {
    if (t.is_array || ty_is_struct(t)) return false;
    if (ty_is_f32(t)) return false;          /* keep 8-byte ctx slots exact */
    if (t.ptr_depth > 0) return true;
    return t.base == TY_I8 || t.base == TY_U8 || t.base == TY_I16 || t.base == TY_U16 ||
           t.base == TY_I32 || t.base == TY_U32 || t.base == TY_I64 || t.base == TY_U64 ||
           t.base == TY_F64;
}

static bool par_add_capture(ParSite *ps, CfStr name, CType ty, bool is_red) {
    for (uint32_t i = 0; i < ps->ncaps; i++) {
        if (cf_str_eq(ps->caps[i].name, name)) return true;
    }
    if (ps->ncaps >= CF_PAR_MAX_CAPS) return false;
    ParCap *c = &ps->caps[ps->ncaps];
    memset(c, 0, sizeof(*c));
    c->name = name;
    c->type    = ty;
    c->ctx_off = ps->ncaps * 8u;
    c->is_red  = is_red ? 1 : 0;
    ps->ncaps++;
    return true;
}

/* Store one capture / reduction partial slot. Helpers for the call site. */
static void par_ctx_store(uint16_t ctxp, uint32_t off, CType ty, uint16_t val) {
    uint8_t mk = par_mem_kind(ty);
    uint8_t fl = (mk == MEM_F64) ? FLAG_FLOAT : 0;
    emit_node(OP_MEM_ST, fl, MEM_AUX(mk, 0), ctxp, WIRE_NONE, val, (int32_t)off);
}

/* Is this already-synthesized core safe to call from a parallel region?
 * Forward-declared callees have no nodes yet: not provable, so rejected.
 * Recursion is handled co-inductively (assume pure on a back edge), matching
 * the greatest-fixpoint demotion in cf_opt_validate_parallel() -- otherwise a
 * self-recursive pure function like the raytracer's shade() is misclassified. */
static bool par_core_pure_rec(int cid, int depth, uint8_t *seen) {
    if (cid < 0 || (uint32_t)cid >= g_cf.core_count || depth > 16) return false;
    if (seen[cid]) return true;                          /* back edge: assume pure */
    seen[cid] = 1;
    IPCore *c = &g_cf.cores[cid];
    if (!c->is_defined) return false;
    if (strncmp(c->name, "__cf_par_", 9) == 0) return false;
    if (c->end_node <= c->start_node) return false;      /* not synthesized yet */
    for (uint32_t i = c->start_node; i < c->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (cf_par_op_stores(n->op) && cf_par_addr_shared(n->in0, 0)) return false;
        if (n->op == OP_EXTERN_CALL &&
            (n->imm < 0 || (uint32_t)n->imm >= g_cf.extern_count ||
             !cf_par_extern_pure(g_cf.externs[n->imm].name))) return false;
        if ((n->op == OP_CORE_CALL || n->op == OP_CORE_TAIL) &&
            !par_core_pure_rec(n->imm, depth + 1, seen)) return false;
    }
    return true;
}

static bool par_core_pure(int cid) {
    static uint8_t seen[MAX_CORES];
    memset(seen, 0, sizeof(seen));
    return par_core_pure_rec(cid, 0, seen);
}

/* Every core the body calls must already be provably pure. */
/* A call in the loop body that hands a global object (array, its address, or a
 * value read from one) to a callee may let that callee write shared memory.
 * Doom-style helpers are the common case: `assign_in(CAND, i, bit)` is "pure"
 * by par_core_pure because it only stores through its pointer parameter, yet
 * every parallel iteration would race on the global CAND.  Without
 * interprocedural alias analysis the safe rule is that no call in an outlined
 * body receives a global. */
static bool par_body_passes_shared(uint32_t s, uint32_t e) {
    for (uint32_t p = s; p + 1 < e; p++) {
        if (g_cf.tokens[p].kind != TOK_IDENT) continue;
        if (g_cf.tokens[p + 1].kind != TOK_LPAREN) continue;
        int depth = 0;
        for (uint32_t q = p + 1; q < e; q++) {
            uint16_t tk = g_cf.tokens[q].kind;
            if (tk == TOK_LPAREN) { depth++; continue; }
            if (tk == TOK_RPAREN) { if (--depth == 0) break; continue; }
            if (tk != TOK_IDENT) continue;
            if (q > p + 1) {
                uint16_t prev = g_cf.tokens[q - 1].kind;
                if (prev == TOK_DOT || prev == TOK_ARROW) continue;   /* field */
            }
            CfStr nm = tok_name(&g_cf.tokens[q]);
            if (find_symbol(SYM_GLOBAL, nm) >= 0) return true;
        }
    }
    return false;
}

static bool par_body_callees_pure(uint32_t s, uint32_t e) {
    for (uint32_t p = s; p + 1 < e; p++) {
        if (g_cf.tokens[p].kind != TOK_IDENT) continue;
        if (g_cf.tokens[p + 1].kind != TOK_LPAREN) continue;
        CfStr nm = tok_name(&g_cf.tokens[p]);
        int cid = find_symbol(SYM_CORE, nm);
        if (cid < 0) continue;                           /* extern: filtered earlier */
        if (!par_core_pure(cid)) return false;
    }
    return true;
}

static const char *s_par_reject = "ok";
#define PAR_REJECT(r) do { s_par_reject = (r); return false; } while (0)

static bool try_synth_parallel_for(uint32_t body_pos, uint32_t body_end,
                                   CfStr iv_name, const LocalVar *iv_loc,
                                   bool bound_is_const, int64_t bound_c,
                                   const LocalVar *bound_loc,
                                   int64_t init_c, int64_t step_c) {
    if (s_in_par_synth) PAR_REJECT("nested");                     /* no nested regions */
    if (strncmp(s_cur_core->name, "__cf_par_", 9) == 0) PAR_REJECT("in par core");
    if (s_par_site_count >= CF_PAR_MAX_SITES) PAR_REJECT("max sites");
    if (!par_cap_ok(iv_loc->type)) PAR_REJECT("iv type");
    if (par_body_calls_impure(body_pos, body_end)) PAR_REJECT("impure call");
    if (par_body_writes_global(body_pos, body_end)) PAR_REJECT("global write");
    if (!par_body_callees_pure(body_pos, body_end)) PAR_REJECT("impure callee");
    if (par_body_passes_shared(body_pos, body_end)) PAR_REJECT("shared arg");
    if (g_cf.node_count + 4096 >= MAX_NODES) return false;
    if (s_cur_core->local_mem_bytes > 8192) return false;
    if (par_body_has_escaping_flow(body_pos, body_end)) PAR_REJECT("escaping flow");
    /* Struct/union locals make the declaration scan unreliable: refuse. */
    for (uint32_t p = body_pos; p < body_end; p++) {
        uint16_t tk = g_cf.tokens[p].kind;
        if (tk == TOK_KW_STRUCT || tk == TOK_KW_UNION) PAR_REJECT("struct in body");
    }

    ParSite *ps = &s_par_sites[s_par_site_count];
    memset(ps, 0, sizeof(*ps));
    ps->body_pos = body_pos;
    ps->body_end = body_end;
    ps->iv_name = iv_name;
    ps->iv_type        = iv_loc->type;
    ps->init_c         = init_c;
    ps->step_c         = step_c;
    ps->bound_is_const = bound_is_const ? 1 : 0;
    ps->bound_c        = bound_c;
    ps->red_cap        = -1;

    /* The bound is evaluated in the outlined core, so capture it if dynamic. */
    if (!bound_is_const) {
        if (!bound_loc || !par_cap_ok(bound_loc->type)) return false;
        ps->bound_name = bound_loc->name;
        if (!par_add_capture(ps, bound_loc->name, bound_loc->type, false)) return false;
    }

    /* ---- Capture scan: every outer local the body touches must be captured
     *      read-only, or be a pure reduction target. ---- */
    for (uint32_t p = body_pos; p < body_end; p++) {
        if (g_cf.tokens[p].kind != TOK_IDENT) continue;
        CfStr nm = tok_name(&g_cf.tokens[p]);
        if (cf_str_eq(nm, iv_name)) continue;
        if (par_decls_name(body_pos, body_end, nm)) continue;   /* body-local */
        int li = find_local(nm);
        if (li < 0) continue;                                   /* global / function */
        LocalVar *lv = &s_locals[li];
        if (lv->on_stack || !par_cap_ok(lv->type)) PAR_REJECT("uncapturable local");

        bool seen = false;
        uint8_t rop = 0;
        bool red = par_reduction_only(body_pos, body_end, nm, &seen, &rop);
        if (!red) {
            /* read-only use: reject if the body writes it at all */
            if (ident_modified_in_tokens(body_pos, body_end, nm)) return false;
            if (!par_add_capture(ps, nm, lv->type, false)) return false;
        } else {
            if (ps->red_cap >= 0) return false;                 /* one reduction in v1 */
            /* Integer reductions are exactly associative, so folding per-chunk
             * partials is bit-identical to the serial loop. FP addition is not,
             * and changing a program's rounding is not an "optimization". */
            if (ty_is_float(lv->type)) return false;
            if (!par_add_capture(ps, nm, lv->type, true)) return false;
            ps->red_cap = (int32_t)(ps->ncaps - 1);
            ps->red_op  = rop;
        }
    }

    /* ---- Reserve the outlined core ---- */
    if (g_cf.core_count >= MAX_CORES) return false;
    int cid = (int)g_cf.core_count++;
    IPCore *pc = &g_cf.cores[cid];
    memset(pc, 0, sizeof(*pc));
    snprintf(pc->name, sizeof(pc->name), "__cf_par_%u", s_par_site_count);
    sym_index_add(SYM_CORE, cid, cf_str_cstr(pc->name));
    pc->ret_type   = make_type(TY_I64);
    pc->num_params = 3;
    pc->param_types[0] = make_type(TY_I64);
    pc->param_types[1] = make_type(TY_I64);
    pc->param_types[2] = make_type(TY_VOID);
    pc->param_types[2].ptr_depth = 1;
    pc->is_defined = 1;
    pc->is_static  = 1;

    ps->core_id  = cid;
    ps->ctx_size = ps->ncaps * 8u + CF_PAR_CHUNKS * 8u;

    /* ---- Call site: ctx on the caller's stack ---- */
    uint32_t ctx_off = (s_cur_core->local_mem_bytes + 15u) & ~15u;
    s_cur_core->local_mem_bytes = ctx_off + ps->ctx_size;
    uint16_t ctxp = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                              (int32_t)ctx_off);

    for (uint32_t i = 0; i < ps->ncaps; i++) {
        ParCap *c = &ps->caps[i];
        if (c->is_red) continue;                    /* caller's value folded after join */
        int li = find_local(c->name);
        if (li < 0) return false;
        LocalVar *lv = &s_locals[li];
        uint16_t w = read_flop(lv->slot);
        par_ctx_store(ctxp, c->ctx_off, c->type, w);
    }

    uint16_t trips_w;
    if (bound_is_const) {
        trips_w = emit_const_int((bound_c - init_c) / step_c);
    } else {
        uint16_t bw = read_flop(bound_loc->slot);
        trips_w = emit_node(OP_SUB, FLAG_PURE, 0, bw, emit_const_int(init_c), WIRE_NONE, 0);
    }

    uint16_t body_ptr = emit_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cid);
    uint16_t nch_w    = emit_const_int(CF_PAR_CHUNKS);

    uint16_t argw[4] = { body_ptr, nch_w, ctxp, trips_w };
    for (uint8_t i = 0; i < 4; i++) {
        uint16_t an = emit_node(OP_ARG, 0, i, argw[i], WIRE_NONE, WIRE_NONE, 0);
        g_cf.nodes[an].next = 0xFFFFu;
    }
    int eid = par_get_extern_id();
    flush_dirty_flops();
    emit_node(OP_EXTERN_CALL, 0, 0x04, WIRE_NONE, WIRE_NONE, WIRE_NONE, eid);

    /* ---- Fold the per-chunk partials back into the reduction ---- */
    if (ps->red_cap >= 0) {
        ParCap *rc = &ps->caps[ps->red_cap];
        int li = find_local(rc->name);
        if (li < 0) return false;
        LocalVar *lv = &s_locals[li];
        uint8_t mk = par_mem_kind(rc->type);
        uint8_t fl = (mk == MEM_F64) ? FLAG_FLOAT : 0;
        uint16_t acc = emit_node(OP_MEM_LD, fl | FLAG_PURE, MEM_AUX(mk, 0), ctxp, WIRE_NONE, WIRE_NONE,
                                 (int32_t)(ps->ncaps * 8u));
        for (uint32_t c = 1; c < CF_PAR_CHUNKS; c++) {
            uint16_t part = emit_node(OP_MEM_LD, fl | FLAG_PURE, MEM_AUX(mk, 0), ctxp, WIRE_NONE, WIRE_NONE,
                                      (int32_t)(ps->ncaps * 8u + c * 8u));
            acc = emit_node(ps->red_op, FLAG_PURE | (fl ? FLAG_FLOAT : 0), 0, acc, part, WIRE_NONE, 0);
        }
        uint16_t prev = read_flop(lv->slot);
        uint16_t sum  = emit_node(ps->red_op, FLAG_PURE | (fl ? FLAG_FLOAT : 0), 0, prev, acc, WIRE_NONE, 0);
        write_flop(lv->slot, coerce_wire(sum, make_type(fl ? TY_F64 : TY_I64), lv->type));
    }

    s_par_site_count++;
    return true;
}

/* ============================================================================
 * Spatial unrolling (--verilog --parallel=N, --par-unroll=N)
 *
 * For RTL there are no threads: the same idea becomes N independent copies of
 * the body evaluated in one FSM state, i.e. N datapath lanes sharing a clock --
 * HLS `UNROLL`. Only straight-line, memory-free, call-free bodies qualify: the
 * module has a single external memory port, so two accesses cannot share a
 * cycle, and a call would need a second FSM instance wired to this one.
 *
 * The transformation is target-independent, so the same code path backs
 * --par-unroll=N on a native target, which is what makes it testable by
 * differential comparison against the serial build.
 * ============================================================================ */
static bool par_body_unrollable(uint32_t s, uint32_t e) {
    for (uint32_t p = s; p < e; p++) {
        uint16_t tk = g_cf.tokens[p].kind;
        if (tk == TOK_LBRACK) return false;                    /* memory access */
        if (tk == TOK_KW_IF || tk == TOK_KW_FOR || tk == TOK_KW_WHILE ||
            tk == TOK_KW_DO || tk == TOK_KW_SWITCH || tk == TOK_QUEST ||
            tk == TOK_KW_BREAK || tk == TOK_KW_CONTINUE || tk == TOK_KW_GOTO ||
            tk == TOK_KW_RETURN) return false;                 /* not straight-line */
        if (tk == TOK_IDENT && p + 1 < e && g_cf.tokens[p + 1].kind == TOK_LPAREN) {
            CfStr nm = tok_name(&g_cf.tokens[p]);
            /* only intrinsics that become pure ops, never a real call */
            if (!cf_str_eq(nm, CF_STR_LIT("sqrt")) && !cf_str_eq(nm, CF_STR_LIT("fabs")) && !cf_str_eq(nm, CF_STR_LIT("floor")) &&
                !cf_str_eq(nm, CF_STR_LIT("abs"))) return false;
        }
    }
    return true;
}

/* Emit: group loop of N lanes, then a serial tail loop. */
static bool try_synth_unroll_for(uint32_t body_pos, uint32_t body_end,
                                 const LocalVar *iv_loc,
                                 bool bound_is_const, int64_t bound_c,
                                 const LocalVar *bound_loc, int64_t step_c,
                                 int nlanes) {
    if (nlanes < 2 || nlanes > 8) return false;
    if (!par_body_unrollable(body_pos, body_end)) return false;
    if (!bound_is_const && !bound_loc) return false;
    if (g_cf.node_count + 2048 >= MAX_NODES) return false;

    uint16_t iv_slot = iv_loc->slot;
    int64_t  span    = (int64_t)(nlanes - 1) * step_c;
    uint32_t node_lo = g_cf.node_count;

    uint32_t lbl_top  = alloc_label();
    uint32_t lbl_tail = alloc_label();
    uint32_t lbl_end  = alloc_label();

    /* helper: bound wire */
    #define PAR_BOUND_W() (bound_is_const ? emit_const_int(bound_c) \
                                          : read_flop(bound_loc->slot))

    /* entry guard: if !(i + span < bound) -> tail */
    {
        uint16_t iv = read_flop(iv_slot);
        uint16_t hi = emit_node(OP_ADD, FLAG_PURE, 0, iv, emit_const_int(span), WIRE_NONE, 0);
        uint16_t bw = PAR_BOUND_W();
        uint16_t c  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, hi, bw, WIRE_NONE, 0);
        flush_dirty_flops();
        emit_node(OP_BRZ, 0, 0, c, WIRE_NONE, WIRE_NONE, (int32_t)lbl_tail);
    }
    /* The loop head must re-read its operands from the flip-flops: the wire
     * cache describes this basic block only. */
    flush_and_invalidate_flops();
    emit_label(lbl_top);

    /* N independent lanes: all see their own value of the induction variable */
    for (int k = 0; k < nlanes; k++) {
        uint16_t saved_nloc = s_cur_core->num_locals;
        uint16_t saved_nif  = s_cur_core->num_int_flops;
        uint16_t saved_nff  = s_cur_core->num_fp_flops;
        uint32_t saved_lmem = s_cur_core->local_mem_bytes;

        uint16_t base = read_flop(iv_slot);
        uint16_t ivk  = (k == 0) ? base
                                 : emit_node(OP_ADD, FLAG_PURE, 0, base,
                                             emit_const_int((int64_t)k * step_c), WIRE_NONE, 0);
        write_flop(iv_slot, coerce_wire(ivk, make_type(TY_I64), iv_loc->type));
        s_pos = body_pos;
        synth_stmt();

        /* release per-lane block locals so the next lane starts clean */
        if (s_cur_core->local_mem_bytes == saved_lmem) {
            for (uint16_t q = saved_nloc; q < s_cur_core->num_locals; q++) {
                s_var_wire[q]  = WIRE_NONE;
                s_var_dirty[q] = 0;
            }
            s_cur_core->num_locals    = saved_nloc;
            s_cur_core->num_int_flops = saved_nif;
            s_cur_core->num_fp_flops  = saved_nff;
        }
        /* restore the lane's base so the next lane starts from the same i */
        if (k + 1 < nlanes) write_flop(iv_slot, base);
    }

    /* i += step (last lane held i + span), then close the group */
    {
        uint16_t cur = read_flop(iv_slot);
        uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, cur, emit_const_int(step_c), WIRE_NONE, 0);
        write_flop(iv_slot, coerce_wire(nxt, make_type(TY_I64), iv_loc->type));

        uint16_t hi = emit_node(OP_ADD, FLAG_PURE, 0, read_flop(iv_slot),
                                emit_const_int(span), WIRE_NONE, 0);
        uint16_t bw = PAR_BOUND_W();
        uint16_t c  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, hi, bw, WIRE_NONE, 0);
        flush_dirty_flops();
        emit_node(OP_BRNZ, 0, 0, c, WIRE_NONE, WIRE_NONE, (int32_t)lbl_top);
        flush_and_invalidate_flops();
    }
    #undef PAR_BOUND_W

    /* serial tail: handles the remainder when the trip count is not a multiple */
    emit_label(lbl_tail);
    {
        uint16_t iv = read_flop(iv_slot);
        uint16_t bw = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
        uint16_t c  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv, bw, WIRE_NONE, 0);
        flush_dirty_flops();
        emit_node(OP_BRZ, 0, 0, c, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
    }
    {
        uint16_t saved_nloc = s_cur_core->num_locals;
        uint16_t saved_nif  = s_cur_core->num_int_flops;
        uint16_t saved_nff  = s_cur_core->num_fp_flops;
        uint32_t saved_lmem = s_cur_core->local_mem_bytes;
        (void)saved_nloc; (void)saved_nif; (void)saved_nff; (void)saved_lmem;
        s_pos = body_pos;
        synth_stmt();
    }
    {
        uint16_t cur = read_flop(iv_slot);
        uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, cur, emit_const_int(step_c), WIRE_NONE, 0);
        write_flop(iv_slot, coerce_wire(nxt, make_type(TY_I64), iv_loc->type));
        flush_dirty_flops();
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_tail);
    }
    emit_label(lbl_end);
    flush_and_invalidate_flops();

    s_cur_core->par_unrolled    = (uint8_t)nlanes;
    s_cur_core->par_unroll_start = node_lo;
    s_cur_core->par_unroll_end   = g_cf.node_count;
    s_pos = body_end;
    return true;
}

/* Escaped-local prescan for an outlined body. Conservative: any `&ident` makes
 * that local stack-resident, which is always correct (only slower). Pass B's
 * prescan_escaped_locals() is bounded by the function braces, which do not exist
 * around an arbitrary loop body, so the range is explicit here. */
static void par_prescan_escaped(uint32_t s, uint32_t e) {
    s_escaped_count = 0;
    for (uint32_t p = s; p + 1 < e; p++) {
        if (g_cf.tokens[p].kind != TOK_AMP) continue;
        if (g_cf.tokens[p + 1].kind != TOK_IDENT) continue;
        CfStr name = tok_name(&g_cf.tokens[p + 1]);
        if (is_escaped_name(name)) continue;
        if (s_escaped_count < 64) s_escaped_names[s_escaped_count++] = name;
    }
}

/* Append one local to the outlined core (params and captures are locals here). */
static LocalVar *par_new_local(CfStr name, CType ty) {
    if (s_local_count >= MAX_LOCALS) cf_die(0, "parallel region: too many locals");
    if (s_cur_core->num_locals >= MAX_LOCALS) cf_die(0, "parallel region: too many flip-flops");
    uint16_t slot = s_cur_core->num_locals++;
    bool is_fp = ty_is_float(ty);
    s_cur_core->flop_is_fp[slot]     = is_fp ? 1 : 0;
    s_cur_core->flop_is_f32[slot]    = ty_is_f32(ty) ? 1 : 0;
    s_cur_core->flop_is_vec[slot]    = 0;
    cf_flop_count(s_cur_core, is_fp);
    LocalVar *lv = &s_locals[s_local_count++];
    memset(lv, 0, sizeof(*lv));
    lv->name = name;
    lv->type       = ty;
    lv->slot       = slot;
    lv->on_stack   = 0;
    lv->scope_depth = 0;
    lv->global_idx = -1;
    s_var_wire[slot]  = WIRE_NONE;
    s_var_dirty[slot] = 0;
    return lv;
}

/* Synthesize every recorded parallel region, after all function cores. */
static void synth_parallel_sites(void) {
    for (uint32_t si = 0; si < s_par_site_count; si++) {
        ParSite *ps = &s_par_sites[si];
        IPCore *core = &g_cf.cores[ps->core_id];

        s_cur_core_id = ps->core_id;
        s_cur_core    = core;
        core->start_node      = g_cf.node_count;
        core->num_locals      = 0;
        core->num_int_flops   = 0;
        core->num_fp_flops    = 0;
        core->local_mem_bytes = 0;
        s_local_count    = 0;
        s_scope_depth    = 0;
        s_loop_sp        = 0;
        s_user_lbl_count = 0;
        for (uint32_t i = 0; i < MAX_LOCALS; i++) {
            s_var_wire[i]  = WIRE_NONE;
            s_var_dirty[i] = 0;
        }

        par_prescan_escaped(ps->body_pos, ps->body_end);

        par_new_local(CF_STR_LIT("__cf_chunk"),   make_type(TY_I64));
        par_new_local(CF_STR_LIT("__cf_nchunks"), make_type(TY_I64));
        LocalVar *lv_ctx = par_new_local(CF_STR_LIT("__cf_ctx"), make_type(TY_VOID));
        lv_ctx->type.ptr_depth = 1;
        uint16_t ctx_slot = lv_ctx->slot;

        /* Seed captures from the caller's context block. */
        for (uint32_t i = 0; i < ps->ncaps; i++) {
            ParCap *c = &ps->caps[i];
            LocalVar *lv = par_new_local(c->name, c->type);
            if (c->is_red) {
                uint16_t z = ty_is_float(c->type) ? emit_const_f64(0) : emit_const_int(0);
                write_flop(lv->slot, coerce_wire(z, ty_is_float(c->type) ? make_type(TY_F64)
                                                                         : make_type(TY_I64), c->type));
                continue;
            }
            uint8_t mk = par_mem_kind(c->type);
            uint8_t fl = (mk == MEM_F64) ? (FLAG_FLOAT | FLAG_PURE) : FLAG_PURE;
            uint16_t v = emit_node(OP_MEM_LD, fl, MEM_AUX(mk, 0), read_flop(ctx_slot),
                                   WIRE_NONE, WIRE_NONE, (int32_t)c->ctx_off);
            write_flop(lv->slot, v);
        }
        flush_and_invalidate_flops();

        LocalVar *lv_iv = par_new_local(ps->iv_name, ps->iv_type);
        uint16_t iv_slot = lv_iv->slot;

        /* i = init + chunk * step */
        uint16_t ch = read_flop(0);
        uint16_t m  = emit_node(OP_MUL, FLAG_PURE, 0, ch, emit_const_int(ps->step_c), WIRE_NONE, 0);
        uint16_t i0 = emit_node(OP_ADD, FLAG_PURE, 0, m, emit_const_int(ps->init_c), WIRE_NONE, 0);
        write_flop(iv_slot, coerce_wire(i0, make_type(TY_I64), ps->iv_type));
        flush_and_invalidate_flops();

        /* bound wire: constant, or the captured local */
        int bi = ps->bound_is_const ? -1 : find_local(ps->bound_name);

        uint32_t lbl_top  = alloc_label();
        uint32_t lbl_step = alloc_label();
        uint32_t lbl_end  = alloc_label();

        uint16_t iv0, bw0;
        iv0 = read_flop(iv_slot);
        bw0 = ps->bound_is_const ? emit_const_int(ps->bound_c) : read_flop(s_locals[bi].slot);
        uint16_t c0 = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, bw0, WIRE_NONE, 0);
        flush_dirty_flops();
        emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
        emit_label(lbl_top);

        uint32_t prev_locals = s_local_count;
        uint8_t  prev_scope  = s_scope_depth;
        s_break_lbl[s_loop_sp]      = lbl_end;
        s_cont_lbl[s_loop_sp]       = lbl_step;
        s_loop_is_switch[s_loop_sp] = 0;
        s_loop_sp++;
        s_scope_depth++;
        s_pos = ps->body_pos;
        s_in_par_synth = true;
        synth_stmt();
        s_in_par_synth = false;
        s_scope_depth = prev_scope;
        s_local_count = prev_locals;
        s_loop_sp--;

        flush_dirty_flops();
        emit_label(lbl_step);
        flush_and_invalidate_flops();

        /* i += nchunks * step */
        uint16_t ivc = read_flop(iv_slot);
        uint16_t nch = read_flop(1);
        uint16_t str = emit_node(OP_MUL, FLAG_PURE, 0, nch, emit_const_int(ps->step_c), WIRE_NONE, 0);
        uint16_t ivn = emit_node(OP_ADD, FLAG_PURE, 0, ivc, str, WIRE_NONE, 0);
        write_flop(iv_slot, coerce_wire(ivn, make_type(TY_I64), ps->iv_type));
        flush_dirty_flops();
        /* if (i < bound) goto top */
        uint16_t ivc2 = read_flop(iv_slot);
        uint16_t bw2  = ps->bound_is_const ? emit_const_int(ps->bound_c) : read_flop(s_locals[bi].slot);
        uint16_t c2   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, ivc2, bw2, WIRE_NONE, 0);
        flush_dirty_flops();
        emit_node(OP_BRNZ, 0, 0, c2, WIRE_NONE, WIRE_NONE, (int32_t)lbl_top);
        flush_and_invalidate_flops();
        emit_label(lbl_end);

        /* Write this chunk's reduction partial (or zero) into ctx->partial[chunk]. */
        uint32_t part_off = ps->ncaps * 8u;
        {
            uint16_t cw = read_flop(0);
            uint16_t st; CType st_ty;
            if (ps->red_cap >= 0) {
                ParCap *rc = &ps->caps[ps->red_cap];
                int li = find_local(rc->name);
                st = read_flop(s_locals[li].slot);
                st_ty = rc->type;
            } else {
                st = emit_const_int(0);
                st_ty = make_type(TY_I64);
            }
            uint8_t mk = par_mem_kind(st_ty);
            uint8_t fl = (mk == MEM_F64) ? FLAG_FLOAT : 0;
            uint16_t offs = emit_node(OP_MUL, FLAG_PURE, 0, cw, emit_const_int(8), WIRE_NONE, 0);
            uint16_t addr = emit_node(OP_ADD, FLAG_PURE, 0, read_flop(ctx_slot), offs, WIRE_NONE, 0);
            flush_dirty_flops();
            emit_node(OP_MEM_ST, fl, MEM_AUX(mk, 0), addr, WIRE_NONE, st, (int32_t)part_off);
        }
        flush_and_invalidate_flops();
        emit_node(OP_RET, FLAG_PURE, 0, emit_const_int(0), WIRE_NONE, WIRE_NONE, 0);

        core->local_mem_bytes = (core->local_mem_bytes + 15u) & ~15u;
        core->end_node = g_cf.node_count;
    }
}

static bool try_synth_simd_for(uint32_t in_s, uint32_t in_e, uint32_t body_pos,
                               CfStr iv_name, LocalVar *iv_loc,
                               bool bound_is_const, int64_t bound_c, LocalVar *bound_loc) {
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    if (g_cf.target_arch == ARCH_RV64) return false; /* RV64IMAFD baseline: scalar/unrolled path */
    if (g_cf.target_arch == ARCH_WASM) return false; /* scalar MVP; Wasm SIMD is a later phase */
    if (g_cf.target_arch == ARCH_X64 && (g_cf.cli_flags & CLI_BARE_METAL)) return false;
    if (s_cur_core->num_locals + 10 >= MAX_LOCALS) return false;
    uint32_t in_len = (in_e > in_s) ? (in_e - in_s) : 0;
    if (in_len < 6 || g_cf.tokens[in_e - 1].kind != TOK_SEMI) return false;

    CfStr n0, n1, n2;

    /* --- V1: 64B/iter SIMD Fill: dst[iv] = const_or_var; --- */
    if ((in_len == 6 || in_len == 7) &&
        tok_is_arr_iv(in_s, iv_name, &n0) &&
        g_cf.tokens[in_s + 4].kind == TOK_ASSIGN) {
        SimdArr dst;
        if (resolve_simd_arr(n0, iv_loc, bound_loc, &dst)) {
            uint16_t scalar_w = WIRE_NONE;
            bool is_fp_arr = (dst.base_ty == TY_F32 || dst.base_ty == TY_F64);
            bool ok_val = false;
            int64_t iv_c = 0; double fp_c = 0.0;
            LocalVar *vloc = NULL;
            if (in_len == 6 && g_cf.tokens[in_s + 5].kind == TOK_INT) {
                iv_c = g_cf.tokens[in_s + 5].val; fp_c = (double)iv_c; ok_val = true;
            } else if (in_len == 7 && g_cf.tokens[in_s + 5].kind == TOK_MINUS &&
                       g_cf.tokens[in_s + 6].kind == TOK_INT) {
                iv_c = -g_cf.tokens[in_s + 6].val; fp_c = (double)iv_c; ok_val = true;
            } else if (in_len == 6 && g_cf.tokens[in_s + 5].kind == TOK_FLOAT && is_fp_arr) {
                memcpy(&fp_c, &g_cf.tokens[in_s + 5].val, 8); ok_val = true;
            } else if (in_len == 6 && g_cf.tokens[in_s + 5].kind == TOK_IDENT) {
                n1 = tok_name(&g_cf.tokens[in_s + 5]);
                int vi = find_local(n1);
                if (vi >= 0 && !s_locals[vi].on_stack && s_locals[vi].type.ptr_depth == 0 &&
                    !s_locals[vi].type.is_array && &s_locals[vi] != iv_loc && &s_locals[vi] != bound_loc) {
                    vloc = &s_locals[vi];
                    if (is_fp_arr == ty_is_float(vloc->type)) ok_val = true;
                }
            }
            if (ok_val) {
                int step_e = dst.lanes * 4; /* 64 bytes/iter */
                int cur_slot = alloc_temp_int_slot();
                int end_slot = alloc_temp_int_slot();
                int vec_slot = alloc_temp_vec_slot();
                uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

                uint16_t bw0   = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                uint16_t kst   = emit_const_int(step_e - 1);
                uint16_t lim   = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
                uint16_t iv0   = read_flop(iv_loc->slot);
                uint16_t c0    = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
                flush_dirty_flops();
                emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                if (vloc) {
                    scalar_w = coerce_wire(read_flop(vloc->slot), vloc->type, make_type(dst.base_ty));
                } else if (is_fp_arr) {
                    if (dst.base_ty == TY_F32) {
                        scalar_w = emit_const_f32((float)fp_c);
                    } else {
                        int64_t fbits = 0; memcpy(&fbits, &fp_c, 8);
                        scalar_w = emit_const_f64(fbits);
                    }
                } else {
                    scalar_w = emit_const_int(iv_c);
                }
                uint16_t vs   = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, scalar_w, WIRE_NONE, WIRE_NONE, 0);
                uint16_t base = emit_simd_arr_base(&dst);
                uint16_t cur0 = emit_node(OP_ADD, FLAG_PURE, 0, base, emit_simd_scaled_iv(iv0, dst.elem_sh), WIRE_NONE, 0);
                uint16_t end0 = emit_node(OP_ADD, FLAG_PURE, 0, base, emit_simd_scaled_iv(lim, dst.elem_sh), WIRE_NONE, 0);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vs, WIRE_NONE, WIRE_NONE, vec_slot);
                emit_node(OP_FFLOP_WR, 0, 0, cur0, WIRE_NONE, WIRE_NONE, cur_slot);
                emit_node(OP_FFLOP_WR, 0, 0, end0, WIRE_NONE, WIRE_NONE, end_slot);
                flush_and_invalidate_flops();

                emit_label(lbl_vec);
                {
                    uint16_t cp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                    uint16_t vv = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vec_slot);
                    emit_node(OP_VSTORE, 0, dst.vec_kind, cp, WIRE_NONE, vv, 0);
                    emit_node(OP_VSTORE, 0, dst.vec_kind, cp, WIRE_NONE, vv, 16);
                    emit_node(OP_VSTORE, 0, dst.vec_kind, cp, WIRE_NONE, vv, 32);
                    emit_node(OP_VSTORE, 0, dst.vec_kind, cp, WIRE_NONE, vv, 48);
                    uint16_t k64 = emit_const_int(64);
                    uint16_t np  = emit_node(OP_ADD, FLAG_PURE, 0, cp, k64, WIRE_NONE, 0);
                    uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, end_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, np, WIRE_NONE, WIRE_NONE, cur_slot);
                    uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, np, ep, WIRE_NONE, 0);
                    emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
                }
                flush_and_invalidate_flops();
                {
                    uint16_t cp   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                    uint16_t base2 = emit_simd_arr_base(&dst);
                    uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, cp, base2, WIRE_NONE, 0);
                    uint16_t niv  = dst.elem_sh ? emit_node(OP_LSR_IMM, FLAG_PURE, dst.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0) : diff;
                    write_flop(iv_loc->slot, niv);
                    flush_dirty_flops();
                }
                flush_and_invalidate_flops();
                emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
                return true;
            }
        }
    }

    /* --- V2 & V3: 64B/iter SIMD Copy (`dst[iv] = src[iv]`) or In-Place Op (`dst[iv] op= src[iv]`) --- */
    if (in_len == 10 &&
        tok_is_arr_iv(in_s, iv_name, &n0) &&
        tok_is_arr_iv(in_s + 5, iv_name, &n1)) {
        uint16_t aop = g_cf.tokens[in_s + 4].kind;
        SimdArr dst, src;
        if (resolve_simd_arr(n0, iv_loc, bound_loc, &dst) &&
            resolve_simd_arr(n1, iv_loc, bound_loc, &src) &&
            dst.elem_sz == src.elem_sz &&
            (aop == TOK_ASSIGN ||
             ((aop == TOK_PIPEEQ || aop == TOK_AMPEQ || aop == TOK_CARETEQ) &&
              dst.base_ty != TY_F32 && dst.base_ty != TY_F64) ||
             ((aop == TOK_PLUSEQ || aop == TOK_MINUSEQ) && dst.vec_kind != VEC_I8x16 && dst.base_ty == src.base_ty) ||
             (aop == TOK_STAREQ && (dst.vec_kind == VEC_I32x4 || dst.vec_kind == VEC_F32x4 || dst.vec_kind == VEC_F64x2) &&
              dst.base_ty == src.base_ty))) {
            int step_e = dst.lanes * 4; /* 64 bytes/iter */
            int d_slot = alloc_temp_int_slot();
            int s_slot = alloc_temp_int_slot();
            int e_slot = alloc_temp_int_slot();
            uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

            uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
            uint16_t kst = emit_const_int(step_e - 1);
            uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
            uint16_t iv0 = read_flop(iv_loc->slot);
            uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
            flush_dirty_flops();
            emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

            uint16_t db = emit_simd_arr_base(&dst);
            uint16_t sb = emit_simd_arr_base(&src);
            if (!(dst.is_glob && src.is_glob && dst.id != src.id)) {
                emit_simd_alias_guard(db, sb, 64, lbl_rem_check);
            }
            uint16_t scaled_iv  = emit_simd_scaled_iv(iv0, dst.elem_sh);
            uint16_t scaled_lim = emit_simd_scaled_iv(lim, dst.elem_sh);
            uint16_t d0 = emit_node(OP_ADD, FLAG_PURE, 0, db, scaled_iv, WIRE_NONE, 0);
            uint16_t s0 = emit_node(OP_ADD, FLAG_PURE, 0, sb, scaled_iv, WIRE_NONE, 0);
            uint16_t e0 = emit_node(OP_ADD, FLAG_PURE, 0, sb, scaled_lim, WIRE_NONE, 0);
            emit_node(OP_FFLOP_WR, 0, 0, d0, WIRE_NONE, WIRE_NONE, d_slot);
            emit_node(OP_FFLOP_WR, 0, 0, s0, WIRE_NONE, WIRE_NONE, s_slot);
            emit_node(OP_FFLOP_WR, 0, 0, e0, WIRE_NONE, WIRE_NONE, e_slot);
            flush_and_invalidate_flops();

            emit_label(lbl_vec);
            {
                uint16_t dp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
                uint16_t sp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
                for (int u = 0; u < 4; u++) {
                    int32_t off = u * 16;
                    uint16_t vs = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, sp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vo = vs;
                    if (aop != TOK_ASSIGN) {
                        uint16_t vd = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, dp, WIRE_NONE, WIRE_NONE, off);
                        if (aop == TOK_AMPEQ || aop == TOK_PIPEEQ || aop == TOK_CARETEQ) {
                            uint8_t bkind = (aop == TOK_AMPEQ) ? 0 : (aop == TOK_PIPEEQ ? 1 : 2);
                            vo = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, bkind, vd, vs, WIRE_NONE, 0);
                        } else {
                            uint8_t vop = (aop == TOK_PLUSEQ) ? OP_VADD : (aop == TOK_MINUSEQ ? OP_VSUB : OP_VMUL);
                            vo = emit_node(vop, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, vd, vs, WIRE_NONE, 0);
                        }
                    }
                    emit_node(OP_VSTORE, 0, dst.vec_kind, dp, WIRE_NONE, vo, off);
                }
                uint16_t k64 = emit_const_int(64);
                uint16_t ndp = emit_node(OP_ADD, FLAG_PURE, 0, dp, k64, WIRE_NONE, 0);
                uint16_t nsp = emit_node(OP_ADD, FLAG_PURE, 0, sp, k64, WIRE_NONE, 0);
                uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                emit_node(OP_FFLOP_WR, 0, 0, ndp, WIRE_NONE, WIRE_NONE, d_slot);
                emit_node(OP_FFLOP_WR, 0, 0, nsp, WIRE_NONE, WIRE_NONE, s_slot);
                uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, nsp, ep, WIRE_NONE, 0);
                emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
            }
            flush_and_invalidate_flops();
            {
                uint16_t sp   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
                uint16_t sb2  = emit_simd_arr_base(&src);
                uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, sp, sb2, WIRE_NONE, 0);
                uint16_t niv  = dst.elem_sh ? emit_node(OP_LSR_IMM, FLAG_PURE, dst.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0) : diff;
                write_flop(iv_loc->slot, niv);
                flush_dirty_flops();
            }
            flush_and_invalidate_flops();
            emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
            return true;
        }
    }

    /* --- V4a: 32B/iter SIMD SAXPY: y[iv] += a * x[iv]; --- */
    if (in_len == 12 &&
        tok_is_arr_iv(in_s, iv_name, &n0) &&
        g_cf.tokens[in_s + 4].kind == TOK_PLUSEQ &&
        g_cf.tokens[in_s + 5].kind == TOK_IDENT &&
        g_cf.tokens[in_s + 6].kind == TOK_STAR &&
        tok_is_arr_iv(in_s + 7, iv_name, &n1)) {
        n2 = tok_name(&g_cf.tokens[in_s + 5]);
        SimdArr y_arr, x_arr;
        int ai = find_local(n2);
        if (ai >= 0 && !s_locals[ai].on_stack && ty_is_float(s_locals[ai].type) &&
            resolve_simd_arr(n0, iv_loc, bound_loc, &y_arr) &&
            resolve_simd_arr(n1, iv_loc, bound_loc, &x_arr) &&
            y_arr.base_ty == x_arr.base_ty &&
            (y_arr.base_ty == TY_F32 || y_arr.base_ty == TY_F64)) {
            int step_e = y_arr.lanes * 2; /* 32 bytes/iter */
            int y_slot = alloc_temp_int_slot();
            int x_slot = alloc_temp_int_slot();
            int e_slot = alloc_temp_int_slot();
            int a_slot = alloc_temp_vec_slot();
            uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

            uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
            uint16_t kst = emit_const_int(step_e - 1);
            uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
            uint16_t iv0 = read_flop(iv_loc->slot);
            uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
            flush_dirty_flops();
            emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

            uint16_t yb = emit_simd_arr_base(&y_arr);
            uint16_t xb = emit_simd_arr_base(&x_arr);
            if (!(y_arr.is_glob && x_arr.is_glob && y_arr.id != x_arr.id)) {
                emit_simd_alias_guard(yb, xb, 32, lbl_rem_check);
            }
            uint16_t aw  = coerce_wire(read_flop(s_locals[ai].slot), s_locals[ai].type, make_type(y_arr.base_ty));
            uint16_t va  = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, y_arr.vec_kind, aw, WIRE_NONE, WIRE_NONE, 0);
            uint16_t siv = emit_simd_scaled_iv(iv0, y_arr.elem_sh);
            uint16_t slm = emit_simd_scaled_iv(lim, y_arr.elem_sh);
            emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, va, WIRE_NONE, WIRE_NONE, a_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, yb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, y_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, xb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, x_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, xb, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
            flush_and_invalidate_flops();

            emit_label(lbl_vec);
            {
                uint16_t yp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, y_slot);
                uint16_t xp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, x_slot);
                uint16_t vav = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, a_slot);
                for (int u = 0; u < 2; u++) {
                    int32_t off = u * 16;
                    uint16_t vx = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, y_arr.vec_kind, xp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vy = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, y_arr.vec_kind, yp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vr = emit_node(OP_VFMA,  FLAG_PURE | FLAG_FLOAT, y_arr.vec_kind, vav, vx, vy, 0);
                    emit_node(OP_VSTORE, 0, y_arr.vec_kind, yp, WIRE_NONE, vr, off);
                }
                uint16_t k32 = emit_const_int(32);
                uint16_t nyp = emit_node(OP_ADD, FLAG_PURE, 0, yp, k32, WIRE_NONE, 0);
                uint16_t nxp = emit_node(OP_ADD, FLAG_PURE, 0, xp, k32, WIRE_NONE, 0);
                uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                emit_node(OP_FFLOP_WR, 0, 0, nyp, WIRE_NONE, WIRE_NONE, y_slot);
                emit_node(OP_FFLOP_WR, 0, 0, nxp, WIRE_NONE, WIRE_NONE, x_slot);
                uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, nxp, ep, WIRE_NONE, 0);
                emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
            }
            flush_and_invalidate_flops();
            {
                uint16_t xp   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, x_slot);
                uint16_t xb2  = emit_simd_arr_base(&x_arr);
                uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, xp, xb2, WIRE_NONE, 0);
                write_flop(iv_loc->slot, emit_node(OP_LSR_IMM, FLAG_PURE, y_arr.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0));
                flush_dirty_flops();
            }
            flush_and_invalidate_flops();
            emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
            return true;
        }
    }

    /* --- V5: 32B/iter SIMD Reduction: acc += a[iv]; or acc += a[iv] * b[iv]; --- */
    if ((in_len == 7 || in_len == 12) &&
        g_cf.tokens[in_s].kind == TOK_IDENT &&
        g_cf.tokens[in_s + 1].kind == TOK_PLUSEQ &&
        tok_is_arr_iv(in_s + 2, iv_name, &n0)) {
        bool is_dot = (in_len == 12 && g_cf.tokens[in_s + 6].kind == TOK_STAR &&
                       tok_is_arr_iv(in_s + 7, iv_name, &n1));
        if (in_len == 7 || is_dot) {
            n2 = tok_name(&g_cf.tokens[in_s]);
            int ai = find_local(n2);
            SimdArr a_arr, b_arr;
            if (ai >= 0 && !s_locals[ai].on_stack && s_locals[ai].type.ptr_depth == 0 &&
                !s_locals[ai].type.is_array && &s_locals[ai] != iv_loc && &s_locals[ai] != bound_loc &&
                resolve_simd_arr(n0, iv_loc, bound_loc, &a_arr) &&
                (!is_dot || (resolve_simd_arr(n1, iv_loc, bound_loc, &b_arr) && b_arr.base_ty == a_arr.base_ty))) {
                LocalVar *acc_loc = &s_locals[ai];
                bool ok_red = false;
                if (a_arr.base_ty == TY_F64 && acc_loc->type.base == TY_F64) ok_red = true;
                else if (a_arr.base_ty == TY_F32 && acc_loc->type.base == TY_F32) ok_red = true;
                else if (a_arr.base_ty == TY_I32 && acc_loc->type.base == TY_I32) ok_red = true;
                else if (a_arr.base_ty == TY_I64 && acc_loc->type.base == TY_I64 && !is_dot) ok_red = true;

                if (ok_red) {
                    int step_e = a_arr.lanes * 2; /* 32 bytes/iter */
                    int p0_slot = alloc_temp_int_slot();
                    int p1_slot = is_dot ? alloc_temp_int_slot() : -1;
                    int e_slot  = alloc_temp_int_slot();
                    int va0_sl  = alloc_temp_vec_slot();
                    int va1_sl  = alloc_temp_vec_slot();
                    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

                    uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                    uint16_t kst = emit_const_int(step_e - 1);
                    uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
                    uint16_t iv0 = read_flop(iv_loc->slot);
                    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                    bool is_fp = (a_arr.base_ty == TY_F32 || a_arr.base_ty == TY_F64);
                    uint16_t z_sc = is_fp ? (a_arr.base_ty == TY_F32 ? emit_const_f32(0.0f) : emit_const_f64(0))
                                          : emit_const_int(0);
                    uint16_t vz   = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, z_sc, WIRE_NONE, WIRE_NONE, 0);
                    uint16_t ab   = emit_simd_arr_base(&a_arr);
                    uint16_t siv  = emit_simd_scaled_iv(iv0, a_arr.elem_sh);
                    uint16_t slm  = emit_simd_scaled_iv(lim, a_arr.elem_sh);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vz, WIRE_NONE, WIRE_NONE, va0_sl);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vz, WIRE_NONE, WIRE_NONE, va1_sl);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ab, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p0_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ab, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
                    if (is_dot) {
                        uint16_t bb = emit_simd_arr_base(&b_arr);
                        emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, bb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p1_slot);
                    }
                    flush_and_invalidate_flops();

                    emit_label(lbl_vec);
                    {
                        uint16_t p0  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                        uint16_t p1  = is_dot ? emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p1_slot) : WIRE_NONE;
                        uint16_t ac0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va0_sl);
                        uint16_t ac1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va1_sl);
                        uint16_t a0  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, p0, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t a1  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, p0, WIRE_NONE, WIRE_NONE, 16);
                        if (is_dot) {
                            uint16_t b0 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, p1, WIRE_NONE, WIRE_NONE, 0);
                            uint16_t b1 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, p1, WIRE_NONE, WIRE_NONE, 16);
                            if (is_fp) {
                                ac0 = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, a0, b0, ac0, 0);
                                ac1 = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, a1, b1, ac1, 0);
                            } else {
                                uint16_t m0 = emit_node(OP_VMUL, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, a0, b0, WIRE_NONE, 0);
                                uint16_t m1 = emit_node(OP_VMUL, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, a1, b1, WIRE_NONE, 0);
                                ac0 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, ac0, m0, WIRE_NONE, 0);
                                ac1 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, ac1, m1, WIRE_NONE, 0);
                            }
                        } else {
                            ac0 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, ac0, a0, WIRE_NONE, 0);
                            ac1 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, ac1, a1, WIRE_NONE, 0);
                        }
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac0, WIRE_NONE, WIRE_NONE, va0_sl);
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac1, WIRE_NONE, WIRE_NONE, va1_sl);
                        uint16_t k32 = emit_const_int(32);
                        uint16_t np0 = emit_node(OP_ADD, FLAG_PURE, 0, p0, k32, WIRE_NONE, 0);
                        emit_node(OP_FFLOP_WR, 0, 0, np0, WIRE_NONE, WIRE_NONE, p0_slot);
                        if (is_dot) {
                            uint16_t np1 = emit_node(OP_ADD, FLAG_PURE, 0, p1, k32, WIRE_NONE, 0);
                            emit_node(OP_FFLOP_WR, 0, 0, np1, WIRE_NONE, WIRE_NONE, p1_slot);
                        }
                        uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                        uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, np0, ep, WIRE_NONE, 0);
                        emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
                    }
                    flush_and_invalidate_flops();
                    /* Horizontal reduction -> acc += hsum(va0 + va1); restore iv */
                    {
                        uint16_t ac0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va0_sl);
                        uint16_t ac1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va1_sl);
                        uint16_t vsm = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, ac0, ac1, WIRE_NONE, 0);
                        uint8_t  hfl = FLAG_PURE | (is_fp ? (FLAG_FLOAT | (a_arr.base_ty == TY_F32 ? FLAG_F32 : 0)) : 0);
                        uint16_t hsm = emit_node(OP_VHSUM, hfl, a_arr.vec_kind, vsm, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t cur_acc = read_flop(acc_loc->slot);
                        uint16_t new_acc = emit_node(is_fp ? OP_FADD : OP_ADD, hfl, 0, cur_acc, hsm, WIRE_NONE, 0);
                        if (acc_loc->type.base == TY_I32) {
                            new_acc = emit_node(OP_SXTW, FLAG_PURE, 0, new_acc, WIRE_NONE, WIRE_NONE, 0);
                        }
                        write_flop(acc_loc->slot, new_acc);
                        uint16_t p0   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                        uint16_t ab2  = emit_simd_arr_base(&a_arr);
                        uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, p0, ab2, WIRE_NONE, 0);
                        write_flop(iv_loc->slot, emit_node(OP_LSR_IMM, FLAG_PURE, a_arr.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0));
                        flush_dirty_flops();
                    }
                    flush_and_invalidate_flops();
                    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
                    return true;
                }
            }
        }
    }

    return false;
}

static bool expr_has_short_circuit(uint32_t pos, uint16_t end_tok) {
    int depth = 0;
    bool found = false;
    while (g_cf.tokens[pos].kind != TOK_EOF) {
        uint16_t tk = g_cf.tokens[pos].kind;
        if (tk == TOK_LPAREN || tk == TOK_LBRACK) {
            depth++;
        } else if (tk == TOK_RPAREN || tk == TOK_RBRACK) {
            if (depth == 0) {
                if (tk == end_tok) break;
                return false;
            }
            depth--;
        } else if (depth == 0) {
            if (tk == end_tok) break;
            if (tk == TOK_LAND || tk == TOK_LOR) found = true;
            else if (tk == TOK_COMMA || tk == TOK_QUEST || tk == TOK_COLON ||
                     tk == TOK_ASSIGN || (tk >= TOK_PLUSEQ && tk <= TOK_RSHIFTEQ)) {
                return false;
            }
        }
        pos++;
    }
    return found;
}

static bool scan_next_top_op(uint32_t pos, uint16_t stop_tok, uint16_t target_op) {
    int depth = 0;
    while (g_cf.tokens[pos].kind != TOK_EOF) {
        uint16_t tk = g_cf.tokens[pos].kind;
        if (tk == TOK_LPAREN || tk == TOK_LBRACK) depth++;
        else if (tk == TOK_RPAREN || tk == TOK_RBRACK) {
            if (depth == 0) return false;
            depth--;
        } else if (depth == 0) {
            if (tk == target_op) return true;
            if (tk == stop_tok || tk == TOK_SEMI) return false;
        }
        pos++;
    }
    return false;
}

static void synth_branch_false_or(uint32_t false_lbl);
static void synth_branch_true_or(uint32_t true_lbl);

static void synth_branch_atom(bool jump_if_true, uint32_t target_lbl) {
    if (peek_kind() == TOK_LPAREN && expr_has_short_circuit(s_pos + 1, TOK_RPAREN)) {
        uint32_t p = s_pos + 1;
        int depth = 0;
        while (g_cf.tokens[p].kind != TOK_EOF) {
            uint16_t tk = g_cf.tokens[p].kind;
            if (tk == TOK_LPAREN || tk == TOK_LBRACK) depth++;
            else if (tk == TOK_RPAREN || tk == TOK_RBRACK) {
                if (depth == 0) break;
                depth--;
            }
            p++;
        }
        uint16_t after = (g_cf.tokens[p].kind == TOK_RPAREN) ? g_cf.tokens[p + 1].kind : TOK_EOF;
        if (after == TOK_RPAREN || after == TOK_SEMI || after == TOK_LAND || after == TOK_LOR) {
            s_pos++;
            if (jump_if_true) synth_branch_true_or(target_lbl);
            else              synth_branch_false_or(target_lbl);
            expect_tok(TOK_RPAREN, "')'");
            return;
        }
    }
    ExprVal v = synth_prec(3);
    uint16_t bw = to_bool_wire(v);
    flush_dirty_flops();
    emit_node(jump_if_true ? OP_BRNZ : OP_BRZ, 0, 0, bw, WIRE_NONE, WIRE_NONE, (int32_t)target_lbl);
    flush_and_invalidate_flops();
}

static void synth_branch_false_and(uint32_t false_lbl) {
    synth_branch_atom(false, false_lbl);
    while (peek_kind() == TOK_LAND) {
        s_pos++;
        synth_branch_atom(false, false_lbl);
    }
}

static void synth_branch_true_and(uint32_t true_lbl) {
    if (!scan_next_top_op(s_pos, TOK_LOR, TOK_LAND)) {
        synth_branch_atom(true, true_lbl);
        return;
    }
    uint32_t lbl_skip = alloc_label();
    while (scan_next_top_op(s_pos, TOK_LOR, TOK_LAND)) {
        synth_branch_atom(false, lbl_skip);
        expect_tok(TOK_LAND, "'&&'");
    }
    synth_branch_atom(true, true_lbl);
    emit_label(lbl_skip);
}

static void synth_branch_false_or(uint32_t false_lbl) {
    if (!scan_next_top_op(s_pos, TOK_RPAREN, TOK_LOR)) {
        synth_branch_false_and(false_lbl);
        return;
    }
    uint32_t lbl_true = alloc_label();
    while (scan_next_top_op(s_pos, TOK_RPAREN, TOK_LOR)) {
        synth_branch_true_and(lbl_true);
        expect_tok(TOK_LOR, "'||'");
    }
    synth_branch_false_and(false_lbl);
    emit_label(lbl_true);
}

static void synth_branch_true_or(uint32_t true_lbl) {
    synth_branch_true_and(true_lbl);
    while (peek_kind() == TOK_LOR) {
        s_pos++;
        synth_branch_true_and(true_lbl);
    }
}

static uint32_t get_or_alloc_user_label(CfStr name, bool mark_def) {
    for (uint32_t i = 0; i < s_user_lbl_count; i++) {
        if (cf_str_eq(s_user_lbls[i].name, name)) {
            if (mark_def) s_user_lbls[i].defined = 1;
            return s_user_lbls[i].lbl_id;
        }
    }
    if (s_user_lbl_count >= 64) cf_die((int)cur_line(), "too many goto labels in function");
    UserLabel *ul = &s_user_lbls[s_user_lbl_count++];
    ul->name = name;
    ul->lbl_id   = alloc_label();
    ul->defined  = mark_def ? 1 : 0;
    return ul->lbl_id;
}

static void synth_stmt(void) {
    uint16_t k = peek_kind();

    /* The break/continue stacks are fixed at 32 entries and none of the eight
     * push sites checked the depth, so a 33rd nested loop or switch wrote past
     * s_break_lbl[]/s_cont_lbl[]/s_loop_is_switch[] into adjacent .bss.  Every
     * push is reached from one of these four statement keywords, and
     * synth_parallel_sites() re-seeds s_loop_sp to 0 before its own push, so
     * checking here covers all eight. */
    if (s_loop_sp >= 32 &&
        (k == TOK_KW_FOR || k == TOK_KW_WHILE || k == TOK_KW_DO || k == TOK_KW_SWITCH))
        cf_die((int)cur_line(), "nested loops/switches exceed %d", 32);

    if (k == TOK_SEMI) { s_pos++; return; }
    if (k == TOK_LBRACE) { synth_block(); return; }

    /* User label: `ident: stmt` */
    if (k == TOK_IDENT && g_cf.tokens[s_pos + 1].kind == TOK_COLON) {
        CfStr lname = tok_name(cur_tok());
        s_pos += 2;
        flush_and_invalidate_flops();
        emit_label(get_or_alloc_user_label(lname, true));
        if (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
            synth_stmt();
        }
        return;
    }

    /* goto label; */
    if (k == TOK_KW_GOTO) {
        s_pos++;
        if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected label name after goto");
        CfStr lname = tok_name(cur_tok());
        s_pos++;
        expect_tok(TOK_SEMI, "';' after goto");
        uint32_t lid = get_or_alloc_user_label(lname, false);
        flush_and_invalidate_flops();
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lid);
        return;
    }

    /* return [expr]; (with automatic O(1) self-tail-call optimization!) */
    if (k == TOK_KW_RETURN) {
        s_pos++;
        if (peek_kind() == TOK_SEMI) {
            s_pos++;
            flush_dirty_flops();
            emit_node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
            flush_and_invalidate_flops();
            return;
        }
        /* Check for direct self-tail-call: return <cur_core_name>(args); */
        if (peek_kind() == TOK_IDENT &&
            tok_is_ident_eq(cur_tok(), symbol_name(SYM_CORE, s_cur_core_id)) &&
            g_cf.tokens[s_pos + 1].kind == TOK_LPAREN &&
            s_cur_core->local_mem_bytes == 0 &&
            !cf_preemptible_function(s_cur_core) &&
            !ty_is_struct(s_cur_core->ret_type)) {
            uint32_t p = s_pos + 2;
            int depth = 1;
            while (g_cf.tokens[p].kind != TOK_EOF && depth > 0) {
                if (g_cf.tokens[p].kind == TOK_LPAREN) depth++;
                else if (g_cf.tokens[p].kind == TOK_RPAREN) depth--;
                p++;
            }
            if (g_cf.tokens[p].kind == TOK_SEMI) {
                uint32_t tail_pos = s_pos;  /* the function name: bail-out point */
                /* The whole tail-call attempt is speculative: the arguments are
                 * parsed (and may emit calls with real side effects) before we
                 * discover whether the call can actually be a tail call.  If it
                 * cannot, everything it emitted has to come back out, or the
                 * ordinary `return expr;` path would emit the argument
                 * evaluation a second time.  Same snapshot shape as sizeof(). */
                uint32_t saved_nodes   = g_cf.node_count;
                uint32_t saved_consts  = g_cf.const_count;
                uint32_t saved_labels  = g_cf.label_count;
                uint16_t saved_locals  = s_cur_core ? s_cur_core->num_locals : 0;
                uint16_t save_vw[MAX_LOCALS];
                uint8_t  save_vd[MAX_LOCALS];
                memcpy(save_vw, s_var_wire, sizeof(save_vw));
                memcpy(save_vd, s_var_dirty, sizeof(save_vd));
                s_pos += 2; /* skip name and '(' */
                ExprVal args[MAX_CALL_ARGS];
                uint16_t nargs = 0;
                if (peek_kind() != TOK_RPAREN) {
                    for (;;) {
                        if (nargs >= MAX_CALL_ARGS) cf_die((int)cur_line(), "too many call arguments (max %d)", MAX_CALL_ARGS);
                        args[nargs++] = synth_assign();
                        if (peek_kind() == TOK_COMMA) { s_pos++; continue; }
                        break;
                    }
                }
                expect_tok(TOK_RPAREN, "')'");
                expect_tok(TOK_SEMI, "';'");
                check_call_arity((int)cur_line(), symbol_name(SYM_CORE, s_cur_core_id), (unsigned)nargs,
                                 s_cur_core->num_params, s_cur_core->is_variadic != 0);
                /* Index with `i < num_params`, not `i < nargs`: param_types has
                 * 16 slots while nargs reaches MAX_CALL_ARGS(64), so a variadic
                 * self-tail-call read past the end of the array. */
                uint16_t coerced[MAX_CALL_ARGS];
                for (uint16_t i = 0; i < nargs; i++) {
                    CType pty = (i < s_cur_core->num_params)
                                ? s_cur_core->param_types[i] : args[i].type;
                    coerced[i] = coerce_wire(args[i].wire, args[i].type, pty);
                }
                /* Does any argument miss the register file?  A self-tail-call
                 * lowers to a bare `b` to the callee's body, but OP_ARG has
                 * already subtracted an outgoing stack area from sp for the
                 * arguments past x0-x7/d0-d7 -- and OP_CORE_TAIL, unlike
                 * OP_CORE_CALL and OP_EXTERN_CALL, neither releases it nor
                 * places the arguments where the callee will look for them.
                 * `return f(12 int args)` therefore crashed with SIGBUS on
                 * every backend, while the identical call written as
                 * `int r = f(...); return r;` was correct.  Rather than try to
                 * build a real stack-argument tail call, fall back to the
                 * normal call+return path.  x86-64 has only 6 integer regs. */
                int int_regs = (g_cf.target_arch == ARCH_X64) ? 6 : 8;
                int n_int = 0, n_fp = 0;
                bool stack_args = false;
                for (uint16_t i = 0; i < nargs; i++) {
                    CType pty = (i < s_cur_core->num_params)
                                ? s_cur_core->param_types[i] : args[i].type;
                    if (type_wire_flags(pty) & FLAG_FLOAT) {
                        if (n_fp++ >= 8) stack_args = true;
                    } else {
                        if (n_int++ >= int_regs) stack_args = true;
                    }
                }
                if (!stack_args) {
                    uint8_t int_idx = 0, fp_idx = 0;
                    for (uint16_t i = 0; i < nargs; i++) {
                        CType pty = (i < s_cur_core->num_params)
                                    ? s_cur_core->param_types[i] : args[i].type;
                        uint8_t fl = type_wire_flags(pty);
                        uint8_t ridx = (fl & FLAG_FLOAT) ? fp_idx++ : int_idx++;
                        uint16_t an = emit_node(OP_ARG, fl, ridx, coerced[i], WIRE_NONE, WIRE_NONE, 0);
                        g_cf.nodes[an].next = 0xFFFFu;
                    }
                    emit_node(OP_CORE_TAIL, 0, (uint8_t)((fp_idx << 4) | int_idx),
                              WIRE_NONE, WIRE_NONE, WIRE_NONE, s_cur_core_id);
                    g_cf.stat_tail_calls++;
                    flush_and_invalidate_flops();
                    return;
                }
                /* Rewind so the ordinary `return expr;` path re-parses the
                 * statement, and discard everything the speculative attempt
                 * emitted. */
                g_cf.node_count  = saved_nodes;
                g_cf.const_count = saved_consts;
                g_cf.label_count = saved_labels;
                if (s_cur_core) s_cur_core->num_locals = saved_locals;
                memcpy(s_var_wire, save_vw, sizeof(save_vw));
                memcpy(s_var_dirty, save_vd, sizeof(save_vd));
                s_pos = tail_pos;
            }
        }
        ExprVal rv = synth_expr();
        expect_tok(TOK_SEMI, "';' after return");
        uint16_t rw = coerce_wire(rv.wire, rv.type, s_cur_core->ret_type);
        flush_dirty_flops();
        emit_node(OP_RET, type_wire_flags(s_cur_core->ret_type), 0, rw, WIRE_NONE, WIRE_NONE, 0);
        flush_and_invalidate_flops();
        return;
    }

    /* if (cond) stmt [else stmt] — with automatic Branchless OP_MUX & direct short-circuit! */
    if (k == TOK_KW_IF) {
        s_pos++;
        expect_tok(TOK_LPAREN, "'(' after if");
        if (expr_has_short_circuit(s_pos, TOK_RPAREN)) {
            uint32_t lbl_else = alloc_label();
            uint32_t lbl_end  = alloc_label();
            synth_branch_false_or(lbl_else);
            expect_tok(TOK_RPAREN, "')' after if condition");
            synth_stmt();
            flush_and_invalidate_flops();
            if (peek_kind() == TOK_KW_ELSE) {
                s_pos++;
                emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
                emit_label(lbl_else);
                synth_stmt();
                flush_and_invalidate_flops();
                emit_label(lbl_end);
            } else {
                emit_label(lbl_else);
            }
            return;
        }
        ExprVal cond = synth_expr();
        expect_tok(TOK_RPAREN, "')' after if condition");
        uint16_t cw = to_bool_wire(cond);

        /* Lookahead: can both branches synthesize as pure branchless MUX?
         * RV64IMAFD has no conditional select, so if-conversion is a pessimisation
         * there: it forces both arms to be computed eagerly, while a real branch
         * executes only one. Keep the branching form on RV64 (same reason the SIMD
         * path is disabled for it). */
        uint32_t probe = s_pos;
        if (g_cf.target_arch != ARCH_RV64 &&
            can_mux_branch(&probe) && g_cf.tokens[probe].kind == TOK_KW_ELSE) {
            uint32_t probe_else = probe + 1;
            if (can_mux_branch(&probe_else)) {
                /* Snapshot SSA wire table before then-branch */
                uint16_t base_w[MAX_LOCALS], then_w[MAX_LOCALS];
                uint8_t  base_d[MAX_LOCALS], then_d[MAX_LOCALS];
                memcpy(base_w, s_var_wire, sizeof(base_w));
                memcpy(base_d, s_var_dirty, sizeof(base_d));

                /* Synthesize then-arm combinationally */
                if (peek_kind() == TOK_LBRACE) {
                    s_pos++;
                    while (peek_kind() != TOK_RBRACE) synth_stmt();
                    s_pos++;
                } else {
                    synth_stmt();
                }
                memcpy(then_w, s_var_wire, sizeof(then_w));
                memcpy(then_d, s_var_dirty, sizeof(then_d));

                /* Restore pre-if wires and synthesize else-arm combinationally */
                memcpy(s_var_wire, base_w, sizeof(base_w));
                memcpy(s_var_dirty, base_d, sizeof(base_d));
                expect_tok(TOK_KW_ELSE, "'else'");
                if (peek_kind() == TOK_LBRACE) {
                    s_pos++;
                    while (peek_kind() != TOK_RBRACE) synth_stmt();
                    s_pos++;
                } else {
                    synth_stmt();
                }

                /* Emit OP_MUX for every variable modified in either arm */
                for (uint32_t i = 0; i < s_local_count; i++) {
                    if (s_locals[i].on_stack) continue;
                    uint16_t sl = s_locals[i].slot;
                    if (then_w[sl] != base_w[sl] || s_var_wire[sl] != base_w[sl]) {
                        uint16_t wt = (then_w[sl] != WIRE_NONE) ? then_w[sl] : read_flop(sl);
                        uint16_t wf = (s_var_wire[sl] != WIRE_NONE) ? s_var_wire[sl] : read_flop(sl);
                        uint8_t fl = FLAG_PURE;
                        if (s_cur_core->flop_is_fp[sl]) {
                            fl |= FLAG_FLOAT | (s_cur_core->flop_is_f32[sl] ? FLAG_F32 : 0);
                        }
                        uint16_t mw = emit_node(OP_MUX, fl, 0, wt, wf, cw, 0);
                        write_flop(sl, mw);
                        g_cf.stat_mux_gates++;
                    }
                }
                return;
            }
        }

        /* Standard branching if/else */
        uint32_t lbl_else = alloc_label();
        uint32_t lbl_end  = alloc_label();
        flush_dirty_flops();
        emit_node(OP_BRZ, 0, 0, cw, WIRE_NONE, WIRE_NONE, (int32_t)lbl_else);
        flush_and_invalidate_flops();

        synth_stmt();
        flush_and_invalidate_flops();

        if (peek_kind() == TOK_KW_ELSE) {
            s_pos++;
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
            emit_label(lbl_else);
            synth_stmt();
            flush_and_invalidate_flops();
            emit_label(lbl_end);
        } else {
            emit_label(lbl_else);
        }
        return;
    }

    /* while (cond) body — loop-rotated (1 conditional branch per iteration!) */
    if (k == TOK_KW_WHILE) {
        s_pos++;
        uint32_t lbl_top  = alloc_label();
        uint32_t lbl_cont = alloc_label();
        uint32_t lbl_end  = alloc_label();

        expect_tok(TOK_LPAREN, "'(' after while");
        uint32_t cond_pos = s_pos;
        bool sc_cond = expr_has_short_circuit(cond_pos, TOK_RPAREN);
        /* Entry guard: skip loop completely if cond is initially false */
        if (sc_cond) {
            synth_branch_false_or(lbl_end);
            expect_tok(TOK_RPAREN, "')'");
        } else {
            ExprVal cond = synth_expr();
            expect_tok(TOK_RPAREN, "')'");
            uint16_t cw = to_bool_wire(cond);
            flush_dirty_flops();
            emit_node(OP_BRZ, 0, 0, cw, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
            flush_and_invalidate_flops();
        }

        emit_label(lbl_top);
        s_break_lbl[s_loop_sp]      = lbl_end;
        s_cont_lbl[s_loop_sp]       = lbl_cont;
        s_loop_is_switch[s_loop_sp] = 0;
        s_loop_sp++;
        synth_stmt();
        s_loop_sp--;

        /* Bottom loop test: single conditional back-edge branch! */
        flush_dirty_flops();
        emit_label(lbl_cont);
        flush_and_invalidate_flops();
        uint32_t after_body = s_pos;
        s_pos = cond_pos;
        if (sc_cond) {
            synth_branch_true_or(lbl_top);
            s_pos = after_body;
        } else {
            ExprVal cond2 = synth_expr();
            s_pos = after_body;
            uint16_t cw2 = to_bool_wire(cond2);
            flush_dirty_flops();
            emit_node(OP_BRNZ, 0, 0, cw2, WIRE_NONE, WIRE_NONE, (int32_t)lbl_top);
            flush_and_invalidate_flops();
        }
        emit_label(lbl_end);
        return;
    }

    /* do stmt while (cond); */
    if (k == TOK_KW_DO) {
        s_pos++;
        uint32_t lbl_top  = alloc_label();
        uint32_t lbl_cond = alloc_label();
        uint32_t lbl_end  = alloc_label();
        flush_and_invalidate_flops();
        emit_label(lbl_top);

        s_break_lbl[s_loop_sp]      = lbl_end;
        s_cont_lbl[s_loop_sp]       = lbl_cond;
        s_loop_is_switch[s_loop_sp] = 0;
        s_loop_sp++;
        synth_stmt();
        s_loop_sp--;

        flush_and_invalidate_flops();
        emit_label(lbl_cond);
        expect_tok(TOK_KW_WHILE, "'while' after do body");
        expect_tok(TOK_LPAREN, "'('");
        if (expr_has_short_circuit(s_pos, TOK_RPAREN)) {
            synth_branch_true_or(lbl_top);
            expect_tok(TOK_RPAREN, "')'");
            expect_tok(TOK_SEMI, "';'");
        } else {
            ExprVal cond = synth_expr();
            expect_tok(TOK_RPAREN, "')'");
            expect_tok(TOK_SEMI, "';'");
            uint16_t cw = to_bool_wire(cond);
            flush_dirty_flops();
            emit_node(OP_BRNZ, 0, 0, cw, WIRE_NONE, WIRE_NONE, (int32_t)lbl_top);
            flush_and_invalidate_flops();
        }
        emit_label(lbl_end);
        return;
    }

    /* for (init; cond; step) body — loop-rotated + general counted-loop unrolling! */
    if (k == TOK_KW_FOR) {
        /* Parallelization facts stashed for the generic lowering path below. */
        int par_unroll_lanes = g_cf.par_threads;
        LocalVar *par_iv_loc = NULL, *par_bound_loc = NULL;
        CfStr     par_iv_name = {0};
        int64_t   par_init_c = 0, par_step_c = 0, par_bound_c = 0;
        bool      par_bound_const = false, par_eligible = false;

        s_pos++;
        uint32_t prev_locals = s_local_count;
        s_scope_depth++;
        expect_tok(TOK_LPAREN, "'(' after for");
        /* Record init token range and synthesize init */
        uint32_t init_start = s_pos;
        if (peek_kind() == TOK_SEMI) {
            s_pos++;
        } else if (is_type_start(s_pos)) {
            synth_local_decl();
        } else {
            synth_expr();
            expect_tok(TOK_SEMI, "';' in for init");
        }
        uint32_t init_end = s_pos; /* token just after ';' */

        /* Check if init was a simple constant assignment to iv: [type] iv = [-]INT ; */
        bool has_const_init = false;
        int64_t init_c0 = 0;
        CfStr init_iv_name = {0};
        if (init_end >= init_start + 4 && g_cf.tokens[init_end - 1].kind == TOK_SEMI) {
            uint32_t eq_p = init_end - 1;
            if (init_end >= init_start + 4 &&
                g_cf.tokens[init_end - 2].kind == TOK_INT &&
                g_cf.tokens[init_end - 3].kind == TOK_ASSIGN &&
                g_cf.tokens[init_end - 4].kind == TOK_IDENT) {
                init_iv_name = tok_name(&g_cf.tokens[init_end - 4]);
                init_c0 = g_cf.tokens[init_end - 2].val;
                has_const_init = true;
            } else if (init_end >= init_start + 5 &&
                       g_cf.tokens[init_end - 2].kind == TOK_INT &&
                       g_cf.tokens[init_end - 3].kind == TOK_MINUS &&
                       g_cf.tokens[init_end - 4].kind == TOK_ASSIGN &&
                       g_cf.tokens[init_end - 5].kind == TOK_IDENT) {
                init_iv_name = tok_name(&g_cf.tokens[init_end - 5]);
                init_c0 = -g_cf.tokens[init_end - 2].val;
                has_const_init = true;
            }
            (void)eq_p;
        }

        /* Pre-scan cond, step, and body boundaries to detect general unrollable counted loops */
        uint32_t cond_pos = s_pos;
        uint32_t cond_end = cond_pos;
        {
            int depth = 0;
            while (g_cf.tokens[cond_end].kind != TOK_EOF) {
                uint16_t tk = g_cf.tokens[cond_end].kind;
                if (tk == TOK_LPAREN || tk == TOK_LBRACK) depth++;
                else if (tk == TOK_RPAREN || tk == TOK_RBRACK) { if (depth > 0) depth--; }
                else if (tk == TOK_SEMI && depth == 0) break;
                cond_end++;
            }
        }
        uint32_t step_pos = (g_cf.tokens[cond_end].kind == TOK_SEMI) ? cond_end + 1 : cond_end;
        uint32_t step_end = step_pos;
        {
            int depth = 0;
            while (g_cf.tokens[step_end].kind != TOK_EOF) {
                uint16_t tk = g_cf.tokens[step_end].kind;
                if (tk == TOK_LPAREN) depth++;
                else if (tk == TOK_RPAREN) { if (depth == 0) break; depth--; }
                step_end++;
            }
        }
        uint32_t body_pos = (g_cf.tokens[step_end].kind == TOK_RPAREN) ? step_end + 1 : step_end;
        uint32_t body_end = (body_pos > step_end) ? skip_for_body_stmt(body_pos) : 0;

        /* Pattern-match counted loop: iv < bound ; (iv++ | ++iv | iv += step) */
        if (body_end > body_pos && cond_end - cond_pos == 3 &&
            g_cf.tokens[cond_pos].kind == TOK_IDENT &&
            g_cf.tokens[cond_pos + 1].kind == TOK_LT &&
            s_cur_core->num_locals + 4 < MAX_LOCALS &&
            g_cf.node_count + 1024 < MAX_NODES) {
            CfStr iv_name = tok_name(&g_cf.tokens[cond_pos]);
            int iv_idx = find_local(iv_name);
            LocalVar *iv_loc = (iv_idx >= 0) ? &s_locals[iv_idx] : NULL;

            bool bound_is_const = false, bound_is_var = false;
            int64_t bound_c = 0;
            CfStr bound_name = {0};
            LocalVar *bound_loc = NULL;
            if (g_cf.tokens[cond_pos + 2].kind == TOK_INT) {
                bound_is_const = true;
                bound_c = g_cf.tokens[cond_pos + 2].val;
            } else if (g_cf.tokens[cond_pos + 2].kind == TOK_IDENT) {
                bound_name = tok_name(&g_cf.tokens[cond_pos + 2]);
                int b_idx = find_local(bound_name);
                bound_loc = (b_idx >= 0) ? &s_locals[b_idx] : NULL;
                if (is_unroll_int_var(bound_loc) && bound_loc != iv_loc) bound_is_var = true;
            }

            bool step_is_const = false, step_is_var = false;
            int64_t step_c = 0;
            CfStr step_name = {0};
            LocalVar *step_loc = NULL;
            uint32_t step_len = step_end - step_pos;
            if (step_len == 2 &&
                ((tok_is_ident_eq(&g_cf.tokens[step_pos], iv_name) && g_cf.tokens[step_pos + 1].kind == TOK_INC) ||
                 (g_cf.tokens[step_pos].kind == TOK_INC && tok_is_ident_eq(&g_cf.tokens[step_pos + 1], iv_name)))) {
                step_is_const = true;
                step_c = 1;
            } else if (step_len == 3 &&
                       tok_is_ident_eq(&g_cf.tokens[step_pos], iv_name) &&
                       g_cf.tokens[step_pos + 1].kind == TOK_PLUSEQ) {
                if (g_cf.tokens[step_pos + 2].kind == TOK_INT && g_cf.tokens[step_pos + 2].val > 0) {
                    step_is_const = true;
                    step_c = g_cf.tokens[step_pos + 2].val;
                } else if (g_cf.tokens[step_pos + 2].kind == TOK_IDENT) {
                    step_name = tok_name(&g_cf.tokens[step_pos + 2]);
                    int s_idx = find_local(step_name);
                    step_loc = (s_idx >= 0) ? &s_locals[s_idx] : NULL;
                    if (is_unroll_int_var(step_loc) && step_loc != iv_loc) step_is_var = true;
                }
            }

            bool has_nested, has_ctrl, has_cont, has_branch, has_call, has_decl;
            scan_for_body_features(body_pos, body_end,
                                   &has_nested, &has_ctrl, &has_cont,
                                   &has_branch, &has_call, &has_decl);

            bool iv_ok = is_unroll_int_var(iv_loc) &&
                         !has_nested &&
                         !ident_modified_in_tokens(body_pos, body_end, iv_name) &&
                         (!bound_is_var || !ident_modified_in_tokens(body_pos, body_end, bound_name)) &&
                         (!step_is_var  || !ident_modified_in_tokens(body_pos, body_end, step_name));
            bool const_init_match = has_const_init && cf_str_eq(init_iv_name, iv_name);
            uint32_t body_len = body_end - body_pos;

            /* Record parallelizability for the generic path (after the fast paths). */
            par_eligible = is_unroll_int_var(iv_loc) && const_init_match &&
                           step_is_const && step_c > 0 &&
                           (bound_is_const || bound_is_var) &&
                           !ident_modified_in_tokens(body_pos, body_end, iv_name);
            if (par_eligible) {
                par_iv_loc      = iv_loc;
                par_bound_loc   = bound_loc;
                par_init_c      = init_c0;
                par_step_c      = step_c;
                par_bound_c     = bound_c;
                par_bound_const = bound_is_const;
                par_iv_name = iv_name;
            }

            /* Case A: Full unroll tiny constant-trip loops (1..4 trips, e.g. 3D/4D vectors/spheres) */
            if (iv_ok && const_init_match && bound_is_const && step_is_const && step_c > 0 &&
                bound_c > init_c0 && body_len <= 160) {
                int64_t trips = (bound_c - init_c0 + step_c - 1) / step_c;
                if (trips >= 1 && trips <= 4) {
                    uint32_t lbl_end = alloc_label();
                    uint16_t saved_nloc = s_cur_core->num_locals;
                    uint16_t saved_nif  = s_cur_core->num_int_flops;
                    uint16_t saved_nff  = s_cur_core->num_fp_flops;
                    uint32_t saved_lmem = s_cur_core->local_mem_bytes;

                    for (int64_t t = 0; t < trips; t++) {
                        if (t > 0 && s_cur_core->local_mem_bytes == saved_lmem) {
                            for (uint16_t s = saved_nloc; s < s_cur_core->num_locals; s++) {
                                s_var_wire[s]  = WIRE_NONE;
                                s_var_dirty[s] = 0;
                            }
                            s_cur_core->num_locals    = saved_nloc;
                            s_cur_core->num_int_flops = saved_nif;
                            s_cur_core->num_fp_flops  = saved_nff;
                        }
                        write_flop(iv_loc->slot, emit_const_int(init_c0 + t * step_c));
                        uint32_t lbl_iter = alloc_label();
                        s_break_lbl[s_loop_sp]      = lbl_end;
                        s_cont_lbl[s_loop_sp]       = lbl_iter;
                        s_loop_is_switch[s_loop_sp] = 0;
                        s_loop_sp++;
                        s_pos = body_pos;
                        synth_stmt();
                        s_loop_sp--;
                        if (has_cont) {
                            flush_dirty_flops();
                            emit_label(lbl_iter);
                            flush_and_invalidate_flops();
                        }
                    }
                    write_flop(iv_loc->slot, emit_const_int(init_c0 + trips * step_c));
                    flush_dirty_flops();
                    emit_label(lbl_end);
                    flush_and_invalidate_flops();

                    s_pos = body_end;
                    s_scope_depth--;
                    s_local_count = prev_locals;
                    return;
                }
            }

            /* Case B: 2x unroll constant even-trip inner loops (e.g. Mandelbrot i < 64) */
            if (iv_ok && const_init_match && bound_is_const && step_is_const && step_c > 0 &&
                bound_c > init_c0 && !has_call && body_len <= 90) {
                int64_t trips = (bound_c - init_c0 + step_c - 1) / step_c;
                if (trips >= 8 && (trips % 2) == 0 && init_c0 + trips * step_c == bound_c) {
                    uint32_t lbl_top  = alloc_label();
                    uint32_t lbl_mid  = alloc_label();
                    uint32_t lbl_step = alloc_label();
                    uint32_t lbl_end  = alloc_label();

                    flush_and_invalidate_flops();
                    emit_label(lbl_top);

                    uint16_t saved_nloc = s_cur_core->num_locals;
                    uint16_t saved_nif  = s_cur_core->num_int_flops;
                    uint16_t saved_nff  = s_cur_core->num_fp_flops;
                    uint32_t saved_lmem = s_cur_core->local_mem_bytes;

                    /* Half 1 */
                    s_break_lbl[s_loop_sp]      = lbl_end;
                    s_cont_lbl[s_loop_sp]       = lbl_mid;
                    s_loop_is_switch[s_loop_sp] = 0;
                    s_loop_sp++;
                    s_pos = body_pos;
                    synth_stmt();
                    s_loop_sp--;
                    if (has_cont) {
                        flush_dirty_flops();
                        emit_label(lbl_mid);
                        flush_and_invalidate_flops();
                    }
                    /* iv += step_c between Half 1 and Half 2 */
                    {
                        uint16_t cur = read_flop(iv_loc->slot);
                        uint16_t sw  = emit_const_int(step_c);
                        uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, cur, sw, WIRE_NONE, 0);
                        write_flop(iv_loc->slot, nxt);
                    }

                    /* Reuse Half 1's block-local Flip-Flop slots for Half 2 (0 extra regs!) */
                    if (s_cur_core->local_mem_bytes == saved_lmem) {
                        for (uint16_t s = saved_nloc; s < s_cur_core->num_locals; s++) {
                            s_var_wire[s]  = WIRE_NONE;
                            s_var_dirty[s] = 0;
                        }
                        s_cur_core->num_locals    = saved_nloc;
                        s_cur_core->num_int_flops = saved_nif;
                        s_cur_core->num_fp_flops  = saved_nff;
                    }

                    /* Half 2 */
                    s_break_lbl[s_loop_sp]      = lbl_end;
                    s_cont_lbl[s_loop_sp]       = lbl_step;
                    s_loop_is_switch[s_loop_sp] = 0;
                    s_loop_sp++;
                    s_pos = body_pos;
                    synth_stmt();
                    s_loop_sp--;
                    if (has_cont) {
                        flush_dirty_flops();
                        emit_label(lbl_step);
                        flush_and_invalidate_flops();
                    }
                    {
                        uint16_t cur = read_flop(iv_loc->slot);
                        uint16_t sw  = emit_const_int(step_c);
                        uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, cur, sw, WIRE_NONE, 0);
                        write_flop(iv_loc->slot, nxt);
                        uint16_t bw  = emit_const_int(bound_c);
                        uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nxt, bw, WIRE_NONE, 0);
                        flush_dirty_flops();
                        emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_top);
                        flush_and_invalidate_flops();
                    }
                    emit_label(lbl_end);

                    s_pos = body_end;
                    s_scope_depth--;
                    s_local_count = prev_locals;
                    return;
                }
            }

            /* Case C: Tight branch-free strided inner loops —
             *   C1. 32-byte/iter 64-bit word-wide byte fill (for ptr[i] = val on uint8_t/char*)
             *   C2. 32-byte/iter SWAR 64-bit uint8_t sum reduction (for acc += ptr[i])
             *   C3s. 4x parallel-stride pointer store (for ptr[m] = val with variable step)
             *   C3. General 4x parallel-offset unroll + 1x remainder (SAXPY, dot, arrays, etc.) */
            if (iv_ok && !has_branch && !has_ctrl && !has_call && !has_decl &&
                body_len <= 32 && (bound_is_const || bound_is_var) &&
                (step_is_const || step_is_var) &&
                (!step_is_const || step_c <= 1024)) {

                /* Unwrap optional single-statement { ... } for idiom detection */
                uint32_t in_s = body_pos, in_e = body_end;
                if (in_e >= in_s + 2 &&
                    g_cf.tokens[in_s].kind == TOK_LBRACE &&
                    g_cf.tokens[in_e - 1].kind == TOK_RBRACE) {
                    in_s++;
                    in_e--;
                }
                uint32_t in_len = (in_e > in_s) ? (in_e - in_s) : 0;

                /* General 128-bit SIMD Auto-Vectorizer (V1..V5: fill, copy, bitwise/arith, SAXPY, sum/dot) */
                if (step_is_const && step_c == 1 &&
                    try_synth_simd_for(in_s, in_e, body_pos, iv_name, iv_loc,
                                       bound_is_const, bound_c, bound_loc)) {
                    s_pos = body_end;
                    s_scope_depth--;
                    s_local_count = prev_locals;
                    return;
                }

                /* Detect C1 / C3s: ptr[iv] = val; on uint8_t* / char* (non-Verilog) */
                if (!(g_cf.cli_flags & CLI_VERILOG) &&
                    s_cur_core->num_locals + 8 < MAX_LOCALS &&
                    (in_len == 6 || in_len == 7) &&
                    g_cf.tokens[in_s].kind == TOK_IDENT &&
                    g_cf.tokens[in_s + 1].kind == TOK_LBRACK &&
                    tok_is_ident_eq(&g_cf.tokens[in_s + 2], iv_name) &&
                    g_cf.tokens[in_s + 3].kind == TOK_RBRACK &&
                    g_cf.tokens[in_s + 4].kind == TOK_ASSIGN &&
                    g_cf.tokens[in_e - 1].kind == TOK_SEMI) {
                    CfStr p_name = tok_name(&g_cf.tokens[in_s]);
                    int p_idx = find_local(p_name);
                    LocalVar *ptr_loc = (p_idx >= 0) ? &s_locals[p_idx] : NULL;
                    bool val_is_c = false, val_is_v = false;
                    int64_t val_c = 0;
                    LocalVar *val_loc = NULL;
                    if (in_len == 6 && g_cf.tokens[in_s + 5].kind == TOK_INT) {
                        val_is_c = true;
                        val_c = g_cf.tokens[in_s + 5].val;
                    } else if (in_len == 7 && g_cf.tokens[in_s + 5].kind == TOK_MINUS &&
                               g_cf.tokens[in_s + 6].kind == TOK_INT) {
                        val_is_c = true;
                        val_c = -g_cf.tokens[in_s + 6].val;
                    } else if (in_len == 6 && g_cf.tokens[in_s + 5].kind == TOK_IDENT) {
                        CfStr v_name = tok_name(&g_cf.tokens[in_s + 5]);
                        int v_idx = find_local(v_name);
                        val_loc = (v_idx >= 0) ? &s_locals[v_idx] : NULL;
                        if (is_unroll_int_var(val_loc) && val_loc != iv_loc) val_is_v = true;
                    }
                    bool ptr_byte = ptr_loc && !ptr_loc->on_stack &&
                                    ptr_loc->type.ptr_depth == 1 && !ptr_loc->type.is_array &&
                                    (ptr_loc->type.base == TY_U8 || ptr_loc->type.base == TY_I8) &&
                                    ptr_loc != iv_loc && ptr_loc != bound_loc && ptr_loc != step_loc;

                    /* C1: 32-byte/iter 64-bit word-wide byte fill (step == 1) */
                    if (ptr_byte && (val_is_c || val_is_v) && step_is_const && step_c == 1) {
                        int cur_slot = alloc_temp_int_slot();
                        int end_slot = alloc_temp_int_slot();
                        int w64_slot = alloc_temp_int_slot();
                        uint32_t lbl_w32       = alloc_label();
                        uint32_t lbl_rem_check = alloc_label();
                        uint32_t lbl_rem       = alloc_label();
                        uint32_t lbl_end       = alloc_label();

                        uint16_t bw0   = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                        uint16_t k31   = emit_const_int(31);
                        uint16_t lim32 = emit_node(OP_SUB, FLAG_PURE, 0, bw0, k31, WIRE_NONE, 0);
                        uint16_t iv0   = read_flop(iv_loc->slot);
                        uint16_t c0    = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim32, WIRE_NONE, 0);
                        flush_dirty_flops();
                        emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                        /* Broadcast byte to 64-bit word, compute cur = ptr + iv, end = ptr + lim32 */
                        uint16_t w64_w;
                        if (val_is_c) {
                            uint64_t b = (uint64_t)((uint8_t)val_c);
                            w64_w = emit_const_int((int64_t)(b * 0x0101010101010101ULL));
                        } else {
                            uint16_t vw   = read_flop(val_loc->slot);
                            uint16_t b8   = emit_node(OP_UXTB, FLAG_PURE | FLAG_NONNEG, 0, vw, WIRE_NONE, WIRE_NONE, 0);
                            uint16_t m01  = emit_const_int((int64_t)0x0101010101010101ULL);
                            w64_w = emit_node(OP_MUL, FLAG_PURE, 0, b8, m01, WIRE_NONE, 0);
                        }
                        uint16_t pw0   = read_flop(ptr_loc->slot);
                        uint16_t cur0  = emit_node(OP_ADD, FLAG_PURE, 0, pw0, iv0, WIRE_NONE, 0);
                        uint16_t end0  = emit_node(OP_ADD, FLAG_PURE, 0, pw0, lim32, WIRE_NONE, 0);
                        emit_node(OP_FFLOP_WR, 0, 0, w64_w, WIRE_NONE, WIRE_NONE, w64_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, cur0,  WIRE_NONE, WIRE_NONE, cur_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, end0,  WIRE_NONE, WIRE_NONE, end_slot);
                        flush_and_invalidate_flops();

                        emit_label(lbl_w32);
                        {
                            uint16_t cp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t wv  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, w64_slot);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), cp, WIRE_NONE, wv, 0);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), cp, WIRE_NONE, wv, 8);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), cp, WIRE_NONE, wv, 16);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), cp, WIRE_NONE, wv, 24);
                            uint16_t k32 = emit_const_int(32);
                            uint16_t np  = emit_node(OP_ADD, FLAG_PURE, 0, cp, k32, WIRE_NONE, 0);
                            uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, end_slot);
                            emit_node(OP_FFLOP_WR, 0, 0, np, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, np, ep, WIRE_NONE, 0);
                            emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_w32);
                        }
                        flush_and_invalidate_flops();
                        /* Restore iv = cur - ptr */
                        {
                            uint16_t cp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t pw  = read_flop(ptr_loc->slot);
                            uint16_t niv = emit_node(OP_SUB, FLAG_PURE, 0, cp, pw, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, niv);
                            flush_dirty_flops();
                        }
                        flush_and_invalidate_flops();

                        /* 1-byte remainder loop */
                        emit_label(lbl_rem_check);
                        {
                            uint16_t iv_r = read_flop(iv_loc->slot);
                            uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                            uint16_t cr   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv_r, bw_r, WIRE_NONE, 0);
                            flush_dirty_flops();
                            emit_node(OP_BRZ, 0, 0, cr, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
                        }
                        flush_and_invalidate_flops();
                        emit_label(lbl_rem);
                        s_pos = body_pos;
                        synth_stmt();
                        {
                            uint16_t cur  = read_flop(iv_loc->slot);
                            uint16_t k1   = emit_const_int(1);
                            uint16_t nxt  = emit_node(OP_ADD, FLAG_PURE, 0, cur, k1, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, nxt);
                            uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                            uint16_t cr2  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nxt, bw_r, WIRE_NONE, 0);
                            flush_dirty_flops();
                            emit_node(OP_BRNZ, 0, 0, cr2, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem);
                            flush_and_invalidate_flops();
                        }
                        emit_label(lbl_end);

                        s_pos = body_end;
                        s_scope_depth--;
                        s_local_count = prev_locals;
                        return;
                    }

                    /* C3s: 4x parallel-stride pointer store (strb [cur], [cur+s], [cur+2s], [cur+3s]; cur += 4s) */
                    if (ptr_byte && (val_is_c || val_is_v) && step_is_var) {
                        int cur_slot = alloc_temp_int_slot();
                        int end_slot = alloc_temp_int_slot();
                        int s2_slot  = alloc_temp_int_slot();
                        int s3_slot  = alloc_temp_int_slot();
                        int s4_slot  = alloc_temp_int_slot();
                        uint32_t lbl_u4        = alloc_label();
                        uint32_t lbl_rem_check = alloc_label();
                        uint32_t lbl_rem       = alloc_label();
                        uint32_t lbl_end       = alloc_label();

                        uint16_t sw0 = read_flop(step_loc->slot);
                        uint16_t z0  = emit_const_int(0);
                        uint16_t pos_cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, sw0, z0, WIRE_NONE, 0);
                        flush_dirty_flops();
                        emit_node(OP_BRZ, 0, 0, pos_cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                        uint16_t sw1 = read_flop(step_loc->slot);
                        uint16_t s2w = emit_node(OP_ADD, FLAG_PURE, 0, sw1, sw1, WIRE_NONE, 0);
                        uint16_t s3w = emit_node(OP_ADD, FLAG_PURE, 0, s2w, sw1, WIRE_NONE, 0);
                        uint16_t s4w = emit_node(OP_ADD, FLAG_PURE, 0, s2w, s2w, WIRE_NONE, 0);
                        uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                        uint16_t lim4 = emit_node(OP_SUB, FLAG_PURE, 0, bw0, s3w, WIRE_NONE, 0);
                        uint16_t iv0 = read_flop(iv_loc->slot);
                        uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim4, WIRE_NONE, 0);
                        flush_dirty_flops();
                        emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                        uint16_t pw0  = read_flop(ptr_loc->slot);
                        uint16_t cur0 = emit_node(OP_ADD, FLAG_PURE, 0, pw0, iv0, WIRE_NONE, 0);
                        uint16_t end0 = emit_node(OP_ADD, FLAG_PURE, 0, pw0, lim4, WIRE_NONE, 0);
                        emit_node(OP_FFLOP_WR, 0, 0, cur0, WIRE_NONE, WIRE_NONE, cur_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, end0, WIRE_NONE, WIRE_NONE, end_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, s2w,  WIRE_NONE, WIRE_NONE, s2_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, s3w,  WIRE_NONE, WIRE_NONE, s3_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, s4w,  WIRE_NONE, WIRE_NONE, s4_slot);
                        flush_and_invalidate_flops();

                        emit_label(lbl_u4);
                        {
                            uint16_t cp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t s1 = read_flop(step_loc->slot);
                            uint16_t s2 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s2_slot);
                            uint16_t s3 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s3_slot);
                            uint16_t s4 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s4_slot);
                            uint16_t v0 = val_is_c ? emit_const_int(val_c) : read_flop(val_loc->slot);
                            uint16_t v1 = val_is_c ? emit_const_int(val_c) : v0;
                            uint16_t v2 = val_is_c ? emit_const_int(val_c) : v0;
                            uint16_t v3 = val_is_c ? emit_const_int(val_c) : v0;
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0), cp, WIRE_NONE, v0, 0);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0), cp, s1,        v1, 0);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0), cp, s2,        v2, 0);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0), cp, s3,        v3, 0);
                            uint16_t np  = emit_node(OP_ADD, FLAG_PURE, 0, cp, s4, WIRE_NONE, 0);
                            uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, end_slot);
                            emit_node(OP_FFLOP_WR, 0, 0, np, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, np, ep, WIRE_NONE, 0);
                            emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_u4);
                        }
                        flush_and_invalidate_flops();
                        {
                            uint16_t cp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t pw  = read_flop(ptr_loc->slot);
                            uint16_t niv = emit_node(OP_SUB, FLAG_PURE, 0, cp, pw, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, niv);
                            flush_dirty_flops();
                        }
                        flush_and_invalidate_flops();

                        /* 1x remainder loop */
                        emit_label(lbl_rem_check);
                        {
                            uint16_t iv_r = read_flop(iv_loc->slot);
                            uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                            uint16_t cr   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv_r, bw_r, WIRE_NONE, 0);
                            flush_dirty_flops();
                            emit_node(OP_BRZ, 0, 0, cr, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
                        }
                        flush_and_invalidate_flops();
                        emit_label(lbl_rem);
                        s_pos = body_pos;
                        synth_stmt();
                        {
                            uint16_t cur  = read_flop(iv_loc->slot);
                            uint16_t sw   = read_flop(step_loc->slot);
                            uint16_t nxt  = emit_node(OP_ADD, FLAG_PURE, 0, cur, sw, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, nxt);
                            uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                            uint16_t cr2  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nxt, bw_r, WIRE_NONE, 0);
                            flush_dirty_flops();
                            emit_node(OP_BRNZ, 0, 0, cr2, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem);
                            flush_and_invalidate_flops();
                        }
                        emit_label(lbl_end);

                        s_pos = body_end;
                        s_scope_depth--;
                        s_local_count = prev_locals;
                        return;
                    }
                }

                /* Detect C2: 32-byte/iter SWAR 64-bit uint8_t sum reduction: acc += ptr[iv]; */
                if (!(g_cf.cli_flags & CLI_VERILOG) &&
                    step_is_const && step_c == 1 &&
                    s_cur_core->num_locals + 6 < MAX_LOCALS &&
                    in_len == 7 &&
                    g_cf.tokens[in_s].kind == TOK_IDENT &&
                    g_cf.tokens[in_s + 1].kind == TOK_PLUSEQ &&
                    g_cf.tokens[in_s + 2].kind == TOK_IDENT &&
                    g_cf.tokens[in_s + 3].kind == TOK_LBRACK &&
                    tok_is_ident_eq(&g_cf.tokens[in_s + 4], iv_name) &&
                    g_cf.tokens[in_s + 5].kind == TOK_RBRACK &&
                    g_cf.tokens[in_s + 6].kind == TOK_SEMI) {
                    CfStr a_name = tok_name(&g_cf.tokens[in_s]);
                    CfStr p_name = tok_name(&g_cf.tokens[in_s + 2]);
                    int a_idx = find_local(a_name);
                    int p_idx = find_local(p_name);
                    LocalVar *acc_loc = (a_idx >= 0) ? &s_locals[a_idx] : NULL;
                    LocalVar *ptr_loc = (p_idx >= 0) ? &s_locals[p_idx] : NULL;
                    bool acc_ok = acc_loc && !acc_loc->on_stack &&
                                  acc_loc->type.ptr_depth == 0 && !acc_loc->type.is_array &&
                                  (acc_loc->type.base == TY_I64 || acc_loc->type.base == TY_U64 ||
                                   acc_loc->type.base == TY_I32) &&
                                  acc_loc != iv_loc && acc_loc != bound_loc;
                    bool ptr_u8 = ptr_loc && !ptr_loc->on_stack &&
                                  ptr_loc->type.ptr_depth == 1 && !ptr_loc->type.is_array &&
                                  ptr_loc->type.base == TY_U8 &&
                                  ptr_loc != iv_loc && ptr_loc != bound_loc;
                    if (acc_ok && ptr_u8) {
                        int cur_slot  = alloc_temp_int_slot();
                        int end_slot  = alloc_temp_int_slot();
                        int mask_slot = alloc_temp_int_slot();
                        int mul1_slot = alloc_temp_int_slot();
                        uint32_t lbl_s32       = alloc_label();
                        uint32_t lbl_rem_check = alloc_label();
                        uint32_t lbl_rem       = alloc_label();
                        uint32_t lbl_end       = alloc_label();

                        uint16_t bw0   = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                        uint16_t k31   = emit_const_int(31);
                        uint16_t lim32 = emit_node(OP_SUB, FLAG_PURE, 0, bw0, k31, WIRE_NONE, 0);
                        uint16_t iv0   = read_flop(iv_loc->slot);
                        uint16_t c0    = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim32, WIRE_NONE, 0);
                        flush_dirty_flops();
                        emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                        uint16_t pw0   = read_flop(ptr_loc->slot);
                        uint16_t cur0  = emit_node(OP_ADD, FLAG_PURE, 0, pw0, iv0, WIRE_NONE, 0);
                        uint16_t end0  = emit_node(OP_ADD, FLAG_PURE, 0, pw0, lim32, WIRE_NONE, 0);
                        uint16_t m00ff = emit_const_int((int64_t)0x00FF00FF00FF00FFULL);
                        uint16_t m0001 = emit_const_int((int64_t)0x0001000100010001ULL);
                        emit_node(OP_FFLOP_WR, 0, 0, cur0,  WIRE_NONE, WIRE_NONE, cur_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, end0,  WIRE_NONE, WIRE_NONE, end_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, m00ff, WIRE_NONE, WIRE_NONE, mask_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, m0001, WIRE_NONE, WIRE_NONE, mul1_slot);
                        flush_and_invalidate_flops();

                        emit_label(lbl_s32);
                        {
                            uint16_t cp   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t msk  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, mask_slot);
                            uint16_t sum  = WIRE_NONE;
                            for (int b = 0; b < 4; b++) {
                                uint16_t w  = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_I64, 0),
                                                        cp, WIRE_NONE, WIRE_NONE, b * 8);
                                uint16_t lo = emit_node(OP_AND, FLAG_PURE, 0, w, msk, WIRE_NONE, 0);
                                uint16_t hi = emit_node(OP_LSR_IMM, FLAG_PURE, 8, w, WIRE_NONE, WIRE_NONE, 0);
                                hi          = emit_node(OP_AND, FLAG_PURE, 0, hi, msk, WIRE_NONE, 0);
                                uint16_t pr = emit_node(OP_ADD, FLAG_PURE, 0, lo, hi, WIRE_NONE, 0);
                                sum = (sum == WIRE_NONE) ? pr : emit_node(OP_ADD, FLAG_PURE, 0, sum, pr, WIRE_NONE, 0);
                            }
                            /* Exact horizontal sum of 4x16-bit lanes (max 32*255 = 8160 < 65535) */
                            uint16_t mul1 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, mul1_slot);
                            uint16_t prod = emit_node(OP_MUL, FLAG_PURE, 0, sum, mul1, WIRE_NONE, 0);
                            uint16_t hsum = emit_node(OP_LSR_IMM, FLAG_PURE | FLAG_NONNEG, 48, prod, WIRE_NONE, WIRE_NONE, 0);
                            uint16_t acc0 = read_flop(acc_loc->slot);
                            uint16_t acc1 = emit_node(OP_ADD, FLAG_PURE, 0, acc0, hsum, WIRE_NONE, 0);
                            write_flop(acc_loc->slot, acc1);
                            uint16_t k32  = emit_const_int(32);
                            uint16_t np   = emit_node(OP_ADD, FLAG_PURE, 0, cp, k32, WIRE_NONE, 0);
                            uint16_t ep   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, end_slot);
                            emit_node(OP_FFLOP_WR, 0, 0, np, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t cmp  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, np, ep, WIRE_NONE, 0);
                            flush_dirty_flops();
                            emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_s32);
                        }
                        flush_and_invalidate_flops();
                        {
                            uint16_t cp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t pw  = read_flop(ptr_loc->slot);
                            uint16_t niv = emit_node(OP_SUB, FLAG_PURE, 0, cp, pw, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, niv);
                            flush_dirty_flops();
                        }
                        flush_and_invalidate_flops();

                        /* 1-byte remainder loop */
                        emit_label(lbl_rem_check);
                        {
                            uint16_t iv_r = read_flop(iv_loc->slot);
                            uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                            uint16_t cr   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv_r, bw_r, WIRE_NONE, 0);
                            flush_dirty_flops();
                            emit_node(OP_BRZ, 0, 0, cr, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
                        }
                        flush_and_invalidate_flops();
                        emit_label(lbl_rem);
                        s_pos = body_pos;
                        synth_stmt();
                        {
                            uint16_t cur  = read_flop(iv_loc->slot);
                            uint16_t k1   = emit_const_int(1);
                            uint16_t nxt  = emit_node(OP_ADD, FLAG_PURE, 0, cur, k1, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, nxt);
                            uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                            uint16_t cr2  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nxt, bw_r, WIRE_NONE, 0);
                            flush_dirty_flops();
                            emit_node(OP_BRNZ, 0, 0, cr2, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem);
                            flush_and_invalidate_flops();
                        }
                        emit_label(lbl_end);

                        s_pos = body_end;
                        s_scope_depth--;
                        s_local_count = prev_locals;
                        return;
                    }
                }

                /* General C3: 4x parallel-offset unroll + 1x remainder (SAXPY, dot, general loops) */
                int lim4_slot = alloc_temp_int_slot();

                uint32_t lbl_u4        = alloc_label();
                uint32_t lbl_rem_check = alloc_label();
                uint32_t lbl_rem       = alloc_label();
                uint32_t lbl_end       = alloc_label();

                /* Compute lim4 = bound - 3 * step (in 64-bit reg, overflow-free for 32-bit int) */
                uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                uint16_t lim4_w;
                if (step_is_const) {
                    uint16_t s3 = emit_const_int(3 * step_c);
                    lim4_w = emit_node(OP_SUB, FLAG_PURE, 0, bw0, s3, WIRE_NONE, 0);
                } else {
                    uint16_t sw0 = read_flop(step_loc->slot);
                    uint16_t z0  = emit_const_int(0);
                    uint16_t pos_cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, sw0, z0, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRZ, 0, 0, pos_cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);
                    uint16_t sw1 = read_flop(step_loc->slot);
                    uint16_t k3  = emit_const_int(3);
                    uint16_t s3  = emit_node(OP_MUL, FLAG_PURE, 0, sw1, k3, WIRE_NONE, 0);
                    uint16_t bw1 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                    lim4_w = emit_node(OP_SUB, FLAG_PURE, 0, bw1, s3, WIRE_NONE, 0);
                }
                emit_node(OP_FFLOP_WR, 0, 0, lim4_w, WIRE_NONE, WIRE_NONE, lim4_slot);

                /* Entry check for 4x unrolled loop: if (iv < lim4) */
                {
                    uint16_t iv0 = read_flop(iv_loc->slot);
                    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim4_w, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);
                }
                flush_and_invalidate_flops();
                emit_label(lbl_u4);

                if (step_is_const) {
                    /* Parallel constant offsets iv0 + k*step_c -> 1-cycle loop-carried latency on iv! */
                    uint16_t iv_base = read_flop(iv_loc->slot);
                    for (int u = 0; u < 4; u++) {
                        if (u > 0) {
                            uint16_t ku = emit_const_int((int64_t)u * step_c);
                            uint16_t wu = emit_node(OP_ADD, FLAG_PURE, 0, iv_base, ku, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, wu);
                        }
                        s_pos = body_pos;
                        synth_stmt();
                    }
                    uint16_t k4  = emit_const_int(4 * step_c);
                    uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, iv_base, k4, WIRE_NONE, 0);
                    write_flop(iv_loc->slot, nxt);
                } else {
                    for (int u = 0; u < 4; u++) {
                        s_pos = body_pos;
                        synth_stmt();
                        uint16_t cur = read_flop(iv_loc->slot);
                        uint16_t sw  = read_flop(step_loc->slot);
                        uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, cur, sw, WIRE_NONE, 0);
                        write_flop(iv_loc->slot, nxt);
                    }
                }
                {
                    uint16_t iv_u = read_flop(iv_loc->slot);
                    uint16_t l4   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, lim4_slot);
                    uint16_t cu   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv_u, l4, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRNZ, 0, 0, cu, WIRE_NONE, WIRE_NONE, (int32_t)lbl_u4);
                    flush_and_invalidate_flops();
                }

                /* 1x Remainder loop: while (iv < bound) */
                emit_label(lbl_rem_check);
                {
                    uint16_t iv_r = read_flop(iv_loc->slot);
                    uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                    uint16_t cr   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv_r, bw_r, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRZ, 0, 0, cr, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
                }
                flush_and_invalidate_flops();
                emit_label(lbl_rem);
                s_pos = body_pos;
                synth_stmt();
                {
                    uint16_t cur = read_flop(iv_loc->slot);
                    uint16_t sw  = step_is_const ? emit_const_int(step_c) : read_flop(step_loc->slot);
                    uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, cur, sw, WIRE_NONE, 0);
                    write_flop(iv_loc->slot, nxt);
                    uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                    uint16_t cr2  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nxt, bw_r, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRNZ, 0, 0, cr2, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem);
                    flush_and_invalidate_flops();
                }
                emit_label(lbl_end);

                s_pos = body_end;
                s_scope_depth--;
                s_local_count = prev_locals;
                return;
            }
        }

        uint32_t lbl_top  = alloc_label();
        uint32_t lbl_step = alloc_label();
        uint32_t lbl_end  = alloc_label();

        /* RTL / explicit spatial unroll: N datapath lanes in one FSM state. */
        if (par_eligible && g_cf.par_threads > 1 && par_unroll_lanes > 0 &&
            !(g_cf.cli_flags & CLI_BARE_METAL) &&
            ((g_cf.cli_flags & CLI_VERILOG) || g_cf.par_unroll) &&
            try_synth_unroll_for(body_pos, body_end, par_iv_loc,
                                 par_bound_const, par_bound_c, par_bound_loc,
                                 par_step_c, par_unroll_lanes)) {
            s_scope_depth--;
            s_local_count = prev_locals;
            return;
        }

        /* Automatic thread parallelization (--parallel): split this loop across
         * cores when the body provably writes nothing shared. Must stay after the
         * SIMD/unroll specialisations so those keep priority, and must consume the
         * loop's tokens when it succeeds. Any core is eligible: the context block
         * lives in the caller's frame, so regions are re-entrant, and a region
         * entered from inside another one degrades to serial (runtime depth guard). */
        if (g_cf.par_threads > 0 && par_eligible &&
            !(g_cf.cli_flags & CLI_VERILOG) &&
            /* Threads need a host runtime. RV64 bare metal has an SMP dispatcher
             * (src/bm_rv64.c) but the region path is not enabled yet: it
             * livelocks, with no trap logged. Gate it off rather than ship it. */
            !(g_cf.cli_flags & CLI_BARE_METAL) && g_cf.target_arch == HOST_ARCH &&
            try_synth_parallel_for(body_pos, body_end, par_iv_name, par_iv_loc,
                                   par_bound_const, par_bound_c, par_bound_loc,
                                   par_init_c, par_step_c)) {
            s_pos = body_end;
            s_scope_depth--;
            s_local_count = prev_locals;
            return;
        }

        /* Entry guard */
        bool has_cond = (peek_kind() != TOK_SEMI);
        bool sc_cond  = has_cond && expr_has_short_circuit(cond_pos, TOK_SEMI);
        if (has_cond) {
            if (sc_cond) {
                synth_branch_false_or(lbl_end);
            } else {
                ExprVal cond = synth_expr();
                uint16_t cw = to_bool_wire(cond);
                flush_dirty_flops();
                emit_node(OP_BRZ, 0, 0, cw, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
            }
        }
        expect_tok(TOK_SEMI, "';' in for cond");
        flush_and_invalidate_flops();
        emit_label(lbl_top);

        /* Record step tokens, skip to ')' so body synthesizes before step */
        step_pos = s_pos;
        bool has_step = (peek_kind() != TOK_RPAREN);
        if (has_step) {
            int depth = 0;
            while (peek_kind() != TOK_EOF) {
                if (peek_kind() == TOK_LPAREN) depth++;
                else if (peek_kind() == TOK_RPAREN) {
                    if (depth == 0) break;
                    depth--;
                }
                s_pos++;
            }
        }
        expect_tok(TOK_RPAREN, "')' in for");

        s_break_lbl[s_loop_sp]      = lbl_end;
        s_cont_lbl[s_loop_sp]       = lbl_step;
        s_loop_is_switch[s_loop_sp] = 0;
        s_loop_sp++;
        synth_stmt();
        s_loop_sp--;

        flush_dirty_flops();
        emit_label(lbl_step);
        flush_and_invalidate_flops();
        uint32_t after_body = s_pos;
        if (has_step) {
            s_pos = step_pos;
            synth_expr();
        }
        if (has_cond) {
            s_pos = cond_pos;
            if (sc_cond) {
                synth_branch_true_or(lbl_top);
            } else {
                ExprVal cond2 = synth_expr();
                uint16_t cw2 = to_bool_wire(cond2);
                flush_dirty_flops();
                emit_node(OP_BRNZ, 0, 0, cw2, WIRE_NONE, WIRE_NONE, (int32_t)lbl_top);
                flush_and_invalidate_flops();
            }
        } else {
            flush_and_invalidate_flops();
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_top);
        }
        s_pos = after_body;
        emit_label(lbl_end);

        s_scope_depth--;
        s_local_count = prev_locals;
        return;
    }

    /* switch (expr) { case C: ... default: ... } */
    if (k == TOK_KW_SWITCH) {
        s_pos++;
        expect_tok(TOK_LPAREN, "'(' after switch");
        ExprVal sv = synth_expr();
        expect_tok(TOK_RPAREN, "')'");
        expect_tok(TOK_LBRACE, "'{' after switch");

        /* Save switch value in a temp Flip-Flop */
        int sw_slot = s_cur_core->num_locals++;
        if (sw_slot >= MAX_LOCALS) cf_die((int)cur_line(), "too many locals for switch");
        s_cur_core->flop_is_fp[sw_slot]     = 0;
        s_cur_core->flop_is_f32[sw_slot]    = 0;
        cf_flop_count(s_cur_core, 0);
        emit_node(OP_FFLOP_WR, 0, 0, coerce_wire(sv.wire, sv.type, make_type(TY_I64)),
                  WIRE_NONE, WIRE_NONE, sw_slot);
        flush_and_invalidate_flops();

        /* Pre-scan cases at this brace depth.  This table used to hold 128
         * entries and *silently dropped* the rest, so a switch with more than
         * 128 cases compiled to a dispatch chain that never reached those cases
         * (their bodies fell through to whatever followed).  Bound it properly
         * and refuse to truncate: a missing case label is a miscompile, not a
         * capacity warning. */
        int64_t  case_vals[MAX_SWITCH_CASES];
        uint32_t case_lbls[MAX_SWITCH_CASES];
        uint32_t case_toks[MAX_SWITCH_CASES];
        uint32_t ncases = 0;
        uint32_t def_lbl = 0;
        bool     has_def = false;
        uint32_t lbl_end = alloc_label();

        uint32_t body_start = s_pos;
        int depth = 0;
        uint32_t p = s_pos;
        while (g_cf.tokens[p].kind != TOK_EOF) {
            uint16_t tk = g_cf.tokens[p].kind;
            if (tk == TOK_LBRACE) depth++;
            else if (tk == TOK_RBRACE) { if (depth == 0) break; depth--; }
            else if (depth == 0 && tk == TOK_KW_CASE) {
                uint32_t save = s_pos;
                s_pos = p + 1;
                int64_t cv = parse_const_expr();
                expect_tok(TOK_COLON, "':' after case");
                if (ncases >= MAX_SWITCH_CASES) {
                    cf_die((int)cur_line(), "switch has more than %d cases",
                           MAX_SWITCH_CASES);
                }
                case_vals[ncases] = cv;
                case_lbls[ncases] = alloc_label();
                case_toks[ncases] = p;
                ncases++;
                p = s_pos;
                s_pos = save;
                continue;
            } else if (depth == 0 && tk == TOK_KW_DEFAULT) {
                def_lbl = alloc_label();
                has_def = true;
            }
            p++;
        }

        /* Emit dispatch chain */
        uint16_t sw_w = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, sw_slot);
        for (uint32_t i = 0; i < ncases; i++) {
            uint16_t cv_w = emit_const_int(case_vals[i]);
            uint16_t cmp  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, sw_w, cv_w, WIRE_NONE, 0);
            emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)case_lbls[i]);
        }
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)(has_def ? def_lbl : lbl_end));
        flush_and_invalidate_flops();

        /* Synthesize switch body */
        s_pos = body_start;
        s_break_lbl[s_loop_sp]      = lbl_end;
        s_cont_lbl[s_loop_sp]       = (s_loop_sp > 0) ? s_cont_lbl[s_loop_sp - 1] : 0;
        s_loop_is_switch[s_loop_sp] = 1;
        s_loop_sp++;

        uint32_t next_case = 0;
        while (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
            if (peek_kind() == TOK_KW_CASE) {
                flush_and_invalidate_flops();
                if (next_case < ncases && case_toks[next_case] == s_pos) {
                    emit_label(case_lbls[next_case++]);
                }
                s_pos++;
                (void)parse_const_expr();
                expect_tok(TOK_COLON, "':'");
                continue;
            }
            if (peek_kind() == TOK_KW_DEFAULT) {
                flush_and_invalidate_flops();
                emit_label(def_lbl);
                s_pos++;
                expect_tok(TOK_COLON, "':'");
                continue;
            }
            if (is_type_start(s_pos)) synth_local_decl();
            else synth_stmt();
        }
        expect_tok(TOK_RBRACE, "'}'");
        s_loop_sp--;
        flush_and_invalidate_flops();
        emit_label(lbl_end);
        return;
    }

    if (k == TOK_KW_BREAK) {
        s_pos++;
        expect_tok(TOK_SEMI, "';'");
        if (s_loop_sp <= 0) cf_die((int)cur_line(), "break outside loop/switch");
        flush_and_invalidate_flops();
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)s_break_lbl[s_loop_sp - 1]);
        return;
    }
    if (k == TOK_KW_CONTINUE) {
        s_pos++;
        expect_tok(TOK_SEMI, "';'");
        int sp = s_loop_sp - 1;
        while (sp >= 0 && s_loop_is_switch[sp]) sp--;
        if (sp < 0) cf_die((int)cur_line(), "continue outside loop");
        flush_and_invalidate_flops();
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)s_cont_lbl[sp]);
        return;
    }

    /* Expression statement */
    synth_expr();
    expect_tok(TOK_SEMI, "';'");
}

/* ============================================================================
 * Mini `addr_taken` Escape Prescan for Function Body
 * ============================================================================ */
/* Tokens allowed inside a cast's parenthesized specifier, beyond the keyword
 * set covered by is_type_start: pointers and array suffixes. Nested parens
 * (function-pointer casts like `(void(*)(void))&f`) bail out to the old
 * decision -- conservative either way. */
static bool parens_are_cast(uint32_t close) {
    /* Walk back to the matching '('. */
    uint32_t open = close;
    int depth = 0, steps = 0;
    for (;;) {
        if (open == 0 || steps++ > 64) return false;
        uint16_t k = g_cf.tokens[open].kind;
        if (k == TOK_RPAREN) depth++;
        else if (k == TOK_LPAREN) {
            depth--;
            if (depth == 0) break;
        }
        open--;
    }
    if (open + 1 >= close) return false;
    /* Everything between the parens must look like a type: specifiers via
     * is_type_start (keywords or typedefs), pointers, array suffixes, and
     * struct/union/enum tags. */
    for (uint32_t i = open + 1; i < close; i++) {
        uint16_t k = g_cf.tokens[i].kind;
        if (k == TOK_LPAREN) return false;
        if (is_type_start(i)) continue;
        if (k == TOK_STAR || k == TOK_LBRACK || k == TOK_RBRACK ||
            k == TOK_INT) continue;
        if (k == TOK_IDENT && i > open + 1 &&
            (g_cf.tokens[i - 1].kind == TOK_KW_STRUCT ||
             g_cf.tokens[i - 1].kind == TOK_KW_UNION ||
             g_cf.tokens[i - 1].kind == TOK_KW_ENUM)) continue;
        return false;
    }
    return true;
}

static void prescan_escaped_locals(uint32_t body_tok) {
    s_escaped_count = 0;
    uint32_t p = body_tok;
    int depth = 0;
    while (g_cf.tokens[p].kind != TOK_EOF) {
        uint16_t k = g_cf.tokens[p].kind;
        if (k == TOK_LBRACE) depth++;
        else if (k == TOK_RBRACE) { depth--; if (depth == 0) break; }
        else if (k == TOK_AMP && g_cf.tokens[p + 1].kind == TOK_IDENT) {
            /* Unary '&ident': check predecessor isn't an expression end. A
             * preceding ')' is *either* binary `(expr) & x` *or* a cast like
             * `(void *)&x`; decide by whether the parens enclose a type. */
            uint16_t prev = (p > 0) ? g_cf.tokens[p - 1].kind : TOK_SEMI;
            bool is_unary = (prev != TOK_IDENT && prev != TOK_INT && prev != TOK_CHAR &&
                             prev != TOK_FLOAT && prev != TOK_RBRACK);
            if (prev == TOK_RPAREN) is_unary = parens_are_cast(p - 1);
            if (is_unary && s_escaped_count < 64) {
                CfStr name = tok_name(&g_cf.tokens[p + 1]);
                if (!is_escaped_name(name)) {
                    s_escaped_names[s_escaped_count++] = name;
                }
            }
        }
        p++;
    }
}

/* ============================================================================
 * Two-Pass Top-Level Translation Unit Synthesizer
 * ============================================================================ */
static void register_builtin_typedefs(void) {
    add_typedef(CF_STR_LIT("int8_t"),    make_type(TY_I8));
    add_typedef(CF_STR_LIT("uint8_t"),   make_type(TY_U8));
    add_typedef(CF_STR_LIT("int16_t"),   make_type(TY_I16));
    add_typedef(CF_STR_LIT("uint16_t"),  make_type(TY_U16));
    add_typedef(CF_STR_LIT("int32_t"),   make_type(TY_I32));
    add_typedef(CF_STR_LIT("uint32_t"),  make_type(TY_U32));
    add_typedef(CF_STR_LIT("int64_t"),   make_type(TY_I64));
    add_typedef(CF_STR_LIT("uint64_t"),  make_type(TY_U64));
    add_typedef(CF_STR_LIT("size_t"),    make_type(TY_U64));
    add_typedef(CF_STR_LIT("ssize_t"),   make_type(TY_I64));
    /* Declaration-only placeholder: it exists so that prototypes taking a
     * va_list (printf-family wrappers) parse.  Reading one (va_start/va_arg)
     * is still unsupported and is diagnosed at the call site; see §M1 in
     * docs/doom.md. */
    /* Darwin/ARM64's va_list is a plain pointer that walks a contiguous
     * argument area (variadic arguments are passed on the stack there), so a
     * char* is the exact ABI type -- sizeof(va_list) == 8, same as clang. */
    {
        CType vaptr = make_type(TY_I8);
        vaptr.ptr_depth = 1;
        add_typedef(CF_STR_LIT("va_list"), vaptr);
        add_typedef(CF_STR_LIT("__builtin_va_list"), vaptr);
    }
    add_typedef(CF_STR_LIT("ptrdiff_t"), make_type(TY_I64));
    add_typedef(CF_STR_LIT("intptr_t"),  make_type(TY_I64));
    add_typedef(CF_STR_LIT("uintptr_t"), make_type(TY_U64));
}

static void record_global_initializer(GlobalInit init) {
    if (s_glob_init_count >= MAX_GLOB_INITS) cf_die((int)cur_line(), "too many global initializers");
    s_glob_inits[s_glob_init_count++] = init;
}

static void record_glob_init(uint32_t off, uint8_t mk, int64_t val) {
    if (val || (g_cf.cli_flags & CLI_HOSTED_OBJ))
        record_global_initializer((GlobalInit){off, mk, INIT_VALUE, 0, val});
}

static int64_t parse_const_val_for_type(CType ty);

static void parse_glob_scalar_init(uint32_t off, CType ty) {
    /* A char array (struct field or array row) initialized from a literal:
     *   struct { char name[9]; } x = { "E1M1" };
     * was previously only handled for whole top-level arrays. */
    if (ty.is_array && (ty.base == TY_I8 || ty.base == TY_U8) && peek_kind() == TOK_STR) {
        Token *st = cur_tok();
        s_pos++;
        const char *str = g_cf.str_pool + st->val;
        uint32_t n = st->len + 1;
        if (ty.array_len && n > ty.array_len) n = ty.array_len;
        for (uint32_t i = 0; i < n; i++)
            record_glob_init(off + i, MEM_U8, (unsigned char)str[i]);
        return;
    }
    if (ty.fn_sig > 0 || ty.ptr_depth > 0) {
        /* A string literal in a pointer initializer: record the string-pool
         * offset; the backends already materialise OP_STR_ADDR.  This is what
         * every Doom name/message table is made of (`char *msg[] = {"..."}`). */
        if (peek_kind() == TOK_STR) {
            Token *st = cur_tok();
            s_pos++;
            record_global_initializer((GlobalInit){off, MEM_I64, INIT_STRING, 0, st->val});
            return;
        }
        if (peek_kind() == TOK_AMP) s_pos++;
        if (peek_kind() == TOK_IDENT) {
            CfStr fn = tok_link_name(cur_tok());
            /* A definition in this TU wins over a header's `extern` decl:
             * `extern int t[];` + `int t[] = {...};` must resolve locally. */
            int gid = find_symbol(SYM_GLOBAL, fn);
            int cid = (gid < 0) ? find_symbol(SYM_CORE, fn) : -1;
            if (cid >= 0) { s_pos++; record_global_initializer((GlobalInit){off, MEM_I64, INIT_CORE, (uint16_t)cid, 0}); return; }
            int xid = (gid < 0) ? find_symbol(SYM_EXTERN, fn) : -1;
            if (xid >= 0) { s_pos++; record_global_initializer((GlobalInit){off, MEM_I64, INIT_EXTERN, (uint16_t)xid, 0}); return; }
            if (gid >= 0) {
                s_pos++;
                int64_t extra = 0;
                if (peek_kind() == TOK_LBRACK) {
                    /* &array[i] / array + i: element size is known from the type. */
                    s_pos++;
                    int64_t idx = parse_const_expr();
                    expect_tok(TOK_RBRACK, "']' in global address initializer");
                    extra = idx * (int64_t)cf_type_size(deref_type(g_cf.globals[gid].type));
                }
                record_global_initializer((GlobalInit){off, MEM_I64, INIT_GLOBAL, (uint16_t)gid, extra});
                return;
            }
        }
    }
    int64_t val = parse_const_val_for_type(ty);
    record_glob_init(off, type_to_mem_kind(ty), val);
}

static void parse_glob_init_into(uint32_t data_off, CType *ty) {
    if (peek_kind() == TOK_LBRACE && ty->is_array) {
        s_pos++;
        CType ety = deref_type(*ty);
        uint32_t esz = cf_type_size(ety);
        uint32_t idx = 0, max_idx = 0;
        while (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
            if (peek_kind() == TOK_LBRACK) {
                s_pos++;
                int64_t des = parse_const_expr();
                expect_tok(TOK_RBRACK, "']' in array designator");
                expect_tok(TOK_ASSIGN, "'=' after array designator");
                if (des < 0)
                    cf_die((int)cur_line(), "negative array designator [%lld]",
                           (long long)des);
                idx = (uint32_t)des;
            }
            /* Bound every element write: without this, `int a[2] = {1,2,3}` and
             * `int a[2] = {[0x40000000] = 1}` both recorded writes at
             * data_off + idx*esz and clobbered the next global (or wrapped to
             * offset 0) at run time.  array_len == 0 means an incomplete type
             * (`int a[] = {...}`), which is sized from max_idx below. */
            if (ty->array_len && idx >= ty->array_len)
                cf_die((int)cur_line(), "excess elements in array initializer (%u > %u)",
                       (unsigned)(idx + 1), (unsigned)ty->array_len);
            if ((ty_is_struct(ety) || ety.is_array) && peek_kind() == TOK_LBRACE) {
                /* Nested braces: aggregates of aggregates (2-D arrays, structs). */
                CType ety_copy = ety;
                parse_glob_init_into(data_off + idx * esz, &ety_copy);
            } else if (ety.is_array) {
                if (peek_kind() == TOK_STR && (ety.base == TY_I8 || ety.base == TY_U8)) {
                    /* C allows a row of a char matrix to be a string literal:
                     *   char names[3][8] = { "e2m1", "e2m2", "e2m3" }; */
                    Token *st = cur_tok();
                    s_pos++;
                    const char *str = g_cf.str_pool + st->val;
                    uint32_t n = st->len + 1;
                    if (ety.array_len && n > ety.array_len) n = ety.array_len;
                    for (uint32_t i2 = 0; i2 < n; i2++)
                        record_glob_init(data_off + idx * esz + i2, MEM_U8, (unsigned char)str[i2]);
                } else {
                    cf_die((int)cur_line(),
                           "flat initializer for a multi-dimensional array; use nested braces");
                }
            } else {
                parse_glob_scalar_init(data_off + idx * esz, ety);
            }
            idx++;
            if (idx > max_idx) max_idx = idx;
            if (peek_kind() == TOK_COMMA) s_pos++;
        }
        expect_tok(TOK_RBRACE, "'}'");
        if (ty->array_len == 0) ty->array_len = max_idx;
    } else if (peek_kind() == TOK_LBRACE && ty_is_struct(*ty)) {
        s_pos++;
        StructDef *sd = &g_cf.structs[ty->base - TY_STRUCT_BASE];
        uint16_t fi = 0;
        while (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
            if (peek_kind() == TOK_DOT) {
                s_pos++;
                if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected field name after '.'");
                CfStr fname = tok_name(cur_tok());
                s_pos++;
                expect_tok(TOK_ASSIGN, "'=' after field designator");
                int found = find_field(sd, fname);
                if (found < 0) cf_die((int)cur_line(), "struct/union '%s' has no field '%.*s'", sd->name, CF_STR_FMT(fname));
                fi = (uint16_t)found;
            }
            if (fi >= sd->num_fields) cf_die((int)cur_line(), "excess elements in struct initializer");
            CType fty = sd->fields[fi].type;
            if (peek_kind() == TOK_LBRACE && (fty.is_array || ty_is_struct(fty))) {
                parse_glob_init_into(data_off + sd->fields[fi].offset, &fty);
            } else {
                parse_glob_scalar_init(data_off + sd->fields[fi].offset, fty);
            }
            fi++;
            if (peek_kind() == TOK_COMMA) s_pos++;
        }
        expect_tok(TOK_RBRACE, "'}'");
    } else if (peek_kind() == TOK_STR && ty->is_array && (ty->base == TY_I8 || ty->base == TY_U8)) {
        Token *st = cur_tok(); s_pos++;
        const char *str = g_cf.str_pool + st->val;
        uint32_t slen = st->len + 1;
        if (ty->array_len == 0) ty->array_len = slen;
        for (uint32_t i = 0; i < slen && i < ty->array_len; i++) {
            record_glob_init(data_off + i, MEM_U8, (unsigned char)str[i]);
        }
    } else {
        parse_glob_scalar_init(data_off, *ty);
    }
}

static int64_t parse_const_val_for_type(CType ty) {
    if (ty_is_float(ty)) {
        bool neg = false;
        if (peek_kind() == TOK_MINUS) { neg = true; s_pos++; }
        else if (peek_kind() == TOK_PLUS) { s_pos++; }
        double dv = 0.0;
        if (peek_kind() == TOK_FLOAT) {
            memcpy(&dv, &cur_tok()->val, 8);
            s_pos++;
        } else {
            dv = (double)parse_const_expr();
        }
        if (neg) dv = -dv;
        if (ty_is_f32(ty)) {
            float fv = (float)dv;
            uint32_t bits = 0;
            memcpy(&bits, &fv, 4);
            return (int64_t)(uint64_t)bits;
        }
        int64_t bits = 0;
        memcpy(&bits, &dv, 8);
        return bits;
    }
    return parse_const_expr();
}

/* `typedef int Row[4];` — legal at file and block scope in C. */
static void parse_typedef_decl(void) {
    s_pos++; /* 'typedef' */
    CType base = parse_type_spec(NULL, NULL);
    while (peek_kind() == TOK_STAR) { s_pos++; base.ptr_depth++; }
    CfStr alias;
    if (is_fn_ptr_declarator()) {
        CType fpt;
        try_parse_fn_ptr_decl(base, &alias, SHORT_NAME_MAX, &fpt);
        base = fpt;
    } else {
        if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected typedef alias name");
        alias = tok_name(cur_tok());
        s_pos++;
        /* typedef int Row[4]; typedef int Grid[3][4]; */
        if (peek_kind() == TOK_LBRACK) {
            s_pos++;
            uint32_t alen = (peek_kind() == TOK_RBRACK) ? 0 : (uint32_t)parse_const_expr();
            expect_tok(TOK_RBRACK, "']' in typedef");
            decl_apply_dims(&base, alen);
            if (peek_kind() == TOK_LBRACK) {
                s_pos++;
                decl_apply_inner(&base, (uint32_t)parse_const_expr());
                expect_tok(TOK_RBRACK, "']' in typedef");
            }
        }
    }
    expect_tok(TOK_SEMI, "';' after typedef");
    add_typedef(alias, base);
}

void cf_synth_program(void) {
    g_cf.node_count    = 0;
    g_cf.const_count   = 0;
    g_cf.label_count   = 0;
    g_cf.struct_count  = 0;
    g_cf.fn_sig_count  = 0;
    g_cf.global_count  = 0;
    g_cf.data_used     = 0;
    g_cf.extern_count  = 0;
    g_cf.core_count    = 0;
    g_cf.init_core_id  = -1;
    g_cf.main_core_id  = -1;
    g_cf.stat_mux_gates  = 0;
    g_cf.stat_tail_calls = 0;

    s_typedef_count    = 0;
    s_enum_count       = 0;
    s_func_body_count  = 0;
    s_glob_init_count  = 0;
    s_static_local_seq = 0;
    s_pos              = 0;

    /* The name indexes must be cleared with the tables they describe. */
    sym_index_clear_all();

    register_builtin_typedefs();

    /* ---- Pass A: Top-level declarations (types, globals, externs, func headers) ---- */
    while (peek_kind() != TOK_EOF) {
        if (peek_kind() == TOK_SEMI) { s_pos++; continue; }

        if (peek_kind() == TOK_KW_TYPEDEF) {
            parse_typedef_decl();
            continue;
        }

        bool is_ext = false, is_stat = false;
        CType base = parse_type_spec(&is_ext, &is_stat);
        if (peek_kind() == TOK_SEMI) {
            /* Standalone `struct S { ... };`, `union U { ... };`, or `enum E { ... };` */
            s_pos++;
            continue;
        }

        CType ty = base;
        while (peek_kind() == TOK_STAR) {
            s_pos++;
            ty.ptr_depth++;
            while (peek_kind() == TOK_KW_CONST || peek_kind() == TOK_KW_RESTRICT) s_pos++;
        }
        CfStr name;
        bool is_fn_ptr_var = false;
        if (is_fn_ptr_declarator()) {
            CType fpt;
            try_parse_fn_ptr_decl(ty, &name, LINK_NAME_MAX, &fpt);
            ty = fpt;
            is_fn_ptr_var = true;
        } else {
            if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected declaration identifier");
            name = tok_link_name(cur_tok());
            s_pos++;
        }

        if (!is_fn_ptr_var && peek_kind() == TOK_LPAREN) {
            /* Function prototype or definition */
            s_pos++;
            CType ptypes[16];
            CfStr pnames[16];
            uint8_t nparams = 0;
            bool is_va = false;

            if (peek_kind() == TOK_KW_VOID && g_cf.tokens[s_pos + 1].kind == TOK_RPAREN) {
                s_pos++;
            } else if (peek_kind() != TOK_RPAREN) {
                for (;;) {
                    if (peek_kind() == TOK_ELLIPSIS) { is_va = true; s_pos++; break; }
                    CType pt = parse_type_spec(NULL, NULL);
                    while (peek_kind() == TOK_STAR) {
                        s_pos++;
                        pt.ptr_depth++;
                        while (peek_kind() == TOK_KW_CONST || peek_kind() == TOK_KW_RESTRICT) s_pos++;
                    }
                    if (nparams >= 16) cf_die((int)cur_line(), "too many parameters (max 16)");
                    pnames[nparams] = (CfStr){0};
                    if (is_fn_ptr_declarator()) {
                        CType fpt;
                        try_parse_fn_ptr_decl(pt, &pnames[nparams], SHORT_NAME_MAX, &fpt);
                        pt = fpt;
                    } else {
                        if (peek_kind() == TOK_IDENT) {
                            pnames[nparams] = tok_name(cur_tok());
                            s_pos++;
                        }
                        if (peek_kind() == TOK_LBRACK) {
                            /* Array parameter decays to pointer; a second dim
                             * makes it a row pointer: int m[3][4] and int m[][4]
                             * both decay to int(*)[4]. */
                            s_pos++;
                            if (peek_kind() != TOK_RBRACK) (void)parse_const_expr();
                            expect_tok(TOK_RBRACK, "']'");
                            if (peek_kind() == TOK_LBRACK) {
                                s_pos++;
                                uint32_t n2 = (peek_kind() == TOK_RBRACK)
                                              ? 0 : (uint32_t)parse_const_expr();
                                expect_tok(TOK_RBRACK, "']'");
                                if (n2 == 0)
                                    cf_die((int)cur_line(),
                                           "array parameter needs an inner size: int m[][4]");
                                pt.is_array   = 1;
                                pt.ptr_to_arr = 1;
                                pt.array_len  = n2;
                                pt.inner_len  = 0;
                            }
                            pt.ptr_depth++;
                        }
                    }
                    ptypes[nparams++] = pt;
                    if (peek_kind() == TOK_COMMA) { s_pos++; continue; }
                    break;
                }
            }
            expect_tok(TOK_RPAREN, "')' after parameter list");

            if (peek_kind() == TOK_SEMI) {
                s_pos++;
                /* Prototype: register as extern if marked extern (or until defined) */
                if (is_ext || is_va) {
                    int eid = find_symbol(SYM_EXTERN, name);
                    if (eid < 0) {
                        if (g_cf.extern_count >= MAX_EXTERNS) cf_die((int)cur_line(), "too many externs");
                        eid = (int)g_cf.extern_count++;
                        sym_index_add(SYM_EXTERN, eid, name);
                    }
                    ExternFn *ef = &g_cf.externs[eid];
                    memset(ef, 0, sizeof(*ef));
                    cf_str_terminate(ef->name, name);
                    ef->ret_type    = ty;
                    ef->num_params  = nparams;
                    ef->is_variadic = is_va ? 1 : 0;
                    for (uint8_t i = 0; i < nparams; i++) ef->param_types[i] = ptypes[i];
                } else {
                    /* Forward declaration of internal function */
                    int cid = find_symbol(SYM_CORE, name);
                    if (cid < 0) {
                        if (g_cf.core_count >= MAX_CORES) cf_die((int)cur_line(), "too many functions");
                        cid = (int)g_cf.core_count++;
                        IPCore *c = &g_cf.cores[cid];
                        memset(c, 0, sizeof(*c));
                        cf_str_terminate(c->name, name);
                        sym_index_add(SYM_CORE, cid, name);
                        c->ret_type    = ty;
                        c->num_params  = nparams;
                        c->is_variadic = is_va ? 1 : 0;
                        c->is_static   = is_stat ? 1 : 0;
                        for (uint8_t i = 0; i < nparams; i++) c->param_types[i] = ptypes[i];
                    }
                }
            } else if (peek_kind() == TOK_LBRACE) {
                int cid = find_symbol(SYM_CORE, name);
                if (cid < 0) {
                    if (g_cf.core_count >= MAX_CORES) cf_die((int)cur_line(), "too many functions");
                    cid = (int)g_cf.core_count++;
                    sym_index_add(SYM_CORE, cid, name);
                }
                IPCore *c = &g_cf.cores[cid];
                memset(c, 0, sizeof(*c));
                cf_str_terminate(c->name, name);
                c->ret_type    = ty;
                c->num_params  = nparams;
                c->is_variadic = is_va ? 1 : 0;
                c->is_defined  = 1;
                c->is_static  = is_stat ? 1 : 0;
                for (uint8_t i = 0; i < nparams; i++) c->param_types[i] = ptypes[i];

                if (cf_str_eq(name, CF_STR_LIT("main")) || cf_str_eq(name, CF_STR_LIT("kmain"))) {
                    g_cf.main_core_id = cid;
                }

                FuncBodyInfo *fb = &s_func_bodies[s_func_body_count++];
                fb->core_id  = cid;
                fb->body_tok = s_pos;
                memcpy(fb->param_names, pnames, nparams * sizeof(pnames[0]));

                /* Skip balanced { ... } body */
                int depth = 0;
                while (peek_kind() != TOK_EOF) {
                    if (peek_kind() == TOK_LBRACE) depth++;
                    else if (peek_kind() == TOK_RBRACE) { depth--; s_pos++; if (depth == 0) break; continue; }
                    s_pos++;
                }
            } else {
                cf_die((int)cur_line(), "expected ';' or '{' after function header");
            }
            continue;
        }

        /* Global variable declaration(s) */
        for (;;) {
            if (peek_kind() == TOK_LBRACK) {
                s_pos++;
                uint32_t alen = (peek_kind() == TOK_RBRACK) ? 0 : (uint32_t)parse_const_expr();
                expect_tok(TOK_RBRACK, "']'");
                decl_apply_dims(&ty, alen);
                if (peek_kind() == TOK_LBRACK) {
                    s_pos++;
                    decl_apply_inner(&ty, (peek_kind() == TOK_RBRACK)
                                          ? 0 : (uint32_t)parse_const_expr());
                    expect_tok(TOK_RBRACK, "']'");
                }
            }
            if (g_cf.global_count >= MAX_GLOBALS) cf_die((int)cur_line(), "too many global variables");

            /* `extern int x;` with no initializer declares an object that lives
             * in another translation unit (or libc, e.g. stdout/stderr).  Do
             * not reserve arena space for it: register it as an extern and
             * load the real object through dlsym at each use site. */
            if (is_ext && peek_kind() != TOK_ASSIGN) {
                register_extern_var(name, ty);
                if (peek_kind() == TOK_COMMA) {
                    s_pos++;
                    ty = base;
                    while (peek_kind() == TOK_STAR) { s_pos++; ty.ptr_depth++; }
                    if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected global name");
                    name = tok_link_name(cur_tok());
                    s_pos++;
                    continue;
                }
                break;
            }

            uint32_t gi = g_cf.global_count++;
            GlobalVar *gv = &g_cf.globals[gi];
            memset(gv, 0, sizeof(*gv));
            CfStr global_name = cf_str_clip(name, SHORT_NAME_MAX);
            bool object = (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0;
            int prior = object ? find_symbol(SYM_GLOBAL, global_name) : -1;
            cf_str_terminate(gv->name, global_name);
            sym_index_add(SYM_GLOBAL, gi, global_name);
            gv->is_static = is_stat ? 1 : 0;
            gv->has_init = peek_kind() == TOK_ASSIGN;
            if (object && !gv->has_init && ty.is_array && !ty.array_len) ty.array_len = 1;

            /* Parse optional initializer first if unsized array `int a[] = {1,2,3};` */
            uint32_t al = cf_type_align(ty);
            g_cf.data_used = (g_cf.data_used + al - 1) & ~(al - 1);
            gv->data_off = g_cf.data_used;

            /* Publish the type before the initializer: an initializer may
             * refer to the object being defined (`&S_sfx[i]` inside S_sfx[]). */
            gv->type = ty;
            if (gv->has_init) {
                s_pos++;
                parse_glob_init_into(gv->data_off, &ty);
            }
            gv->type      = ty;
            gv->byte_size = cf_type_size(ty);
            if (gv->byte_size > DATA_ARENA_SIZE - g_cf.data_used)
                cf_die((int)cur_line(), "global data arena overflow");
            g_cf.data_used += gv->byte_size;

            if (prior >= 0) {
                GlobalVar *prev = &g_cf.globals[prior];
                if (prev->has_init && gv->has_init)
                    cf_die((int)cur_line(), "multiple definitions of '%s'", gv->name);
                if (gv->has_init || (!prev->has_init && gv->byte_size > prev->byte_size))
                    prev->replacement = (uint16_t)(gi + 1);
                else gv->replacement = (uint16_t)(prior + 1);
            }

            if (peek_kind() == TOK_COMMA) {
                s_pos++;
                ty = base;
                while (peek_kind() == TOK_STAR) { s_pos++; ty.ptr_depth++; }
                if (is_fn_ptr_declarator()) {
                    CType fpt;
                    try_parse_fn_ptr_decl(ty, &name, LINK_NAME_MAX, &fpt);
                    ty = fpt;
                } else {
                    if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected global name");
                    name = tok_link_name(cur_tok());
                    s_pos++;
                }
                continue;
            }
            break;
        }
        expect_tok(TOK_SEMI, "';' after global declaration");
    }

    /* Register undefined function declarations as externs before Pass B. */
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        if (g_cf.cores[i].is_defined || find_symbol(SYM_EXTERN, symbol_name(SYM_CORE, i)) >= 0)
            continue;
        if (g_cf.extern_count >= MAX_EXTERNS) continue;
        {
            uint32_t eid = g_cf.extern_count++;
            ExternFn *ef = &g_cf.externs[eid];
            memset(ef, 0, sizeof(*ef));
            cf_str_terminate(ef->name, symbol_name(SYM_CORE, i));
            sym_index_add(SYM_EXTERN, eid, symbol_name(SYM_CORE, i));
            ef->ret_type   = g_cf.cores[i].ret_type;
            ef->num_params = g_cf.cores[i].num_params;
            for (uint8_t p = 0; p < ef->num_params; p++) ef->param_types[p] = g_cf.cores[i].param_types[p];
        }
    }
    /* ---- Pass B: Synthesize every defined IP Core ---- */
    for (uint32_t f = 0; f < s_func_body_count; f++) {
        FuncBodyInfo *fb = &s_func_bodies[f];
        s_cur_core_id = fb->core_id;
        s_cur_core    = &g_cf.cores[fb->core_id];
        s_cur_core->start_node      = g_cf.node_count;
        s_cur_core->num_locals      = 0;
        s_cur_core->num_int_flops   = 0;
        s_cur_core->num_fp_flops    = 0;
        s_cur_core->local_mem_bytes = 0;

        s_local_count    = 0;
        s_scope_depth    = 0;
        s_loop_sp        = 0;
        s_user_lbl_count = 0;
        for (uint32_t i = 0; i < MAX_LOCALS; i++) {
            s_var_wire[i]  = WIRE_NONE;
            s_var_dirty[i] = 0;
        }

        prescan_escaped_locals(fb->body_tok);

        /* Allocate Flip-Flops for parameters (and spill to stack if &param taken) */
        for (uint8_t p = 0; p < s_cur_core->num_params; p++) {
            CType pty = s_cur_core->param_types[p];
            uint16_t slot = s_cur_core->num_locals++;
            bool is_fp = ty_is_float(pty);
            s_cur_core->flop_is_fp[slot]     = is_fp ? 1 : 0;
            s_cur_core->flop_is_f32[slot]    = ty_is_f32(pty) ? 1 : 0;
            cf_flop_count(s_cur_core, is_fp);

            LocalVar *lv = &s_locals[s_local_count++];
            lv->name = fb->param_names[p];
            lv->type        = pty;
            lv->scope_depth = 0;
            lv->global_idx  = -1;

            if (is_escaped_name(lv->name) || ty_is_struct(pty)) {
                /* Struct params are passed as the address of the caller's object;
                 * give the callee its own memory copy so field access and writes
                 * are safe and identical to pass-by-value semantics. */
                uint32_t al = cf_type_align(pty);
                uint32_t sz = cf_type_size(pty);
                s_cur_core->local_mem_bytes = (s_cur_core->local_mem_bytes + al - 1) & ~(al - 1);
                lv->on_stack  = 1;
                lv->stack_off = s_cur_core->local_mem_bytes;
                s_cur_core->local_mem_bytes += sz;
                uint16_t pw = emit_node(OP_FFLOP_RD, FLAG_PURE | type_wire_flags(pty),
                                        0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)slot);
                uint16_t sa = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                        WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lv->stack_off);
                if (ty_is_struct(pty)) {
                    emit_struct_copy(sa, pw, sz);
                } else {
                    LVal slv = { LV_MEM, 0, sa, WIRE_NONE, 0, 0, pty };
                    emit_mem_store(slv, pw);
                }
            } else {
                lv->on_stack = 0;
                lv->slot     = slot;
            }
        }

        s_pos = fb->body_tok;
        synth_block();
        flush_dirty_flops();

        for (uint32_t ul = 0; ul < s_user_lbl_count; ul++) {
            if (!s_user_lbls[ul].defined) {
                cf_die(0, "undefined goto label '%.*s' in function '%s'",
                       CF_STR_FMT(s_user_lbls[ul].name), s_cur_core->name);
            }
        }

        /* Ensure implicit return at end of function */
        if (g_cf.node_count == s_cur_core->start_node ||
            g_cf.nodes[g_cf.node_count - 1].op != OP_RET) {
            if (s_cur_core->ret_type.base == TY_VOID && s_cur_core->ret_type.ptr_depth == 0) {
                emit_node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
            } else {
                uint16_t z = ty_is_f32(s_cur_core->ret_type) ? emit_const_f32(0.0f)
                           : (ty_is_float(s_cur_core->ret_type) ? emit_const_f64(0) : emit_const_int(0));
                emit_node(OP_RET, type_wire_flags(s_cur_core->ret_type), 0, z, WIRE_NONE, WIRE_NONE, 0);
            }
        }

        /* 16-byte align local_mem_bytes */
        s_cur_core->local_mem_bytes = (s_cur_core->local_mem_bytes + 15u) & ~15u;
        s_cur_core->end_node = g_cf.node_count;
    }

    /* ---- Synthesize any outlined parallel loop bodies ---- */
    if (s_par_site_count > 0) synth_parallel_sites();

    /* ---- Emit __cf_init_globals core (covers globals + static function locals!) ---- */
    if (s_glob_init_count > 0 && !(g_cf.cli_flags & CLI_HOSTED_OBJ)) {
        if (g_cf.core_count >= MAX_CORES) cf_die(0, "too many functions for global initializer");
        int icid = (int)g_cf.core_count++;
        IPCore *ic = &g_cf.cores[icid];
        memset(ic, 0, sizeof(*ic));
        CfStr name = CF_STR_LIT("__cf_init_globals");
        cf_str_terminate(ic->name, name);
        sym_index_add(SYM_CORE, icid, name);
        ic->ret_type   = make_type(TY_VOID);
        ic->is_defined = 1;
        ic->start_node = g_cf.node_count;
        for (uint32_t i = 0; i < s_glob_init_count; i++) {
            const GlobalInit *init = &s_glob_inits[i];
            uint16_t ga = emit_node(OP_GLOB_ADDR, FLAG_PURE, 0,
                                    WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)init->data_off);
            uint8_t mk = init->mem_kind;
            uint16_t vw;
            if (init->sym_kind == INIT_CORE || init->sym_kind == INIT_EXTERN) {
                vw = emit_node(OP_CORE_ADDR, FLAG_PURE, init->sym_kind == INIT_EXTERN,
                               WIRE_NONE, WIRE_NONE, WIRE_NONE, init->sym_id);
            } else if (init->sym_kind == INIT_STRING) {
                vw = emit_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                               (int32_t)init->val);
            } else if (init->sym_kind == INIT_GLOBAL) {
                vw = emit_node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                               (int32_t)(g_cf.globals[init->sym_id].data_off + init->val));
            } else if (mk == MEM_F64) {
                vw = emit_const_f64(init->val);
            } else if (mk == MEM_F32) {
                vw = emit_node(OP_CONST, FLAG_PURE | FLAG_FLOAT | FLAG_F32, 0,
                               WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)add_const_val(init->val));
            } else {
                vw = emit_const_int(init->val);
            }
            uint8_t fl = (mk == MEM_F64) ? FLAG_FLOAT : ((mk == MEM_F32) ? (FLAG_FLOAT | FLAG_F32) : 0);
            emit_node(OP_MEM_ST, fl, MEM_AUX(mk, 0), ga, WIRE_NONE, vw, 0);
        }
        emit_node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        ic->end_node = g_cf.node_count;
        g_cf.init_core_id = icid;
    }

    /* Forward-declared-but-undefined functions were converted to externs
     * earlier; every call node now exists (Pass B is done), so remap the call
     * sites to go through the extern resolver instead of branching to a core
     * with no emitted body. */
    for (uint32_t i = 0; i < g_cf.node_count; i++) {
        Node *n = &g_cf.nodes[i];
        int ei;
        if (n->op == OP_CORE_ADDR && n->aux == 0) {
            /* Address of a function that was declared but is not defined in
             * this translation unit: in --link mode it lives in another TU
             * (or libc), so treat it as an extern reference.  Emitting a
             * fixup for it would patch the address of the *first* core in
             * this TU instead -- which is why taking the address of an extern
             * function used to yield that TU's code base. */
            if (n->imm < 0 || n->imm >= (int32_t)g_cf.core_count) continue;
            if (g_cf.cores[n->imm].is_defined) continue;
            ei = find_symbol(SYM_EXTERN, symbol_name(SYM_CORE, n->imm));
            if (ei >= 0) {
                n->aux = 1;
                n->imm = (int32_t)ei;
            }
            continue;
        }
        if (n->op != OP_CORE_CALL && n->op != OP_CORE_TAIL) continue;
        if (n->imm < 0 || n->imm >= (int32_t)g_cf.core_count) continue;
        if (g_cf.cores[n->imm].is_defined) continue;
        ei = find_symbol(SYM_EXTERN, symbol_name(SYM_CORE, n->imm));
        if (ei >= 0) {
            n->op = OP_EXTERN_CALL;   /* extern tail == plain call + epilogue */
            n->imm = (int32_t)ei;
        }
    }
}
