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
#include "c_synth_internal.h"
#include "c_virtual_decls.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Synthesizer Static Tables (Zero Malloc)
 * ============================================================================ */
typedef struct {
    CType    type;
    uint32_t stack_off;    /* Stack offset in local_mem (if on_stack) */
    uint16_t slot;         /* Flip-Flop slot (if !on_stack && global_idx < 0) */
    int16_t  global_idx;   /* >= 0 if static local lowered to GlobalVar, else -1 */
    uint8_t  on_stack;     /* 1 if &local taken, local array, or struct */
} LocalVar;

typedef struct {
    CfStr    name;
    uint32_t lbl_id;
    uint32_t def_node;  /* definition node index + 1 */
    bool     address_taken;
} UserLabel;

enum ObjectBodyKind { OBJECT_BODY_WORKER, OBJECT_BODY_STATIC, OBJECT_BODY_BARRIER, OBJECT_BODY_UNSAFE };

typedef struct {
    int      core_id;
    uint32_t body_tok;     /* Token index of '{' */
    uint32_t body_end;
    uint32_t param_scope;  /* tags declared in the parameter list */
    bool     reachable;
    uint8_t  object_kind;
    size_t   ir_offset;
    uint32_t ir_count;
} FuncBodyInfo;

typedef struct {
    uint16_t wire;
    CType    type;
} ExprVal;

enum LValKind { LV_NONE = 0, LV_FLOP, LV_MEM, LV_BITFIELD };

typedef struct {
    int      kind;
    int      slot;         /* LV_FLOP: local slot; LV_BITFIELD: width << 3 | shift */
    uint16_t addr_wire;    /* LV_MEM: base address wire */
    uint16_t idx_wire;     /* LV_MEM: optional index wire or WIRE_NONE */
    int32_t  offset;       /* LV_MEM: constant byte offset */
    uint8_t  scale;        /* LV_MEM: 0..3 shift on idx_wire */
    CType    type;
} LVal;

static uint32_t     s_enum_count;
static CF_SCRATCH(FuncBodyInfo, s_func_bodies, MAX_CORES);
static uint32_t     s_func_body_count;
static Node        *s_object_ir;
static size_t       s_object_ir_used, s_object_ir_capacity;
static uint32_t     s_object_ir_next, s_object_ir_limit;
static uint32_t     s_object_batches_loaded;
static bool         s_check_span_declarations, s_object_span_mutates_decls;
static bool         s_check_overflow;
static bool         s_generated_source;

/* Per-function synthesis state */
uint32_t cf_token_pos;
static int      s_cur_core_id;
static IPCore  *s_cur_core;
/* Stack-resident bindings do not consume Flip-Flop slots. Keep stable
 * addresses for the local table while nested initializer expressions parse. */
#define MAX_LOCAL_BINDINGS 8192u
#define LOCAL_BUCKETS (2u * MAX_LOCAL_BINDINGS)
static uint16_t s_local_heads[LOCAL_BUCKETS]; /* binding index plus one */
static uint16_t s_local_chain[MAX_LOCAL_BINDINGS];
static uint16_t s_local_buckets[MAX_LOCAL_BINDINGS];
static uint32_t s_indexed_locals;
static CF_SCRATCH(CfStr, s_local_names, MAX_LOCAL_BINDINGS);
static CF_SCRATCH(LocalVar, s_locals, MAX_LOCAL_BINDINGS);
/* Scope id for each binding, so a redeclaration can be told apart from a legal
 * shadowing declaration in an inner block. */
static uint32_t s_local_scope[MAX_LOCAL_BINDINGS];
static uint32_t s_local_count;
static uint32_t s_scope_next;
static uint32_t s_scope_current;
static CF_SCRATCH(CfStr, s_escaped_names, MAX_LOCAL_BINDINGS);
/* Reuse the table between bodies without clearing every bucket on small C. */
#define ESCAPED_BUCKETS (2u * MAX_LOCAL_BINDINGS)
static uint16_t s_escaped_index[ESCAPED_BUCKETS];
static uint16_t s_escaped_buckets[MAX_LOCAL_BINDINGS];
static uint32_t s_escaped_count;

/* Straight-line SSA wire cache for Flip-Flops */
static uint16_t s_var_wire[MAX_LOCALS];
static uint8_t  s_var_dirty[MAX_LOCALS];

/* Copies of the cache taken by the speculative parses in progress, innermost
 * last.  Those parses nest, so the copies are kept off the stack. */
typedef struct {
    uint16_t wire[MAX_LOCALS];
    uint8_t  dirty[MAX_LOCALS];
} VarSnapshot;

static VarSnapshot *s_var_snapshots;
static uint32_t s_var_snapshot_count, s_var_snapshot_capacity;

static uint32_t save_var_cache(void) {
    if (s_var_snapshot_count == s_var_snapshot_capacity) {
        uint32_t capacity = s_var_snapshot_capacity ? 2 * s_var_snapshot_capacity : 16;
        VarSnapshot *snapshots = realloc(s_var_snapshots, (size_t)capacity * sizeof(*snapshots));
        if (!snapshots) cf_die(0, "cannot save variable state");
        s_var_snapshots = snapshots;
        s_var_snapshot_capacity = capacity;
    }
    VarSnapshot *snapshot = &s_var_snapshots[s_var_snapshot_count];
    memcpy(snapshot->wire, s_var_wire, sizeof(snapshot->wire));
    memcpy(snapshot->dirty, s_var_dirty, sizeof(snapshot->dirty));
    return s_var_snapshot_count++;
}

/* Drops the copy taken by save_var_cache() and those taken after it,
 * restoring the cache from it if asked. */
static void drop_var_cache(uint32_t index, bool restore) {
    if (restore) {
        memcpy(s_var_wire, s_var_snapshots[index].wire, sizeof(s_var_snapshots[index].wire));
        memcpy(s_var_dirty, s_var_snapshots[index].dirty, sizeof(s_var_snapshots[index].dirty));
    }
    s_var_snapshot_count = index;
}

/* Loop / switch break & continue stacks */
static uint32_t s_break_lbl[32];
static uint32_t s_cont_lbl[32];
static uint8_t  s_loop_is_switch[32];
static int      s_loop_sp;

typedef struct {
    uint32_t token, statement, label;
} SwitchLabel;

typedef struct {
    uint32_t next, end;
} SwitchBody;

static CF_SCRATCH(SwitchLabel, s_switch_labels, MAX_LABELS);
static uint32_t s_switch_label_count;
static SwitchBody *s_switch_body;

/* Binary-search dispatch for `switch`. The pre-scan collects case intervals;
 * when they are pairwise disjoint and few enough, a decision tree replaces the
 * linear compare chain: O(log n) compares executed instead of O(n). Case
 * constants are stored as *comparison keys* -- the 64-bit value the emitted
 * OP_CMP against the (coerced) switch value actually sees -- so sorting,
 * splitting and emitting all use one representation. */
#define CF_SWITCH_MAX_TREE_CASES 4096

typedef struct {
    uint64_t lo, hi;    /* inclusive interval in key space */
    uint32_t seq;       /* source order, for a stable sort */
    uint32_t label;
} SwitchCase;

static CF_SCRATCH(SwitchCase, s_switch_cases, CF_SWITCH_MAX_TREE_CASES);
static CF_SCRATCH(SwitchCase, s_switch_sorted, CF_SWITCH_MAX_TREE_CASES);

/* Per-function user goto labels */
static UserLabel *s_user_lbls;
static uint32_t  s_user_lbl_capacity;
static uint32_t  s_user_lbl_count;
static uint32_t  s_user_lbl_highwater;
static uint32_t  s_static_local_seq;

static CF_SCRATCH(uint16_t, s_static_literals, MAX_GLOBALS);
static uint32_t s_static_literal_count;

/* ============================================================================
 * Token & Type Utilities
 * ============================================================================ */
static uint8_t type_to_mem_kind(CType t) {
    if (t.ptr_depth > 0) return cf_target_ilp32() ? MEM_U32 : MEM_I64;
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

typedef struct {
    CfStr name;
    uint32_t next;
    uint32_t scope;   /* block scope id; 0 = file scope */
} SymEntry;

typedef struct {
    uint32_t head[SYM_HASH_BUCKETS]; /* entry index + 1, or zero */
    uint16_t occupied[SYM_HASH_BUCKETS];
    SymEntry *entries;
    size_t capacity;
} SymIndex;

static CF_SCRATCH(SymIndex, s_symbols, SYM_COUNT);
static uint16_t s_symbol_occupied_counts[SYM_COUNT];
static int64_t *s_enum_values;

/* Block-scope chain for typedefs, struct/union tags and enum constants.
 * 0 is file scope; entering a block allocates a new id whose parent is the
 * current scope.  A symbol is visible when its scope is on this chain. */
static uint32_t *s_scope_parent;
static uint32_t s_scope_count;
static uint32_t s_scope_capacity;
static uint32_t s_current_scope;
static uint32_t s_parameter_scope;

static int find_symbol_in_bucket(SymKind kind, CfStr name, uint32_t bucket);

static void sym_index_clear_all(void) {
    for (int i = 0; i < SYM_COUNT; i++) {
        SymIndex *ix = &s_symbols[i];
        for (uint16_t j = 0; j < s_symbol_occupied_counts[i]; j++)
            ix->head[ix->occupied[j]] = 0;
        s_symbol_occupied_counts[i] = 0;
    }
}

static void sym_index_add(SymKind kind, uint32_t id, CfStr name) {
    SymIndex *ix = &s_symbols[kind];
    if (id >= ix->capacity) {
        if (id >= INT32_MAX) cf_die(0, "symbol index overflow");
        size_t capacity = ix->capacity ? ix->capacity * 2 : 128;
        while (capacity <= id) capacity *= 2;
        if (capacity > SIZE_MAX / sizeof(*ix->entries)) cf_die(0, "symbol index overflow");
        SymEntry *entries = realloc(ix->entries, capacity * sizeof(*entries));
        if (!entries) cf_die(0, "cannot grow symbol index");
        ix->entries = entries;
        if (kind == SYM_ENUM) {
            int64_t *values = realloc(s_enum_values, capacity * sizeof(*values));
            if (!values) cf_die(0, "cannot save enum values");
            s_enum_values = values;
        }
        ix->capacity = capacity;
    }
    uint32_t b = cf_str_hash(name) & (SYM_HASH_BUCKETS - 1);
    if (!ix->head[b]) ix->occupied[s_symbol_occupied_counts[kind]++] = (uint16_t)b;
    SymEntry *entry = &ix->entries[id];
    *entry = (SymEntry){.name = name, .next = ix->head[b], .scope = s_current_scope};
    ix->head[b] = id + 1;
}

void cf_synth_add_symbol(SymKind kind, uint32_t id, CfStr name) {
    sym_index_add(kind, id, name);
}

uint32_t cf_synth_scope_enter(void) {
    uint32_t saved = s_current_scope;
    uint32_t id = s_scope_count + 1;
    if (id >= s_scope_capacity) {
        uint32_t capacity = s_scope_capacity ? s_scope_capacity * 2 : 64;
        while (capacity <= id) capacity *= 2;
        uint32_t *parent = realloc(s_scope_parent, capacity * sizeof(*parent));
        if (!parent) cf_die(0, "cannot grow scope table");
        s_scope_parent = parent;
        s_scope_capacity = capacity;
    }
    s_scope_parent[id] = saved;
    s_scope_count = id;
    s_current_scope = id;
    return saved;
}

void cf_synth_scope_leave(uint32_t saved) {
    s_current_scope = saved;
}

bool cf_synth_in_block_scope(void) {
    return s_current_scope != 0;
}

uint32_t cf_synth_scope_current(void) {
    return s_current_scope;
}

void cf_synth_parameter_scope_set(uint32_t scope) {
    s_parameter_scope = scope;
}

uint32_t cf_synth_parameter_scope(void) {
    return s_parameter_scope;
}

/* Visibility is the ancestor chain of the current block, not a numeric
 * comparison: a symbol from a closed block must stay hidden even after later
 * file-scope declarations have taken higher ids. */
static bool symbol_scope_visible(uint32_t scope) {
    if (!scope) return true;
    for (uint32_t s = s_current_scope; s; s = s_scope_parent[s])
        if (s == scope) return true;
    return false;
}

static bool symbol_kind_is_scoped(SymKind kind) {
    return kind == SYM_TYPEDEF || kind == SYM_STRUCT || kind == SYM_ENUM || kind == SYM_ENUM_TAG;
}

void cf_synth_add_enum(CfStr name, int64_t value) {
    /* File-scope duplicate enumerators keep their first value, as before.
     * A block-scope declaration shadows instead. */
    if (s_current_scope == 0 &&
        find_symbol_in_bucket(SYM_ENUM, name, cf_str_hash(name) & (SYM_HASH_BUCKETS - 1)) >= 0)
        return;
    sym_index_add(SYM_ENUM, s_enum_count, name);
    s_enum_values[s_enum_count++] = value;
}

uint32_t cf_synth_enum_mark(void) {
    return s_enum_count;
}

bool cf_synth_enum_defined_since(uint32_t mark, CfStr name) {
    const SymIndex *ix = &s_symbols[SYM_ENUM];
    for (uint32_t id = mark; id < s_enum_count; id++)
        if (cf_str_eq(ix->entries[id].name, name)) return true;
    return false;
}

static int find_symbol_in_bucket(SymKind kind, CfStr name, uint32_t bucket) {
    const SymIndex *ix = &s_symbols[kind];
    bool scoped = symbol_kind_is_scoped(kind);
    int found = -1;
    for (uint32_t e = ix->head[bucket]; e; e = ix->entries[e - 1].next) {
        if (!cf_str_eq(ix->entries[e - 1].name, name)) continue;
        if (scoped) {
            /* Newest visible declaration wins (block shadowing). */
            if (symbol_scope_visible(ix->entries[e - 1].scope)) return (int)(e - 1);
        } else {
            /* Preserve the historical first-declaration behaviour. */
            found = (int)(e - 1);
        }
    }
    if (kind == SYM_GLOBAL && found >= 0) return (int)cf_global_definition((uint32_t)found);
    return found;
}

int cf_synth_find_symbol(SymKind kind, CfStr name) {
    return find_symbol_in_bucket(kind, name, cf_str_hash(name) & (SYM_HASH_BUCKETS - 1));
}

bool cf_synth_symbol_in_current_scope(SymKind kind, CfStr name) {
    int id = cf_synth_find_symbol(kind, name);
    return id >= 0 && s_symbols[kind].entries[id].scope == s_current_scope;
}

static CfStr symbol_name(SymKind kind, uint32_t id) {
    return s_symbols[kind].entries[id].name;
}

typedef struct {
    const StructField *field;
    uint32_t offset;
    uint16_t index;
} RecordMember;

static RecordMember find_field(const StructDef *sd, CfStr name) {
    CF_CHECK_STACK();
    for (uint16_t i = 0; i < sd->num_fields; i++) {
        const StructField *field = &sd->fields[i];
        if (cf_str_eq(field->name, name)) return (RecordMember){field, field->offset, i};
        if (is_anonymous_member(field)) {
            RecordMember child = find_field(type_record(field->type), name);
            if (child.field) return (RecordMember){child.field, field->offset + child.offset, i};
        }
    }
    return (RecordMember){0};
}

static RecordMember require_field(const StructDef *sd, CfStr name) {
    RecordMember member = find_field(sd, name);
    if (!member.field)
        cf_die((int)cur_line(), "struct/union '%s' has no field '%.*s'", sd->name, CF_STR_FMT(name));
    return member;
}

/* Block exit and speculative parsing can rewind s_local_count. Synchronize
 * the index before a lookup or before reusing a rewound binding slot. */
static void sync_local_index(uint32_t count) {
    while (s_indexed_locals > count) {
        uint32_t index = --s_indexed_locals;
        s_local_heads[s_local_buckets[index]] = s_local_chain[index];
    }
    while (s_indexed_locals < count) {
        uint32_t index = s_indexed_locals++;
        uint32_t bucket = cf_str_hash(s_local_names[index]) & (LOCAL_BUCKETS - 1);
        s_local_buckets[index] = (uint16_t)bucket;
        s_local_chain[index] = s_local_heads[bucket];
        s_local_heads[bucket] = (uint16_t)(index + 1);
    }
}

static LocalVar *push_local(CfStr name) {
    unsigned limit = g_cf.allow_buffer_growth ? MAX_LOCAL_BINDINGS : MAX_LOCALS;
    if (s_local_count >= limit) cf_die((int)cur_line(), "too many local variables");
    if (s_indexed_locals > s_local_count) sync_local_index(s_local_count);
    uint32_t id = s_local_count++;
    s_local_names[id] = name;
    s_local_scope[id] = s_scope_current;
    return &s_locals[id];
}

/* A declaration is a redefinition only when the visible binding of that name
 * lives in the current block.  Bindings from an enclosing block may be
 * shadowed (C99 6.2.1). */
static bool local_redefined_in_scope(CfStr name) {
    int li = cf_synth_find_local(name);
    return li >= 0 && s_local_scope[li] == s_scope_current;
}

int cf_synth_find_local(CfStr name) {
    if (s_local_count >= 16) {
        if (s_indexed_locals != s_local_count) sync_local_index(s_local_count);
        uint32_t bucket = cf_str_hash(name) & (LOCAL_BUCKETS - 1);
        for (uint16_t entry = s_local_heads[bucket]; entry; entry = s_local_chain[entry - 1])
            if (cf_str_eq(s_local_names[entry - 1], name)) return entry - 1;
    } else {
        for (uint32_t i = s_local_count; i; i--)
            if (cf_str_eq(s_local_names[i - 1], name)) return (int)i - 1;
    }
    return -1;
}

static uint32_t escaped_name_bucket(CfStr name) {
    uint32_t bucket = cf_str_hash(name) & (ESCAPED_BUCKETS - 1);
    while (s_escaped_index[bucket] &&
           !cf_str_eq(s_escaped_names[s_escaped_index[bucket] - 1], name))
        bucket = (bucket + 1) & (ESCAPED_BUCKETS - 1);
    return bucket;
}

static bool is_escaped_name(CfStr name) {
    /* Conservatively keep locals on the stack if the prescan fills its table. */
    return s_escaped_count == MAX_LOCAL_BINDINGS ||
           (s_escaped_count && s_escaped_index[escaped_name_bucket(name)] != 0);
}

static void record_escaped_name(CfStr name) {
    if (s_escaped_count == MAX_LOCAL_BINDINGS) return;
    uint32_t bucket = escaped_name_bucket(name);
    if (s_escaped_index[bucket]) return;
    s_escaped_names[s_escaped_count] = name;
    s_escaped_buckets[s_escaped_count] = (uint16_t)bucket;
    s_escaped_index[bucket] = (uint16_t)(++s_escaped_count);
}

static void reset_escaped_names(void) {
    for (uint32_t i = 0; i < s_escaped_count; i++)
        s_escaped_index[s_escaped_buckets[i]] = 0;
    s_escaped_count = 0;
}

/* ============================================================================
 * Netlist Node Emission Helpers
 * ============================================================================ */
static uint16_t emit_node(uint8_t op, uint8_t flags, uint8_t aux,
                          uint16_t in0, uint16_t in1, uint16_t in2, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES) {
        cf_die((int)cur_line(), "netlist node overflow (max %d) in %s", MAX_NODES, s_cur_core ? s_cur_core->name : "unknown");
    }
    return cf_ir_append(op, flags, aux, in0, in1, in2, imm);
}

static void c_type_hls_info(CType t, uint8_t *bits, bool *is_unsigned) {
    *is_unsigned = false;
    if (t.ptr_depth > 0 || t.is_array) { *bits = 64; *is_unsigned = true; return; }
    switch (t.base) {
    case TY_BOOL: *bits = 1;  *is_unsigned = true;  break;
    case TY_I8:   *bits = 8;  *is_unsigned = false; break;
    case TY_U8:   *bits = 8;  *is_unsigned = true;  break;
    case TY_I16:  *bits = 16; *is_unsigned = false; break;
    case TY_U16:  *bits = 16; *is_unsigned = true;  break;
    case TY_I32:  *bits = 32; *is_unsigned = false; break;
    case TY_U32:  *bits = 32; *is_unsigned = true;  break;
    case TY_I64:  *bits = 64; *is_unsigned = false; break;
    case TY_U64:  *bits = 64; *is_unsigned = true;  break;
    case TY_F32:  *bits = 32; *is_unsigned = false; break;
    case TY_F64:  *bits = 64; *is_unsigned = false; break;
    default:      *bits = 64; *is_unsigned = false; break;
    }
}

static inline void set_node_hls_type(uint16_t w, CType t) {
    uint8_t bits = 64;
    bool uns = false;
    c_type_hls_info(t, &bits, &uns);
    cf_ir_set_node_bits(w, bits, uns);
}

static uint16_t emit_const_int(int64_t val) {
    uint8_t fl = FLAG_PURE | (val >= 0 ? FLAG_NONNEG : 0);
    return emit_node(OP_CONST, fl, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const(val));
}

static uint16_t emit_const_f64(int64_t bits) {
    return emit_node(OP_CONST, FLAG_PURE | FLAG_FLOAT, 0,
                     WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const(bits));
}

static uint16_t emit_const_f32(float f) {
    uint32_t bits = 0;
    memcpy(&bits, &f, 4);
    return emit_node(OP_CONST, FLAG_PURE | FLAG_FLOAT | FLAG_F32, 0,
                     WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const((int64_t)(uint64_t)bits));
}

static uint32_t alloc_label(void) {
    return cf_new_label((int)cur_line());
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
                uint8_t fl = s_cur_core->slots[slot].is_fp
                           ? (FLAG_FLOAT | (s_cur_core->slots[slot].is_f32 ? FLAG_F32 : 0))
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
    if (s_cur_core->slots[slot].is_fp) {
        fl |= FLAG_FLOAT;
        if (s_cur_core->slots[slot].is_f32) fl |= FLAG_F32;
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
static uint16_t convert_quad(uint16_t wire, CType from, CType to);
static uint16_t convert_wide(uint16_t wire, CType from, CType to);

static uint16_t coerce_wire(uint16_t w, CType from, CType to) {
    if (ty_is_wide_int(from) || ty_is_wide_int(to)) return convert_wide(w, from, to);
    if (ty_is_quad(from) || ty_is_quad(to)) return convert_quad(w, from, to);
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

/* --- Runtime signed-overflow checks (--overflow-checks) -------------------
 * Emits `if (overflowed) trap;` right after an arithmetic result.  a/b are the
 * operands already coerced to ct and w is the raw 64-bit result of nop.
 * Only signed 32/64-bit arithmetic is checked: unsigned wraps by definition,
 * narrower types are promoted to int first, and pointers are not arithmetic
 * values.  The trap is OP_BREAKPOINT (int3/brk/ebreak/unreachable), the same
 * op the checked frontend uses, so it needs no runtime and works bare-metal.
 * On hosted targets the trap first writes a diagnostic to fd 2, so a failed
 * run says which function and line overflowed instead of dying silently.
 * Embedded images trap bare, importing nothing and writing nothing: they run
 * inside processes that are not theirs.
 */
#ifndef CF_EMBED
static int overflow_write_extern(void) {
    /* write(2) is POSIX; Windows' UCRT spells it _write. */
    CfStr name = (g_cf.target_os == CF_OS_WINDOWS) ? CF_STR_LIT("_write") : CF_STR_LIT("write");
    int id = cf_synth_find_symbol(SYM_EXTERN, name);
    if (id >= 0) return id;
    if (g_cf.extern_count >= MAX_EXTERNS) cf_die(0, "too many externs for overflow checks");
    id = (int)g_cf.extern_count++;
    ExternFn *fn = &g_cf.externs[id];
    memset(fn, 0, sizeof(*fn));
    sym_index_add(SYM_EXTERN, id, cf_str_terminate(fn->name, name));
    fn->ret_type   = make_type(TY_I64);            /* ssize_t */
    fn->num_params = 3;
    fn->param_offset = cf_reserve_param_types(3);
    CType *params = g_cf.param_types + fn->param_offset;
    params[0] = make_type(TY_I32);                 /* int fd */
    params[1] = cf_ptr_to(make_type(TY_VOID));     /* const void *buf */
    params[2] = make_type(TY_I64);                 /* size_t count */
    return id;
}
#endif

static void emit_trap(const char *what) {
#ifdef CF_EMBED
    (void)what;
#else
    if (g_cf.target_arch != ARCH_WASM && !(g_cf.cli_flags & (CLI_BARE_METAL | CLI_VERILOG))) {
        char msg[160];
        int n = snprintf(msg, sizeof msg,
                         "cfabric: %s in %s at line %u\n",
                         what, s_cur_core->name, (unsigned)cur_line());
        if (n > 0 && (size_t)n < sizeof msg) {
            uint32_t off = cf_store_literal(msg, (size_t)n);
            int eid = overflow_write_extern();
            uint16_t fd  = emit_const_int(2);
            uint16_t buf = emit_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
            uint16_t len = emit_const_int(n);
            uint16_t args[3] = { fd, buf, len };
            for (uint8_t i = 0; i < 3; i++) {
                uint16_t an = emit_node(OP_ARG, 0, i, args[i], WIRE_NONE, WIRE_NONE, 0);
                g_cf.nodes[an].next = UINT16_MAX;
            }
            emit_node(OP_EXTERN_CALL, 0, 3, WIRE_NONE, WIRE_NONE, WIRE_NONE, eid);
        }
    }
#endif
    emit_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
}

/* Branch over a trap when ovf is zero.  The condition is consumed here, so the
 * caller may keep using values defined before the split after the join label. */
static void emit_trap_guard(uint16_t ovf, const char *what) {
    uint32_t lbl_ok = alloc_label();
    flush_dirty_flops();
    emit_node(OP_BRZ, 0, 0, ovf, WIRE_NONE, WIRE_NONE, (int32_t)lbl_ok);
    flush_and_invalidate_flops();
    emit_trap(what);
    emit_label(lbl_ok);
}

static unsigned integer_width(CType type) {
    if (type.ptr_depth || type.is_array || type.base < TY_BOOL || type.base > TY_U64) return 0;
    return type.base == TY_BOOL ? 1 : cf_type_size(type) * 8;
}

static int64_t signed_maximum(unsigned width) {
    return INT64_MAX >> (64 - width);
}

static void check_signed_range(uint16_t value, unsigned width, bool unsigned_source) {
    int64_t max = signed_maximum(width);
    uint16_t bad = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, unsigned_source ? CC_HI : CC_GT,
                             value, emit_const_int(max), WIRE_NONE, 0);
    if (!unsigned_source) {
        uint16_t low = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                                 value, emit_const_int(-max - 1), WIRE_NONE, 0);
        bad = emit_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, bad, low, WIRE_NONE, 0);
    }
    emit_trap_guard(bad, "integer conversion out of range");
}

/* A source conversion checks the value. Internal wire coercions also
 * normalize low bits after loads and must remain usable for that purpose. */
static uint16_t convert_value(uint16_t value, CType from, CType to) {
    if (s_check_overflow) {
        unsigned source = integer_width(from), dest = integer_width(to);
        bool unsigned_source = ty_is_unsigned(from);
        if (source && dest > 1 && !ty_is_unsigned(to) &&
            (source > dest || (source == dest && unsigned_source))) {
            uint16_t full = coerce_wire(value, from, make_type(unsigned_source ? TY_U64 : TY_I64));
            check_signed_range(full, dest, unsigned_source);
        }
    }
    return coerce_wire(value, from, to);
}

static void emit_overflow_check(uint8_t nop, uint16_t a, uint16_t b, uint16_t w, CType ct) {
    if (!s_check_overflow) return;
    if (ct.ptr_depth > 0 || ct.is_array || ty_is_float(ct) || ty_is_unsigned(ct)) return;
    if (ct.base != TY_I32 && ct.base != TY_I64) return;
    if (nop != OP_ADD && nop != OP_SUB && nop != OP_MUL && nop != OP_NEG) return;

    uint16_t ovf;
    if (ct.base == TY_I32) {
        /* Both operands are sign-extended int32 values, so the 64-bit result
         * is exact; it overflows iff it does not fit back into int32. */
        uint16_t r32 = emit_node(OP_SXTW, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
        ovf = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, r32, w, WIRE_NONE, 0);
    } else if (nop == OP_NEG) { /* INT64_MIN is the only value without a positive twin. */
        uint16_t minv = emit_const_int((int64_t)((uint64_t)1 << 63));
        ovf = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, a, minv, WIRE_NONE, 0);
    } else {
        ovf = cf_ir_i64_overflow(nop, a, b, w);
    }
    emit_trap_guard(ovf, "signed integer overflow");
}

/* INT_MIN / -1 (and INT_MIN % -1) is the one signed division overflow.  It has
 * to be checked BEFORE the division: x86-64 `idiv` raises SIGFPE on it. */
static void emit_div_overflow_check(uint16_t a, uint16_t b, CType ct) {
    if (!s_check_overflow) return;
    if (ct.ptr_depth > 0 || ct.is_array || ty_is_float(ct) || ty_is_unsigned(ct)) return;
    if (ct.base != TY_I32 && ct.base != TY_I64) return;

    int64_t minimum = ct.base == TY_I32 ? INT32_MIN : INT64_MIN;
    emit_trap_guard(cf_ir_div_overflow(a, b, minimum), "signed integer overflow");
}

/* Division or remainder by zero is undefined for both signedness classes, and
 * ARM64's sdiv/udiv silently return 0 instead of faulting like x86-64. */
static void emit_div_zero_check(uint16_t b) {
    if (!s_check_overflow) return;
    uint16_t is_zero = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, b,
                                 emit_const_int(0), WIRE_NONE, 0);
    emit_trap_guard(is_zero, "division by zero");
}

/* Shifting by a negative count or by the operand width (or more) is undefined.
 * A single unsigned compare catches both: a negative count is a huge unsigned
 * value.  The width follows the promoted left operand, not the value. */
static unsigned shift_width(CType type) {
    return type.base == TY_I32 || type.base == TY_U32 ? 32 : 64;
}

static void emit_shift_check(uint16_t lhs, uint16_t count, CType ct, bool left) {
    if (!s_check_overflow) return;
    if (ct.ptr_depth > 0 || ct.is_array || ty_is_float(ct)) return;
    unsigned width = shift_width(ct);
    uint16_t bad = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, count, emit_const_int(width), WIRE_NONE, 0);
    emit_trap_guard(bad, "shift count out of range");
    if (left && !ty_is_unsigned(ct)) {
        uint16_t limit = emit_node(OP_LSR, FLAG_PURE, 0, emit_const_int(signed_maximum(width)),
                                   count, WIRE_NONE, 0);
        /* The unsigned comparison also rejects a negative left operand. */
        bad = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HI, lhs, limit, WIRE_NONE, 0);
        emit_trap_guard(bad, "signed left shift out of range");
    }
}

static CType usual_arith_type(CType a, CType b) {
    if (ty_is_quad(a) || ty_is_quad(b)) return make_type(TY_F128);
    if (a.unsupported_long_double || b.unsupported_long_double) return long_double_type();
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

static uint32_t parse_sizeof(void);
static int binop_prec(uint16_t kind);
static bool ptrauth_enabled(void);
static uint64_t ptrauth_string_discriminator(uint32_t line);

static long double token_float_value(const Token *token) {
    if (token->len == TOKEN_FLOAT128) {
        long double value;
        memcpy(&value, g_cf.str_pool + token->val, sizeof(value));
        return value;
    }
    double value;
    memcpy(&value, &token->val, sizeof(value));
    return value;
}

static uint32_t parse_subobject_offset(CType *type, bool first_member) {
    uint64_t offset = 0;
    for (;;) {
        if (first_member || peek_kind() == TOK_DOT) {
            if (!first_member) cf_token_pos++;
            if (!ty_is_struct(*type) || !type_record(*type)->defined)
                cf_die((int)cur_line(), "member designator requires a complete struct or union");
            if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected member name");
            RecordMember member = require_field(type_record(*type), tok_name(cur_tok()));
            cf_token_pos++;
            if (member.field->bit_size) cf_die((int)cur_line(), "bit-field has no addressable offset");
            offset += member.offset;
            *type = member.field->type;
            first_member = false;
        } else if (peek_kind() == TOK_LBRACK) {
            if (!type->is_array || type->ptr_to_arr)
                cf_die((int)cur_line(), "constant subscript requires an array object");
            cf_token_pos++;
            int64_t index = cf_parse_const_expr();
            expect_tok(TOK_RBRACK, "']' after constant subscript");
            if (index < 0 || index > UINT32_MAX) cf_die((int)cur_line(), "constant subscript out of range");
            *type = cf_deref_type(*type);
            offset += (uint64_t)index * cf_type_size(*type);
        } else {
            return (uint32_t)offset;
        }
        if (offset > UINT32_MAX) cf_die((int)cur_line(), "subobject offset out of range");
    }
}

static uint32_t parse_offsetof_args(void) {
    CType type = cf_parse_type_name();
    expect_tok(TOK_COMMA, "',' before offsetof member designator");
    uint32_t offset = parse_subobject_offset(&type, true);
    expect_tok(TOK_RPAREN, "')' after offsetof");
    return offset;
}

static uint32_t parse_alignof(void) {
    cf_token_pos++;
    expect_tok(TOK_LPAREN, "'(' after alignof");
    uint32_t align = cf_required_alignment(cf_parse_type_name());
    expect_tok(TOK_RPAREN, "')' after alignof type name");
    return align;
}

typedef struct {
    uint64_t bits;
    CType type;
    long double fp;   /* the value, when `type` is floating point */
} ConstInt;

static CType int_literal_type(const Token *t) {
    bool u = (t->len & 1) != 0;
    bool l = (t->len & 2) != 0;
    bool wide = l || (u ? (uint64_t)t->val > UINT32_MAX : t->val > INT32_MAX || t->val < INT32_MIN);
    return make_type(wide ? (u ? TY_U64 : TY_I64) : (u ? TY_U32 : TY_I32));
}

static ConstInt int_constant(uint64_t bits, CType type) {
    if (!ty_is_ptr_or_arr(type)) {
        switch (type.base) {
        case TY_BOOL: bits = bits != 0; break;
        case TY_I8:   bits = (int8_t)bits; break;
        case TY_U8:   bits = (uint8_t)bits; break;
        case TY_I16:  bits = (int16_t)bits; break;
        case TY_U16:  bits = (uint16_t)bits; break;
        case TY_I32:  bits = (int32_t)bits; break;
        case TY_U32:  bits = (uint32_t)bits; break;
        default: break;
        }
    }
    return (ConstInt){bits, type, 0};
}

static ConstInt parse_const_cond(bool evaluate);

static void check_const_signed_range(ConstInt value, unsigned width, int line) {
    int64_t max = signed_maximum(width);
    bool outside = ty_is_unsigned(value.type) ? value.bits > (uint64_t)max :
                   (int64_t)value.bits < -max - 1 || (int64_t)value.bits > max;
    if (outside) cf_die(line, "integer conversion out of range");
}

static uint64_t convert_const_int(ConstInt value, CType to, bool evaluate, int line) {
    if (evaluate && s_check_overflow) {
        unsigned dest = integer_width(to);
        if (dest > 1 && !ty_is_unsigned(to) && integer_width(value.type))
            check_const_signed_range(value, dest, line);
    }
    return value.bits;
}

static bool const_is_fp(CType type) {
    return ty_is_float(type) || ty_is_quad(type);
}

/* Rounds to the precision of `type`, from a value that is either exact or
 * already of that precision. */
static ConstInt fp_constant(long double value, CType type) {
    if (ty_is_f32(type)) value = (float)value;
    else if (!ty_is_quad(type)) value = (double)value;
    return (ConstInt){0, type, value};
}

static bool const_truth(ConstInt value) {
    return const_is_fp(value.type) ? value.fp != 0 : value.bits != 0;
}

/* Converts straight to the destination's precision: through a wider type,
 * an integer would be rounded twice. */
static long double int_to_fp(ConstInt value, CType to) {
    bool u = ty_is_unsigned(value.type);
    int64_t s = (int64_t)value.bits;
    if (ty_is_f32(to)) return u ? (float)value.bits : (float)s;
    if (!ty_is_quad(to)) return u ? (double)value.bits : (double)s;
    return u ? (long double)value.bits : (long double)s;
}

static uint64_t fp_to_int(long double value, CType to, bool evaluate, int line) {
    if (to.base == TY_BOOL) return value != 0;
    unsigned width = integer_width(to);
    if (!width) cf_die(line, "invalid floating-point conversion in constant expression");
    bool u = ty_is_unsigned(to);
    long double limit = (long double)(UINT64_C(1) << (width - 1)) * (u ? 2 : 1);
    /* -limit - 1 rounds to -limit where long double is double. */
    bool above = u ? value > -1 : value >= -limit || value > -limit - 1;
    if (!(above && value < limit)) {
        if (evaluate) cf_die(line, "floating-point conversion out of range");
        return 0;
    }
    if (u && value >= 0x1p63L) return (uint64_t)value;
    return (uint64_t)(int64_t)value;
}

static ConstInt convert_const(ConstInt value, CType to, bool evaluate, int line) {
    if (const_is_fp(to)) {
        if (const_is_fp(value.type)) return fp_constant(value.fp, to);
        return fp_constant(int_to_fp(value, to), to);
    }
    if (const_is_fp(value.type)) return int_constant(fp_to_int(value.fp, to, evaluate, line), to);
    return int_constant(convert_const_int(value, to, evaluate, line), to);
}

/* In the precision of `type`, which both operands already have. */
static long double fp_arithmetic(uint16_t op, long double l, long double r, CType type) {
    if (ty_is_f32(type)) {
        float a = (float)l, b = (float)r;
        return op == TOK_PLUS ? a + b : op == TOK_MINUS ? a - b : op == TOK_STAR ? a * b : a / b;
    }
    if (!ty_is_quad(type)) {
        double a = (double)l, b = (double)r;
        return op == TOK_PLUS ? a + b : op == TOK_MINUS ? a - b : op == TOK_STAR ? a * b : a / b;
    }
    return op == TOK_PLUS ? l + r : op == TOK_MINUS ? l - r : op == TOK_STAR ? l * r : l / r;
}

static ConstInt const_fp_binary(uint16_t op, ConstInt lhs, ConstInt rhs, int line) {
    CType int_type = make_type(TY_I32);
    if (op == TOK_LAND) return int_constant(const_truth(lhs) && const_truth(rhs), int_type);
    if (op == TOK_LOR) return int_constant(const_truth(lhs) || const_truth(rhs), int_type);
    CType type = usual_arith_type(lhs.type, rhs.type);
    long double l = convert_const(lhs, type, false, line).fp;
    long double r = convert_const(rhs, type, false, line).fp;
    switch (op) {
    case TOK_PLUS: case TOK_MINUS: case TOK_STAR: case TOK_SLASH:
        return fp_constant(fp_arithmetic(op, l, r, type), type);
    case TOK_LT: return int_constant(l < r, int_type);
    case TOK_LE: return int_constant(l <= r, int_type);
    case TOK_GT: return int_constant(l > r, int_type);
    case TOK_GE: return int_constant(l >= r, int_type);
    case TOK_EQ: return int_constant(l == r, int_type);
    case TOK_NE: return int_constant(l != r, int_type);
    default:
        cf_die(line, "invalid floating-point operand in constant expression");
        return int_constant(0, int_type);
    }
}

static bool s_const_expr_in_array_bound;

bool cf_const_expr_in_array_bound(bool enable) {
    bool previous = s_const_expr_in_array_bound;
    s_const_expr_in_array_bound = enable;
    return previous;
}

/* int, or the type of an L'', u'' or U'' literal. */
static CType char_literal_type(const Token *t) {
    return make_type(t->len > 1 ? (uint16_t)(t->len - 1) : TY_I32);
}

static ConstInt parse_const_primary(bool evaluate) {
    CF_CHECK_STACK();
    Token *t = cur_tok();
    CType int_type = make_type(TY_I32);
    switch (t->kind) {
    case TOK_INT: cf_token_pos++; return int_constant(t->val, int_literal_type(t));
    case TOK_CHAR: cf_token_pos++; return int_constant(t->val, char_literal_type(t));
    case TOK_KW_TRUE: cf_token_pos++; return int_constant(1, int_type);
    case TOK_KW_FALSE: case TOK_KW_NULL: cf_token_pos++; return int_constant(0, int_type);
    case TOK_KW_ALIGNOF: return int_constant(parse_alignof(), word_int_type(true));
    case TOK_KW_SIZEOF: return int_constant(parse_sizeof(), word_int_type(true));
    case TOK_FLOAT: {
        cf_token_pos++;
        CType type = t->len == TOKEN_FLOAT128 ? make_type(TY_F128) :
                     t->len == 1 ? make_type(TY_F32) :
                     t->len == TOKEN_FLOAT_LONG_DOUBLE ? long_double_type() : make_type(TY_F64);
        return fp_constant(token_float_value(t), type);
    }
    case TOK_IDENT: {
        CfStr name = tok_name(t);
        if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_string_discriminator"))) {
            cf_token_pos++;
            if (!ptrauth_enabled()) cf_die((int)cur_line(), "'%.*s' requires pointer authentication", CF_STR_FMT(name));
            expect_tok(TOK_LPAREN, "'(' after the string discriminator builtin");
            uint64_t discriminator = ptrauth_string_discriminator(cur_line());
            expect_tok(TOK_RPAREN, "')' after the string discriminator");
            return int_constant((int64_t)discriminator, make_type(TY_U64));
        }
        if (cf_str_eq(name, CF_STR_LIT("__builtin_offsetof"))) {
            cf_token_pos++;
            expect_tok(TOK_LPAREN, "'(' after offsetof");
            return int_constant(parse_offsetof_args(), word_int_type(true));
        }
        int e = cf_synth_find_symbol(SYM_ENUM, name);
        if (e >= 0) {
            cf_token_pos++;
            return (ConstInt){(uint64_t)s_enum_values[e], int_type, 0};
        }
        if (s_const_expr_in_array_bound)
            cf_die((int)t->line, "variable-length arrays are not supported "
                                 "(array bound must be a constant expression)");
        cf_die((int)t->line, "non-constant identifier '%.*s' in constant expression", CF_STR_FMT(name));
        break;
    }
    case TOK_LPAREN: {
        cf_token_pos++;
        if (cf_is_type_start(cf_token_pos)) {
            CType type = cf_parse_type_name();
            expect_tok(TOK_RPAREN, "')'");
            ConstInt operand = parse_const_primary(evaluate);
            return convert_const(operand, type, evaluate, (int)t->line);
        }
        ConstInt value = parse_const_cond(evaluate);
        expect_tok(TOK_RPAREN, "')'");
        return value;
    }
    case TOK_MINUS: case TOK_PLUS: case TOK_TILDE: case TOK_BANG: {
        cf_token_pos++;
        ConstInt value = parse_const_primary(evaluate);
        CType type = usual_arith_type(value.type, int_type);
        if (t->kind == TOK_BANG) return int_constant(!const_truth(value), int_type);
        if (const_is_fp(type)) {
            if (t->kind == TOK_TILDE) cf_die((int)t->line, "invalid floating-point operand in constant expression");
            return fp_constant(t->kind == TOK_MINUS ? -value.fp : value.fp, type);
        }
        if (t->kind == TOK_MINUS) {
            if (evaluate && s_check_overflow && !ty_is_unsigned(type)) {
                unsigned width = integer_width(type);
                if (width && (int64_t)value.bits == -signed_maximum(width) - 1)
                    cf_die((int)t->line, "signed integer overflow");
            }
            value.bits = -value.bits;
        }
        if (t->kind == TOK_TILDE) value.bits = ~value.bits;
        return int_constant(value.bits, type);
    }
    default:
        cf_die((int)t->line, "expected constant expression");
    }
    return int_constant(0, int_type);
}

static void check_const_arithmetic(uint16_t op, uint64_t lhs, uint64_t rhs, CType type, int line) {
    unsigned width = integer_width(type);
    if (!width) return;
    bool unsigned_op = ty_is_unsigned(type);
    int64_t max = signed_maximum(width);
    if (op == TOK_LSHIFT || op == TOK_RSHIFT) {
        if (rhs >= width) cf_die(line, "shift count out of range");
        if (op == TOK_LSHIFT && !unsigned_op && lhs > ((uint64_t)max >> rhs))
            cf_die(line, "signed left shift out of range");
        return;
    }
    if (op == TOK_SLASH || op == TOK_PERCENT) {
        if (!rhs) cf_die(line, "division by zero");
        if (!unsigned_op && (int64_t)lhs == -max - 1 && rhs == UINT64_MAX)
            cf_die(line, "signed integer overflow");
        return;
    }
    if (unsigned_op) return;
    int64_t result;
    bool overflow;
    switch (op) {
    case TOK_PLUS:  overflow = __builtin_add_overflow((int64_t)lhs, (int64_t)rhs, &result); break;
    case TOK_MINUS: overflow = __builtin_sub_overflow((int64_t)lhs, (int64_t)rhs, &result); break;
    case TOK_STAR:  overflow = __builtin_mul_overflow((int64_t)lhs, (int64_t)rhs, &result); break;
    default: return;
    }
    if (overflow || result < -max - 1 || result > max) cf_die(line, "signed integer overflow");
}

static ConstInt const_binary(uint16_t op, ConstInt lhs, ConstInt rhs, bool evaluate, int line) {
    if (const_is_fp(lhs.type) || const_is_fp(rhs.type)) return const_fp_binary(op, lhs, rhs, line);
    bool shift = op == TOK_LSHIFT || op == TOK_RSHIFT;
    CType int_type = make_type(TY_I32);
    CType type = usual_arith_type(lhs.type, shift ? int_type : rhs.type);
    bool unsigned_op = ty_is_unsigned(type);
    uint64_t l = int_constant(lhs.bits, type).bits;
    uint64_t r = shift ? rhs.bits : int_constant(rhs.bits, type).bits;
    if (evaluate && s_check_overflow) check_const_arithmetic(op, l, r, type, line);
    uint64_t bits;
    switch (op) {
    case TOK_STAR: bits = l * r; break;
    case TOK_SLASH: case TOK_PERCENT:
        if (!evaluate || !r || (!unsigned_op && l == (UINT64_C(1) << 63) && r == UINT64_MAX)) bits = 0;
        else if (unsigned_op) bits = op == TOK_SLASH ? l / r : l % r;
        else bits = op == TOK_SLASH ? (int64_t)l / (int64_t)r : (int64_t)l % (int64_t)r;
        break;
    case TOK_PLUS: bits = l + r; break;
    case TOK_MINUS: bits = l - r; break;
    case TOK_LSHIFT: bits = r < 64 ? l << r : 0; break;
    case TOK_RSHIFT:
        bits = r >= 64 ? 0 : unsigned_op ? l >> r : (uint64_t)((int64_t)l >> r);
        break;
    case TOK_AMP: bits = l & r; break;
    case TOK_CARET: bits = l ^ r; break;
    case TOK_PIPE: bits = l | r; break;
    case TOK_LT: return int_constant(unsigned_op ? l < r : (int64_t)l < (int64_t)r, int_type);
    case TOK_LE: return int_constant(unsigned_op ? l <= r : (int64_t)l <= (int64_t)r, int_type);
    case TOK_GT: return int_constant(unsigned_op ? l > r : (int64_t)l > (int64_t)r, int_type);
    case TOK_GE: return int_constant(unsigned_op ? l >= r : (int64_t)l >= (int64_t)r, int_type);
    case TOK_EQ: return int_constant(l == r, int_type);
    case TOK_NE: return int_constant(l != r, int_type);
    case TOK_LAND: return int_constant(lhs.bits && rhs.bits, int_type);
    case TOK_LOR: return int_constant(lhs.bits || rhs.bits, int_type);
    default:
        cf_die((int)cur_line(), "invalid constant operator");
        return int_constant(0, int_type);
    }
    return int_constant(bits, type);
}

static ConstInt parse_const_prec(int min_prec, bool evaluate) {
    ConstInt lhs = parse_const_primary(evaluate);
    for (;;) {
        uint16_t op = peek_kind();
        int prec = binop_prec(op);
        if (prec < min_prec) return lhs;
        int line = (int)cur_line();
        cf_token_pos++;
        bool eval_rhs = evaluate && (op != TOK_LAND || const_truth(lhs)) && (op != TOK_LOR || !const_truth(lhs));
        lhs = const_binary(op, lhs, parse_const_prec(prec + 1, eval_rhs), evaluate, line);
    }
}

static ConstInt parse_const_cond(bool evaluate) {
    CF_CHECK_STACK();
    ConstInt condition = parse_const_prec(1, evaluate);
    if (peek_kind() != TOK_QUEST) return condition;
    cf_token_pos++;
    bool take_yes = const_truth(condition);
    int line = (int)cur_line();
    ConstInt yes = parse_const_cond(evaluate && take_yes);
    expect_tok(TOK_COLON, "':' in constant conditional expression");
    ConstInt no = parse_const_cond(evaluate && !take_yes);
    CType type = usual_arith_type(yes.type, no.type);
    if (const_is_fp(type)) return convert_const(take_yes ? yes : no, type, evaluate, line);
    return int_constant(take_yes ? yes.bits : no.bits, type);
}

int64_t cf_parse_const_expr(void) {
    int line = (int)cur_line();
    ConstInt value = parse_const_cond(true);
    if (const_is_fp(value.type)) value = convert_const(value, make_type(TY_I64), true, line);
    return (int64_t)value.bits;
}

/* ============================================================================
 * Type Specifier & Declarator Parsing
 * ============================================================================ */
/* ============================================================================
 * Expression & LValue Synthesis
 * ============================================================================ */
static ExprVal synth_expr(void);
static ExprVal synth_assign(void);
static ExprVal synth_cond(void);
static ExprVal synth_unary(void);
static void    synth_stmt(void);
static void    synth_stmt_value(ExprVal *value);
static void    synth_block(ExprVal *value);
/* The function body shares its scope with the parameters; nested blocks do
 * not. */
static void    synth_block_in_scope(ExprVal *value, bool same_scope);
static bool    fn_signature_matches(CType old_ret, uint8_t old_np, uint32_t old_off,
                                    bool old_va, CType new_ret, uint8_t new_np,
                                    uint32_t new_off, bool new_va);
static uint32_t reserve_local_storage(CType type, uint8_t requested);
static uint32_t parse_label_address(void);
static uint16_t lval_address(LVal lv);
static void emit_object_copy(uint16_t dst, uint16_t src, uint32_t bytes, uint8_t dst_aux, uint8_t src_aux);
static void emit_struct_copy(uint16_t dst_addr, uint16_t src_addr, uint32_t bytes);

static uint8_t volatile_mem_aux(CType type) {
    return cf_volatile_qualified(type) ? MEM_AUX_VOLATILE : 0;
}

static bool is_va_list(CType type) {
    if (uses_sysv_va_record())
        return type.base == TY_ARM_VA_LIST && !type.ptr_to_arr &&
               (type.is_array ? type.ptr_depth == 0 && !type.inner_shape : type.ptr_depth == 1);
    CType builtin = builtin_va_list_type();
    return type.base == builtin.base && type.ptr_depth == builtin.ptr_depth &&
           !type.is_array;
}

static uint64_t bit_mask(unsigned bits) {
    return UINT64_MAX >> (64 - bits);
}

static uint16_t mask_wire(uint16_t wire, uint64_t mask) {
    if (mask == UINT64_MAX) return wire;
    return emit_node(OP_AND, FLAG_PURE, 0, wire, emit_const_int((int64_t)mask), WIRE_NONE, 0);
}

static uint16_t narrow_bitfield(LVal lv, uint16_t wire) {
    unsigned width = (unsigned)lv.slot >> 3;
    if (ty_is_unsigned(lv.type)) return mask_wire(wire, bit_mask(width));
    if (width == 64) return wire;
    wire = emit_node(OP_SHL_IMM, FLAG_PURE, 64 - width, wire, WIRE_NONE, WIRE_NONE, 0);
    return emit_node(OP_ASR_IMM, FLAG_PURE, 64 - width, wire, WIRE_NONE, WIRE_NONE, 0);
}

/* Access only the bytes the field occupies, even at the end of a packed type. */
static uint16_t access_bitfield(LVal lv, uint16_t value) {
    unsigned width = (unsigned)lv.slot >> 3;
    unsigned shift = (unsigned)lv.slot & 7;
    uint16_t result = WIRE_NONE;
    uint8_t vaux = volatile_mem_aux(lv.type);
    for (unsigned done = 0; done < width; shift = 0) {
        unsigned bytes = (width - done + shift + 7) / 8;
        unsigned size = bytes >= 8 ? 8 : bytes >= 4 ? 4 : bytes >= 2 ? 2 : 1;
        unsigned count = size * 8 - shift;
        if (count > width - done) count = width - done;
        uint8_t mk = size == 8 ? MEM_I64 : size == 4 ? MEM_U32 : size == 2 ? MEM_U16 : MEM_U8;
        uint64_t mask = bit_mask(count);
        bool store = value != WIRE_NONE;
        uint16_t old = WIRE_NONE;
        if (!store || count != size * 8)
            old = emit_node(OP_MEM_LD, vaux ? 0 : FLAG_PURE, MEM_AUX(mk, lv.scale) | vaux,
                            lv.addr_wire, lv.idx_wire, WIRE_NONE, lv.offset);
        if (store) {
            uint16_t piece = value;
            if (done) piece = emit_node(OP_LSR_IMM, FLAG_PURE, done, piece, WIRE_NONE, WIRE_NONE, 0);
            if (old != WIRE_NONE) {
                piece = mask_wire(piece, mask);
                if (shift) piece = emit_node(OP_SHL_IMM, FLAG_PURE, shift, piece, WIRE_NONE, WIRE_NONE, 0);
                old = mask_wire(old, ~(mask << shift));
                piece = emit_node(OP_OR, FLAG_PURE, 0, old, piece, WIRE_NONE, 0);
            }
            emit_node(OP_MEM_ST, 0, MEM_AUX(mk, lv.scale) | vaux, lv.addr_wire, lv.idx_wire, piece, lv.offset);
        } else {
            if (shift) old = emit_node(OP_LSR_IMM, FLAG_PURE, shift, old, WIRE_NONE, WIRE_NONE, 0);
            if (count + shift < size * 8) old = mask_wire(old, mask);
            if (done) {
                old = emit_node(OP_SHL_IMM, FLAG_PURE, done, old, WIRE_NONE, WIRE_NONE, 0);
                result = emit_node(OP_OR, FLAG_PURE, 0, result, old, WIRE_NONE, 0);
            } else {
                result = old;
            }
        }
        lv.offset += size;
        done += count;
    }
    return value != WIRE_NONE || ty_is_unsigned(lv.type) ? result : narrow_bitfield(lv, result);
}

static uint16_t emit_atomic(uint8_t op, CType type, uint16_t addr, uint16_t value, int order) {
    uint8_t mk = type_to_mem_kind(type);
    uint16_t wire = emit_node(op, 0, mk, addr, value, WIRE_NONE, order);
    /* The atomic result is one machine word: U64 on LP64, U32 on ILP32.
     * Coercing from TY_U64 on IA-32 treats the 32-bit result as the low half
     * of an 8-byte pair and materialises the bogus high half from the stack. */
    if (op != OP_ATOMIC_ST && !ty_is_unsigned(type))
        wire = coerce_wire(wire, word_int_type(true), type);
    return wire;
}

static uint16_t atomic_addend(CType type, ExprVal delta, bool subtract) {
    uint16_t step = coerce_wire(delta.wire, delta.type, type.ptr_depth
                                    ? make_type(cf_target_ilp32() ? TY_U32 : TY_I64)
                                    : type);
    if (type.ptr_depth) {
        uint32_t stride = cf_type_size(cf_deref_type(type));
        if (stride != 1)
            step = emit_node(OP_MUL, FLAG_PURE, 0, step, emit_const_int(stride), WIRE_NONE, 0);
    }
    return subtract ? emit_node(OP_NEG, FLAG_PURE, 0, step, WIRE_NONE, WIRE_NONE, 0) : step;
}

static ExprVal atomic_update(LVal lv, ExprVal delta, bool subtract, bool return_new) {
    CType type = lv.type;
    type.atomic_level = 0;
    if (!type.ptr_depth && type.base == TY_BOOL)
        cf_die((int)cur_line(), "atomic arithmetic requires an integer other than _Bool or a pointer");
    uint16_t step = atomic_addend(type, delta, subtract);
    uint16_t value = emit_atomic(OP_ATOMIC_ADD, type, lval_address(lv), step, ATOMIC_SEQ_CST);
    if (return_new) {
        value = emit_node(OP_ADD, FLAG_PURE, 0, value, step, WIRE_NONE, 0);
        value = coerce_wire(value, word_int_type(false), type);
    }
    return (ExprVal){value, type};
}

static uint16_t atomic_new_value(enum AtomicRmw rmw, CType type, uint16_t old, uint16_t value);

/* &=, |= and ^= on an atomic object. */
static ExprVal atomic_bitwise_update(LVal lv, ExprVal operand, uint16_t aop) {
    CType type = lv.type;
    type.atomic_level = 0;
    if (type.ptr_depth || type.base == TY_BOOL)
        cf_die((int)cur_line(), "atomic bitwise assignment requires an integer other than _Bool");
    enum AtomicRmw rmw = aop == TOK_AMPEQ ? ATOMIC_RMW_AND : aop == TOK_PIPEEQ ? ATOMIC_RMW_OR : ATOMIC_RMW_XOR;
    uint16_t value = coerce_wire(operand.wire, operand.type, type);
    uint16_t old = emit_atomic(OP_ATOMIC_RMW, type, lval_address(lv), value,
                               ATOMIC_SEQ_CST | (int)rmw << ATOMIC_ORDER_BITS);
    return (ExprVal){atomic_new_value(rmw, type, old, value), type};
}

static uint16_t emit_mem_load(LVal lv) {
    if (ty_is_quad(lv.type) || ty_is_wide_int(lv.type)) return lval_address(lv);
    if (lv.kind == LV_BITFIELD) return access_bitfield(lv, WIRE_NONE);
    if (atomic_object(lv.type))
        return emit_atomic(OP_ATOMIC_LD, lv.type, lval_address(lv), WIRE_NONE, ATOMIC_SEQ_CST);
    uint8_t mk = type_to_mem_kind(lv.type);
    uint8_t vaux = volatile_mem_aux(lv.type);
    uint8_t fl = type_wire_flags(lv.type) | (vaux ? 0 : FLAG_PURE);
    if (mk == MEM_U8 || mk == MEM_U16 || mk == MEM_U32) fl |= FLAG_NONNEG;
    return emit_node(OP_MEM_LD, fl, MEM_AUX(mk, lv.scale) | vaux,
                     lv.addr_wire, lv.idx_wire, WIRE_NONE, lv.offset);
}

static void emit_mem_store(LVal lv, uint16_t val_wire) {
    if (ty_is_quad(lv.type) || ty_is_wide_int(lv.type)) {
        /* Wide integers are one logical object split into two words, so the
         * copy must not be forwarded half-by-half. */
        uint8_t aux = ty_is_wide_int(lv.type) ? MEM_AUX_VOLATILE : volatile_mem_aux(lv.type);
        emit_object_copy(lval_address(lv), val_wire, ty_is_quad(lv.type) ? 16u : 8u, aux, 0);
        return;
    }
    if (lv.kind == LV_BITFIELD) {
        if (s_check_overflow && lv.type.base != TY_BOOL && !ty_is_unsigned(lv.type))
            check_signed_range(val_wire, (unsigned)lv.slot >> 3, false);
        access_bitfield(lv, val_wire);
        return;
    }
    if (atomic_object(lv.type)) {
        emit_atomic(OP_ATOMIC_ST, lv.type, lval_address(lv), val_wire, ATOMIC_SEQ_CST);
        return;
    }
    uint8_t mk = type_to_mem_kind(lv.type);
    uint8_t fl = type_wire_flags(lv.type);
    emit_node(OP_MEM_ST, fl, MEM_AUX(mk, lv.scale) | volatile_mem_aux(lv.type),
              lv.addr_wire, lv.idx_wire, val_wire, lv.offset);
}

static uint16_t lval_address(LVal lv) {
    if (lv.kind == LV_BITFIELD) cf_die((int)cur_line(), "cannot take the address of a bit-field");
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

static LVal member_lval(const StructField *field, uint16_t base) {
    LVal lv = {LV_MEM, 0, base, WIRE_NONE, (int32_t)field->offset, 0, field->type};
    if (field->bit_size) {
        lv.kind = LV_BITFIELD;
        lv.slot = ((field->bit_size - 1) << 3) | field->bit_shift;
    }
    return lv;
}

static void emit_object_copy(uint16_t dst_addr, uint16_t src_addr, uint32_t bytes,
                             uint8_t dst_aux, uint8_t src_aux) {
    bool ordinary = !(dst_aux | src_aux);
    if (ordinary && dst_addr == src_addr) return;
    /* Small copies stay unrolled so store-to-load forwarding and the load-CSE
     * passes keep seeing plain MEM_LD/MEM_ST; anything bigger becomes one
     * block node, which the backends lower to a tight register loop. */
    if (ordinary && cf_bulk_mem_ok() && bytes > 64) {
        emit_node(OP_MEM_BLOCK, 0, 0, dst_addr, src_addr, WIRE_NONE, (int32_t)bytes);
        return;
    }
    if (ordinary && cf_batches_object_ir() && bytes > 4) {
        emit_node(OP_MEM_BLOCK, 0, 0, dst_addr, src_addr, WIRE_NONE, (int32_t)bytes);
        return;
    }
    uint32_t word = cf_target_ilp32() ? 4u : 8u;
    for (uint32_t off = 0; off < bytes;) {
        uint32_t left = bytes - off;
        uint32_t width = left >= word ? word : left >= 4 ? 4 : 1;
        uint8_t mk = width == 8 ? MEM_I64 : width == 4 ? MEM_U32 : MEM_U8;
        uint16_t v = emit_node(OP_MEM_LD, src_aux ? 0 : FLAG_PURE, MEM_AUX(mk, 0) | src_aux,
                               src_addr, WIRE_NONE, WIRE_NONE, (int32_t)off);
        emit_node(OP_MEM_ST, 0, MEM_AUX(mk, 0) | dst_aux,
                  dst_addr, WIRE_NONE, v, (int32_t)off);
        off += width;
    }
}

static void emit_struct_copy(uint16_t dst_addr, uint16_t src_addr, uint32_t bytes) {
    emit_object_copy(dst_addr, src_addr, bytes, 0, 0);
}

static ExprVal lval_to_rval(LVal lv) {
    ExprVal ev;
    ev.type = lv.type;
    if (lv.kind == LV_FLOP) {
        ev.wire = read_flop((uint16_t)lv.slot);
        return ev;
    }
    if (lv.type.is_array && !lv.type.ptr_to_arr) {
        /* Array objects decay to address (cf_ptr_to keeps the row shape for 2-D
         * arrays: T[M][N] decays to T(*)[N], so a second subscript chains
         * through it); structs pass around by address internally. A pointer to
         * array (ptr_to_arr) is an ordinary 8-byte pointer value, loaded. */
        ev.wire = lval_address(lv);
        ev.type = cf_ptr_to(lv.type);
        return ev;
    }
    if (ty_is_struct(lv.type) || ty_is_quad(lv.type) || ty_is_wide_int(lv.type)) {
        ev.wire = lval_address(lv);
        if (cf_volatile_qualified(lv.type)) {
            uint32_t off = reserve_local_storage(lv.type, 0);
            uint16_t copy = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
            emit_object_copy(copy, ev.wire, cf_type_size(lv.type), 0, MEM_AUX_VOLATILE);
            ev.wire = copy;
            cf_unqualify_volatile(&ev.type);
        }
        return ev;
    }
    ev.wire = emit_mem_load(lv);
    if (atomic_object(ev.type)) ev.type.atomic_level = 0;
    cf_unqualify_volatile(&ev.type);
    if (lv.kind == LV_BITFIELD && (lv.slot >> 3) < 32 && cf_type_size(lv.type) <= 4)
        ev.type = make_type(TY_I32);
    return ev;
}

static CF_NOINLINE ExprVal synth_call_by_name(CfStr name, uint32_t line, uint32_t bucket);
static CF_NOINLINE ExprVal finish_call_by_name(CfStr name, uint32_t line, uint32_t bucket, const ExprVal *args,
                                               uint8_t nargs);

/* Parse postfix / primary returning either LVal (if out_lv != NULL and lvalue) or ExprVal */
static CType fn_ptr_type_for_core(int cid) {
    const IPCore *c = &g_cf.cores[cid];
    FnSig sig = {.ret_type = c->ret_type, .param_offset = c->param_offset,
                 .num_params = c->num_params, .is_variadic = c->is_variadic};
    return (CType){.base = TY_VOID, .ptr_depth = 1, .fn_sig = cf_register_fn_sig(sig)};
}

static CType fn_ptr_type_for_extern(int eid) {
    const ExternFn *ef = &g_cf.externs[eid];
    FnSig sig = {.ret_type = ef->ret_type, .param_offset = ef->param_offset,
                 .num_params = ef->num_params, .is_variadic = ef->is_variadic};
    return (CType){.base = TY_VOID, .ptr_depth = 1, .fn_sig = cf_register_fn_sig(sig)};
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
/* Integers narrower than 64 bits arrive from other code with their upper
 * bits unspecified: AAPCS64 and SysV x86-64 leave them so for arguments and
 * results alike. */
static uint16_t normalize_incoming(uint16_t w, CType t) {
    if (t.base == TY_VOID && t.ptr_depth == 0) return w;
    if (ty_is_float(t) || ty_is_struct(t)) return w;
    if (t.ptr_depth > 0 || t.is_array) return w;
    uint32_t size = cf_type_size(t);
    if (size >= 8) return w;
    bool uns = ty_is_unsigned(t);
    uint16_t op = size == 1 ? (uns ? OP_UXTB : OP_SXTB) : size == 2 ? (uns ? OP_UXTH : OP_SXTH)
                                                                    : (uns ? OP_UXTW : OP_SXTW);
    return emit_node(op, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
}

static CType promote_vararg(CType type) {
    if (ty_is_f32(type)) return make_type(TY_F64);
    if (!ty_is_ptr_or_arr(type) && !ty_is_struct(type) && cf_type_size(type) < 4)
        return make_type(TY_I32);
    return type;
}

static CType variadic_arg_type(CType type) {
    reject_unsupported_long_double(type, "variadic argument");
    return promote_vararg(type);
}

static uint16_t external_arg(ExprVal arg, CType type) {
    uint16_t wire = convert_value(arg.wire, arg.type, type);
    if (uses_arm_va_record() && is_va_list(type)) {
        uint16_t copy = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                  (int32_t)reserve_local_storage(type, 0));
        emit_struct_copy(copy, wire, (uint32_t)sizeof(ArmVaList));
        return copy;
    }
    return wire;
}

/* Windows arm64 passes every argument of a variadic function, floating point
 * included, in x0-x7 and then in 8-byte stack slots. */
static bool variadic_args_in_gprs(bool variadic) {
    return variadic && g_cf.target_arch == ARCH_ARM64 && cf_target_windows();
}

static uint16_t emit_typed_arg(CType type, uint16_t wire, uint8_t *gp, uint8_t *fp) {
    bool quad = ty_is_quad(type);
    uint8_t flags = type_wire_flags(type);
    /* SysV x86-64 passes x87 `long double` in memory: it consumes neither a
     * GPR nor an XMM slot (and must not shift later arguments' indices). */
    uint8_t index;
    if (quad && cf_uses_x87_quad()) index = 0;
    else if (quad || (flags & FLAG_FLOAT)) index = (*fp)++;
    else index = (*gp)++;
    uint32_t size = 0;
    if ((g_cf.target_arch == ARCH_CUDA || (CF_ABI_DARWIN && g_cf.target_arch == ARCH_ARM64)) &&
        !ty_is_struct(type))
        size = ty_is_ptr_or_arr(type) ? 8u : cf_type_size(type);
    /* IA-32 cdecl passes structs by value on the stack: tell the backend how
     * many bytes to push so a GCC/libgcc callee sees the real ABI layout.
     * The size is encoded as a negative imm so it can never be confused with
     * the wide-integer marker (imm == 8). aux stays a plain register index. */
    bool struct_arg = ty_is_struct(type) && g_cf.target_arch == ARCH_X86;
    if (struct_arg) size = cf_type_size(type);
    /* Wide integers are addressed objects: the IA-32 emitter pushes both
     * words when imm == 8. */
    if (ty_is_wide_int(type)) size = 8;
    return emit_node(OP_ARG, flags, index | (quad ? ARG_QUAD : 0),
                     wire, WIRE_NONE, WIRE_NONE,
                     struct_arg ? -(int32_t)size : (int32_t)size);
}

#ifdef CF_EMBED
#include "embed/c_abi.inc"
#endif

static uint16_t quad_result_slot(CType type) {
    if (!ty_is_quad(type)) return WIRE_NONE;
    return emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                     (int32_t)reserve_local_storage(type, 0));
}

/* x86-64: x87 extended-precision operations.  `long double` values are the
 * addresses of 16-byte objects, so arithmetic consumes two addresses and
 * writes the result slot passed as in2. */
static uint16_t x87_node(uint8_t sub, uint8_t flags, uint16_t in0, uint16_t in1,
                         uint16_t in2) {
    return emit_node(OP_X87, flags, sub, in0, in1, in2, 0);
}

static uint16_t quad_libcall(const char *symbol, CType result, const ExprVal *args, uint8_t count) {
    CfStr name = cf_str_cstr(symbol);
    int id = cf_synth_find_symbol(SYM_EXTERN, name);
    if (id < 0) {
        if (g_cf.extern_count >= MAX_EXTERNS) cf_die((int)cur_line(), "too many externs");
        id = (int)g_cf.extern_count++;
        ExternFn *fn = &g_cf.externs[id];
        memset(fn, 0, sizeof(*fn));
        sym_index_add(SYM_EXTERN, id, cf_str_terminate(fn->name, name));
        fn->ret_type = result;
        fn->num_params = count;
        fn->param_offset = cf_reserve_param_types(count);
        for (uint8_t i = 0; i < count; i++) g_cf.param_types[fn->param_offset + i] = args[i].type;
    }
    uint16_t quad = quad_result_slot(result);
    uint8_t gp = 0, fp = 0;
    for (uint8_t i = 0; i < count; i++) {
        uint16_t arg = emit_typed_arg(args[i].type, args[i].wire, &gp, &fp);
        g_cf.nodes[arg].next = UINT16_MAX;
    }
    uint16_t call = emit_node(OP_EXTERN_CALL, type_wire_flags(result), count,
                              WIRE_NONE, WIRE_NONE, quad, id);
    g_cf.nodes[call].next = 0;
    return quad != WIRE_NONE ? quad : normalize_incoming(call, result);
}

static uint16_t quad_half(uint16_t address, int32_t offset) {
    return emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_I64, 0), address, WIRE_NONE, WIRE_NONE, offset);
}

static uint16_t quad_magnitude_high(uint16_t address) {
    return emit_node(OP_AND, FLAG_PURE, 0, quad_half(address, 8), emit_const_int(INT64_MAX), WIRE_NONE, 0);
}

static uint16_t quad_truth(uint16_t address) {
    if (cf_uses_x87_quad())
        return x87_node(X87_TRUTH, FLAG_PURE | FLAG_BOOL, address, WIRE_NONE, WIRE_NONE);
    uint16_t bits = emit_node(OP_OR, FLAG_PURE, 0, quad_half(address, 0),
                              quad_magnitude_high(address), WIRE_NONE, 0);
    return emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE, bits, WIRE_NONE, WIRE_NONE, 0);
}

static uint16_t convert_quad(uint16_t wire, CType from, CType to) {
    if (ty_is_quad(from) && ty_is_quad(to)) return wire;
    if (ty_is_ptr_or_arr(from) || ty_is_ptr_or_arr(to) || ty_is_struct(from) || ty_is_struct(to))
        cf_die((int)cur_line(), "invalid long double conversion");
    if (cf_uses_x87_quad()) {
        if (ty_is_quad(to)) {
            uint16_t slot = quad_result_slot(to);
            if (ty_is_float(from)) {
                bool f32 = ty_is_f32(from);
                /* The node's result is the result slot's address, an integer:
                 * FLAG_FLOAT here would make PnR hand it an XMM register. */
                return x87_node(f32 ? X87_FROM_F32 : X87_FROM_F64,
                                0, wire, WIRE_NONE, slot);
            }
            CType integer = make_type(ty_is_unsigned(from) ? TY_U64 : TY_I64);
            wire = coerce_wire(wire, from, integer);
            return x87_node(ty_is_unsigned(integer) ? X87_FROM_U64 : X87_FROM_I64,
                            0, wire, WIRE_NONE, slot);
        }
        if (to.base == TY_BOOL) return quad_truth(wire);
        if (ty_is_float(to)) {
            bool f32 = ty_is_f32(to);
            return x87_node(f32 ? X87_TO_F32 : X87_TO_F64,
                            FLAG_PURE | (f32 ? FLAG_FLOAT | FLAG_F32 : FLAG_FLOAT),
                            wire, WIRE_NONE, WIRE_NONE);
        }
        CType integer = make_type(ty_is_unsigned(to) ? TY_U64 : TY_I64);
        uint16_t r = x87_node(ty_is_unsigned(to) ? X87_TO_U64 : X87_TO_I64,
                              FLAG_PURE, wire, WIRE_NONE, WIRE_NONE);
        return coerce_wire(r, integer, to);
    }
    const char *symbol;
    CType result = to;
    if (ty_is_quad(to)) {
        if (ty_is_float(from)) {
            symbol = ty_is_f32(from) ? "__extendsftf2" : "__extenddftf2";
        } else {
            CType integer = make_type(ty_is_unsigned(from) ? TY_U64 : TY_I64);
            symbol = ty_is_unsigned(from) ? "__floatunditf" : "__floatditf";
            wire = coerce_wire(wire, from, integer);
            from = integer;
        }
    } else if (to.base == TY_BOOL) {
        return quad_truth(wire);
    } else if (ty_is_float(to)) {
        symbol = ty_is_f32(to) ? "__trunctfsf2" : "__trunctfdf2";
    } else {
        result = make_type(ty_is_unsigned(to) ? TY_U64 : TY_I64);
        symbol = ty_is_unsigned(to) ? "__fixunstfdi" : "__fixtfdi";
    }
    ExprVal arg = {wire, from};
    wire = quad_libcall(symbol, result, &arg, 1);
    return result.base == to.base ? wire : coerce_wire(wire, result, to);
}

/* --- 64-bit integers on IA-32 ------------------------------------------------
 * Values are addresses of 8-byte objects.  Every access materialises a fresh
 * stack address so that a wire can never be spilled, recycled, and then read
 * back as if it still held the object's base.
 */
static uint16_t wide_slot(void) {
    return emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                     (int32_t)reserve_local_storage(make_type(TY_I64), 0));
}
static uint16_t wide_addr(uint16_t handle) {
    const Node *h = &g_cf.nodes[handle];
    /* A stack slot is materialised fresh so a recycled wire can never be read
     * back as a stale base.  Anything else is already an ordinary address
     * value (e.g. &member for a wide lvalue): use it as-is - its `imm` field
     * belongs to whatever node it is, not to a stack offset. */
    if (h->op != OP_STACK_ADDR) return handle;
    return emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, h->imm);
}
/* The two halves are separate 4-byte accesses to one logical 8-byte object.
 * Marking them volatile keeps the word-granular optimizer from forwarding or
 * eliminating one half based on the other. */
static uint16_t wide_ld(uint16_t handle, int32_t off) {
    return emit_node(OP_MEM_LD, 0, MEM_AUX(MEM_U32, 0) | MEM_AUX_VOLATILE,
                     wide_addr(handle), WIRE_NONE, WIRE_NONE, off);
}
static void wide_st(uint16_t handle, int32_t off, uint16_t value) {
    emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U32, 0) | MEM_AUX_VOLATILE,
              wide_addr(handle), WIRE_NONE, value, off);
}
static uint16_t wide_make(uint16_t lo, uint16_t hi) {
    uint16_t a = wide_slot();
    wide_st(a, 0, lo);
    wide_st(a, 4, hi);
    return a;
}
/* A count register kept in its own stack slot: the shift loop reads and
 * decrements it, so it must not live in a register across the loop. */
static uint16_t wide_addr_cnt(uint32_t off) {
    return emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
}
static uint16_t wide_from_const(uint64_t bits) {
    return wide_make(emit_const_int((int64_t)(uint32_t)bits),
                     emit_const_int((int64_t)(uint32_t)(bits >> 32)));
}
static uint16_t wide_truth(uint16_t handle) {
    uint16_t bits = emit_node(OP_OR, FLAG_PURE, 0, wide_ld(handle, 0), wide_ld(handle, 4), WIRE_NONE, 0);
    return emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE, bits, WIRE_NONE, WIRE_NONE, 0);
}
static uint16_t wide_result_slot(CType type) {
    if (!ty_is_wide_int(type)) return WIRE_NONE;
    return wide_slot();
}

static uint16_t convert_wide(uint16_t w, CType from, CType to) {
    if (ty_is_wide_int(from) && ty_is_wide_int(to)) return w;
    if (ty_is_wide_int(to)) {
        if (ty_is_float(from) || ty_is_quad(from))
            cf_die((int)cur_line(), "conversion between 64-bit integers and floating point is not implemented yet");
        bool extend = !ty_is_unsigned(from) && !ty_is_ptr_or_arr(from) && from.base != TY_BOOL;
        if (extend) w = coerce_wire(w, from, make_type(TY_I32));
        uint16_t hi = extend ? emit_node(OP_ASR_IMM, FLAG_PURE, 31, w, WIRE_NONE, WIRE_NONE, 0)
                             : emit_const_int(0);
        return wide_make(w, hi);
    }
    if (ty_is_wide_int(from)) {
        if (to.base == TY_BOOL) return wide_truth(w);
        if (ty_is_float(to) || ty_is_quad(to))
            cf_die((int)cur_line(), "conversion between 64-bit integers and floating point is not implemented yet");
        return coerce_wire(wide_ld(w, 0), make_type(ty_is_unsigned(from) ? TY_U32 : TY_I32), to);
    }
    return w;
}

/* a < b as a boolean wire. */
static uint16_t wide_lt(uint16_t a, uint16_t b, bool is_unsigned) {
    uint16_t ah = wide_ld(a, 4), bh = wide_ld(b, 4);
    uint16_t al = wide_ld(a, 0), bl = wide_ld(b, 0);
    uint16_t hi_lt = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, is_unsigned ? CC_LO : CC_LT,
                               ah, bh, WIRE_NONE, 0);
    uint16_t hi_eq = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ah, bh, WIRE_NONE, 0);
    uint16_t lo_lt = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, al, bl, WIRE_NONE, 0);
    return emit_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, hi_lt,
                     emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, hi_eq, lo_lt, WIRE_NONE, 0),
                     WIRE_NONE, 0);
}

static ExprVal wide_shift(ExprVal lhs, ExprVal rhs, bool left, bool arith) {
    if (!ty_is_wide_int(lhs.type)) {
        uint16_t cnt = convert_wide(rhs.wire, rhs.type, make_type(TY_U32));
        uint16_t w = emit_node(left ? OP_SHL : (arith ? OP_ASR : OP_LSR), FLAG_PURE, 0,
                               lhs.wire, cnt, WIRE_NONE, 0);
        return (ExprVal){ w, make_type(TY_I32) };
    }
    uint16_t src = convert_wide(lhs.wire, lhs.type, make_type(TY_I64));
    /* Constant counts are the common case: unroll them into a handful of
     * machine-word shifts instead of the runtime bit-at-a-time loop. */
    const Node *cn = &g_cf.nodes[rhs.wire];
    int64_t kconst = -1;
    if (cn->op == OP_CONST && !(cn->flags & FLAG_FLOAT)) kconst = g_cf.consts[cn->imm];
    else if (cn->op == OP_AND && g_cf.nodes[cn->in1].op == OP_CONST) {
        const Node *m = &g_cf.nodes[cn->in1];
        if (g_cf.consts[m->imm] == 63 && g_cf.nodes[cn->in0].op == OP_CONST)
            kconst = g_cf.consts[g_cf.nodes[cn->in0].imm] & 63;
    }
    if (kconst >= 0) {
        unsigned k = (unsigned)(kconst & 63);
        uint16_t lo = wide_ld(src, 0), hi = wide_ld(src, 4);
        if (k == 0) return (ExprVal){ wide_make(lo, hi), lhs.type };
        uint16_t nlo, nhi;
        if (left) {
            if (k < 32) {
                nlo = emit_node(OP_SHL_IMM, FLAG_PURE, k, lo, WIRE_NONE, WIRE_NONE, 0);
                nhi = emit_node(OP_OR, FLAG_PURE, 0,
                                emit_node(OP_SHL_IMM, FLAG_PURE, k, hi, WIRE_NONE, WIRE_NONE, 0),
                                emit_node(OP_LSR_IMM, FLAG_PURE, 32 - k, lo, WIRE_NONE, WIRE_NONE, 0),
                                WIRE_NONE, 0);
            } else if (k == 32) {
                nlo = emit_const_int(0); nhi = lo;
            } else {
                nlo = emit_const_int(0);
                nhi = emit_node(OP_SHL_IMM, FLAG_PURE, k - 32, lo, WIRE_NONE, WIRE_NONE, 0);
            }
        } else if (k < 32) {
            nlo = emit_node(OP_OR, FLAG_PURE, 0,
                            emit_node(OP_LSR_IMM, FLAG_PURE, k, lo, WIRE_NONE, WIRE_NONE, 0),
                            emit_node(OP_SHL_IMM, FLAG_PURE, 32 - k, hi, WIRE_NONE, WIRE_NONE, 0),
                            WIRE_NONE, 0);
            nhi = emit_node(arith ? OP_ASR_IMM : OP_LSR_IMM, FLAG_PURE, k, hi, WIRE_NONE, WIRE_NONE, 0);
        } else if (k == 32) {
            nlo = hi;
            nhi = arith ? emit_node(OP_ASR_IMM, FLAG_PURE, 31, hi, WIRE_NONE, WIRE_NONE, 0)
                        : emit_const_int(0);
        } else {
            nlo = arith ? emit_node(OP_ASR_IMM, FLAG_PURE, k - 32, hi, WIRE_NONE, WIRE_NONE, 0)
                        : emit_node(OP_LSR_IMM, FLAG_PURE, k - 32, hi, WIRE_NONE, WIRE_NONE, 0);
            nhi = arith ? emit_node(OP_ASR_IMM, FLAG_PURE, 31, hi, WIRE_NONE, WIRE_NONE, 0)
                        : emit_const_int(0);
        }
        return (ExprVal){ wide_make(nlo, nhi), lhs.type };
    }
    uint16_t cnt = emit_node(OP_AND, FLAG_PURE, 0,
                             convert_wide(rhs.wire, rhs.type, make_type(TY_U32)),
                             emit_const_int(63), WIRE_NONE, 0);
    uint32_t cnt_off = reserve_local_storage(make_type(TY_U32), 0);
    uint16_t cnt_addr = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                  (int32_t)cnt_off);
    emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U32, 0), cnt_addr, WIRE_NONE, cnt, 0);
    uint16_t res = wide_make(wide_ld(src, 0), wide_ld(src, 4));

    uint32_t top = alloc_label(), end = alloc_label();
    emit_label(top);
    uint16_t c = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_U32, 0), wide_addr_cnt(cnt_off),
                           WIRE_NONE, WIRE_NONE, 0);
    emit_node(OP_BRZ, 0, 0, c, WIRE_NONE, WIRE_NONE, (int32_t)end);
    uint16_t lo = wide_ld(res, 0), hi = wide_ld(res, 4);
    uint16_t nlo, nhi;
    if (left) {
        nhi = emit_node(OP_OR, FLAG_PURE, 0,
                        emit_node(OP_SHL_IMM, FLAG_PURE, 1, hi, WIRE_NONE, WIRE_NONE, 0),
                        emit_node(OP_LSR_IMM, FLAG_PURE, 31, lo, WIRE_NONE, WIRE_NONE, 0),
                        WIRE_NONE, 0);
        nlo = emit_node(OP_SHL_IMM, FLAG_PURE, 1, lo, WIRE_NONE, WIRE_NONE, 0);
    } else {
        nlo = emit_node(OP_OR, FLAG_PURE, 0,
                        emit_node(OP_LSR_IMM, FLAG_PURE, 1, lo, WIRE_NONE, WIRE_NONE, 0),
                        emit_node(OP_SHL_IMM, FLAG_PURE, 31, hi, WIRE_NONE, WIRE_NONE, 0),
                        WIRE_NONE, 0);
        nhi = emit_node(arith ? OP_ASR_IMM : OP_LSR_IMM, FLAG_PURE, 1, hi, WIRE_NONE, WIRE_NONE, 0);
    }
    wide_st(res, 0, nlo);
    wide_st(res, 4, nhi);
    uint16_t cnt2 = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_U32, 0), wide_addr_cnt(cnt_off),
                              WIRE_NONE, WIRE_NONE, 0);
    emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U32, 0), wide_addr_cnt(cnt_off), WIRE_NONE,
              emit_node(OP_SUB, FLAG_PURE, 0, cnt2, emit_const_int(1), WIRE_NONE, 0), 0);
    emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)top);
    emit_label(end);
    return (ExprVal){ res, lhs.type };
}

static ExprVal wide_binary(uint16_t op, ExprVal lhs, ExprVal rhs);

/* Unsigned 64-bit division by a restoring loop over the bits of `a`.  The
 * loop body is emitted once; `i` lives in its own stack slot. */
static uint16_t wide_udivmod(uint16_t a_in, uint16_t b_in, bool want_rem) {
    /* Loop-carried state lives in fixed slots and is updated in place, so both
     * sides of the `if` merge on the same memory (SSA wires cannot). */
    uint16_t q = wide_from_const(0);
    uint16_t r = wide_from_const(0);
    uint16_t x = wide_make(wide_ld(a_in, 0), wide_ld(a_in, 4));
    uint32_t i_off = reserve_local_storage(make_type(TY_U32), 0);
    emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U32, 0), wide_addr_cnt(i_off), WIRE_NONE,
              emit_const_int(64), 0);
    uint32_t top = alloc_label(), end = alloc_label(), skip = alloc_label();
    emit_label(top);
    uint16_t i = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_U32, 0), wide_addr_cnt(i_off),
                           WIRE_NONE, WIRE_NONE, 0);
    emit_node(OP_BRZ, 0, 0, i, WIRE_NONE, WIRE_NONE, (int32_t)end);
    emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U32, 0), wide_addr_cnt(i_off), WIRE_NONE,
              emit_node(OP_SUB, FLAG_PURE, 0, i, emit_const_int(1), WIRE_NONE, 0), 0);

    ExprVal one = { emit_const_int(1), make_type(TY_I32) };
    ExprVal sh63 = { emit_const_int(63), make_type(TY_I32) };
    CType u64 = make_type(TY_U64);

    /* r = (r << 1) | (x >> 63) */
    ExprVal rv = wide_binary(TOK_LSHIFT, (ExprVal){ r, u64 }, one);
    ExprVal tb = wide_binary(TOK_RSHIFT, (ExprVal){ x, u64 }, sh63);
    tb = wide_binary(TOK_AMP, tb, one);
    rv = wide_binary(TOK_PIPE, rv, tb);
    emit_object_copy(wide_addr(r), rv.wire, 8, 0, 0);
    /* x <<= 1; q <<= 1 */
    ExprVal xv = wide_binary(TOK_LSHIFT, (ExprVal){ x, u64 }, one);
    emit_object_copy(wide_addr(x), xv.wire, 8, 0, 0);
    ExprVal qv = wide_binary(TOK_LSHIFT, (ExprVal){ q, u64 }, one);
    emit_object_copy(wide_addr(q), qv.wire, 8, 0, 0);

    /* if (r < b) skip, else subtract (r == b must still subtract). */
    uint16_t lt = wide_lt(r, b_in, true);
    emit_node(OP_BRNZ, 0, 0, lt, WIRE_NONE, WIRE_NONE, (int32_t)skip);
    ExprVal diff = wide_binary(TOK_MINUS, (ExprVal){ r, u64 }, (ExprVal){ b_in, u64 });
    emit_object_copy(wide_addr(r), diff.wire, 8, 0, 0);
    ExprVal qor = wide_binary(TOK_PIPE, (ExprVal){ q, u64 }, one);
    emit_object_copy(wide_addr(q), qor.wire, 8, 0, 0);
    emit_label(skip);
    emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)top);
    emit_label(end);
    return want_rem ? r : q;
}

static ExprVal wide_binary(uint16_t op, ExprVal lhs, ExprVal rhs) {
    if (op == TOK_LSHIFT) return wide_shift(lhs, rhs, true, false);
    if (op == TOK_RSHIFT) return wide_shift(lhs, rhs, false, !ty_is_unsigned(lhs.type));

    CType wt = make_type((ty_is_unsigned(lhs.type) || ty_is_unsigned(rhs.type)) ? TY_U64 : TY_I64);
    uint16_t a = convert_wide(lhs.wire, lhs.type, wt);
    uint16_t b = convert_wide(rhs.wire, rhs.type, wt);
    if ((op == TOK_SLASH || op == TOK_PERCENT) && ty_is_wide_int(lhs.type)) {
        bool sgn = !ty_is_unsigned(wt);
        CType u64 = make_type(TY_U64);
        /* Work on magnitudes selected with branches (a MUX over handles would
         * select an address, not a value). */
        uint16_t ua = wide_make(wide_ld(a, 0), wide_ld(a, 4));
        uint16_t ub = wide_make(wide_ld(b, 0), wide_ld(b, 4));
        uint16_t neg_a = 0, neg_b = 0;
        if (sgn) {
            uint32_t la = alloc_label(), lb = alloc_label();
            neg_a = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, wide_ld(a, 4),
                              emit_const_int(0), WIRE_NONE, 0);
            emit_node(OP_BRZ, 0, 0, neg_a, WIRE_NONE, WIRE_NONE, (int32_t)la);
            /* Negate as 0 - a: `a - 0` would be a no-op. */
            emit_object_copy(wide_addr(ua),
                             wide_binary(TOK_MINUS, (ExprVal){wide_from_const(0), make_type(TY_I64)},
                                         (ExprVal){a, make_type(TY_I64)}).wire,
                             8, 0, 0);
            emit_label(la);
            neg_b = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, wide_ld(b, 4),
                              emit_const_int(0), WIRE_NONE, 0);
            emit_node(OP_BRZ, 0, 0, neg_b, WIRE_NONE, WIRE_NONE, (int32_t)lb);
            emit_object_copy(wide_addr(ub),
                             wide_binary(TOK_MINUS, (ExprVal){wide_from_const(0), make_type(TY_I64)},
                                         (ExprVal){b, make_type(TY_I64)}).wire,
                             8, 0, 0);
            emit_label(lb);
        }
        uint16_t res = wide_udivmod(ua, ub, op == TOK_PERCENT);
        if (sgn) {
            /* C: the quotient takes the sign of the dividend; the remainder
             * takes the sign of the dividend too. */
            uint16_t neg = op == TOK_PERCENT ? neg_a
                                            : emit_node(OP_XOR, FLAG_PURE | FLAG_BOOL, 0,
                                                        neg_a, neg_b, WIRE_NONE, 0);
            uint32_t done = alloc_label();
            emit_node(OP_BRZ, 0, 0, neg, WIRE_NONE, WIRE_NONE, (int32_t)done);
            emit_object_copy(wide_addr(res),
                             wide_binary(TOK_MINUS, (ExprVal){wide_from_const(0), make_type(TY_I64)},
                                         (ExprVal){res, make_type(TY_I64)}).wire,
                             8, 0, 0);
            emit_label(done);
        }
        (void)u64;
        return (ExprVal){ res, wt };
    }

    uint16_t al = wide_ld(a, 0), ah = wide_ld(a, 4);
    uint16_t bl = wide_ld(b, 0), bh = wide_ld(b, 4);
    uint16_t lo, hi;
    switch (op) {
    case TOK_PLUS:
        lo = emit_node(OP_ADD, FLAG_PURE, 0, al, bl, WIRE_NONE, 0);
        hi = emit_node(OP_ADD, FLAG_PURE, 0,
                       emit_node(OP_ADD, FLAG_PURE, 0, ah, bh, WIRE_NONE, 0),
                       emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, lo, al, WIRE_NONE, 0),
                       WIRE_NONE, 0);
        return (ExprVal){ wide_make(lo, hi), wt };
    case TOK_MINUS:
        lo = emit_node(OP_SUB, FLAG_PURE, 0, al, bl, WIRE_NONE, 0);
        hi = emit_node(OP_SUB, FLAG_PURE, 0,
                       emit_node(OP_SUB, FLAG_PURE, 0, ah, bh, WIRE_NONE, 0),
                       emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, al, bl, WIRE_NONE, 0),
                       WIRE_NONE, 0);
        return (ExprVal){ wide_make(lo, hi), wt };
    case TOK_STAR: {
        /* Schoolbook 64x64->64 multiply on 32-bit limbs. */
        /* The low 64 bits are the same for signed and unsigned operands, so
         * only the unsigned high word of the limb product is needed. */
        uint16_t lo = emit_node(OP_MUL, FLAG_PURE, 0, al, bl, WIRE_NONE, 0);
        uint16_t t1 = emit_node(OP_MULHI32, FLAG_PURE, 0, al, bl, WIRE_NONE, 0);
        uint16_t t2 = emit_node(OP_MUL, FLAG_PURE, 0, al, bh, WIRE_NONE, 0);
        uint16_t t3 = emit_node(OP_MUL, FLAG_PURE, 0, ah, bl, WIRE_NONE, 0);
        uint16_t hi = emit_node(OP_ADD, FLAG_PURE, 0, t1,
                                emit_node(OP_ADD, FLAG_PURE, 0, t2, t3, WIRE_NONE, 0),
                                WIRE_NONE, 0);
        return (ExprVal){ wide_make(lo, hi), wt };
    }
    case TOK_AMP: case TOK_PIPE: case TOK_CARET:
        return (ExprVal){ wide_make(
            emit_node(op == TOK_AMP ? OP_AND : op == TOK_PIPE ? OP_OR : OP_XOR,
                      FLAG_PURE, 0, al, bl, WIRE_NONE, 0),
            emit_node(op == TOK_AMP ? OP_AND : op == TOK_PIPE ? OP_OR : OP_XOR,
                      FLAG_PURE, 0, ah, bh, WIRE_NONE, 0)), wt };
    case TOK_EQ: case TOK_NE: {
        uint16_t diff = emit_node(OP_OR, FLAG_PURE, 0,
                                  emit_node(OP_XOR, FLAG_PURE, 0, al, bl, WIRE_NONE, 0),
                                  emit_node(OP_XOR, FLAG_PURE, 0, ah, bh, WIRE_NONE, 0),
                                  WIRE_NONE, 0);
        uint16_t eq = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                diff, emit_const_int(0), WIRE_NONE, 0);
        if (op == TOK_NE)
            eq = emit_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, eq, WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){ eq, make_type(TY_I32) };
    }
    case TOK_LT: case TOK_LE: case TOK_GT: case TOK_GE: {
        bool u = ty_is_unsigned(wt);
        uint16_t r;
        if (op == TOK_LT) r = wide_lt(a, b, u);
        else if (op == TOK_GE) r = emit_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0,
                                            wide_lt(a, b, u), WIRE_NONE, WIRE_NONE, 0);
        else if (op == TOK_GT) r = wide_lt(b, a, u);
        else r = emit_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0,
                           wide_lt(b, a, u), WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){ r, make_type(TY_I32) };
    }
    default:
        cf_die((int)cur_line(), "this 64-bit operator is not implemented yet on IA-32");
        return (ExprVal){ WIRE_NONE, wt };
    }
}

static ExprVal wide_increment(LVal lv, bool subtract, bool updated) {
    ExprVal old = lval_to_rval(lv);
    if (!updated) {
        uint16_t copy = wide_make(wide_ld(old.wire, 0), wide_ld(old.wire, 4));
        old.wire = copy;
    }
    ExprVal one = { emit_const_int(1), make_type(TY_I32) };
    ExprVal value = wide_binary(subtract ? TOK_MINUS : TOK_PLUS, old, one);
    emit_mem_store(lv, value.wire);
    return updated ? value : old;
}

static ExprVal quad_binary(uint16_t op, ExprVal lhs, ExprVal rhs) {
    CType type = make_type(TY_F128);
    if (cf_uses_x87_quad()) {
        uint16_t a = coerce_wire(lhs.wire, lhs.type, type);
        uint16_t b = coerce_wire(rhs.wire, rhs.type, type);
        uint8_t sub;
        switch (op) {
        case TOK_PLUS:  sub = X87_ADD; break;
        case TOK_MINUS: sub = X87_SUB; break;
        case TOK_STAR:  sub = X87_MUL; break;
        case TOK_SLASH: sub = X87_DIV; break;
        case TOK_EQ:    sub = X87_CMP_EQ; break;
        case TOK_NE:    sub = X87_CMP_NE; break;
        case TOK_LT:    sub = X87_CMP_LT; break;
        case TOK_LE:    sub = X87_CMP_LE; break;
        case TOK_GT:    sub = X87_CMP_GT; break;
        case TOK_GE:    sub = X87_CMP_GE; break;
        default:
            cf_die((int)cur_line(), "invalid long double operator");
            return (ExprVal){WIRE_NONE, type};
        }
        if (op >= TOK_PLUS && op <= TOK_SLASH) {
            uint16_t slot = quad_result_slot(type);
            /* The node's own result is the address of the slot, so the value's
             * dataflow keeps the write ordered with its later reads. */
            return (ExprVal){x87_node(sub, 0, a, b, slot), type};
        }
        uint16_t r = x87_node(sub, FLAG_PURE | FLAG_BOOL, a, b, WIRE_NONE);
        return (ExprVal){r, make_type(TY_I32)};
    }
    const char *symbol;
    uint8_t comparison = 0;
    switch (op) {
    case TOK_PLUS: symbol = "__addtf3"; break;
    case TOK_MINUS: symbol = "__subtf3"; break;
    case TOK_STAR: symbol = "__multf3"; break;
    case TOK_SLASH: symbol = "__divtf3"; break;
    case TOK_EQ: symbol = "__eqtf2"; comparison = CC_EQ; break;
    case TOK_NE: symbol = "__netf2"; comparison = CC_NE; break;
    case TOK_LT: symbol = "__letf2"; comparison = CC_LT; break;
    case TOK_LE: symbol = "__letf2"; comparison = CC_LE; break;
    case TOK_GT: symbol = "__getf2"; comparison = CC_GT; break;
    case TOK_GE: symbol = "__getf2"; comparison = CC_GE; break;
    default:
        cf_die((int)cur_line(), "invalid long double operator");
        return (ExprVal){WIRE_NONE, type};
    }
    ExprVal args[] = {{coerce_wire(lhs.wire, lhs.type, type), type},
                      {coerce_wire(rhs.wire, rhs.type, type), type}};
    if (op >= TOK_PLUS && op <= TOK_SLASH) {
        return (ExprVal){quad_libcall(symbol, type, args, 2), type};
    }
    CType integer = make_type(TY_I32);
    uint16_t difference = quad_libcall(symbol, integer, args, 2);
    return (ExprVal){emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, comparison,
                               difference, WIRE_NONE, WIRE_NONE, 0), integer};
}

static ExprVal quad_increment(LVal lv, bool subtract, bool updated) {
    ExprVal old = lval_to_rval(lv);
    if (!updated) {
        uint16_t copy = quad_result_slot(old.type);
        emit_struct_copy(copy, old.wire, 16);
        old.wire = copy;
    }
    ExprVal one = {emit_const_int(1), make_type(TY_I32)};
    ExprVal value = quad_binary(subtract ? TOK_MINUS : TOK_PLUS, old, one);
    emit_mem_store(lv, value.wire);
    return updated ? value : old;
}

/* Arguments of the calls being parsed, innermost last.  Nested calls share
 * this array instead of each keeping MAX_CALL_ARGS of them on the stack. */
static ExprVal *s_call_args;
static uint32_t s_call_arg_count, s_call_arg_capacity;

/* Parses `args)` onto s_call_args, from the returned index on. */
static uint32_t parse_call_args(uint32_t line, uint8_t *count) {
    uint32_t base = s_call_arg_count;
    uint8_t nargs = 0;
    if (peek_kind() != TOK_RPAREN) {
        for (;;) {
            if (nargs >= MAX_CALL_ARGS) cf_die((int)line, "too many call arguments (max %d)", MAX_CALL_ARGS);
            ExprVal arg = synth_assign();
            if (s_call_arg_count == s_call_arg_capacity) {
                uint32_t capacity = s_call_arg_capacity ? 2 * s_call_arg_capacity : 64;
                ExprVal *args = realloc(s_call_args, (size_t)capacity * sizeof(*args));
                if (!args) cf_die((int)line, "cannot grow call argument stack");
                s_call_args = args;
                s_call_arg_capacity = capacity;
            }
            s_call_args[s_call_arg_count++] = arg;
            nargs++;
            if (peek_kind() == TOK_COMMA) { cf_token_pos++; continue; }
            break;
        }
    }
    expect_tok(TOK_RPAREN, "')'");
    *count = nargs;
    return base;
}

static CF_NOINLINE ExprVal finish_indirect_call(ExprVal fn_ev, uint32_t line, const ExprVal *args, uint8_t nargs);

static CF_NOINLINE ExprVal synth_indirect_call(ExprVal fn_ev, uint32_t line) {
    expect_tok(TOK_LPAREN, "'('");
    if (fn_ev.type.fn_sig == 0) {
        cf_die((int)line, "called object is not a function or function pointer");
    }
    uint8_t nargs;
    uint32_t base = parse_call_args(line, &nargs);
    ExprVal result = finish_indirect_call(fn_ev, line, s_call_args + base, nargs);
    s_call_arg_count = base;
    return result;
}

static CF_NOINLINE ExprVal finish_indirect_call(ExprVal fn_ev, uint32_t line, const ExprVal *args, uint8_t nargs) {
    const FnSig *sig = &g_cf.fn_sigs[fn_ev.type.fn_sig - 1];
    check_call_arity((int)line, CF_STR_LIT("indirect call"), (unsigned)nargs,
                     sig->num_params, sig->is_variadic != 0);
    uint16_t coerced[MAX_CALL_ARGS];
    CType    ptys[MAX_CALL_ARGS];
    bool     is_vas[MAX_CALL_ARGS];
    for (uint8_t i = 0; i < nargs; i++) {
        is_vas[i] = sig->is_variadic && (i >= sig->num_params);
        if (!is_vas[i] && i < sig->num_params) {
            ptys[i] = g_cf.param_types[sig->param_offset + i];
        } else {
            ptys[i] = variadic_arg_type(args[i].type);
        }
        coerced[i] = external_arg(args[i], ptys[i]);
    }
#ifdef CF_EMBED
    if (embed_abi_wanted(sig->ret_type, ptys, (uint8_t)nargs))
        return embed_abi_call(CF_ABI_TARGET_INDIRECT, 0, fn_ev.wire, sig->ret_type, ptys, coerced, (uint8_t)nargs,
                              sig->is_variadic ? sig->num_params : (uint8_t)nargs, sig->is_variadic, line);
#endif
    uint16_t quad = quad_result_slot(sig->ret_type);
    uint16_t wide = wide_result_slot(sig->ret_type);
    uint16_t slot = quad != WIRE_NONE ? quad : wide;
    uint8_t int_idx = 0, fp_idx = 0;
    uint16_t vararg_cnt = 0;
    bool in_gprs = variadic_args_in_gprs(sig->is_variadic);
    for (uint8_t i = 0; i < nargs; i++) {
        uint16_t an = emit_typed_arg(ptys[i], coerced[i], &int_idx, in_gprs ? &int_idx : &fp_idx);
        g_cf.nodes[an].next = is_vas[i] ? vararg_cnt++ : in_gprs ? ARG_NAMED_IN_GPR : 0xFFFFu;
    }
    uint8_t rfl = type_wire_flags(sig->ret_type);
    uint16_t call_w = emit_node(OP_CALL_IND, rfl, (uint8_t)nargs,
                                fn_ev.wire, WIRE_NONE, slot, 0);
    g_cf.nodes[call_w].next = vararg_cnt;
    /* imm: declared return kind (0 void, 1 int/ptr, 2 f64, 3 f32). Backends
     * that need an exact callee signature (Wasm call_indirect) use it; the
     * fixed-register backends ignore it. */
    g_cf.nodes[call_w].imm = wide != WIRE_NONE ? 8
                           : (sig->ret_type.base == TY_VOID) ? 0
                           : ty_is_f32(sig->ret_type) ? 3
                           : ty_is_float(sig->ret_type) ? 2 : 1;
    /* A wide integer result is an address.  On IA-32 the call writes the pair to
     * the hidden result slot and leaves nothing in a register, so the slot is
     * the value; elsewhere the call's own result wire already carries it. */
    ExprVal r = { (g_cf.target_arch == ARCH_X86 && wide != WIRE_NONE) ? wide
                   : quad != WIRE_NONE ? quad : normalize_incoming(call_w, sig->ret_type), sig->ret_type };
    return r;
}

static ExprVal synth_postfix(LVal *out_lv);
static ExprVal synth_postfix_tail(LVal *out_lv, LVal lv, ExprVal ev);
static LVal synth_compound_literal(CType type);

static LVal function_name_literal(void) {
    uint32_t len = (uint32_t)strlen(s_cur_core->name) + 1;
    uint32_t *saved = &s_cur_core->name_literal;
    if (!*saved) *saved = cf_store_literal(s_cur_core->name, len) + 1;
    uint16_t addr = emit_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                              (int32_t)(*saved - 1));
    CType array = make_type(TY_I8);
    cf_decl_apply_dims(&array, len);
    return (LVal){LV_MEM, 0, addr, WIRE_NONE, 0, 0, array};
}

/* Index of the closing token, or zero for an unbalanced group. */
static uint32_t token_group_close(uint32_t start, uint16_t open, uint16_t close) {
    unsigned depth = 1;
    for (uint32_t i = start + 1; i < g_cf.tok_count; i++) {
        uint16_t kind = g_cf.tokens[i].kind;
        if (kind == open) depth++;
        else if (kind == close && --depth == 0) return i;
    }
    return 0;
}

static uint32_t paren_group_close(uint32_t start) {
    return token_group_close(start, TOK_LPAREN, TOK_RPAREN);
}

static bool is_compound_literal(uint32_t pos) {
    if (g_cf.tokens[pos].kind != TOK_LPAREN || !cf_is_type_start(pos + 1)) return false;
    uint32_t close = paren_group_close(pos);
    return close && g_cf.tokens[close + 1].kind == TOK_LBRACE;
}

/* Recognize the grouped postfix chains for which the caller needs an lvalue.
 * Subscripts and grouped bases can contain arbitrary expressions. */
static bool paren_group_is_lvalue(uint32_t lp) {
    CF_CHECK_STACK();
    uint32_t p = lp + 1;
    if (p >= g_cf.tok_count || cf_is_type_start(p)) return false;
    bool dereference = g_cf.tokens[p].kind == TOK_STAR;
    while (g_cf.tokens[p].kind == TOK_STAR) p++;
    while (dereference && g_cf.tokens[p].kind == TOK_LPAREN && cf_is_type_start(p + 1)) {
        uint32_t close = paren_group_close(p);
        if (!close) return false;
        p = close + 1;
    }
    bool lvalue;
    if (g_cf.tokens[p].kind == TOK_IDENT || is_string_token(&g_cf.tokens[p])) {
        lvalue = true;
        p++;
    } else if (g_cf.tokens[p].kind == TOK_LPAREN) {
        uint32_t close = paren_group_close(p);
        if (!close) return false;
        bool cast = cf_is_type_start(p + 1) && g_cf.tokens[close + 1].kind != TOK_LBRACE;
        if (cast && !dereference) return false;
        lvalue = !cast && (dereference || paren_group_is_lvalue(p));
        p = close + 1;
    } else {
        return false;
    }
    while (p < g_cf.tok_count) {
        uint16_t k = g_cf.tokens[p++].kind;
        if (k == TOK_RPAREN) return lvalue || dereference;
        if (k == TOK_DOT || k == TOK_ARROW) {
            if (g_cf.tokens[p++].kind != TOK_IDENT) return false;
            lvalue = true;
        } else if (k == TOK_LPAREN) {
            uint32_t close = paren_group_close(p - 1);
            if (!close) return false;
            p = close + 1;
            lvalue = false;
        } else if (k == TOK_LBRACK) {
            unsigned depth = 1;
            while (p < g_cf.tok_count && depth) {
                k = g_cf.tokens[p++].kind;
                if (k == TOK_LBRACK) depth++;
                else if (k == TOK_RBRACK) depth--;
            }
            lvalue = true;
        } else {
            return false;
        }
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
        cf_token_pos++;
        ExprVal p = synth_unary();
        CType dt = cf_deref_type(p.type);
        if (p.type.fn_sig > 0 && !p.type.is_array) {
            ev = p;                                  /* (*fp) == fp */
        } else {
            out_lv->kind      = LV_MEM;
            out_lv->addr_wire = p.wire;
            out_lv->idx_wire  = WIRE_NONE;
            out_lv->offset    = 0;
            out_lv->scale     = 0;
            out_lv->type      = dt;
            ev.wire = WIRE_NONE;
            ev.type = dt;
        }
    } else {
        ev = synth_postfix(out_lv);
    }

    expect_tok(TOK_RPAREN, "')'");
    return ev;
}

static ExprVal synth_postfix(LVal *out_lv) {
    CF_CHECK_STACK();
    if (out_lv) out_lv->kind = LV_NONE;
    Token *t = cur_tok();
    ExprVal ev = { WIRE_NONE, make_type(TY_I32) };
    LVal lv;
    memset(&lv, 0, sizeof(lv));
    lv.kind = LV_NONE;
    lv.idx_wire = WIRE_NONE;

    if (t->kind == TOK_INT) {
        cf_token_pos++;
        ev.wire = emit_const_int(t->val);
        ev.type = int_literal_type(t);
        if (ty_is_wide_int(ev.type)) ev.wire = wide_from_const((uint64_t)t->val);
    } else if (t->kind == TOK_CHAR) {
        cf_token_pos++;
        ev.wire = emit_const_int(t->val);
        ev.type = char_literal_type(t);
    } else if (t->kind == TOK_KW_TRUE) {
        cf_token_pos++;
        ev.wire = emit_const_int(1);
        ev.type = make_type(TY_BOOL);
    } else if (t->kind == TOK_KW_FALSE) {
        cf_token_pos++;
        ev.wire = emit_const_int(0);
        ev.type = make_type(TY_BOOL);
    } else if (t->kind == TOK_KW_NULL) {
        cf_token_pos++;
        ev.wire = emit_const_int(0);
        ev.type = cf_ptr_to(make_type(TY_VOID));
    } else if (t->kind == TOK_FLOAT) {
        cf_token_pos++;
        if (t->len == TOKEN_FLOAT128) {
            ev.wire = emit_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)t->val);
            ev.type = make_type(TY_F128);
        } else if (t->len == 1) {
            double dv = 0.0;
            memcpy(&dv, &t->val, 8);
            ev.wire = emit_const_f32((float)dv);
            ev.type = make_type(TY_F32);
        } else {
            ev.wire = emit_const_f64(t->val);
            ev.type = t->len == TOKEN_FLOAT_LONG_DOUBLE ? long_double_type() : make_type(TY_F64);
        }
    } else if (is_string_token(t)) {
        cf_token_pos++;
        uint16_t wire = emit_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                  (int32_t)string_pool_offset(t));
        CType type = string_element_type(t);
        cf_decl_apply_dims(&type, (uint32_t)t->len + 1);
        lv = (LVal){LV_MEM, 0, wire, WIRE_NONE, 0, 0, type};
    } else if (t->kind == TOK_LPAREN) {
        /* Keep the lvalue when a grouped operand is used by a mutating
         * postfix operator or when the caller requests it. */
        uint32_t close = paren_group_close(cf_token_pos);
        if (g_cf.tokens[cf_token_pos + 1].kind == TOK_LBRACE) {
            cf_token_pos++;
            synth_block(&ev);
            expect_tok(TOK_RPAREN, "')' after statement expression");
            if (ev.wire == WIRE_NONE) ev.wire = emit_const_int(0);
        } else if (close && g_cf.tokens[close + 1].kind == TOK_LBRACE && cf_is_type_start(cf_token_pos + 1)) {
            cf_token_pos++;
            CType type = cf_parse_type_name();
            expect_tok(TOK_RPAREN, "')' before compound literal initializer");
            lv = synth_compound_literal(type);
        } else if (close && paren_group_is_lvalue(cf_token_pos) &&
            (out_lv || g_cf.tokens[close + 1].kind == TOK_INC ||
             g_cf.tokens[close + 1].kind == TOK_DEC)) {
            ev = synth_paren_lvalue(&lv);
        } else {
            cf_token_pos++;
            ev = synth_expr();
            expect_tok(TOK_RPAREN, "')'");
        }
    } else if (t->kind == TOK_IDENT) {
        CfStr name = tok_name(t);
        uint32_t line = t->line;
        cf_token_pos++;

        int li = cf_synth_find_local(name);
        uint32_t bucket = li < 0 ? cf_str_hash(name) & (SYM_HASH_BUCKETS - 1) : 0;
        int gi = li < 0 ? find_symbol_in_bucket(SYM_GLOBAL, name, bucket) : -1;
        /* An `extern` *variable* of function-pointer type is not a function:
         * `colfunc()` must load the pointer and call through it (indirect),
         * not emit a direct call to the symbol.  In link mode the symbol
         * exists as a data symbol, so a direct call would jump into .data. */
        int xe = li < 0 && gi < 0 ? find_symbol_in_bucket(SYM_EXTERN, name, bucket) : -1;
        bool name_is_extern_var = (xe >= 0 && g_cf.externs[xe].is_var);
        if (li < 0 && gi < 0 && xe < 0 && s_cur_core_id >= 0 &&
            (cf_str_eq(name, CF_STR_LIT("__func__")) || cf_str_eq(name, CF_STR_LIT("__FUNCTION__")))) {
            lv = function_name_literal();
        } else if (peek_kind() == TOK_LPAREN && li < 0 && gi < 0 && !name_is_extern_var) {
            ev = synth_call_by_name(name, line, bucket);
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
                lv.addr_wire = g->thread_local
                    ? emit_node(OP_TLS_ADDR, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, gi)
                    : emit_node(OP_GLOB_ADDR, FLAG_PURE, 0,
                                WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)g->data_off);
                lv.idx_wire  = WIRE_NONE;
                lv.offset    = 0;
                lv.scale     = 0;
                lv.type      = g->type;
            } else {
                int ei = find_symbol_in_bucket(SYM_ENUM, name, bucket);
                if (ei >= 0) {
                    ev.wire = emit_const_int(s_enum_values[ei]);
                    ev.type = make_type(TY_I32);
                } else {
                    int cid = find_symbol_in_bucket(SYM_CORE, name, bucket);
                    if (cid >= 0) {
                        ev.wire = emit_node(OP_CORE_ADDR, FLAG_PURE, 0,
                                            WIRE_NONE, WIRE_NONE, WIRE_NONE, cid);
                        ev.type = fn_ptr_type_for_core(cid);
                    } else {
                        int xid = xe;
                        if (xid >= 0 && g_cf.externs[xid].is_var) {
                            /* extern object: its address comes from dlsym, and
                             * it is a real lvalue, so `x = 1` works too. */
                            CType vt = g_cf.externs[xid].ret_type;
                            lv.kind      = LV_MEM;
                            lv.addr_wire = g_cf.externs[xid].thread_local
                                ? emit_node(OP_TLS_ADDR, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, xid)
                                : emit_node(OP_CORE_ADDR, FLAG_PURE, 1,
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

    return synth_postfix_tail(out_lv, lv, ev);
}

static ExprVal synth_postfix_tail(LVal *out_lv, LVal lv, ExprVal ev) {
    for (;;) {
        uint16_t k = peek_kind();
        if (k == TOK_LBRACK) {
            cf_token_pos++;
            ExprVal base_ev = (lv.kind != LV_NONE) ? lval_to_rval(lv) : ev;
            if (!ty_is_ptr_or_arr(base_ev.type)) {
                cf_die((int)cur_line(), "subscripted value is not a pointer or array");
            }
            CType elem_ty = cf_deref_type(base_ev.type);
            ExprVal idx_ev = synth_expr();
            expect_tok(TOK_RBRACK, "']'");
            uint16_t idx_w = (idx_ev.type.ptr_depth == 0 && !idx_ev.type.is_array &&
                              (idx_ev.type.base == TY_I32 || idx_ev.type.base == TY_I64))
                             ? idx_ev.wire
                             : coerce_wire(idx_ev.wire, idx_ev.type, word_int_type(true));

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
            cf_token_pos++;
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
                st_ty = cf_deref_type(pev.type);
            }
            if (!ty_is_struct(st_ty)) {
                cf_die((int)cur_line(), "member access on non-struct type");
            }
            if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected field name");
            CfStr fname = tok_name(cur_tok());
            cf_token_pos++;

            const StructDef *sd = type_record(st_ty);
            RecordMember member = require_field(sd, fname);
            lv = member_lval(member.field, base_addr);
            lv.offset = (int32_t)member.offset;
            if (cf_volatile_qualified(st_ty)) cf_qualify_volatile(&lv.type);
            ev.wire      = WIRE_NONE;
            continue;
        }
        if (k == TOK_INC || k == TOK_DEC) {
            cf_token_pos++;
            if (lv.kind == LV_NONE) cf_die((int)cur_line(), "lvalue required for postfix ++/--");
            if (atomic_object(lv.type)) {
                ev = atomic_update(lv, (ExprVal){emit_const_int(1), make_type(TY_I32)}, k == TOK_DEC, false);
                lv.kind = LV_NONE;
                continue;
            }
            if (ty_is_quad(lv.type)) {
                ev = quad_increment(lv, k == TOK_DEC, false);
                lv.kind = LV_NONE;
                continue;
            }
            if (ty_is_wide_int(lv.type)) {
                ev = wide_increment(lv, k == TOK_DEC, false);
                lv.kind = LV_NONE;
                continue;
            }
            ExprVal old_v = lval_to_rval(lv);
            uint16_t next_w;
            if (ty_is_float(lv.type)) {
                uint16_t one = ty_is_f32(lv.type) ? emit_const_f32(1.0f) : emit_const_f64(0x3FF0000000000000LL);
                next_w = emit_node(k == TOK_INC ? OP_FADD : OP_FSUB, FLAG_PURE | type_wire_flags(lv.type),
                                   0, old_v.wire, one, WIRE_NONE, 0);
            } else {
                int64_t step = (lv.type.ptr_depth > 0) ? (int64_t)cf_type_size(cf_deref_type(lv.type)) : 1;
                uint16_t one = emit_const_int(step);
                next_w = emit_node(k == TOK_INC ? OP_ADD : OP_SUB, FLAG_PURE, 0, old_v.wire, one, WIRE_NONE, 0);
                emit_overflow_check(k == TOK_INC ? OP_ADD : OP_SUB, old_v.wire, one, next_w, lv.type);
                if (lv.type.ptr_depth == 0 && lv.type.base != TY_I32 && lv.type.base != TY_I64 && lv.type.base != TY_U64) {
                    /* The addend is a native int, not a 64-bit object.  Coercing
                     * from TY_I64 is wrong where 64-bit integers are lowered as
                     * an address of a pair (IA-32): the result would be
                     * reinterpreted as a pointer to an 8-byte wide value. */
                    next_w = convert_value(next_w, word_int_type(false), lv.type);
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

static LVal synth_operand_lvalue(void) {
    LVal lv;
    if (peek_kind() == TOK_STAR) {
        cf_token_pos++;
        ExprVal pointer = synth_unary();
        return (LVal){LV_MEM, 0, pointer.wire, WIRE_NONE, 0, 0, cf_deref_type(pointer.type)};
    }
    synth_postfix(&lv);
    return lv;
}

static void write_va_cursor(LVal list, uint16_t value) {
    if (list.kind == LV_FLOP) write_flop((uint16_t)list.slot, value);
    else emit_mem_store(list, value);
}

/* The va_list's record, where the platform's va_list is one (AAPCS64's
 * record, SysV x86-64's __va_list_tag[1]); otherwise WIRE_NONE, for a
 * va_list that is a cursor. */
static uint16_t va_list_record(LVal list) {
    if (uses_arm_va_record()) return lval_address(list);
    if (uses_sysv_va_record()) return lval_to_rval(list).wire;
    return WIRE_NONE;
}

static ExprVal synth_va_call(CfStr name, uint32_t line) {
    bool start = cf_str_eq(name, CF_STR_LIT("va_start"));
    if (start && (!s_cur_core || !s_cur_core->is_variadic))
        cf_die((int)line, "va_start used in a non-variadic function");
    if (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64 &&
        g_cf.target_arch != ARCH_X86)
        cf_die((int)line, "variadic definitions and va_list operations require ARM64, x86-64 or IA-32");

    LVal list = synth_operand_lvalue();
    if (list.kind == LV_NONE || !is_va_list(list.type))
        cf_die((int)line, "%.*s: first argument must be a va_list", CF_STR_FMT(name));
    if (start) {
        expect_tok(TOK_COMMA, "',' before last named parameter");
        expect_tok(TOK_IDENT, "last named parameter");
        uint16_t record = va_list_record(list);
        uint16_t value = cf_ir_va_start(s_cur_core, record, line);
        if (record == WIRE_NONE) write_va_cursor(list, value);
    } else if (cf_str_eq(name, CF_STR_LIT("va_copy"))) {
        expect_tok(TOK_COMMA, "',' before source va_list");
        LVal src = synth_operand_lvalue();
        if (src.kind == LV_NONE || !is_va_list(src.type))
            cf_die((int)line, "va_copy: second argument must be a va_list");
        uint16_t record = va_list_record(list);
        uint16_t value = cf_ir_va_copy(s_cur_core, record, lval_to_rval(src).wire, line);
        if (record == WIRE_NONE) write_va_cursor(list, value);
    } else if (cf_str_eq(name, CF_STR_LIT("va_arg"))) {
        expect_tok(TOK_COMMA, "',' before the va_arg type");
        CType type = cf_parse_type_name();
        reject_unsupported_long_double(type, "va_arg type");
        expect_tok(TOK_RPAREN, "')' after va_arg");
#ifdef CF_EMBED
        if (cf_abi_is_aggregate(type)) return embed_va_arg_aggregate(list, type, line);
#endif
        if (type.is_array || ty_is_struct(type) || (!type.ptr_depth && type.base == TY_VOID))
            cf_die((int)line, "va_arg requires a scalar type");
        uint16_t next;
        uint16_t cursor = uses_arm_va_record() ? lval_address(list) : lval_to_rval(list).wire;
        uint16_t addr = cf_ir_va_arg(cursor, type, &next, line);
        if (next != WIRE_NONE) write_va_cursor(list, next);
        LVal value = {LV_MEM, 0, addr, WIRE_NONE, 0, 0, type};
        return (ExprVal){emit_mem_load(value), type};
    }
    expect_tok(TOK_RPAREN, "')' after va_list operation");
    return (ExprVal){emit_const_int(0), make_type(TY_VOID)};
}

static int synth_atomic_order(uint8_t op, uint32_t line, int fallback) {
    ExprVal ordering = synth_assign();
    const Node *n = &g_cf.nodes[ordering.wire];
    if (n->op != OP_CONST || (n->flags & FLAG_FLOAT)) return fallback;
    int64_t order = g_cf.consts[n->imm];
    if (order < ATOMIC_RELAXED || order > ATOMIC_SEQ_CST ||
        (op == OP_ATOMIC_LD && (order == ATOMIC_RELEASE || order == ATOMIC_ACQ_REL)) ||
        (op == OP_ATOMIC_ST && order != ATOMIC_RELAXED && order != ATOMIC_RELEASE && order != ATOMIC_SEQ_CST))
        cf_die((int)line, "invalid atomic memory order");
    return (int)order;
}

static int parse_atomic_order(uint8_t op, uint32_t line, int fallback) {
    expect_tok(TOK_COMMA, "',' before atomic memory order");
    return synth_atomic_order(op, line, fallback);
}

static int strongest_failure_order(int success) {
    if (success == ATOMIC_RELEASE) return ATOMIC_RELAXED;
    if (success == ATOMIC_ACQ_REL) return ATOMIC_ACQUIRE;
    return success;
}

static CType atomic_builtin_type(CType pointer, uint32_t line) {
    CType type = cf_deref_type(pointer);
    if ((g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64 &&
         g_cf.target_arch != ARCH_X86 && g_cf.target_arch != ARCH_METAL) ||
        (g_cf.cli_flags & CLI_VERILOG) || type.is_array ||
        (!type.ptr_depth && (type.base == TY_VOID || type.base >= TY_F32)))
        cf_die((int)line, "atomic builtins require an integer or pointer object on ARM64, x86-64, IA-32 or Metal");
    if (g_cf.target_arch == ARCH_METAL && cf_mem_width(type_to_mem_kind(type)) != 4)
        cf_die((int)line, "GPU/Metal requires a 32-bit atomic object");
    type.atomic_level = 0;
    return type;
}

static void check_atomic_alignment(uint16_t address, CType type) {
    unsigned width = cf_mem_width(type_to_mem_kind(type));
    if ((g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) || width == 1) return;
    uint16_t misaligned = emit_node(OP_AND, FLAG_PURE, 0, address,
                                    emit_const_int(width - 1), WIRE_NONE, 0);
    emit_trap_guard(misaligned, "misaligned atomic address");
}

/* How an atomic builtin takes its memory order and what it returns. */
typedef enum {
    ATOMIC_FORM_FETCH,     /* __atomic_fetch_OP: the old value */
    ATOMIC_FORM_NEW,       /* __atomic_OP_fetch: the new value */
    ATOMIC_FORM_SYNC,      /* __sync_fetch_and_OP: the old value, sequentially consistent */
    ATOMIC_FORM_SYNC_NEW,  /* __sync_OP_and_fetch */
    ATOMIC_FORM_SYNC_LOCK, /* __sync_lock_test_and_set: acquire */
} AtomicForm;

static uint16_t atomic_new_value(enum AtomicRmw rmw, CType type, uint16_t old, uint16_t value) {
    uint8_t op = rmw == ATOMIC_RMW_AND ? OP_AND : rmw == ATOMIC_RMW_OR ? OP_OR : rmw == ATOMIC_RMW_XOR ? OP_XOR : OP_ADD;
    uint16_t wire = emit_node(op, FLAG_PURE, 0, old, value, WIRE_NONE, 0);
    return coerce_wire(wire, make_type(TY_I64), type);
}

static ExprVal synth_atomic_builtin_form(uint8_t op, enum AtomicRmw rmw, AtomicForm form, uint32_t line);

static ExprVal synth_atomic_builtin(uint8_t op, enum AtomicRmw rmw, uint32_t line) {
    return synth_atomic_builtin_form(op, rmw, ATOMIC_FORM_FETCH, line);
}

static ExprVal synth_atomic_builtin_form(uint8_t op, enum AtomicRmw rmw, AtomicForm form, uint32_t line) {
    ExprVal pointer = synth_assign();
    CType type = atomic_builtin_type(pointer.type, line);
    if ((op == OP_ATOMIC_ADD || (op == OP_ATOMIC_RMW && rmw != ATOMIC_RMW_EXCHANGE)) &&
         !type.ptr_depth && type.base == TY_BOOL)
        cf_die((int)line, "atomic fetch requires an integer other than _Bool or a pointer");
    uint16_t value = WIRE_NONE;
    if (op != OP_ATOMIC_LD) {
        expect_tok(TOK_COMMA, "',' before atomic value");
        ExprVal operand = synth_assign();
        if (rmw == ATOMIC_RMW_C11_ADD || rmw == ATOMIC_RMW_C11_SUB) {
            value = atomic_addend(type, operand, rmw == ATOMIC_RMW_C11_SUB);
        } else {
            value = coerce_wire(operand.wire, operand.type, type);
            if (rmw == ATOMIC_RMW_SUB) value = emit_node(OP_NEG, FLAG_PURE, 0, value, WIRE_NONE, WIRE_NONE, 0);
        }
    }
    int order = form == ATOMIC_FORM_SYNC_LOCK ? ATOMIC_ACQUIRE
              : form == ATOMIC_FORM_SYNC || form == ATOMIC_FORM_SYNC_NEW ? ATOMIC_SEQ_CST
              : parse_atomic_order(op, line, ATOMIC_SEQ_CST);
    expect_tok(TOK_RPAREN, "')' after atomic operation");
    check_atomic_alignment(pointer.wire, type);
    if (op == OP_ATOMIC_RMW) order |= (int)rmw << ATOMIC_ORDER_BITS;
    uint16_t wire = emit_atomic(op, type, pointer.wire, value, order);
    if (form == ATOMIC_FORM_NEW || form == ATOMIC_FORM_SYNC_NEW) wire = atomic_new_value(rmw, type, wire, value);
    return (ExprVal){wire, op == OP_ATOMIC_ST ? make_type(TY_VOID) : type};
}

/* __sync_val_compare_and_swap and __sync_bool_compare_and_swap. */
static ExprVal synth_sync_compare_and_swap(bool returns_value, uint32_t line) {
    ExprVal pointer = synth_assign();
    CType type = atomic_builtin_type(pointer.type, line);
    expect_tok(TOK_COMMA, "',' before the old value");
    ExprVal old = synth_assign();
    expect_tok(TOK_COMMA, "',' before the new value");
    ExprVal desired = synth_assign();
    expect_tok(TOK_RPAREN, "')' after compare and swap");
    uint16_t value = coerce_wire(desired.wire, desired.type, type);
    uint32_t offset = reserve_local_storage(type, 0);
    uint16_t slot = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)offset);
    LVal expected = {LV_MEM, 0, slot, WIRE_NONE, 0, 0, type};
    emit_mem_store(expected, coerce_wire(old.wire, old.type, type));
    check_atomic_alignment(pointer.wire, type);
    uint16_t swapped = emit_node(OP_ATOMIC_CAS, FLAG_BOOL, type_to_mem_kind(type), pointer.wire, slot, value,
                                 ATOMIC_SEQ_CST | (ATOMIC_SEQ_CST << ATOMIC_ORDER_BITS));
    if (!returns_value) return (ExprVal){swapped, make_type(TY_BOOL)};
    return (ExprVal){emit_mem_load(expected), type};
}

/* __atomic_test_and_set and __atomic_clear, on the byte at any pointer. */
static ExprVal synth_atomic_flag(bool set, uint32_t line) {
    ExprVal pointer = synth_assign();
    if (!ty_is_ptr_or_arr(pointer.type)) cf_die((int)line, "atomic flag operations require a pointer");
    CType type = atomic_builtin_type(cf_ptr_to(make_type(TY_U8)), line);
    int order = parse_atomic_order(set ? OP_ATOMIC_RMW : OP_ATOMIC_ST, line, ATOMIC_SEQ_CST);
    expect_tok(TOK_RPAREN, "')' after atomic flag operation");
    if (!set) {
        emit_atomic(OP_ATOMIC_ST, type, pointer.wire, emit_const_int(0), order);
        return (ExprVal){WIRE_NONE, make_type(TY_VOID)};
    }
    order |= ATOMIC_RMW_EXCHANGE << ATOMIC_ORDER_BITS;
    uint16_t old = emit_atomic(OP_ATOMIC_RMW, type, pointer.wire, emit_const_int(1), order);
    uint16_t was_set = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, old, emit_const_int(0), WIRE_NONE, 0);
    return (ExprVal){was_set, make_type(TY_BOOL)};
}

/* __atomic_always_lock_free and __atomic_is_lock_free: objects of 1, 2, 4
 * and 8 bytes are. */
static ExprVal synth_atomic_lock_free(void) {
    int64_t size = cf_parse_const_expr();
    expect_tok(TOK_COMMA, "',' before the object pointer");
    (void)synth_assign();
    expect_tok(TOK_RPAREN, "')' after lock-free query");
    bool lock_free = size == 1 || size == 2 || size == 4 || size == 8;
    return (ExprVal){emit_const_int(lock_free), make_type(TY_BOOL)};
}

static ExprVal synth_atomic_fence(bool thread, uint32_t line) {
    if ((g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64 &&
         g_cf.target_arch != ARCH_X86 && g_cf.target_arch != ARCH_METAL) ||
        (g_cf.cli_flags & CLI_VERILOG))
        cf_die((int)line, "atomic fences require ARM64, x86-64, IA-32 or Metal");
    int order = ATOMIC_SEQ_CST;
    if (peek_kind() != TOK_RPAREN) order = synth_atomic_order(OP_ATOMIC_FENCE, line, ATOMIC_SEQ_CST);
    expect_tok(TOK_RPAREN, "')' after atomic fence");
    if (order != ATOMIC_RELAXED) {
        if (thread) emit_node(OP_ATOMIC_FENCE, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, order);
        else emit_node(OP_COMPILER_BARRIER, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    }
    return (ExprVal){WIRE_NONE, make_type(TY_VOID)};
}

typedef struct {
    const char *name;
    uint8_t op;
    uint8_t rmw;
    uint8_t form;
} AtomicBuiltin;

/* ---- Pointer authentication builtins (arm64e) ---------------------------- */

static bool ptrauth_enabled(void) {
#ifdef CF_EMBED
    return g_cf.target_arch == ARCH_ARM64 && cf_embed_arm64_ptrauth();
#else
    return false;
#endif
}

static uint64_t siphash_rotate(uint64_t x, unsigned bits) {
    return (x << bits) | (x >> (64 - bits));
}

static void siphash_round(uint64_t v[4]) {
    v[0] += v[1]; v[1] = siphash_rotate(v[1], 13); v[1] ^= v[0]; v[0] = siphash_rotate(v[0], 32);
    v[2] += v[3]; v[3] = siphash_rotate(v[3], 16); v[3] ^= v[2];
    v[0] += v[3]; v[3] = siphash_rotate(v[3], 21); v[3] ^= v[0];
    v[2] += v[1]; v[1] = siphash_rotate(v[1], 17); v[1] ^= v[2]; v[2] = siphash_rotate(v[2], 32);
}

/* SipHash-2-4 of `bytes`, under the key LLVM uses for its stable
 * discriminators. */
static uint64_t ptrauth_siphash(const uint8_t *bytes, size_t length) {
    static const uint8_t key[16] = { 0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79,
                                     0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4 };
    uint64_t k0 = 0, k1 = 0;
    for (unsigned i = 0; i < 8; i++) {
        k0 |= (uint64_t)key[i] << (8 * i);
        k1 |= (uint64_t)key[8 + i] << (8 * i);
    }
    uint64_t v[4] = { k0 ^ UINT64_C(0x736f6d6570736575), k1 ^ UINT64_C(0x646f72616e646f6d),
                      k0 ^ UINT64_C(0x6c7967656e657261), k1 ^ UINT64_C(0x7465646279746573) };
    size_t whole = length & ~(size_t)7;
    for (size_t i = 0; i <= whole; i += 8) {
        uint64_t m = 0;
        if (i < whole) {
            for (unsigned j = 0; j < 8; j++) m |= (uint64_t)bytes[i + j] << (8 * j);
        } else {
            m = (uint64_t)(length & 0xFF) << 56;
            for (size_t j = 0; j < (length & 7); j++) m |= (uint64_t)bytes[i + j] << (8 * j);
        }
        v[3] ^= m;
        siphash_round(v);
        siphash_round(v);
        v[0] ^= m;
    }
    v[2] ^= 0xFF;
    for (unsigned i = 0; i < 4; i++) siphash_round(v);
    return v[0] ^ v[1] ^ v[2] ^ v[3];
}

/* As clang's __builtin_ptrauth_string_discriminator: never zero, and fits
 * a blend. */
static uint64_t ptrauth_string_discriminator(uint32_t line) {
    const Token *string = cur_tok();
    if (string->kind != TOK_STR) cf_die((int)line, "string discriminator requires a string literal");
    cf_token_pos++;
    uint64_t hash = ptrauth_siphash((const uint8_t *)g_cf.str_pool + string_pool_offset(string), string->len);
    return hash % 0xFFFF + 1;
}

static int ptrauth_key_argument(uint32_t line) {
    int64_t key = cf_parse_const_expr();
    if (key < 0 || key > 3) cf_die((int)line, "invalid pointer authentication key");
    return (int)key;
}

static ExprVal ptrauth_pointer(uint32_t line) {
    ExprVal value = synth_assign();
    if (!value.type.ptr_depth && !value.type.fn_sig)
        cf_die((int)line, "pointer authentication requires a pointer");
    return value;
}

/* A discriminator or other extra data: a pointer or an integer. */
static uint16_t ptrauth_extra_data(uint32_t line) {
    ExprVal value = synth_assign();
    if (value.type.is_array || ty_is_struct(value.type) || ty_is_float(value.type) || ty_is_quad(value.type))
        cf_die((int)line, "pointer authentication data must be a pointer or an integer");
    return coerce_wire(value.wire, value.type, make_type(TY_U64));
}

static uint16_t emit_ptrauth(enum PtrauthOperation operation, int key, uint16_t value, uint16_t modifier) {
    return emit_node(OP_ARM64_PTRAUTH, 0, 0, value, modifier, WIRE_NONE, (int32_t)operation | key << 4);
}

static ExprVal synth_ptrauth_builtin(CfStr name, uint32_t line) {
    if (!ptrauth_enabled()) cf_die((int)line, "'%.*s' requires pointer authentication", CF_STR_FMT(name));
    ExprVal result;
    if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_strip"))) {
        result = ptrauth_pointer(line);
        expect_tok(TOK_COMMA, "',' before the key");
        result.wire = emit_ptrauth(PTRAUTH_STRIP, ptrauth_key_argument(line), result.wire, WIRE_NONE);
    } else if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_sign_unauthenticated")) ||
               cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_sign_constant"))) {
        result = ptrauth_pointer(line);
        expect_tok(TOK_COMMA, "',' before the key");
        int key = ptrauth_key_argument(line);
        expect_tok(TOK_COMMA, "',' before the discriminator");
        result.wire = emit_ptrauth(PTRAUTH_SIGN, key, result.wire, ptrauth_extra_data(line));
    } else if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_auth"))) {
        result = ptrauth_pointer(line);
        expect_tok(TOK_COMMA, "',' before the key");
        int key = ptrauth_key_argument(line);
        expect_tok(TOK_COMMA, "',' before the discriminator");
        result.wire = emit_ptrauth(PTRAUTH_AUTH, key, result.wire, ptrauth_extra_data(line));
    } else if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_auth_and_resign"))) {
        result = ptrauth_pointer(line);
        expect_tok(TOK_COMMA, "',' before the old key");
        int old_key = ptrauth_key_argument(line);
        expect_tok(TOK_COMMA, "',' before the old discriminator");
        uint16_t old_data = ptrauth_extra_data(line);
        expect_tok(TOK_COMMA, "',' before the new key");
        int new_key = ptrauth_key_argument(line);
        expect_tok(TOK_COMMA, "',' before the new discriminator");
        uint16_t new_data = ptrauth_extra_data(line);
        uint16_t authenticated = emit_ptrauth(PTRAUTH_AUTH, old_key, result.wire, old_data);
        result.wire = emit_ptrauth(PTRAUTH_SIGN, new_key, authenticated, new_data);
    } else if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_blend_discriminator"))) {
        uint16_t pointer = ptrauth_extra_data(line);
        expect_tok(TOK_COMMA, "',' before the integer");
        uint16_t integer = ptrauth_extra_data(line);
        uint16_t low = emit_node(OP_AND, FLAG_PURE, 0, pointer, emit_const_int(INT64_C(0x0000FFFFFFFFFFFF)),
                                 WIRE_NONE, 0);
        uint16_t high = emit_node(OP_AND, FLAG_PURE, 0, integer, emit_const_int(0xFFFF), WIRE_NONE, 0);
        high = emit_node(OP_SHL, FLAG_PURE, 0, high, emit_const_int(48), WIRE_NONE, 0);
        result = (ExprVal){emit_node(OP_OR, FLAG_PURE, 0, low, high, WIRE_NONE, 0), make_type(TY_U64)};
    } else if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_sign_generic_data"))) {
        uint16_t value = ptrauth_extra_data(line);
        expect_tok(TOK_COMMA, "',' before the data");
        uint16_t data = ptrauth_extra_data(line);
        result = (ExprVal){emit_ptrauth(PTRAUTH_SIGN_GENERIC, 0, value, data), make_type(TY_U64)};
    } else if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_string_discriminator"))) {
        result = (ExprVal){emit_const_int((int64_t)ptrauth_string_discriminator(line)), make_type(TY_U64)};
    } else {
        cf_die((int)line, "unsupported pointer authentication builtin '%.*s'", CF_STR_FMT(name));
    }
    expect_tok(TOK_RPAREN, "')' after pointer authentication builtin");
    return result;
}

static const AtomicBuiltin s_atomic_builtins[] = {
    { "__atomic_add_fetch", OP_ATOMIC_ADD, ATOMIC_RMW_ADD, ATOMIC_FORM_NEW },
    { "__atomic_sub_fetch", OP_ATOMIC_ADD, ATOMIC_RMW_SUB, ATOMIC_FORM_NEW },
    { "__atomic_and_fetch", OP_ATOMIC_RMW, ATOMIC_RMW_AND, ATOMIC_FORM_NEW },
    { "__atomic_or_fetch", OP_ATOMIC_RMW, ATOMIC_RMW_OR, ATOMIC_FORM_NEW },
    { "__atomic_xor_fetch", OP_ATOMIC_RMW, ATOMIC_RMW_XOR, ATOMIC_FORM_NEW },
    { "__sync_fetch_and_add", OP_ATOMIC_ADD, ATOMIC_RMW_ADD, ATOMIC_FORM_SYNC },
    { "__sync_fetch_and_sub", OP_ATOMIC_ADD, ATOMIC_RMW_SUB, ATOMIC_FORM_SYNC },
    { "__sync_fetch_and_and", OP_ATOMIC_RMW, ATOMIC_RMW_AND, ATOMIC_FORM_SYNC },
    { "__sync_fetch_and_or", OP_ATOMIC_RMW, ATOMIC_RMW_OR, ATOMIC_FORM_SYNC },
    { "__sync_fetch_and_xor", OP_ATOMIC_RMW, ATOMIC_RMW_XOR, ATOMIC_FORM_SYNC },
    { "__sync_add_and_fetch", OP_ATOMIC_ADD, ATOMIC_RMW_ADD, ATOMIC_FORM_SYNC_NEW },
    { "__sync_sub_and_fetch", OP_ATOMIC_ADD, ATOMIC_RMW_SUB, ATOMIC_FORM_SYNC_NEW },
    { "__sync_and_and_fetch", OP_ATOMIC_RMW, ATOMIC_RMW_AND, ATOMIC_FORM_SYNC_NEW },
    { "__sync_or_and_fetch", OP_ATOMIC_RMW, ATOMIC_RMW_OR, ATOMIC_FORM_SYNC_NEW },
    { "__sync_xor_and_fetch", OP_ATOMIC_RMW, ATOMIC_RMW_XOR, ATOMIC_FORM_SYNC_NEW },
    { "__sync_lock_test_and_set", OP_ATOMIC_RMW, ATOMIC_RMW_EXCHANGE, ATOMIC_FORM_SYNC_LOCK },
};

/* The builtins above, the __sync ones that take no value, and the flag,
 * fence and lock-free ones; false if `name` is none of them. */
static bool synth_more_atomic_builtins(CfStr name, uint32_t line, ExprVal *result) {
    for (size_t i = 0; i < sizeof(s_atomic_builtins) / sizeof(s_atomic_builtins[0]); i++) {
        const AtomicBuiltin *b = &s_atomic_builtins[i];
        if (cf_str_eq(name, cf_str(b->name, strlen(b->name)))) {
            *result = synth_atomic_builtin_form(b->op, (enum AtomicRmw)b->rmw, (AtomicForm)b->form, line);
            return true;
        }
    }
    if (cf_str_eq(name, CF_STR_LIT("__sync_val_compare_and_swap"))) *result = synth_sync_compare_and_swap(true, line);
    else if (cf_str_eq(name, CF_STR_LIT("__sync_bool_compare_and_swap"))) *result = synth_sync_compare_and_swap(false, line);
    else if (cf_str_eq(name, CF_STR_LIT("__sync_lock_release"))) {
        ExprVal pointer = synth_assign();
        CType type = atomic_builtin_type(pointer.type, line);
        expect_tok(TOK_RPAREN, "')' after lock release");
        check_atomic_alignment(pointer.wire, type);
        emit_atomic(OP_ATOMIC_ST, type, pointer.wire, emit_const_int(0), ATOMIC_RELEASE);
        *result = (ExprVal){WIRE_NONE, make_type(TY_VOID)};
    }
    else if (cf_str_eq(name, CF_STR_LIT("__sync_synchronize"))) *result = synth_atomic_fence(true, line);
    else if (cf_str_eq(name, CF_STR_LIT("__atomic_signal_fence"))) *result = synth_atomic_fence(false, line);
    else if (cf_str_eq(name, CF_STR_LIT("__atomic_test_and_set"))) *result = synth_atomic_flag(true, line);
    else if (cf_str_eq(name, CF_STR_LIT("__atomic_clear"))) *result = synth_atomic_flag(false, line);
    else if (cf_str_eq(name, CF_STR_LIT("__atomic_always_lock_free")) ||
             cf_str_eq(name, CF_STR_LIT("__atomic_is_lock_free"))) *result = synth_atomic_lock_free();
    else return false;
    return true;
}

static ExprVal synth_atomic_compare_exchange(uint32_t line) {
    ExprVal pointer = synth_assign();
    CType type = atomic_builtin_type(pointer.type, line);
    expect_tok(TOK_COMMA, "',' before expected value pointer");
    ExprVal expected = synth_assign();
    CType expected_type = cf_deref_type(expected.type);
    if (expected_type.base != type.base || expected_type.ptr_depth != type.ptr_depth || expected_type.is_array ||
        atomic_object(expected_type))
        cf_die((int)line, "expected value must point to the atomic object's value type");
    expect_tok(TOK_COMMA, "',' before desired value");
    ExprVal desired = synth_assign();
    uint16_t value = coerce_wire(desired.wire, desired.type, type);
    expect_tok(TOK_COMMA, "',' before weak argument");
    (void)synth_assign(); /* A strong exchange also satisfies the weak operation. */
    int success = parse_atomic_order(OP_ATOMIC_CAS, line, ATOMIC_SEQ_CST);
    int limit = strongest_failure_order(success);
    int failure = parse_atomic_order(OP_ATOMIC_LD, line, limit);
    expect_tok(TOK_RPAREN, "')' after compare exchange");
    if (failure > limit)
        cf_die((int)line, "compare-exchange failure order exceeds the success order");
    check_atomic_alignment(pointer.wire, type);
    check_atomic_alignment(expected.wire, type);
    int orders = success | (failure << ATOMIC_ORDER_BITS);
    uint16_t wire = emit_node(OP_ATOMIC_CAS, FLAG_BOOL, type_to_mem_kind(type),
                              pointer.wire, expected.wire, value, orders);
    return (ExprVal){wire, make_type(TY_BOOL)};
}

enum FloatClassification { FLOAT_INFINITY, FLOAT_NAN, FLOAT_FINITE, FLOAT_SIGN };

static ExprVal synth_float_classification(enum FloatClassification kind) {
    ExprVal value = synth_assign();
    expect_tok(TOK_RPAREN, "')' after classification operand");
    bool quad = ty_is_quad(value.type);
    if (!quad && !ty_is_float(value.type))
        cf_die((int)cur_line(), "floating classification requires a floating operand");
    bool f32 = ty_is_f32(value.type);
    if (quad && cf_uses_x87_quad()) {
        /* x87 80-bit layout: [0..7] mantissa (bit 63 is the explicit integer
         * bit), [8..9] sign bit + 15-bit exponent. */
        LVal hi = {LV_MEM, 0, value.wire, WIRE_NONE, 8, 0, make_type(TY_U16)};
        uint16_t es = emit_mem_load(hi);
        if (kind == FLOAT_SIGN) {
            uint16_t sign = emit_node(OP_AND, FLAG_PURE, 0, es, emit_const_int(0x8000),
                                      WIRE_NONE, 0);
            return (ExprVal){emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE,
                                       sign, WIRE_NONE, WIRE_NONE, 0),
                             make_type(TY_I32)};
        }
        uint16_t exp = emit_node(OP_AND, FLAG_PURE, 0, es, emit_const_int(0x7fff),
                                 WIRE_NONE, 0);
        uint16_t is_max = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                    exp, WIRE_NONE, WIRE_NONE, 0x7fff);
        if (kind == FLOAT_FINITE)
            return (ExprVal){emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE,
                                       exp, WIRE_NONE, WIRE_NONE, 0x7fff),
                             make_type(TY_I32)};
        LVal lo = {LV_MEM, 0, value.wire, WIRE_NONE, 0, 0, make_type(TY_U64)};
        uint16_t mant = emit_mem_load(lo);
        uint16_t int_bit = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, mant,
                                     emit_const_int(INT64_MIN), WIRE_NONE, 0);
        uint16_t test = kind == FLOAT_INFINITY
                      ? int_bit
                      : emit_node(OP_XOR, FLAG_PURE, 0, int_bit, emit_const_int(1),
                                  WIRE_NONE, 0);
        return (ExprVal){emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, is_max, test,
                                   WIRE_NONE, 0), make_type(TY_I32)};
    }
    LVal object = {LV_MEM, 0, value.wire, WIRE_NONE, quad ? 8 : 0, 0, value.type};
    if (!quad) {
        uint32_t offset = reserve_local_storage(value.type, 0);
        object.addr_wire = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                                    WIRE_NONE, (int32_t)offset);
        emit_mem_store(object, value.wire);
    }
    object.type = make_type(f32 ? TY_U32 : TY_U64);
    uint16_t bits = emit_mem_load(object);
    uint16_t limit = emit_const_int(f32 ? INT32_MAX : INT64_MAX);
    if (kind != FLOAT_SIGN) {
        bits = emit_node(OP_AND, FLAG_PURE, 0, bits, limit, WIRE_NONE, 0);
        limit = emit_const_int(quad ? INT64_C(0x7fff000000000000) :
                              f32 ? 0x7f800000 : INT64_C(0x7ff0000000000000));
        if (quad) {
            /* A binary128 NaN may have nonzero fraction bits only in its low word. */
            object.offset = 0;
            uint16_t low = emit_mem_load(object);
            uint16_t nonzero = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                        low, emit_const_int(0), WIRE_NONE, 0);
            bits = emit_node(OP_OR, FLAG_PURE, 0, bits, nonzero, WIRE_NONE, 0);
        }
    }
    uint8_t comparison = kind == FLOAT_INFINITY ? CC_EQ : kind == FLOAT_FINITE ? CC_LO : CC_HI;
    uint16_t result = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, comparison, bits, limit, WIRE_NONE, 0);
    return (ExprVal){result, make_type(TY_I32)};
}

/* A string literal argument materialises as OP_STR_ADDR with the pool offset
 * in imm; the pool is NUL-terminated, so its text is recoverable here. */
static bool literal_text(uint16_t wire, const char **text) {
    if (wire == WIRE_NONE || wire >= g_cf.node_count) return false;
    const Node *n = &g_cf.nodes[wire];
    if (n->op != OP_STR_ADDR) return false;
    *text = g_cf.str_pool + n->imm;
    return true;
}

/* Constant-fold libc string calls whose result is fully specified.  strcmp and
 * friends are deliberately absent: only the sign of their result is defined, so
 * folding them could change programs that compare the exact value. */
static bool fold_string_builtin(CfStr name, const ExprVal *args, uint8_t nargs,
                                uint32_t bucket, ExprVal *out) {
    if (nargs != 1 || !cf_str_eq(name, CF_STR_LIT("strlen"))) return false;
    int eid = find_symbol_in_bucket(SYM_EXTERN, name, bucket);
    if (eid < 0 || g_cf.externs[eid].is_var ||
        find_symbol_in_bucket(SYM_CORE, name, bucket) >= 0) return false;
    const char *text;
    if (!literal_text(args[0].wire, &text)) return false;
    *out = (ExprVal){emit_const_int((int64_t)strlen(text)), g_cf.externs[eid].ret_type};
    return true;
}

static CF_NOINLINE ExprVal synth_call_by_name(CfStr name, uint32_t line, uint32_t bucket) {
    expect_tok(TOK_LPAREN, "'('");

    if (s_generated_source && cf_str_eq(name, CF_STR_LIT("__cf_i64_from_bits"))) {
        ExprVal bits = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        if (bits.type.base != TY_U64 || bits.type.ptr_depth || bits.type.is_array)
            cf_die((int)line, "__cf_i64_from_bits requires an unsigned 64-bit integer");
        /* Signedness is carried by uses of the wire. All 64 bits survive. */
        return (ExprVal){bits.wire, make_type(TY_I64)};
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_offsetof")))
        return (ExprVal){emit_const_int(parse_offsetof_args()), word_int_type(true)};
    if (cf_str_eq(name, CF_STR_LIT("__builtin_isinf"))) return synth_float_classification(FLOAT_INFINITY);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_isnan"))) return synth_float_classification(FLOAT_NAN);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_isfinite"))) return synth_float_classification(FLOAT_FINITE);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_signbit"))) return synth_float_classification(FLOAT_SIGN);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_expect"))) {
        ExprVal value = synth_assign();
        expect_tok(TOK_COMMA, "',' before the expected value");
        (void)cf_parse_const_expr();
        expect_tok(TOK_RPAREN, "')'");
        /* CFabric currently has no branch probability hints. */
        CType type = make_type(TY_I64);
        return (ExprVal){coerce_wire(value.wire, value.type, type), type};
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_return_address"))) {
        if (g_cf.target_arch != ARCH_X86 || (g_cf.cli_flags & CLI_VERILOG))
            cf_die((int)line, "__builtin_return_address requires the IA-32 emitter");
        int64_t level = cf_parse_const_expr();
        expect_tok(TOK_RPAREN, "')'");
        if (level != 0)
            cf_die((int)line, "__builtin_return_address only supports level 0");
        uint16_t address = emit_node(OP_RET_ADDR, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){address, addr_of_type(make_type(TY_VOID))};
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_alloca"))) {
        if ((g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) ||
            (g_cf.cli_flags & CLI_VERILOG))
            cf_die((int)line, "alloca requires the native ARM64 or x86-64 emitter");
        ExprVal count = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t size = coerce_wire(count.wire, count.type, make_type(TY_U64));
        s_cur_core->dynamic_stack = true;
        uint16_t address = emit_node(OP_ALLOCA, 0, 0, size, WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){address, addr_of_type(make_type(TY_VOID))};
    }

    if (name.len > 18 && !memcmp(name.ptr, "__builtin_ptrauth_", 18)) return synth_ptrauth_builtin(name, line);

    if (cf_str_eq(name, CF_STR_LIT("va_start")) || cf_str_eq(name, CF_STR_LIT("va_arg")) ||
        cf_str_eq(name, CF_STR_LIT("va_end")) || cf_str_eq(name, CF_STR_LIT("va_copy")))
        return synth_va_call(name, line);

    ExprVal atomic;
    if (synth_more_atomic_builtins(name, line, &atomic)) return atomic;
    if (cf_str_eq(name, CF_STR_LIT("__atomic_thread_fence"))) return synth_atomic_fence(true, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_fetch_add")))
        return synth_atomic_builtin(OP_ATOMIC_ADD, ATOMIC_RMW_ADD, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_fetch_sub")))
        return synth_atomic_builtin(OP_ATOMIC_ADD, ATOMIC_RMW_SUB, line);
    if (cf_str_eq(name, CF_STR_LIT("__cf_atomic_fetch_add")))
        return synth_atomic_builtin(OP_ATOMIC_ADD, ATOMIC_RMW_C11_ADD, line);
    if (cf_str_eq(name, CF_STR_LIT("__cf_atomic_fetch_sub")))
        return synth_atomic_builtin(OP_ATOMIC_ADD, ATOMIC_RMW_C11_SUB, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_fetch_and")))
        return synth_atomic_builtin(OP_ATOMIC_RMW, ATOMIC_RMW_AND, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_fetch_or")))
        return synth_atomic_builtin(OP_ATOMIC_RMW, ATOMIC_RMW_OR, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_fetch_xor")))
        return synth_atomic_builtin(OP_ATOMIC_RMW, ATOMIC_RMW_XOR, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_exchange_n")))
        return synth_atomic_builtin(OP_ATOMIC_RMW, ATOMIC_RMW_EXCHANGE, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_compare_exchange_n")))
        return synth_atomic_compare_exchange(line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_load_n")))
        return synth_atomic_builtin(OP_ATOMIC_LD, ATOMIC_RMW_ADD, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_store_n")))
        return synth_atomic_builtin(OP_ATOMIC_ST, ATOMIC_RMW_ADD, line);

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
        /* The parameter is unsigned int (suffix 0), unsigned long (1) or
         * unsigned long long (2); `long` is 32-bit on ILP32 and LLP64. */
        unsigned suffix = name.len - (sizeof("__builtin_popcount") - 1);
        bool is32 = suffix == 0 || (suffix == 1 && cf_long_size() == 4);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, make_type(is32 ? TY_U32 : TY_U64));
        if (is32) w = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        uint16_t count;
        if (!is32 && ty_is_wide_int(make_type(TY_U64))) {
            /* ILP32 IA-32: the 64-bit operand is a handle; the 64-bit count
             * is the sum of the two machine-word counts. */
            uint16_t plo = emit_node(OP_POPCNT, FLAG_PURE | FLAG_NONNEG, 0, wide_ld(w, 0), WIRE_NONE, WIRE_NONE, 0);
            uint16_t phi = emit_node(OP_POPCNT, FLAG_PURE | FLAG_NONNEG, 0, wide_ld(w, 4), WIRE_NONE, WIRE_NONE, 0);
            count = emit_node(OP_ADD, FLAG_PURE | FLAG_NONNEG, 0, plo, phi, WIRE_NONE, 0);
        } else {
            count = emit_node(OP_POPCNT, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        }
        return (ExprVal){count, make_type(TY_I32)};
    }
    bool leading = cf_str_eq(name, CF_STR_LIT("__builtin_clz")) || cf_str_eq(name, CF_STR_LIT("__builtin_clzl")) ||
                   cf_str_eq(name, CF_STR_LIT("__builtin_clzll"));
    if (leading || cf_str_eq(name, CF_STR_LIT("__builtin_ctz")) || cf_str_eq(name, CF_STR_LIT("__builtin_ctzl")) ||
        cf_str_eq(name, CF_STR_LIT("__builtin_ctzll"))) {
        /* The parameter is unsigned int (suffix 0), unsigned long (1) or
         * unsigned long long (2); `long` is 32-bit on ILP32 and LLP64. */
        unsigned suffix = name.len - (sizeof("__builtin_ctz") - 1);
        bool is32 = suffix == 0 || (suffix == 1 && cf_long_size() == 4);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, make_type(is32 ? TY_U32 : TY_U64));
        if (is32) w = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        uint16_t count;
        if (!is32 && ty_is_wide_int(make_type(TY_U64))) {
            /* ILP32 IA-32: the 64-bit operand is a handle; combine the
             * machine-word counts of the two halves.  The op contract is a
             * 64-bit count, so per half the backend yields clz32+32 (64 if
             * 0) and ctz32 (64 if 0). */
            uint16_t lo = wide_ld(w, 0), hi = wide_ld(w, 4);
            if (leading) {
                /* clz64 = hi ? clz32(hi) : 32 + clz32(lo) */
                uint16_t chi = emit_node(OP_CLZ, FLAG_PURE | FLAG_NONNEG, 0, hi, WIRE_NONE, WIRE_NONE, 0);
                chi = emit_node(OP_SUB_IMM, FLAG_PURE | FLAG_NONNEG, 0, chi, WIRE_NONE, WIRE_NONE, 32);
                uint16_t clo = emit_node(OP_CLZ, FLAG_PURE | FLAG_NONNEG, 0, lo, WIRE_NONE, WIRE_NONE, 0);
                uint16_t nz = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE, hi, WIRE_NONE, WIRE_NONE, 0);
                count = emit_node(OP_MUX, FLAG_PURE | FLAG_NONNEG, 0, chi, clo, nz, 0);
            } else {
                /* ctz64 = lo ? ctz32(lo) : 32 + ctz32(hi) */
                uint16_t tlo = emit_node(OP_CTZ, FLAG_PURE | FLAG_NONNEG, 0, lo, WIRE_NONE, WIRE_NONE, 0);
                uint16_t thi = emit_node(OP_CTZ, FLAG_PURE | FLAG_NONNEG, 0, hi, WIRE_NONE, WIRE_NONE, 0);
                uint16_t ahi = emit_node(OP_ADD_IMM, FLAG_PURE | FLAG_NONNEG, 0, thi, WIRE_NONE, WIRE_NONE, 32);
                uint16_t nzhi = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE, hi, WIRE_NONE, WIRE_NONE, 0);
                uint16_t alt = emit_node(OP_MUX, FLAG_PURE | FLAG_NONNEG, 0, ahi, emit_const_int(64), nzhi, 0);
                uint16_t nzlo = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE, lo, WIRE_NONE, WIRE_NONE, 0);
                count = emit_node(OP_MUX, FLAG_PURE | FLAG_NONNEG, 0, tlo, alt, nzlo, 0);
            }
        } else {
            count = emit_node(leading ? OP_CLZ : OP_CTZ, FLAG_PURE | FLAG_NONNEG, 0,
                              w, WIRE_NONE, WIRE_NONE, 0);
        }
        if (leading && is32)
            count = emit_node(OP_SUB_IMM, FLAG_PURE | FLAG_NONNEG, 0, count, WIRE_NONE, WIRE_NONE, 32);
        return (ExprVal){count, make_type(TY_I32)};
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
    uint8_t nargs;
    uint32_t base = parse_call_args(line, &nargs);
    ExprVal result = finish_call_by_name(name, line, bucket, s_call_args + base, nargs);
    s_call_arg_count = base;
    return result;
}

static CF_NOINLINE ExprVal finish_call_by_name(CfStr name, uint32_t line, uint32_t bucket, const ExprVal *args,
                                               uint8_t nargs) {
    {
        ExprVal folded;
        if (fold_string_builtin(name, args, nargs, bucket, &folded)) return folded;
    }

    /* Check internal IP Core first, then Extern C FFI */
    int cid = find_symbol_in_bucket(SYM_CORE, name, bucket);
    if (cid >= 0) {
        IPCore *cal = &g_cf.cores[cid];
        check_call_arity((int)line, name, (unsigned)nargs,
                         cal->num_params, cal->is_variadic != 0);
        uint16_t coerced[MAX_CALL_ARGS];
        CType    ptys[MAX_CALL_ARGS];
        for (uint8_t i = 0; i < nargs; i++) {
            ptys[i] = i < cal->num_params ? g_cf.param_types[cal->param_offset + i] : variadic_arg_type(args[i].type);
            coerced[i] = convert_value(args[i].wire, args[i].type, ptys[i]);
        }
#ifdef CF_EMBED
        if (cal->is_variadic && embed_abi_wanted(cal->ret_type, ptys, nargs))
            return embed_abi_variadic_core_call((uint32_t)cid, ptys, coerced, nargs, line);
#endif
        uint16_t quad = quad_result_slot(cal->ret_type);
        uint16_t wide = wide_result_slot(cal->ret_type);
        uint16_t slot = quad != WIRE_NONE ? quad : wide;
        uint8_t int_idx = 0, fp_idx = 0;
        uint16_t vararg_cnt = 0;
        bool in_gprs = variadic_args_in_gprs(cal->is_variadic);
        for (uint8_t i = 0; i < nargs; i++) {
            bool is_va = cal->is_variadic && (i >= cal->num_params);
            uint16_t an = emit_typed_arg(ptys[i], coerced[i], &int_idx, in_gprs ? &int_idx : &fp_idx);
            g_cf.nodes[an].next = is_va ? vararg_cnt++ : in_gprs ? ARG_NAMED_IN_GPR : 0xFFFFu;
        }
        uint8_t rfl = type_wire_flags(cal->ret_type);
        uint16_t call_w = emit_node(OP_CORE_CALL, rfl, (uint8_t)nargs,
                                    WIRE_NONE, WIRE_NONE, slot, cid);
        g_cf.nodes[call_w].next = vararg_cnt;   /* nvarargs, not an operand */
        /* A wide integer result is an address.  On IA-32 the call writes the pair to
     * the hidden result slot and leaves nothing in a register, so the slot is
     * the value; elsewhere the call's own result wire already carries it. */
    ExprVal r = { (g_cf.target_arch == ARCH_X86 && wide != WIRE_NONE) ? wide
                   : quad != WIRE_NONE ? quad : normalize_incoming(call_w, cal->ret_type), cal->ret_type };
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

    int eid = find_symbol_in_bucket(SYM_EXTERN, name, bucket);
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
            ptys[i] = g_cf.param_types[ef->param_offset + i];
        } else {
            ptys[i] = variadic_arg_type(args[i].type);
        }
        coerced[i] = external_arg(args[i], ptys[i]);
    }
#ifdef CF_EMBED
    if (embed_abi_wanted(ef->ret_type, ptys, nargs))
        return embed_abi_call(CF_ABI_TARGET_IMPORT, (uint32_t)eid, WIRE_NONE, ef->ret_type, ptys, coerced, nargs,
                              ef->is_variadic ? ef->num_params : nargs, ef->is_variadic, line);
#endif
    uint16_t quad = quad_result_slot(ef->ret_type);
    uint16_t wide = wide_result_slot(ef->ret_type);
    uint16_t slot = quad != WIRE_NONE ? quad : wide;
    uint8_t int_idx = 0, fp_idx = 0;
    uint16_t vararg_cnt = 0;
    bool in_gprs = variadic_args_in_gprs(ef->is_variadic);
    for (uint8_t i = 0; i < nargs; i++) {
        uint16_t an = emit_typed_arg(ptys[i], coerced[i], &int_idx, in_gprs ? &int_idx : &fp_idx);
        g_cf.nodes[an].next = is_vas[i] ? vararg_cnt++ : in_gprs ? ARG_NAMED_IN_GPR : 0xFFFFu;
    }
    uint8_t rfl = type_wire_flags(ef->ret_type);
    uint16_t call_w = emit_node(OP_EXTERN_CALL, rfl, (uint8_t)nargs,
                                WIRE_NONE, WIRE_NONE, slot, eid);
    g_cf.nodes[call_w].next = vararg_cnt;
    /* A wide integer result is an address.  On IA-32 the call writes the pair to
     * the hidden result slot and leaves nothing in a register, so the slot is
     * the value; elsewhere the call's own result wire already carries it. */
    ExprVal r = { (g_cf.target_arch == ARCH_X86 && wide != WIRE_NONE) ? wide
                   : quad != WIRE_NONE ? quad : normalize_incoming(call_w, ef->ret_type), ef->ret_type };
    return r;
}

static uint32_t parse_sizeof(void) {
    cf_token_pos++;
    bool compound = is_compound_literal(cf_token_pos);
    if (!compound && peek_kind() == TOK_LPAREN && cf_is_type_start(cf_token_pos + 1)) {
        cf_token_pos++;
        CType ty = cf_parse_type_name();
        expect_tok(TOK_RPAREN, "')' after sizeof");
        return cf_type_size(ty);
    }
    /* File-scope operands use the same expression parser, with scratch storage
     * for the frame bookkeeping of the discarded expression. */
    IPCore *core = s_cur_core;
    if (!core) {
        static IPCore scratch;
        cf_reset_core(&scratch);
        s_cur_core = &scratch;
    }
    unsigned parens = 0;
    if (peek_kind() == TOK_LPAREN && !compound) {
        uint32_t close = paren_group_close(cf_token_pos);
        cf_token_pos++;
        parens++;
        while (close && peek_kind() == TOK_LPAREN && !cf_is_type_start(cf_token_pos + 1) &&
               paren_group_close(cf_token_pos) == close - 1) {
            cf_token_pos++;
            parens++;
            close--;
        }
    }
    /* The operand is parsed speculatively and then discarded, so EVERYTHING
     * it allocated has to be rolled back -- not just the nodes.  Restoring
     * only node_count left s_var_wire[] pointing at a node id that the next
     * emit_node() reused, so `sizeof(a[i++])` made a later read of `i`
     * silently yield an unrelated value (the sizeof constant itself).
     * Same snapshot/restore shape as synth_assign(). */
    uint32_t saved_nodes   = g_cf.node_count;
    uint32_t saved_consts  = g_cf.const_count;
    uint32_t saved_labels  = g_cf.label_count;
    uint16_t saved_locals  = s_cur_core->num_locals;
    uint32_t saved_storage = s_cur_core->local_mem_bytes;
    uint32_t saved_vars = save_var_cache();
    CType ty;
    uint16_t operand = peek_kind();
    if (parens && !paren_group_is_lvalue(cf_token_pos - 1) && !is_compound_literal(cf_token_pos)) {
        ty = synth_expr().type;
    } else if (operand == TOK_STAR || operand == TOK_AMP || operand == TOK_LAND ||
               operand == TOK_PLUS || operand == TOK_MINUS || operand == TOK_BANG ||
               operand == TOK_TILDE || operand == TOK_INC || operand == TOK_DEC ||
               operand == TOK_KW_SIZEOF || operand == TOK_KW_ALIGNOF) {
        ty = synth_unary().type;
    } else {
        LVal lv;
        ExprVal ev = synth_postfix(&lv);
        if (lv.kind == LV_BITFIELD) cf_die((int)cur_line(), "sizeof applied to a bit-field");
        ty = (lv.kind != LV_NONE) ? lv.type : ev.type;
    }
    while (parens--) expect_tok(TOK_RPAREN, "')'");
    g_cf.node_count  = saved_nodes;   /* discard speculative nodes */
    g_cf.const_count = saved_consts;
    g_cf.label_count = saved_labels > s_user_lbl_highwater ? saved_labels : s_user_lbl_highwater;
    s_cur_core->num_locals = saved_locals;
    s_cur_core->local_mem_bytes = saved_storage;
    s_cur_core = core;
    drop_var_cache(saved_vars, true);
    return cf_type_size(ty);
}

static void skip_generic_assoc_expr(void) {
    int depth = 0;
    while (peek_kind() != TOK_EOF) {
        uint16_t tk = peek_kind();
        if (depth == 0 && (tk == TOK_COMMA || tk == TOK_RPAREN)) break;
        if (tk == TOK_LPAREN || tk == TOK_LBRACK || tk == TOK_LBRACE) depth++;
        else if (tk == TOK_RPAREN || tk == TOK_RBRACK || tk == TOK_RBRACE) {
            if (depth > 0) depth--;
        }
        cf_token_pos++;
    }
}

static bool generic_type_match(CType a, CType b) {
    return a.base == b.base && a.ptr_depth == b.ptr_depth && a.fn_sig == b.fn_sig;
}

static ExprVal synth_generic(void) {
    uint32_t line = cur_line();
    cf_token_pos++; /* _Generic */
    expect_tok(TOK_LPAREN, "'(' after _Generic");
    uint32_t saved_nodes = g_cf.node_count;
    ExprVal ctrl = synth_assign();
    g_cf.node_count = saved_nodes; /* controlling expression is not evaluated */
    CType ctype = ctrl.type;
    if (ctype.is_array) {
        ctype.is_array = 0;
        ctype = cf_ptr_to(ctype);
    }
    expect_tok(TOK_COMMA, "',' after _Generic controlling expression");

    int32_t match_pos = -1;
    int32_t default_pos = -1;
    while (peek_kind() != TOK_RPAREN && peek_kind() != TOK_EOF) {
        if (peek_kind() == TOK_KW_DEFAULT) {
            cf_token_pos++;
            expect_tok(TOK_COLON, "':' after default in _Generic");
            if (default_pos < 0) default_pos = (int32_t)cf_token_pos;
            skip_generic_assoc_expr();
        } else {
            CType assoc = cf_parse_type_name();
            expect_tok(TOK_COLON, "':' after type in _Generic");
            if (match_pos < 0 && generic_type_match(ctype, assoc))
                match_pos = (int32_t)cf_token_pos;
            skip_generic_assoc_expr();
        }
        if (peek_kind() == TOK_COMMA) cf_token_pos++;
        else break;
    }
    expect_tok(TOK_RPAREN, "')' after _Generic");
    int32_t chosen = (match_pos >= 0) ? match_pos : default_pos;
    if (chosen < 0) cf_die((int)line, "_Generic: no matching type and no default");
    uint32_t end_pos = cf_token_pos;
    cf_token_pos = (uint32_t)chosen;
    ExprVal res = synth_assign();
    cf_token_pos = end_pos;
    return res;
}

static ExprVal synth_unary(void) {
    CF_CHECK_STACK();
    uint16_t k = peek_kind();

    if (k == TOK_IDENT && tok_is_ident_eq(cur_tok(), CF_STR_LIT("_Generic"))) {
        return synth_generic();
    }

    if (k == TOK_LAND) {
        uint32_t label = parse_label_address();
        return (ExprVal){emit_node(OP_LABEL_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                                  WIRE_NONE, (int32_t)label), cf_ptr_to(make_type(TY_VOID))};
    }

    if (k == TOK_KW_ALIGNOF) {
        ExprVal r = { emit_const_int(parse_alignof()), word_int_type(true) };
        return r;
    }

    /* Cast: (Type)expr */
    if (k == TOK_LPAREN && cf_is_type_start(cf_token_pos + 1)) {
        cf_token_pos++;
        CType target = cf_parse_type_name();
        expect_tok(TOK_RPAREN, "')' after cast");
        if (peek_kind() == TOK_LBRACE)
            return synth_postfix_tail(NULL, synth_compound_literal(target), (ExprVal){0});
        ExprVal v = synth_unary();
        if (target.base == TY_VOID && target.ptr_depth == 0 && target.fn_sig == 0) {
            /* `(void)expr;` discards the value but keeps its side effects. */
            ExprVal r = { emit_const_int(0), make_type(TY_I32) };
            return r;
        }
        ExprVal r = { convert_value(v.wire, v.type, target), target };
        return r;
    }

    if (k == TOK_KW_SIZEOF) {
        ExprVal r = { emit_const_int(parse_sizeof()), word_int_type(true) };
        return r;
    }

    if (k == TOK_PLUS) {
        cf_token_pos++;
        return synth_unary();
    }
    if (k == TOK_MINUS) {
        cf_token_pos++;
        ExprVal v = synth_unary();
        if (ty_is_wide_int(v.type)) {
            uint16_t lo = wide_ld(v.wire, 0), hi = wide_ld(v.wire, 4);
            uint16_t zero = emit_const_int(0);
            uint16_t nlo = emit_node(OP_SUB, FLAG_PURE, 0, zero, lo, WIRE_NONE, 0);
            uint16_t nz  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, lo, zero, WIRE_NONE, 0);
            uint16_t nhi = emit_node(OP_SUB, FLAG_PURE, 0,
                                    emit_node(OP_SUB, FLAG_PURE, 0, zero, hi, WIRE_NONE, 0),
                                    nz, WIRE_NONE, 0);
            return (ExprVal){ wide_make(nlo, nhi), v.type };
        }
        if (ty_is_quad(v.type)) {
            if (cf_uses_x87_quad()) {
                uint16_t slot = quad_result_slot(v.type);
                v.wire = x87_node(X87_NEG, 0, v.wire, WIRE_NONE, slot);
            } else {
                v.wire = quad_libcall("__negtf2", v.type, &v, 1);
            }
            return v;
        }
        if (ty_is_float(v.type)) {
            ExprVal r = { emit_node(OP_FNEG, FLAG_PURE | type_wire_flags(v.type), 0,
                                    v.wire, WIRE_NONE, WIRE_NONE, 0), v.type };
            return r;
        }
        CType rt = (cf_type_size(v.type) < 4) ? make_type(TY_I32) : v.type;
        uint16_t w = emit_node(OP_NEG, FLAG_PURE, 0, v.wire, WIRE_NONE, WIRE_NONE, 0);
        emit_overflow_check(OP_NEG, v.wire, WIRE_NONE, w, rt);
        if (rt.base == TY_U32) w = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        else if (rt.base == TY_I32) w = emit_node(OP_SXTW, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
        ExprVal r = { w, rt };
        return r;
    }
    if (k == TOK_TILDE) {
        cf_token_pos++;
        ExprVal v = synth_unary();
        if (ty_is_quad(v.type)) cf_die((int)cur_line(), "invalid long double operator");
        if (ty_is_wide_int(v.type))
            return (ExprVal){ wide_make(
                emit_node(OP_BITNOT, FLAG_PURE, 0, wide_ld(v.wire, 0), WIRE_NONE, WIRE_NONE, 0),
                emit_node(OP_BITNOT, FLAG_PURE, 0, wide_ld(v.wire, 4), WIRE_NONE, WIRE_NONE, 0)), v.type };
        CType rt = (cf_type_size(v.type) < 4) ? make_type(TY_I32) : v.type;
        uint16_t w = emit_node(OP_BITNOT, FLAG_PURE, 0, v.wire, WIRE_NONE, WIRE_NONE, 0);
        if (rt.base == TY_U32) w = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        else if (rt.base == TY_I32) w = emit_node(OP_SXTW, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
        ExprVal r = { w, rt };
        return r;
    }
    if (k == TOK_BANG) {
        cf_token_pos++;
        ExprVal v = synth_unary();
        if (ty_is_quad(v.type)) v.wire = quad_truth(v.wire);
        if (ty_is_wide_int(v.type)) { v.wire = wide_truth(v.wire); v.type = make_type(TY_I32); }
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
        cf_token_pos++;
        if (peek_kind() == TOK_IDENT) {
            CfStr fname = tok_name(cur_tok());
            /* `&name` is the function's address; `&name(...)` is not -- that is
             * the address of a call result, e.g. Doom-style
             * `&cur_tok()->val`, which is an ordinary member lvalue. */
            bool followed_by_call = (g_cf.tokens[cf_token_pos + 1].kind == TOK_LPAREN);
            if (!followed_by_call && cf_synth_find_local(fname) < 0 && cf_synth_find_symbol(SYM_GLOBAL, fname) < 0) {
                int cid = cf_synth_find_symbol(SYM_CORE, fname);
                if (cid >= 0) {
                    cf_token_pos++;
                    ExprVal r = { emit_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cid),
                                  fn_ptr_type_for_core(cid) };
                    return r;
                }
                int xid = cf_synth_find_symbol(SYM_EXTERN, fname);
                if (xid >= 0 && !g_cf.externs[xid].is_var) {
                    cf_token_pos++;
                    ExprVal r = { emit_node(OP_CORE_ADDR, FLAG_PURE, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, xid),
                                  fn_ptr_type_for_extern(xid) };
                    return r;
                }
            }
        }
        LVal lv = synth_operand_lvalue();
        if (lv.kind == LV_NONE) cf_die((int)cur_line(), "cannot take address of non-lvalue");
        ExprVal r = { lval_address(lv), addr_of_type(lv.type) };
        return r;
    }
    if (k == TOK_STAR) {
        cf_token_pos++;
        ExprVal p = synth_unary();
        if (p.type.fn_sig > 0 && p.type.ptr_depth == 1 && !p.type.is_array) {
            return p; /* A function designator decays back to the same pointer. */
        }
        CType dt = cf_deref_type(p.type);
        if (dt.is_array && !dt.ptr_to_arr) {
            ExprVal r = { p.wire, dt };
            return r;
        }
        LVal lv = { LV_MEM, 0, p.wire, WIRE_NONE, 0, 0, dt };
        return lval_to_rval(lv);
    }
    if (k == TOK_INC || k == TOK_DEC) {
        cf_token_pos++;
        LVal lv = synth_operand_lvalue();
        if (lv.kind == LV_NONE) cf_die((int)cur_line(), "lvalue required for prefix ++/--");
        if (atomic_object(lv.type))
            return atomic_update(lv, (ExprVal){emit_const_int(1), make_type(TY_I32)}, k == TOK_DEC, true);
        if (ty_is_quad(lv.type)) return quad_increment(lv, k == TOK_DEC, true);
        if (ty_is_wide_int(lv.type)) return wide_increment(lv, k == TOK_DEC, true);
        ExprVal old_v = lval_to_rval(lv);
        uint16_t next_w;
        if (ty_is_float(lv.type)) {
            uint16_t one = ty_is_f32(lv.type) ? emit_const_f32(1.0f) : emit_const_f64(0x3FF0000000000000LL);
            next_w = emit_node(k == TOK_INC ? OP_FADD : OP_FSUB, FLAG_PURE | type_wire_flags(lv.type),
                               0, old_v.wire, one, WIRE_NONE, 0);
        } else {
            int64_t step = (lv.type.ptr_depth > 0) ? (int64_t)cf_type_size(cf_deref_type(lv.type)) : 1;
            uint16_t one = emit_const_int(step);
            next_w = emit_node(k == TOK_INC ? OP_ADD : OP_SUB, FLAG_PURE, 0, old_v.wire, one, WIRE_NONE, 0);
            emit_overflow_check(k == TOK_INC ? OP_ADD : OP_SUB, old_v.wire, one, next_w, lv.type);
            if (lv.type.ptr_depth == 0 && lv.type.base != TY_I32 && lv.type.base != TY_I64 && lv.type.base != TY_U64) {
                /* See synth_postfix_tail: the arithmetic result is a native
                 * int, so narrow/zero-extend it from the target word type. */
                next_w = convert_value(next_w, word_int_type(false), lv.type);
            }
        }
        if (lv.kind == LV_FLOP) write_flop((uint16_t)lv.slot, next_w);
        else emit_mem_store(lv, next_w);
        if (lv.kind == LV_BITFIELD) next_w = narrow_bitfield(lv, next_w);
        ExprVal r = { next_w, lv.type };
        return r;
    }

    return synth_postfix(NULL);
}

static ExprVal synth_binary_op(uint16_t op, ExprVal lhs, ExprVal rhs) {
    /* Pointer arithmetic first: on a 32-bit target `ptr + uint64_t` has a
     * wide-int operand, and falling into wide_binary would add the raw index
     * without the element-size scale (f + i became &f + i, not &f + i*4). */
    if ((op == TOK_PLUS || op == TOK_MINUS) && (ty_is_ptr_or_arr(lhs.type) || ty_is_ptr_or_arr(rhs.type))) {
        if (op == TOK_MINUS && ty_is_ptr_or_arr(lhs.type) && ty_is_ptr_or_arr(rhs.type)) {
            uint32_t esz = cf_type_size(cf_deref_type(lhs.type));
            uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, lhs.wire, rhs.wire, WIRE_NONE, 0);
            if (esz > 1) {
                uint16_t c = emit_const_int((int64_t)esz);
                diff = emit_node(OP_SDIV, FLAG_PURE, 0, diff, c, WIRE_NONE, 0);
            }
            ExprVal r = { diff, word_int_type(false) };
            return r;
        }
        ExprVal ptr = ty_is_ptr_or_arr(lhs.type) ? lhs : rhs;
        ExprVal idx = ty_is_ptr_or_arr(lhs.type) ? rhs : lhs;
        uint32_t esz = cf_type_size(cf_deref_type(ptr.type));
        uint16_t iw = coerce_wire(idx.wire, idx.type, word_int_type(true));
        if (esz > 1) {
            uint16_t c = emit_const_int((int64_t)esz);
            iw = emit_node(OP_MUL, FLAG_PURE, 0, iw, c, WIRE_NONE, 0);
        }
        uint16_t w = emit_node(op == TOK_PLUS ? OP_ADD : OP_SUB, FLAG_PURE, 0, ptr.wire, iw, WIRE_NONE, 0);
        ExprVal r = { w, ptr.type };
        return r;
    }
    if (ty_is_quad(lhs.type) || ty_is_quad(rhs.type))
        return quad_binary(op, lhs, rhs);
    if (ty_is_wide_int(lhs.type) || ty_is_wide_int(rhs.type))
        return wide_binary(op, lhs, rhs);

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
        /* Pointers compare in the target's word type: U64 on LP64, but U32 on
         * ILP32 (IA-32), where coercing to U64 turns each operand into an
         * 8-byte pair and the OP_CMP then compares the pair addresses instead
         * of the pointer values. */
        CType ct = (ty_is_ptr_or_arr(lhs.type) || ty_is_ptr_or_arr(rhs.type))
                   ? word_int_type(true) : usual_arith_type(lhs.type, rhs.type);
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
    bool shift = op == TOK_LSHIFT || op == TOK_RSHIFT;
    CType ct = usual_arith_type(lhs.type, rhs.type);
    if (shift) {
        if (s_check_overflow && (!integer_width(lhs.type) || !integer_width(rhs.type)))
            cf_die((int)cur_line(), "shift requires integer operands");
        /* C: shifts use integer promotion on the LEFT operand only; the right
         * (the count) never participates in the result type.  Folding both
         * sides together made `int64 >> uint64` unsigned and emitted a logical
         * shift (zero-fill) for a negative value, which is a miscompile the
         * existing test corpus never reached because its shifts are all
         * constant-folded (found by the shiftdiv fuzzer, seed 3). */
        ct = usual_arith_type(lhs.type, make_type(TY_I32));
    }
    uint16_t lw = coerce_wire(lhs.wire, lhs.type, ct);
    /* Retain the full count and sign-extend signed counts for the unsigned guard. */
    CType count_type = shift && s_check_overflow ? make_type(TY_U64) : ct;
    uint16_t rw = coerce_wire(rhs.wire, rhs.type, count_type);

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
    if (nop == OP_SDIV || nop == OP_SMOD) emit_div_overflow_check(lw, rw, ct);
    if (nop == OP_SDIV || nop == OP_SMOD || nop == OP_UDIV || nop == OP_UMOD)
        emit_div_zero_check(rw);
    if (shift) emit_shift_check(lw, rw, ct, nop == OP_SHL);
    uint16_t w = emit_node(nop, FLAG_PURE, 0, lw, rw, WIRE_NONE, 0);
    set_node_hls_type(w, ct);
    emit_overflow_check(nop, lw, rw, w, ct);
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
    if (ty_is_quad(v.type)) return quad_truth(v.wire);
    if (ty_is_wide_int(v.type)) return wide_truth(v.wire);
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
        cf_token_pos++;

        if (op == TOK_LAND || op == TOK_LOR) {
            /* Short-circuit && / || */
            uint32_t lbl_short = alloc_label();
            uint32_t lbl_end   = alloc_label();
            /* Allocate a temporary Flip-Flop slot? Even cleaner: evaluate via local temp slot */
            if (s_cur_core->num_locals == MAX_LOCALS)
                cf_die((int)cur_line(), "too many locals for &&/||");
            uint16_t tmp_slot = cf_add_core_slot(s_cur_core, (FlopSlot){0});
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

static bool volatile_name(CfStr name) {
    int id = cf_synth_find_local(name);
    if (id >= 0) return s_locals[id].type.volatile_quals != 0;
    id = cf_synth_find_symbol(SYM_GLOBAL, name);
    if (id >= 0) return g_cf.globals[id].type.volatile_quals != 0;
    id = cf_synth_find_symbol(SYM_EXTERN, name);
    return id >= 0 && g_cf.externs[id].is_var && g_cf.externs[id].ret_type.volatile_quals != 0;
}

static bool expr_tokens_are_pure(uint32_t start, uint32_t end) {
    bool has_volatile_types = cf_decl_has_volatile_types();
    for (uint32_t i = start; i < end; i++) {
        uint16_t k = g_cf.tokens[i].kind;
        if (k == TOK_INC || k == TOK_DEC || k == TOK_ASSIGN ||
            (k >= TOK_PLUSEQ && k <= TOK_RSHIFTEQ) ||
            k == TOK_LAND || k == TOK_LOR || k == TOK_LBRACK || k == TOK_ARROW ||
            k == TOK_KW_VOLATILE || (k == TOK_DOT && has_volatile_types)) {
            return false;
        }
        if (k == TOK_STAR) {
            /* Allow binary multiply (preceded by value), reject unary pointer dereference *p */
            if (i == start) return false;
            uint16_t prev = g_cf.tokens[i - 1].kind;
            if (prev != TOK_IDENT && prev != TOK_INT && prev != TOK_FLOAT &&
                prev != TOK_CHAR && (prev != TOK_RPAREN || has_volatile_types)) {
                return false;
            }
        }
        if (k == TOK_IDENT && ((i + 1 < end && g_cf.tokens[i + 1].kind == TOK_LPAREN) ||
                               (has_volatile_types && volatile_name(tok_name(&g_cf.tokens[i]))))) {
            return false;
        }
    }
    return true;
}

static CType merge_volatile_pointee(CType type, CType other) {
    if (type.ptr_depth && type.ptr_depth == other.ptr_depth && other.volatile_quals &&
        cf_volatile_qualified(cf_deref_type(other))) {
        CType pointee = cf_deref_type(type);
        cf_qualify_volatile(&pointee);
        type.volatile_quals = pointee.volatile_quals;
    }
    return type;
}

static ExprVal synth_cond(void) {
    CF_CHECK_STACK();
    ExprVal c = synth_prec(1);
    if (peek_kind() != TOK_QUEST) return c;
    cf_token_pos++;

    /* Scan to find ':' and end of ternary to test if pure -> Branchless OP_MUX! */
    uint32_t t_start = cf_token_pos;
    int depth = 0, qdepth = 0;
    uint32_t colon_pos = 0;
    uint32_t p = cf_token_pos;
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
        CType rt = ty_is_ptr_or_arr(tv.type) ? merge_volatile_pointee(tv.type, fv.type)
                                             : usual_arith_type(tv.type, fv.type);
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

    if (s_cur_core->num_locals == MAX_LOCALS)
        cf_die((int)cur_line(), "too many locals for ternary");
    bool is_fp = ty_is_float(tv.type);
    uint16_t tmp_slot = cf_add_core_slot(s_cur_core, (FlopSlot){
        .is_fp = is_fp, .is_f32 = ty_is_f32(tv.type),
    });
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
                            WIRE_NONE, WIRE_NONE, WIRE_NONE, tmp_slot), merge_volatile_pointee(tv.type, fv.type) };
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

/* An identifier can introduce a read or a call as well as an assignment.
 * Look past its postfix operators before taking the snapshot needed to parse
 * an lvalue. Nested call arguments and subscripts may contain assignments
 * of their own, which are handled by the ordinary expression parser. */
static bool identifier_starts_assignment(uint32_t position) {
    while (position < g_cf.tok_count) {
        uint16_t kind = g_cf.tokens[position].kind;
        switch (kind) {
        case TOK_DOT:
        case TOK_ARROW:
            if (g_cf.tokens[position + 1].kind != TOK_IDENT) return false;
            position += 2;
            break;
        case TOK_LPAREN:
        case TOK_LBRACK: {
            uint16_t close = kind == TOK_LPAREN ? TOK_RPAREN : TOK_RBRACK;
            uint32_t end = token_group_close(position, kind, close);
            if (!end) return false;
            position = end + 1;
            break;
        }
        case TOK_INC:
        case TOK_DEC:
            position++;
            break;
        default:
            return is_assign_op(kind);
        }
    }
    return false;
}

static ExprVal synth_assign(void) {
    CF_CHECK_STACK();
    uint16_t token = peek_kind();
    if (token == TOK_LPAREN) {
        uint32_t close = paren_group_close(cf_token_pos);
        if (!close) return synth_cond();
        uint16_t next = g_cf.tokens[close + 1].kind;
        if (cf_is_type_start(cf_token_pos + 1) ? next != TOK_LBRACE :
            !is_assign_op(next) && next != TOK_LBRACK && next != TOK_DOT &&
            next != TOK_ARROW && next != TOK_LPAREN)
            return synth_cond();
    } else if (token == TOK_IDENT) {
        if (!identifier_starts_assignment(cf_token_pos + 1)) return synth_cond();
    } else if (token != TOK_STAR) {
        return synth_cond();
    }
    /* Speculatively try parsing an lvalue if followed by assignment op */
    uint32_t save_pos   = cf_token_pos;
    uint32_t save_nodes = g_cf.node_count;
    uint32_t save_consts = g_cf.const_count;
    uint32_t save_storage = s_cur_core->local_mem_bytes;
    uint16_t save_locals = s_cur_core->num_locals;
    uint16_t save_int_flops = s_cur_core->num_int_flops;
    uint16_t save_fp_flops = s_cur_core->num_fp_flops;
    uint32_t saved_vars = save_var_cache();

    LVal lv;
    lv.kind = LV_NONE;
    if (token == TOK_STAR) {
        cf_token_pos++;
        ExprVal p = synth_unary();
        if (is_assign_op(peek_kind())) {
            lv.kind      = LV_MEM;
            lv.addr_wire = p.wire;
            lv.idx_wire  = WIRE_NONE;
            lv.offset    = 0;
            lv.scale     = 0;
            lv.type      = cf_deref_type(p.type);
        }
    } else {
        synth_postfix(&lv);
    }

    if (lv.kind != LV_NONE && is_assign_op(peek_kind())) {
        drop_var_cache(saved_vars, false);
        uint16_t aop = peek_kind();
        cf_token_pos++;
        ExprVal rhs = synth_assign();
        if (atomic_object(lv.type) && aop != TOK_ASSIGN) {
            if (aop == TOK_PLUSEQ || aop == TOK_MINUSEQ)
                return atomic_update(lv, rhs, aop == TOK_MINUSEQ, true);
            if (aop == TOK_AMPEQ || aop == TOK_PIPEEQ || aop == TOK_CARETEQ)
                return atomic_bitwise_update(lv, rhs, aop);
            cf_die((int)cur_line(), "unsupported atomic compound assignment");
        }
        if (aop == TOK_ASSIGN && ty_is_struct(lv.type)) {
            uint16_t address = lval_address(lv);
            uint8_t vaux = volatile_mem_aux(lv.type);
            emit_object_copy(address, rhs.wire, cf_type_size(lv.type), vaux, 0);
            ExprVal r = { vaux ? rhs.wire : address, lv.type };
            cf_unqualify_volatile(&r.type);
            return r;
        }
        uint16_t val_w;
        if (aop == TOK_ASSIGN) {
            val_w = convert_value(rhs.wire, rhs.type, lv.type);
        } else {
            ExprVal cur = lval_to_rval(lv);
            ExprVal res = synth_binary_op(compound_to_binop(aop), cur, rhs);
            val_w = convert_value(res.wire, res.type, lv.type);
        }
        if (lv.kind == LV_FLOP) write_flop((uint16_t)lv.slot, val_w);
        else emit_mem_store(lv, val_w);
        if (lv.kind == LV_BITFIELD) val_w = narrow_bitfield(lv, val_w);
        ExprVal r = { val_w, lv.type };
        return r;
    }

    /* Rollback and parse conditional expression */
    cf_token_pos            = save_pos;
    g_cf.node_count  = save_nodes;
    g_cf.const_count = save_consts;
    s_cur_core->local_mem_bytes = save_storage;
    s_cur_core->num_locals = save_locals;
    s_cur_core->num_int_flops = save_int_flops;
    s_cur_core->num_fp_flops = save_fp_flops;
    drop_var_cache(saved_vars, true);
    return synth_cond();
}

static ExprVal synth_expr(void) {
    ExprVal v = synth_assign();
    while (peek_kind() == TOK_COMMA) {
        cf_token_pos++;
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
        int li = cf_synth_find_local(name);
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
static uint32_t parse_glob_init_into(uint32_t data_off, CType *ty, bool standalone);

static void emit_zero_stack_bytes(uint32_t stack_off, uint32_t sz) {
    uint16_t base = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                              WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)stack_off);
    if (cf_bulk_mem_ok() && sz > 64) {
        emit_node(OP_MEM_BLOCK, 0, 0, base, WIRE_NONE, WIRE_NONE, (int32_t)sz);
        return;
    }
    if (cf_batches_object_ir() && sz > 4) {
        emit_node(OP_MEM_BLOCK, 0, 0, base, WIRE_NONE, WIRE_NONE, (int32_t)sz);
        return;
    }
    uint16_t z = emit_const_int(0);
    uint32_t off = 0;
    if (!cf_target_ilp32()) {
        while (off + 8 <= sz) {
            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), base, WIRE_NONE, z, (int32_t)off);
            off += 8;
        }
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


static bool is_init_array(CType type) {
    return type.is_array && !type.ptr_to_arr;
}

typedef struct {
    CType type;
    uint32_t offset;
    uint32_t next;
} InitFrame;

#define INIT_MAX_FRAMES 64

typedef struct {
    InitFrame *frames;   /* INIT_MAX_FRAMES of them */
    unsigned depth;
    uint32_t count;
    bool allow_flexible;
} InitCursor;

/* Frames for the cursors of the initializers being parsed, one block per
 * cursor, innermost first.  Nested initializers recurse, so the blocks are
 * kept off the stack, and spare ones are reused. */
typedef struct InitFrameBlock {
    struct InitFrameBlock *next;
    InitFrame frames[INIT_MAX_FRAMES];
} InitFrameBlock;

static InitFrameBlock *s_init_blocks, *s_spare_init_blocks;

static InitCursor open_init_cursor(CType type, uint32_t offset) {
    InitFrameBlock *block = s_spare_init_blocks;
    if (block) {
        s_spare_init_blocks = block->next;
    } else {
        block = malloc(sizeof(*block));
        if (!block) cf_die((int)cur_line(), "cannot allocate initializer state");
    }
    block->next = s_init_blocks;
    s_init_blocks = block;
    block->frames[0] = (InitFrame){type, offset, 0};
    return (InitCursor){.frames = block->frames, .depth = 1};
}

static void close_init_cursor(void) {
    InitFrameBlock *block = s_init_blocks;
    s_init_blocks = block->next;
    block->next = s_spare_init_blocks;
    s_spare_init_blocks = block;
}

static void close_all_init_cursors(void) {
    while (s_init_blocks) close_init_cursor();
}

typedef struct {
    CType type;
    uint32_t offset;
    uint32_t repeat;
    uint32_t stride;
    const StructField *field;
} InitSlot;

static InitSlot init_array_slot(InitCursor *cursor, uint32_t lo, uint32_t hi) {
    InitFrame *frame = &cursor->frames[cursor->depth - 1];
    if (!is_init_array(frame->type)) cf_die((int)cur_line(), "index designator requires an array");
    if (hi == UINT32_MAX || (frame->type.array_len && hi >= frame->type.array_len))
        cf_die((int)cur_line(), "excess elements in array initializer");
    CType type = cf_deref_type(frame->type);
    uint32_t size = cf_type_size(type);
    if ((uint64_t)(hi + 1) * size + frame->offset > UINT32_MAX)
        cf_die((int)cur_line(), "array initializer offset is too large");
    frame->next = hi + 1;
    if (cursor->depth == 1 && frame->next > cursor->count) cursor->count = frame->next;
    return (InitSlot){type, frame->offset + lo * size, hi - lo, size, NULL};
}

static InitSlot init_field_slot(InitCursor *cursor, const StructDef *record, uint32_t index) {
    InitFrame *frame = &cursor->frames[cursor->depth - 1];
    const StructField *field = &record->fields[index];
    frame->next = record->is_union ? record->num_fields : index + 1;
    if (is_init_array(field->type) && !field->type.array_len &&
        (!cursor->allow_flexible || cursor->depth != 1))
        cf_die((int)cur_line(), "cannot initialize a flexible array member");
    return (InitSlot){field->type, frame->offset + field->offset, 0, 0, field};
}

static void init_enter(InitCursor *cursor, InitSlot slot) {
    if (cursor->depth == INIT_MAX_FRAMES)
        cf_die((int)cur_line(), "too many nested initializer designators");
    cursor->frames[cursor->depth++] = (InitFrame){slot.type, slot.offset, 0};
}

static InitSlot init_field_designator(InitCursor *cursor, CfStr name) {
    for (;;) {
        InitFrame *frame = &cursor->frames[cursor->depth - 1];
        if (!ty_is_struct(frame->type)) cf_die((int)cur_line(), "field designator requires a struct or union");
        const StructDef *record = type_record(frame->type);
        RecordMember member = require_field(record, name);
        InitSlot slot = init_field_slot(cursor, record, member.index);
        if (slot.field == member.field) return slot;
        init_enter(cursor, slot);
    }
}

static InitSlot init_designated_slot(InitCursor *cursor) {
    cursor->depth = 1;
    for (;;) {
        InitSlot slot;
        if (peek_kind() == TOK_DOT) {
            cf_token_pos++;
            if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected field name after '.'");
            slot = init_field_designator(cursor, tok_name(cur_tok()));
            cf_token_pos++;
        } else {
            cf_token_pos++;
            int64_t lo = cf_parse_const_expr(), hi = lo;
            if (peek_kind() == TOK_ELLIPSIS) {
                cf_token_pos++;
                hi = cf_parse_const_expr();
            }
            expect_tok(TOK_RBRACK, "']' in array designator");
            if (lo < 0) cf_die((int)cur_line(), "negative array designator [%lld]", (long long)lo);
            if (hi < lo || hi >= UINT32_MAX)
                cf_die((int)cur_line(), "invalid array designator range [%lld ... %lld]",
                       (long long)lo, (long long)hi);
            slot = init_array_slot(cursor, (uint32_t)lo, (uint32_t)hi);
        }
        if (peek_kind() != TOK_DOT && peek_kind() != TOK_LBRACK) {
            expect_tok(TOK_ASSIGN, "'=' after initializer designator");
            return slot;
        }
        if (slot.repeat) cf_die((int)cur_line(), "an array range must end the initializer designator");
        init_enter(cursor, slot);
    }
}

static InitSlot init_next_slot(InitCursor *cursor) {
    if (peek_kind() == TOK_DOT || peek_kind() == TOK_LBRACK) return init_designated_slot(cursor);
    for (;;) {
        InitFrame *frame = &cursor->frames[cursor->depth - 1];
        if (is_init_array(frame->type)) {
            uint32_t len = frame->type.array_len;
            if (!len || frame->next < len) return init_array_slot(cursor, frame->next, frame->next);
            if (cursor->depth == 1) cf_die((int)cur_line(), "excess elements in array initializer");
        } else {
            const StructDef *record = type_record(frame->type);
            uint32_t index = frame->next;
            while (index < record->num_fields && record->fields[index].bit_size &&
                   !record->fields[index].name.len) index++;
            if (index < record->num_fields) return init_field_slot(cursor, record, index);
            if (cursor->depth == 1) cf_die((int)cur_line(), "excess elements in struct initializer");
        }
        cursor->depth--;
    }
}

/* A string literal initializing an array of its element size. */
static const Token *array_init_string(CType type) {
    const Token *string = cur_tok() + (peek_kind() == TOK_LBRACE);
    if (!is_init_array(type) || type.ptr_depth || type.inner_shape || !is_string_token(string)) return NULL;
    CType element = cf_array_element(type);
    if (ty_is_ptr_or_arr(element)) return NULL;
    switch (element.base) {
    case TY_I8: case TY_U8: case TY_I16: case TY_U16: case TY_I32: case TY_U32:
        return cf_type_size(element) == cf_type_size(string_element_type(string)) ? string : NULL;
    default:
        return NULL;
    }
}

static void consume_array_init_string(const Token *string) {
    bool braced = string != cur_tok();
    cf_token_pos += braced ? 2 : 1;
    if (braced) {
        if (peek_kind() == TOK_COMMA) cf_token_pos++;
        expect_tok(TOK_RBRACE, "'}' after string initializer");
    }
}

static InitSlot init_elide_braces(InitCursor *cursor, InitSlot slot, CType value) {
    while (is_init_array(slot.type) || ty_is_struct(slot.type)) {
        if (array_init_string(slot.type) || (ty_is_struct(value) && value.base == slot.type.base &&
                                        ty_is_struct(slot.type)))
            break;
        if (slot.repeat) cf_die((int)cur_line(), "an aggregate range initializer requires braces");
        init_enter(cursor, slot);
        slot = init_next_slot(cursor);
    }
    return slot;
}

static ExprVal synth_scalar_initializer(void) {
    bool braced = peek_kind() == TOK_LBRACE;
    if (braced) cf_token_pos++;
    ExprVal value = synth_assign();
    if (braced) {
        if (peek_kind() == TOK_COMMA) cf_token_pos++;
        expect_tok(TOK_RBRACE, "'}' after scalar initializer");
    }
    return value;
}

static void parse_local_aggregate(uint32_t off, CType type) {
    CF_CHECK_STACK();
    uint16_t base = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
    const Token *string = array_init_string(type);
    if (string) {
        consume_array_init_string(string);
        CType element = cf_array_element(type);
        uint32_t count = string->len + 1u, unit = cf_type_size(element);
        LVal lv = {LV_MEM, 0, base, WIRE_NONE, 0, 0, element};
        for (uint32_t i = 0; i < count && i < type.array_len; i++, lv.offset += (int32_t)unit)
            emit_mem_store(lv, emit_const_int(string_unit(string, i)));
        return;
    }
    InitCursor cursor = open_init_cursor(type, off);
    expect_tok(TOK_LBRACE, "'{' in aggregate initializer");
    while (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
        InitSlot slot = init_next_slot(&cursor);
        bool braces = peek_kind() == TOK_LBRACE;
        bool aggregate = is_init_array(slot.type) || ty_is_struct(slot.type);
        ExprVal value = {0};
        if (!braces && peek_kind() == TOK_STR) slot = init_elide_braces(&cursor, slot, make_type(TY_VOID));
        if (!array_init_string(slot.type) && !(braces && aggregate)) {
            value = synth_scalar_initializer();
            if (!braces) slot = init_elide_braces(&cursor, slot, value.type);
        }
        uint32_t size = cf_type_size(slot.type);
        LVal lv = slot.field ? member_lval(slot.field, base)
                             : (LVal){LV_MEM, 0, base, WIRE_NONE, 0, 0, slot.type};
        lv.offset = (int32_t)(slot.offset - off);
        if ((braces && aggregate) || array_init_string(slot.type)) {
            emit_zero_stack_bytes(slot.offset, size);
            parse_local_aggregate(slot.offset, slot.type);
        } else {
            if (ty_is_struct(slot.type)) emit_struct_copy(lval_address(lv), value.wire, size);
            else emit_mem_store(lv, convert_value(value.wire, value.type, slot.type));
        }
        if (slot.repeat) {
            uint16_t source = lval_address(lv);
            for (uint32_t i = 0; i < slot.repeat; i++) {
                lv.offset += (int32_t)slot.stride;
                emit_struct_copy(lval_address(lv), source, size);
            }
        }
        if (peek_kind() != TOK_COMMA) break;
        cf_token_pos++;
    }
    expect_tok(TOK_RBRACE, "'}'");
    close_init_cursor();
}

/* During array sizing, an unbraced expression may initialize a whole record
 * or its first scalar member. Parse its type and discard the generated IR. */
static CType initializer_value_type(void) {
    IPCore saved_core = *s_cur_core;
    uint32_t nodes = g_cf.node_count, constants = g_cf.const_count, labels = g_cf.label_count;
    uint32_t saved_vars = save_var_cache();
    CType result = synth_assign().type;
    /* The probe may have grown the slot buffer. Only its new slots are discarded. */
    saved_core.slots = s_cur_core->slots;
    saved_core.slot_capacity = s_cur_core->slot_capacity;
    *s_cur_core = saved_core;
    g_cf.node_count = nodes;
    g_cf.const_count = constants;
    g_cf.label_count = labels > s_user_lbl_highwater ? labels : s_user_lbl_highwater;
    drop_var_cache(saved_vars, true);
    return result;
}

/* Size an unsized array before reserving storage. The cursor accounts for
 * explicit indices and continuation within a designated nested subobject. */
static uint32_t count_brace_elements(CType type) {
    InitCursor cursor = open_init_cursor(type, 0);
    uint32_t saved = cf_token_pos++;
    while (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
        InitSlot slot = init_next_slot(&cursor);
        if (peek_kind() == TOK_STR) {
            init_elide_braces(&cursor, slot, make_type(TY_VOID));
        } else if (peek_kind() != TOK_LBRACE && (is_init_array(slot.type) || ty_is_struct(slot.type))) {
            CType value = initializer_value_type();
            init_elide_braces(&cursor, slot, value);
        }
        uint32_t depth = 0;
        while (peek_kind() != TOK_EOF) {
            uint16_t k = peek_kind();
            if (!depth && (k == TOK_COMMA || k == TOK_RBRACE)) break;
            if (k == TOK_LPAREN || k == TOK_LBRACK || k == TOK_LBRACE) depth++;
            else if (k == TOK_RPAREN || k == TOK_RBRACK || k == TOK_RBRACE) {
                if (!depth) cf_die((int)cur_line(), "unbalanced array initializer");
                depth--;
            }
            cf_token_pos++;
        }
        if (peek_kind() != TOK_COMMA) break;
        cf_token_pos++;
    }
    cf_token_pos = saved;
    close_init_cursor();
    return cursor.count;
}

static uint32_t object_alignment(CType type, uint8_t requested) {
    uint32_t align = cf_type_align(type);
    return align > requested ? align : requested;
}

static uint32_t reserve_local_storage(CType type, uint8_t requested) {
    uint32_t align = object_alignment(type, requested);
    uint32_t off = (s_cur_core->local_mem_bytes + align - 1) & ~(align - 1);
    s_cur_core->local_mem_bytes = off + cf_type_size(type);
    return off;
}

/* Large arrays of constant scalars or flat records can be copied from one
 * literal. Keep the scan conservative so dynamic or nested initializers
 * retain the normal run-time evaluation and sequencing. */
static bool can_pack_array_initializer(void) {
    unsigned depth = 1;
    for (uint32_t i = cf_token_pos + 1; i < g_cf.tok_count; i++) {
        const Token *t = &g_cf.tokens[i];
        switch (t->kind) {
        case TOK_LBRACE:
            if (++depth > 2) return false;
            break;
        case TOK_RBRACE:
            if (!--depth) return true;
            break;
        case TOK_INT: case TOK_CHAR: case TOK_KW_TRUE: case TOK_KW_FALSE:
        case TOK_KW_INT: case TOK_KW_LONG: case TOK_KW_SHORT: case TOK_KW_CHAR:
        case TOK_KW_UNSIGNED: case TOK_KW_SIGNED:
        case TOK_PLUS: case TOK_MINUS: case TOK_COMMA: case TOK_LPAREN: case TOK_RPAREN:
            break;
        case TOK_DOT:
        case TOK_ASSIGN:
            if (depth != 2) return false;
            break;
        case TOK_IDENT: {
            if (g_cf.tokens[i - 1].kind == TOK_DOT) break;
            if (g_cf.tokens[i - 1].kind == TOK_LPAREN &&
                g_cf.tokens[i + 1].kind == TOK_RPAREN && cf_is_type_start(i)) break;
            CfStr name = tok_name(t);
            if (cf_synth_find_local(name) >= 0 || cf_synth_find_symbol(SYM_ENUM, name) < 0 ||
                g_cf.tokens[i + 1].kind == TOK_LPAREN) return false;
            break;
        }
        default:
            return false;
        }
    }
    return false;
}

static void init_local_aggregate(uint32_t off, CType type) {
    uint32_t size = cf_type_size(type);
    if (cf_batches_object_ir() && g_cf.allow_buffer_growth && is_init_array(type) &&
        size >= 512 && size <= DATA_ARENA_SIZE && peek_kind() == TOK_LBRACE &&
        can_pack_array_initializer()) {
        uint32_t first = g_cf.global_init_count;
        parse_glob_init_into(0, &type, false);
        uint32_t offset = cf_reserve_literal(size);
        unsigned char *data = (unsigned char *)g_cf.str_pool + offset;
        memset(data, 0, size);
        for (uint32_t i = first; i < g_cf.global_init_count; i++) {
            const GlobalInit *init = &g_cf.global_inits[i];
            uint32_t width = cf_mem_width(init->mem_kind);
            if (init->data_off > size || width > size - init->data_off ||
                (init->sym_kind != INIT_VALUE && init->sym_kind != INIT_MASKED_BYTE))
                cf_die((int)cur_line(), "invalid constant array initializer");
            unsigned char *bytes = data + init->data_off;
            if (init->sym_kind == INIT_MASKED_BYTE) {
                *bytes = (uint8_t)((*bytes & ~init->sym_id) | init->val);
            } else {
                for (uint32_t b = 0; b < width; b++)
                    bytes[b] = (uint8_t)((uint64_t)init->val >> (b * 8));
            }
        }
        g_cf.global_init_count = first;
        uint16_t dest = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                  WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
        uint16_t src = emit_node(OP_STR_ADDR, FLAG_PURE, 0,
                                 WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)offset);
        emit_struct_copy(dest, src, size);
        return;
    }
    emit_zero_stack_bytes(off, size);
    parse_local_aggregate(off, type);
}

static LVal synth_compound_literal(CType type) {
    if (is_init_array(type) && !type.array_len) {
        const Token *string = array_init_string(type);
        type.array_len = string ? (uint32_t)string->len + 1u : count_brace_elements(type);
    }
    uint32_t off = reserve_local_storage(type, 0);
    uint16_t addr = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                              WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
    LVal lv = { LV_MEM, 0, addr, WIRE_NONE, 0, 0, type };
    if (type.is_array || ty_is_struct(type)) {
        init_local_aggregate(off, type);
    } else {
        ExprVal value = synth_scalar_initializer();
        emit_mem_store(lv, convert_value(value.wire, value.type, type));
    }
    return lv;
}

static void add_local_var(CfStr name, CType ty, bool has_init, uint8_t alignment) {
    /* `T a[] = {...}` / `char a[] = "..."`: the declarator has no length, so
     * take it from the initializer before deciding how much stack to reserve. */
    if (has_init && ty.is_array && ty.array_len == 0) {
        const Token *string = array_init_string(ty);
        if (string) ty.array_len = (uint32_t)string->len + 1u;
        else if (peek_kind() == TOK_LBRACE) ty.array_len = count_brace_elements(ty);
    }

    LocalVar *v = push_local(name);
    v->type        = ty;
    v->global_idx  = -1;

    bool stack_needed = alignment || ty.is_array || ty_is_struct(ty) ||
                        atomic_object(ty) || cf_volatile_qualified(ty) || ty_is_quad(ty) ||
                        ty_is_wide_int(ty) || is_escaped_name(name);
    if (stack_needed) {
        v->on_stack  = 1;
        v->stack_off = reserve_local_storage(ty, alignment);
    } else {
        if (s_cur_core->num_locals == MAX_LOCALS) cf_die((int)cur_line(), "Flip-Flop slot overflow");
        bool is_fp = ty_is_float(ty);
        uint16_t slot = cf_add_core_slot(s_cur_core, (FlopSlot){
            .is_fp = is_fp, .is_f32 = ty_is_f32(ty),
        });
        cf_flop_count(s_cur_core, is_fp);
        v->on_stack = 0;
        v->slot     = slot;
        s_var_wire[slot]  = WIRE_NONE;
        s_var_dirty[slot] = 0;
    }

    if (has_init) {
        if ((peek_kind() == TOK_LBRACE && (ty.is_array || ty_is_struct(ty))) || array_init_string(ty)) {
            init_local_aggregate(v->stack_off, ty);
        } else {
            ExprVal iv = synth_scalar_initializer();
            if (v->on_stack) {
                uint16_t base = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                          WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)v->stack_off);
                if (ty_is_struct(ty)) {
                    emit_object_copy(base, iv.wire, cf_type_size(ty), volatile_mem_aux(ty), 0);
                } else {
                    uint16_t w = convert_value(iv.wire, iv.type, ty);
                    LVal lv = { LV_MEM, 0, base, WIRE_NONE, 0, 0, ty };
                    emit_mem_store(lv, w);
                }
            } else {
                uint16_t w = convert_value(iv.wire, iv.type, ty);
                write_flop(v->slot, w);
            }
        }
    }
}


static void merge_function_nullability(FnNullability *dst, const FnNullability *src) {
    for (unsigned i = 0; i < CF_PARAM_WORDS; i++)
        dst->nonnull_params[i] |= src->nonnull_params[i];
    dst->returns_nonnull |= src->returns_nonnull;
}

static FnNullability function_nullability(FnSig sig, const DeclAttributes *attrs) {
    FnNullability result = {
        .returns_nonnull = sig.ret_type.ptr_depth && attrs->nullability.returns_nonnull,
    };
    bool has_param_contract = attrs->nonnull_all;
    for (unsigned w = 0; w < CF_PARAM_WORDS; w++)
        has_param_contract |= attrs->nullability.nonnull_params[w] != 0;
    if (!has_param_contract) return result;
    for (unsigned i = 0; i < sig.num_params; i++) {
        if (!g_cf.param_types[sig.param_offset + i].ptr_depth) continue;
        uint64_t bit = UINT64_C(1) << (i % 64);
        if (attrs->nonnull_all || (attrs->nullability.nonnull_params[i / 64] & bit))
            result.nonnull_params[i / 64] |= bit;
    }
    return result;
}

/* Register (or refresh) an extern *object*: `extern int x;`.  Its address
 * comes from dlsym at run time (or from the link symbol table), and uses of the
 * name load/store at the object's real type. */
static void register_extern_var(CfStr name, CType ty, DeclAttributes attrs) {
    int eid = cf_synth_find_symbol(SYM_EXTERN, name);
    bool seen = eid >= 0;
    if (!seen) {
        if (g_cf.extern_count >= MAX_EXTERNS) cf_die((int)cur_line(), "too many externs");
        eid = (int)g_cf.extern_count++;
        memset(&g_cf.externs[eid], 0, sizeof(g_cf.externs[eid]));
        cf_str_terminate(g_cf.externs[eid].name, name);
        sym_index_add(SYM_EXTERN, eid, name);
    }
    ExternFn *symbol = &g_cf.externs[eid];
    int gid = cf_synth_find_symbol(SYM_GLOBAL, name);
    if (seen && !symbol->is_var)
        cf_die((int)cur_line(), "redefinition of '%.*s' as a different kind of symbol",
               CF_STR_FMT(name));
    /* Virtual-header declarations are deliberately overridable, so only a
     * real object definition is checked for a conflicting type. */
    if (gid >= 0 && !cf_type_compatible(g_cf.globals[gid].type, ty))
        cf_die((int)cur_line(), "conflicting types for '%.*s'", CF_STR_FMT(name));
    if ((symbol->is_var && symbol->thread_local != attrs.thread_local) ||
        (gid >= 0 && g_cf.globals[gid].thread_local != attrs.thread_local))
        cf_die((int)cur_line(), "conflicting thread storage for '%.*s'", CF_STR_FMT(name));
    symbol->is_var = 1;
    symbol->ret_type = ty;
    symbol->weak |= attrs.weak;
    symbol->thread_local = attrs.thread_local;
    symbol->visibility = cf_merge_visibility(symbol->visibility, attrs.visibility);
    if (gid >= 0) g_cf.globals[gid].weak |= attrs.weak;
}

static void synth_local_decl(void) {
    bool is_stat = false;
    bool is_ext  = false;
    DeclAttributes common = {0};
    CType base = cf_parse_type_spec_attrs(&is_ext, &is_stat, &common);
    if (common.thread_local && !is_ext)
        cf_die((int)cur_line(), "local thread-local definitions are unsupported");
    if (peek_kind() == TOK_SEMI) {
        cf_token_pos++;   /* enum { ... }; / struct S { ... }; declares no object */
        return;
    }
    for (;;) {
        DeclAttributes attrs = common;
        CType ty = base;
        cf_parse_pointer_stars(&ty);
        CfStr name;
        if (is_fn_ptr_declarator()) {
            CType fpt;
            cf_try_parse_fn_ptr_decl(ty, &name, &fpt, NULL);
            ty = fpt;
            if (!name.len) cf_die((int)cur_line(), "expected variable name");
        } else {
            if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected variable name");
            name = tok_name(cur_tok());
            cf_token_pos++;
            parse_attributes(&attrs);
            if (is_ext && peek_kind() != TOK_LPAREN && !is_function_type(ty)) {
                /* `extern int x;` at block scope declares an object that lives
                 * somewhere else.  It must NOT become a fresh local: Doom's
                 * `RunTic` has `extern boolean advancedemo;` and an
                 * uninitialised local there restarted the demo every tic.
                 * Arrays are common here too (`extern int forwardmove[2];`). */
                for (;;) {
                    cf_parse_array_dimensions(&ty, false);
                    parse_attributes(&attrs);
                    register_extern_var(name, ty, attrs);
                    if (peek_kind() != TOK_COMMA) break;
                    cf_token_pos++;
                    ty = base;
                    attrs = common;
                    cf_parse_pointer_stars(&ty);
                    if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected extern name");
                    name = tok_name(cur_tok());
                    cf_token_pos++;
                }
                expect_tok(TOK_SEMI, "';' after extern declaration");
                return;
            }
        }
        /* Block-scope function prototype: `extern void f(void);` or a
         * plain `void f(void);`. A declaration, not an object -- register
         * it in the extern table so calls resolve by name. */
        if (peek_kind() == TOK_LPAREN || is_function_type(ty)) {
            if (s_check_span_declarations) s_object_span_mutates_decls = true;
            FnSig sig = cf_parse_fn_parameters(ty, NULL);
            parse_attributes(&attrs);
            expect_tok(TOK_SEMI, "';' after extern declaration");
            int eid = cf_synth_find_symbol(SYM_EXTERN, name);
            if (eid < 0) {
                if (g_cf.extern_count >= MAX_EXTERNS) cf_die((int)cur_line(), "too many externs");
                eid = (int)g_cf.extern_count++;
                memset(&g_cf.externs[eid], 0, sizeof(g_cf.externs[eid]));
                cf_str_terminate(g_cf.externs[eid].name, name);
                sym_index_add(SYM_EXTERN, eid, name);
            }
            if (attrs.thread_local)
                cf_die((int)cur_line(), "_Thread_local requires an object declaration");
            g_cf.externs[eid].weak |= attrs.weak;
            g_cf.externs[eid].ret_type   = sig.ret_type;
            g_cf.externs[eid].param_offset = sig.param_offset;
            g_cf.externs[eid].num_params = sig.num_params;
            g_cf.externs[eid].is_variadic = sig.is_variadic;
            g_cf.externs[eid].visibility = cf_merge_visibility(g_cf.externs[eid].visibility, attrs.visibility);
            FnNullability nullability = function_nullability(sig, &attrs);
            merge_function_nullability(&g_cf.externs[eid].nullability, &nullability);
            if (attrs.no_inline) {
                int cid = cf_synth_find_symbol(SYM_CORE, name);
                if (cid >= 0) g_cf.cores[cid].no_inline = true;
            }
            return;
        }
        cf_parse_array_dimensions(&ty, false);
        /* A binding declared in this block may not be declared again;
         * a binding from an enclosing block may be shadowed. */
        if (local_redefined_in_scope(name))
            cf_die((int)cur_line(), "redefinition of '%.*s'", CF_STR_FMT(name));
        parse_attributes(&attrs);
        if (attrs.packed)
            cf_die((int)cur_line(), "packed attribute must be applied to a struct, union or field");
        bool has_init = false;
        if (peek_kind() == TOK_ASSIGN) {
            cf_token_pos++;
            has_init = true;
        }
        if (is_stat) {
            if (g_cf.global_count >= MAX_GLOBALS) cf_die((int)cur_line(), "too many static/global variables");
            int gi = (int)g_cf.global_count++;
            GlobalVar *gv = &g_cf.globals[gi];
            memset(gv, 0, sizeof(*gv));
            gv->is_static = 1;
            gv->has_init = has_init;
            snprintf(gv->name, sizeof(gv->name), "__sl_%u_%.*s",
                     s_static_local_seq++, CF_STR_FMT(name));
            sym_index_add(SYM_GLOBAL, gi, cf_str_cstr(gv->name));
            uint32_t al = object_alignment(ty, attrs.alignment);
            gv->alignment = (uint8_t)al;
            g_cf.data_used = (g_cf.data_used + al - 1) & ~(al - 1);
            gv->data_off = g_cf.data_used;
            LocalVar *lv = push_local(name);
            memset(lv, 0, sizeof(*lv));
            lv->type        = ty;
            lv->global_idx  = (int16_t)gi;
            gv->type = ty;
            gv->byte_size = has_init ? parse_glob_init_into(gv->data_off, &ty, true) : cf_type_size(ty);
            lv->type = gv->type = ty;
            if (gv->byte_size > DATA_ARENA_SIZE - g_cf.data_used)
                cf_die((int)cur_line(), "global data arena overflow");
            g_cf.data_used += gv->byte_size;
        } else {
            add_local_var(name, ty, has_init, attrs.alignment);
        }
        if (peek_kind() == TOK_COMMA) { cf_token_pos++; continue; }
        break;
    }
    expect_tok(TOK_SEMI, "';' after declaration");
}

static void synth_block_in_scope(ExprVal *value, bool same_scope) {
    expect_tok(TOK_LBRACE, "'{'");
    uint32_t prev_locals = s_local_count;
    uint32_t prev_scope = s_scope_current;
    uint32_t prev_type_scope = cf_synth_scope_enter();
    if (!same_scope) s_scope_current = ++s_scope_next;
    ExprVal empty = {WIRE_NONE, make_type(TY_VOID)};
    if (value) *value = empty;
    while (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
        if (value) *value = empty;
        if (cf_is_static_assert()) {
            cf_parse_static_assert();
        } else if (peek_kind() == TOK_KW_TYPEDEF) {
            cf_parse_typedef_decl();
        } else if (cf_is_type_start(cf_token_pos)) {
            synth_local_decl();
        } else {
            synth_stmt_value(value);
        }
    }
    expect_tok(TOK_RBRACE, "'}'");
    flush_dirty_flops();
    s_local_count = prev_locals;
    s_scope_current = prev_scope;
    cf_synth_scope_leave(prev_type_scope);
}

static void synth_block(ExprVal *value) {
    synth_block_in_scope(value, false);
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
                                   bool *has_branch, bool *has_call, bool *has_decl, bool *has_jump) {
    *has_nested = *has_ctrl = *has_cont = *has_branch = *has_call = *has_decl = false;
    *has_jump = false;
    for (uint32_t p = start; p < end; p++) {
        uint16_t tk = g_cf.tokens[p].kind;
        if (tk == TOK_KW_FOR || tk == TOK_KW_WHILE || tk == TOK_KW_DO || tk == TOK_KW_SWITCH) {
            *has_nested = true;
        } else if (tk == TOK_KW_GOTO || tk == TOK_KW_CASE || tk == TOK_KW_DEFAULT ||
                   (tk == TOK_IDENT && g_cf.tokens[p + 1].kind == TOK_COLON)) {
            /* An enclosing switch can jump directly to a label in the loop. */
            *has_jump = true;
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
        } else if (cf_is_type_start(p)) {
            *has_decl = true;
        }
    }
}

static bool is_unroll_int_var(const LocalVar *lv) {
    return lv && !lv->on_stack && lv->type.ptr_depth == 0 && !lv->type.is_array &&
           (lv->type.base == TY_I32 || lv->type.base == TY_I64);
}

/* Current compile-time value of a local, when its Flip-Flop wire is already a
 * folded OP_CONST.  This is what makes `for (j = i + 1; j < 3; j++)` unrollable:
 * while the enclosing loop is being unrolled, `i` is a literal, so the inner
 * loop has a constant trip count too -- and only then do the `px[j]` indices
 * become constants, which is the precondition for pass_sroa to promote the
 * array to Flip-Flops instead of leaving it in the stack frame. */
static bool slot_const_value(uint16_t slot, int64_t *out) {
    if (slot >= MAX_LOCALS) return false;
    uint16_t w = s_var_wire[slot];
    if (w == WIRE_NONE || w >= g_cf.node_count) return false;
    const Node *n = &g_cf.nodes[w];
    if (n->op != OP_CONST || (n->flags & FLAG_FLOAT) || n->imm < 0) return false;
    *out = g_cf.consts[n->imm];
    return true;
}

static int alloc_temp_int_slot(void) {
    if (s_cur_core->num_locals == MAX_LOCALS) cf_die((int)cur_line(), "too many locals");
    uint16_t sl = cf_add_core_slot(s_cur_core, (FlopSlot){0});
    cf_flop_count(s_cur_core, 0);
    return sl;
}

static int alloc_temp_vec_slot(void) {
    if (s_cur_core->num_locals == MAX_LOCALS) cf_die((int)cur_line(), "too many locals");
    uint16_t sl = cf_add_core_slot(s_cur_core, (FlopSlot){.is_fp = 1, .is_vec = 1});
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
 *   V7. 16B/32B-per-iter 2-term FMA:   dst[i] += x[i]*s1 (+|-) y[i]*s2;
 *                                      dst[i] += (x[i] (+|-) y[i]) * s;
 *   V6b. 32B/iter shifted max/min:     dst[i] = max(c + src[i-k], cmp[i]);
 *                                      c and k are loop-invariant scalars.
 * Includes runtime overlap checks and exact 1x scalar remainder loops.
 *
 * Step width is chosen by simd_step_elems(): long and runtime bounds keep the
 * 32B/64B step, while a short constant trip count shrinks to one 16-byte vector
 * so the loop enters the vector body at all and the scalar tail covers the odd
 * element.  Note that this does *not* pay for the 3-element arrays of an N-body
 * integrator: a 3-trip loop only yields 1.5 vector iterations, and because
 * addressing is already folded into each scalar load/store, the saved accesses
 * are outweighed by the pointer and induction-variable setup.  Closing that gap
 * needs the arrays register-resident in paired vector slots, not a wider step.
 * ============================================================================ */
typedef struct {
    bool    is_glob;
    bool    on_stack;
    int     id;       /* local slot, stack offset, or global idx */
    uint16_t base_ty;
    uint8_t elem_sz;
    uint8_t elem_sh;
    uint8_t vec_kind;
    uint8_t lanes;
} SimdArr;

static bool resolve_simd_arr(CfStr name, const LocalVar *iv_loc,
                             const LocalVar *bound_loc, SimdArr *out) {
    CType ty;
    int li = cf_synth_find_local(name);
    if (li >= 0) {
        LocalVar *lv = &s_locals[li];
        if (lv == iv_loc || lv == bound_loc) return false;
        ty = lv->type;
        if (!lv->on_stack && ty.ptr_depth == 1 && !ty.is_array) {
            out->is_glob = false; out->on_stack = false; out->id = lv->slot;
        } else if (lv->on_stack && ty.is_array && ty.ptr_depth == 0 && ty.inner_shape == 0) {
            out->is_glob = false; out->on_stack = true; out->id = (int)lv->stack_off;
        } else {
            return false;
        }
    } else {
        int gi = cf_synth_find_symbol(SYM_GLOBAL, name);
        if (gi < 0) return false;
        ty = g_cf.globals[gi].type;
        if (!ty.is_array || ty.ptr_depth != 0 || ty.inner_shape != 0) return false;
        out->is_glob = true; out->on_stack = false; out->id = gi;
    }
    if (ty.volatile_quals) return false;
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

/* Elements consumed per vector iteration.  The SIMD templates default to
 * 2 chunks of 16 bytes (32B/iter) or 4 chunks (64B/iter) so that long trips
 * amortise the loop overhead.  A short counted loop - e.g. the 3-element
 * position/velocity updates of an N-body integrator - can never satisfy
 * `iv < bound - (step-1)` at those widths, so it falls straight through to the
 * scalar remainder and is never vectorised at all.  When the trip count is a
 * small known constant, shrink the step to a single 16-byte vector (one
 * VEC_F64x2 / VEC_F32x4 register) so one vector iteration runs and the exact
 * scalar tail covers the odd element.  Long and runtime bounds are unchanged. */
static int simd_step_elems(bool bound_is_const, int64_t bound_c, uint8_t lanes, int chunks) {
    if (bound_is_const && bound_c > 0 && bound_c < (int64_t)lanes * chunks) return (int)lanes;
    return (int)lanes * chunks;
}

/* Loop-invariant scalar that may be broadcast into a vector: a plain local of
 * exactly the array's element type (no widening/narrowing), not the loop
 * induction variable or its bound. */
static bool simd_scalar_local(CfStr name, const LocalVar *iv_loc, const LocalVar *bound_loc,
                              uint16_t want_base, LocalVar **out) {
    int i = cf_synth_find_local(name);
    if (i < 0) return false;
    LocalVar *lv = &s_locals[i];
    if (lv->on_stack || lv->type.ptr_depth != 0 || lv->type.is_array) return false;
    if (lv == iv_loc || lv == bound_loc) return false;
    if (lv->type.base != want_base) return false;
    *out = lv;
    return true;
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

static void emit_simd_tail_loop_stmts(uint32_t body_pos, int stmts, LocalVar *iv_loc,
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
    cf_token_pos = body_pos;
    for (int st = 0; st < stmts; st++) synth_stmt();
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

static void emit_simd_tail_loop(uint32_t body_pos, LocalVar *iv_loc,
                                bool bound_is_const, int64_t bound_c, LocalVar *bound_loc,
                                uint32_t lbl_rem_check, uint32_t lbl_end) {
    emit_simd_tail_loop_stmts(body_pos, 1, iv_loc, bound_is_const, bound_c, bound_loc,
                             lbl_rem_check, lbl_end);
}

/* --- V8: 16B/iter SIMD masked blit ----------------------------------------
 *   *dst = *src ? *src : *dst;   (or  ? mask :)
 *   src += ss;  dst += sd;
 * Both pointers walk with runtime steps; the vector body runs only while the
 * steps are exactly +1 (hflip's -1 falls back to the scalar tail) and while
 * dst does not overlap src from above.  The ternary becomes a lane mask:
 *   m = (src == 0) per byte,  out = m ? dst : src   (or  m ? dst : maskvec)
 * which is VCEQ + a couple of bitwise selects. */
static bool blit_tok(uint32_t *p, uint32_t end, uint16_t kind) {
    if (*p >= end || g_cf.tokens[*p].kind != kind) return false;
    (*p)++;
    return true;
}
static bool blit_ident(uint32_t *p, uint32_t end, CfStr *out) {
    if (*p >= end || g_cf.tokens[*p].kind != TOK_IDENT) return false;
    *out = tok_name(&g_cf.tokens[*p]);
    (*p)++;
    return true;
}

static bool try_synth_simd_blit(uint32_t in_s, uint32_t in_e, uint32_t body_pos,
                               LocalVar *iv_loc,
                               bool bound_is_const, int64_t bound_c, LocalVar *bound_loc) {
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    if (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) return false;
    if (g_cf.target_arch == ARCH_X64 && (g_cf.cli_flags & CLI_BARE_METAL)) return false;
    if (s_cur_core->num_locals + 10 >= MAX_LOCALS) return false;
    if (g_cf.node_count + 1024 >= MAX_NODES) return false;

    uint32_t p = in_s;
    CfStr pd_name, ps_name, val_name = {0}, ss_name, sd_name;
    bool mask_mode = false;

    if (!blit_tok(&p, in_e, TOK_STAR) || !blit_ident(&p, in_e, &pd_name) ||
        !blit_tok(&p, in_e, TOK_ASSIGN) || !blit_tok(&p, in_e, TOK_STAR) ||
        !blit_ident(&p, in_e, &ps_name) || !blit_tok(&p, in_e, TOK_QUEST))
        return false;
    if (p < in_e && g_cf.tokens[p].kind == TOK_STAR) {
        /* *src ? *src : *dst */
        CfStr again;
        p++;
        if (!blit_ident(&p, in_e, &again) || !cf_str_eq(again, ps_name)) return false;
    } else {
        /* *src ? mask : *dst */
        if (!blit_ident(&p, in_e, &val_name)) return false;
        mask_mode = true;
    }
    CfStr pd_again;
    if (!blit_tok(&p, in_e, TOK_COLON) || !blit_tok(&p, in_e, TOK_STAR) ||
        !blit_ident(&p, in_e, &pd_again) || !cf_str_eq(pd_again, pd_name) ||
        !blit_tok(&p, in_e, TOK_SEMI))
        return false;

    CfStr ps_again;
    if (!blit_ident(&p, in_e, &ps_again) || !cf_str_eq(ps_again, ps_name) ||
        !blit_tok(&p, in_e, TOK_PLUSEQ) || !blit_ident(&p, in_e, &ss_name) ||
        !blit_tok(&p, in_e, TOK_SEMI))
        return false;
    CfStr pd_again2;
    if (!blit_ident(&p, in_e, &pd_again2) || !cf_str_eq(pd_again2, pd_name) ||
        !blit_tok(&p, in_e, TOK_PLUSEQ) || !blit_ident(&p, in_e, &sd_name) ||
        !blit_tok(&p, in_e, TOK_SEMI))
        return false;
    if (p != in_e) return false;

    SimdArr dst, src;
    if (!resolve_simd_arr(pd_name, iv_loc, bound_loc, &dst) ||
        !resolve_simd_arr(ps_name, iv_loc, bound_loc, &src))
        return false;
    if (dst.is_glob || src.is_glob || dst.on_stack || src.on_stack) return false;
    if (dst.vec_kind != VEC_I8x16 || src.vec_kind != VEC_I8x16) return false;

    int ssi = cf_synth_find_local(ss_name), sdi = cf_synth_find_local(sd_name);
    if (ssi < 0 || sdi < 0) return false;
    LocalVar *ssl = &s_locals[ssi], *sdl = &s_locals[sdi];
    if (ssl->on_stack || ssl->type.ptr_depth != 0 || ssl->type.is_array) return false;
    if (sdl->on_stack || sdl->type.ptr_depth != 0 || sdl->type.is_array) return false;

    uint16_t mask_slot = 0;
    if (mask_mode) {
        int mi = cf_synth_find_local(val_name);
        if (mi < 0) return false;
        LocalVar *ml = &s_locals[mi];
        if (ml->on_stack || ml->type.ptr_depth != 0 || ml->type.is_array) return false;
        mask_slot = ml->slot;
    }

    int cur_end = alloc_temp_int_slot();
    int vec_slot = mask_mode ? alloc_temp_vec_slot() : 0;
    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

    flush_dirty_flops();

    uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
    uint16_t k15 = emit_const_int(15);
    uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, k15, WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, 0, 0, lim, WIRE_NONE, WIRE_NONE, (int32_t)cur_end);
    if (mask_mode) {
        uint16_t mw = read_flop(mask_slot);
        uint16_t mv = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_I8x16,
                                mw, WIRE_NONE, WIRE_NONE, 0);
        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, mv, WIRE_NONE, WIRE_NONE, (int32_t)vec_slot);
    }

    /* Steps must be exactly +1: the vector body walks forward by 16. */
    uint16_t ss = read_flop(ssl->slot);
    uint16_t sd = read_flop(sdl->slot);
    uint16_t k1 = emit_const_int(1);
    uint16_t cs = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, ss, k1, WIRE_NONE, 0);
    uint16_t cd = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, sd, k1, WIRE_NONE, 0);
    uint16_t bad = emit_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, cs, cd, WIRE_NONE, 0);
    flush_dirty_flops();
    emit_node(OP_BRNZ, 0, 0, bad, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

    emit_simd_alias_guard(read_flop(dst.id), read_flop(src.id), 16, lbl_rem_check);

    uint16_t iv0 = read_flop(iv_loc->slot);
    uint16_t c0 = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
    flush_dirty_flops();
    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

    flush_and_invalidate_flops();
    emit_label(lbl_vec);
    {
        uint16_t sp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)src.id);
        uint16_t dp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)dst.id);
        uint16_t vs = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, sp, WIRE_NONE, WIRE_NONE, 0);
        uint16_t vd = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, dp, WIRE_NONE, WIRE_NONE, 0);
        uint16_t m  = emit_node(OP_VCMPEQZ, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, vs, WIRE_NONE, WIRE_NONE, 0);
        uint16_t sel;
        if (mask_mode) {
            uint16_t mv = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)vec_slot);
            uint16_t t0 = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 2, vd, mv, WIRE_NONE, 0);
            uint16_t t1 = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 0, t0, m, WIRE_NONE, 0);
            sel = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 2, mv, t1, WIRE_NONE, 0);
        } else {
            uint16_t t0 = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 0, m, vd, WIRE_NONE, 0);
            sel = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 1, vs, t0, WIRE_NONE, 0);
        }
        emit_node(OP_VSTORE, 0, VEC_I8x16, dp, WIRE_NONE, sel, 0);

        uint16_t k16 = emit_const_int(16);
        uint16_t nsp = emit_node(OP_ADD, FLAG_PURE, 0, sp, k16, WIRE_NONE, 0);
        uint16_t ndp = emit_node(OP_ADD, FLAG_PURE, 0, dp, k16, WIRE_NONE, 0);
        emit_node(OP_FFLOP_WR, 0, 0, nsp, WIRE_NONE, WIRE_NONE, (int32_t)src.id);
        emit_node(OP_FFLOP_WR, 0, 0, ndp, WIRE_NONE, WIRE_NONE, (int32_t)dst.id);

        uint16_t ivr = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)iv_loc->slot);
        uint16_t niv = emit_node(OP_ADD, FLAG_PURE, 0, ivr, k16, WIRE_NONE, 0);
        emit_node(OP_FFLOP_WR, 0, 0, niv, WIRE_NONE, WIRE_NONE, (int32_t)iv_loc->slot);
        uint16_t ep = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cur_end);
        uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, niv, ep, WIRE_NONE, 0);
        emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
    }
    flush_and_invalidate_flops();
    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc,
                        lbl_rem_check, lbl_end);
    return true;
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
    uint32_t scope;           /* type/enumerator scope enclosing the loop */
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
    int eid = cf_synth_find_symbol(SYM_EXTERN, name);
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
    ef->param_offset = cf_reserve_param_types(ef->num_params);
    CType *params = g_cf.param_types + ef->param_offset;
    params[0] = make_type(TY_I64);            /* body code pointer */
    params[1] = make_type(TY_I32);            /* nchunks */
    params[2] = cf_ptr_to(make_type(TY_VOID));  /* ctx pointer */
    params[3] = make_type(TY_I64);            /* trip estimate */
    ef->resolved_addr  = NULL;
    return eid;
}

static uint8_t par_mem_kind(CType t) {
    if (t.ptr_depth > 0 || t.is_array) return cf_target_ilp32() ? MEM_U32 : MEM_I64;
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
            if (cf_synth_find_symbol(SYM_GLOBAL, nm) >= 0) return true;
        }
    }
    return false;
}

static bool par_body_callees_pure(uint32_t s, uint32_t e) {
    for (uint32_t p = s; p + 1 < e; p++) {
        if (g_cf.tokens[p].kind != TOK_IDENT) continue;
        if (g_cf.tokens[p + 1].kind != TOK_LPAREN) continue;
        CfStr nm = tok_name(&g_cf.tokens[p]);
        int cid = cf_synth_find_symbol(SYM_CORE, nm);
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
    ps->scope = s_current_scope;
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
        ps->bound_name = s_local_names[bound_loc - s_locals];
        if (!par_add_capture(ps, ps->bound_name, bound_loc->type, false)) return false;
    }

    /* ---- Capture scan: every outer local the body touches must be captured
     *      read-only, or be a pure reduction target. ---- */
    for (uint32_t p = body_pos; p < body_end; p++) {
        if (g_cf.tokens[p].kind != TOK_IDENT) continue;
        CfStr nm = tok_name(&g_cf.tokens[p]);
        if (cf_str_eq(nm, iv_name)) continue;
        if (par_decls_name(body_pos, body_end, nm)) continue;   /* body-local */
        int li = cf_synth_find_local(nm);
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
    cf_reset_core(pc);
    snprintf(pc->name, sizeof(pc->name), "__cf_par_%u", s_par_site_count);
    sym_index_add(SYM_CORE, cid, cf_str_cstr(pc->name));
    pc->ret_type   = make_type(TY_I64);
    pc->num_params = 3;
    pc->param_offset = cf_reserve_param_types(pc->num_params);
    CType *params = g_cf.param_types + pc->param_offset;
    params[0] = make_type(TY_I64);
    params[1] = make_type(TY_I64);
    params[2] = cf_ptr_to(make_type(TY_VOID));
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
        int li = cf_synth_find_local(c->name);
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
    emit_node(OP_EXTERN_CALL, 0, 4, WIRE_NONE, WIRE_NONE, WIRE_NONE, eid);

    /* ---- Fold the per-chunk partials back into the reduction ---- */
    if (ps->red_cap >= 0) {
        ParCap *rc = &ps->caps[ps->red_cap];
        int li = cf_synth_find_local(rc->name);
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
        write_flop(iv_slot, coerce_wire(ivk, word_int_type(false), iv_loc->type));
        cf_token_pos = body_pos;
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
        write_flop(iv_slot, coerce_wire(nxt, word_int_type(false), iv_loc->type));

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
        cf_token_pos = body_pos;
        synth_stmt();
    }
    {
        uint16_t cur = read_flop(iv_slot);
        uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, cur, emit_const_int(step_c), WIRE_NONE, 0);
        write_flop(iv_slot, coerce_wire(nxt, word_int_type(false), iv_loc->type));
        flush_dirty_flops();
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_tail);
    }
    emit_label(lbl_end);
    flush_and_invalidate_flops();

    s_cur_core->par_unrolled    = (uint8_t)nlanes;
    s_cur_core->par_unroll_start = node_lo;
    s_cur_core->par_unroll_end   = g_cf.node_count;
    cf_token_pos = body_end;
    return true;
}

/* Escaped-local prescan for an outlined body. Conservative: any `&ident` makes
 * that local stack-resident, which is always correct (only slower). Pass B's
 * prescan_escaped_locals() is bounded by the function braces, which do not exist
 * around an arbitrary loop body, so the range is explicit here. */
static void par_prescan_escaped(uint32_t s, uint32_t e) {
    reset_escaped_names();
    for (uint32_t p = s; p + 1 < e; p++) {
        if (g_cf.tokens[p].kind != TOK_AMP) continue;
        /* `&x` and the macro-friendly `&(x)` / `&((x))`.  A false positive
         * here only forces the local to stack storage, so no cast/binary
         * disambiguation is needed. */
        uint32_t q = p + 1, open = 0;
        while (q < e && g_cf.tokens[q].kind == TOK_LPAREN) { open++; q++; }
        if (q >= e || g_cf.tokens[q].kind != TOK_IDENT) continue;
        bool wrapped = true;
        for (uint32_t k = 0; k < open; k++) {
            if (q + 1 + k >= e || g_cf.tokens[q + 1 + k].kind != TOK_RPAREN) {
                wrapped = false;
                break;
            }
        }
        if (wrapped) record_escaped_name(tok_name(&g_cf.tokens[q]));
    }
}

/* Append one local to the outlined core (params and captures are locals here). */
static LocalVar *par_new_local(CfStr name, CType ty) {
    if (s_cur_core->num_locals >= MAX_LOCALS) cf_die(0, "parallel region: too many flip-flops");
    bool is_fp = ty_is_float(ty);
    uint16_t slot = cf_add_core_slot(s_cur_core, (FlopSlot){
        .is_fp = is_fp, .is_f32 = ty_is_f32(ty),
    });
    cf_flop_count(s_cur_core, is_fp);
    LocalVar *lv = push_local(name);
    memset(lv, 0, sizeof(*lv));
    lv->type       = ty;
    lv->slot       = slot;
    lv->on_stack   = 0;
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
        s_scope_next     = 0;
        s_scope_current  = 0;
        s_loop_sp        = 0;
        s_user_lbl_count = s_user_lbl_highwater = 0;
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
        write_flop(iv_slot, coerce_wire(i0, word_int_type(false), ps->iv_type));
        flush_and_invalidate_flops();

        /* bound wire: constant, or the captured local */
        int bi = ps->bound_is_const ? -1 : cf_synth_find_local(ps->bound_name);

        uint32_t lbl_top  = alloc_label();
        uint32_t lbl_step = alloc_label();
        uint32_t lbl_end  = alloc_label();

        uint16_t iv0, bw0;
        iv0 = read_flop(iv_slot);
        bw0 = ps->bound_is_const ? emit_const_int(ps->bound_c) : read_flop(s_locals[bi].slot);
        uint16_t c0 = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, bw0, WIRE_NONE, 0);
        flush_dirty_flops();
        emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
        flush_and_invalidate_flops();
        emit_label(lbl_top);

        uint32_t prev_locals = s_local_count;
        s_break_lbl[s_loop_sp]      = lbl_end;
        s_cont_lbl[s_loop_sp]       = lbl_step;
        s_loop_is_switch[s_loop_sp] = 0;
        s_loop_sp++;
        cf_token_pos = ps->body_pos;
        uint32_t prev_type_scope = s_current_scope;
        s_current_scope = ps->scope;
        s_in_par_synth = true;
        synth_stmt();
        s_in_par_synth = false;
        s_current_scope = prev_type_scope;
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
        write_flop(iv_slot, coerce_wire(ivn, word_int_type(false), ps->iv_type));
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
                int li = cf_synth_find_local(rc->name);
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

/* Split a two-statement body at the first top-level ';'.  Returns the start of
 * the second statement, or 0 when the body is not exactly two statements. */
static uint32_t simd_split_pair2(uint32_t in_s, uint32_t in_e) {
    int depth = 0;
    for (uint32_t k = in_s; k < in_e; k++) {
        uint16_t kind = g_cf.tokens[k].kind;
        if (kind == TOK_LPAREN || kind == TOK_LBRACE || kind == TOK_LBRACK) depth++;
        else if (kind == TOK_RPAREN || kind == TOK_RBRACE || kind == TOK_RBRACK) depth--;
        else if (kind == TOK_SEMI && depth == 0) {
            if (k + 1 < in_e && g_cf.tokens[in_e - 1].kind == TOK_SEMI)
                return k + 1;
            return 0;
        }
    }
    return 0;
}

static bool try_synth_simd_for_impl(uint32_t in_s, uint32_t in_e, uint32_t body_pos,
                               CfStr iv_name, LocalVar *iv_loc,
                               bool bound_is_const, int64_t bound_c, LocalVar *bound_loc) {
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    /* The SIMD templates emit their own arithmetic, which would bypass the
     * per-operation overflow checks; keep those loops scalar when enabled. */
    if (s_check_overflow) return false;
    if (g_cf.target_arch == ARCH_RV64) return false; /* RV64IMAFD baseline: scalar/unrolled path */
    if (g_cf.target_arch == ARCH_XTENSA || g_cf.target_arch == ARCH_Z80 ||
        g_cf.target_arch == ARCH_6502 || g_cf.target_arch == ARCH_M68K ||
        g_cf.target_arch == ARCH_I8086 || g_cf.target_arch == ARCH_PDP11 ||
        g_cf.target_arch == ARCH_X86)
        return false; /* no 128-bit SIMD on these targets */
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
            if (in_len == 7 && g_cf.tokens[in_s + 5].kind == TOK_INT) {
                iv_c = g_cf.tokens[in_s + 5].val; fp_c = (double)iv_c; ok_val = true;
            } else if (in_len == 7 && g_cf.tokens[in_s + 5].kind == TOK_MINUS &&
                       g_cf.tokens[in_s + 6].kind == TOK_INT) {
                iv_c = -g_cf.tokens[in_s + 6].val; fp_c = (double)iv_c; ok_val = true;
            } else if (in_len == 7 && g_cf.tokens[in_s + 5].kind == TOK_FLOAT && is_fp_arr) {
                memcpy(&fp_c, &g_cf.tokens[in_s + 5].val, 8); ok_val = true;
            } else if (in_len == 7 && g_cf.tokens[in_s + 5].kind == TOK_IDENT) {
                n1 = tok_name(&g_cf.tokens[in_s + 5]);
                int vi = cf_synth_find_local(n1);
                if (vi >= 0 && !s_locals[vi].on_stack && s_locals[vi].type.ptr_depth == 0 &&
                    !s_locals[vi].type.is_array && &s_locals[vi] != iv_loc && &s_locals[vi] != bound_loc) {
                    vloc = &s_locals[vi];
                    if (is_fp_arr == ty_is_float(vloc->type)) ok_val = true;
                }
            }
            if (ok_val) {
                int step_e = simd_step_elems(bound_is_const, bound_c, dst.lanes, 4);
                int chunks = step_e / dst.lanes;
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
                    for (int u = 0; u < chunks; u++) {
                        emit_node(OP_VSTORE, 0, dst.vec_kind, cp, WIRE_NONE, vv, u * 16);
                    }
                    uint16_t kstp = emit_const_int(chunks * 16);
                    uint16_t np  = emit_node(OP_ADD, FLAG_PURE, 0, cp, kstp, WIRE_NONE, 0);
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
            int step_e = simd_step_elems(bound_is_const, bound_c, dst.lanes, 4);
            int chunks = step_e / dst.lanes;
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
                emit_simd_alias_guard(db, sb, chunks * 16, lbl_rem_check);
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
                for (int u = 0; u < chunks; u++) {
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
                uint16_t kstp = emit_const_int(chunks * 16);
                uint16_t ndp = emit_node(OP_ADD, FLAG_PURE, 0, dp, kstp, WIRE_NONE, 0);
                uint16_t nsp = emit_node(OP_ADD, FLAG_PURE, 0, sp, kstp, WIRE_NONE, 0);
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
        int ai = cf_synth_find_local(n2);
        if (ai >= 0 && !s_locals[ai].on_stack && ty_is_float(s_locals[ai].type) &&
            resolve_simd_arr(n0, iv_loc, bound_loc, &y_arr) &&
            resolve_simd_arr(n1, iv_loc, bound_loc, &x_arr) &&
            y_arr.base_ty == x_arr.base_ty &&
            (y_arr.base_ty == TY_F32 || y_arr.base_ty == TY_F64)) {
            int step_e = simd_step_elems(bound_is_const, bound_c, y_arr.lanes, 2);
            int chunks = step_e / y_arr.lanes;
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
                emit_simd_alias_guard(yb, xb, chunks * 16, lbl_rem_check);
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
                for (int u = 0; u < chunks; u++) {
                    int32_t off = u * 16;
                    uint16_t vx = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, y_arr.vec_kind, xp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vy = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, y_arr.vec_kind, yp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vr = emit_node(OP_VFMA,  FLAG_PURE | FLAG_FLOAT, y_arr.vec_kind, vav, vx, vy, 0);
                    emit_node(OP_VSTORE, 0, y_arr.vec_kind, yp, WIRE_NONE, vr, off);
                }
                uint16_t k32 = emit_const_int(chunks * 16);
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
            int ai = cf_synth_find_local(n2);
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
                /* u8 sums widen each 16-byte load into u32 lanes (OP_VPADAL),
                 * so a byte lane never overflows.  The x64 SWAR path is kept:
                 * its allocator has no register outside every pool to use as
                 * scratch, unlike ARM64's v8-v15. */
                else if (a_arr.base_ty == TY_U8 && !is_dot &&
                         g_cf.target_arch == ARCH_ARM64 && !(g_cf.cli_flags & CLI_VERILOG) &&
                         (acc_loc->type.base == TY_I32 || acc_loc->type.base == TY_U32 ||
                          acc_loc->type.base == TY_I64 || acc_loc->type.base == TY_U64))
                    ok_red = true;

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
                    bool u8_sum = (a_arr.base_ty == TY_U8);
                    /* Byte sums accumulate in 32-bit lanes after widening. */
                    uint8_t acc_kind = u8_sum ? VEC_I32x4 : a_arr.vec_kind;
                    uint16_t z_sc = is_fp ? (a_arr.base_ty == TY_F32 ? emit_const_f32(0.0f) : emit_const_f64(0))
                                          : emit_const_int(0);
                    uint16_t vz   = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, acc_kind, z_sc, WIRE_NONE, WIRE_NONE, 0);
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
                        } else if (u8_sum) {
                            ac0 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, ac0, a0, WIRE_NONE, 0);
                            ac1 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, ac1, a1, WIRE_NONE, 0);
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
                        uint16_t vsm = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, acc_kind, ac0, ac1, WIRE_NONE, 0);
                        uint8_t  hfl = FLAG_PURE | (is_fp ? (FLAG_FLOAT | (a_arr.base_ty == TY_F32 ? FLAG_F32 : 0)) : 0);
                        uint16_t hsm = emit_node(OP_VHSUM, hfl, acc_kind, vsm, WIRE_NONE, WIRE_NONE, 0);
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

    /* --- V9: 32B/iter byte scan: sum += a[iv]; hits += (a[iv] == K); --------
     * Two reductions share one loaded 16-byte vector:
     *   sum  widens the bytes with OP_VPADAL (u8 -> u32 lanes, no overflow);
     *   hits turns the bytes into an all-ones mask (xor with the splatted key,
     *        compare to zero) and widens that too.  A mask byte is 0xFF, so the
     *        accumulated total counts 255 per match and one exact /255 at the
     *        end recovers the hit count.
     * ARM64 only, since OP_VPADAL lowers there. */
    if (g_cf.target_arch == ARCH_ARM64 && in_len == 18 &&
        g_cf.tokens[in_s].kind == TOK_IDENT &&
        g_cf.tokens[in_s + 1].kind == TOK_PLUSEQ &&
        tok_is_arr_iv(in_s + 2, iv_name, &n0) &&
        g_cf.tokens[in_s + 7].kind == TOK_IDENT &&
        g_cf.tokens[in_s + 8].kind == TOK_PLUSEQ &&
        g_cf.tokens[in_s + 9].kind == TOK_LPAREN &&
        tok_is_arr_iv(in_s + 10, iv_name, &n1) && cf_str_eq(n0, n1) &&
        g_cf.tokens[in_s + 14].kind == TOK_EQ &&
        (g_cf.tokens[in_s + 15].kind == TOK_INT || g_cf.tokens[in_s + 15].kind == TOK_CHAR) &&
        g_cf.tokens[in_s + 16].kind == TOK_RPAREN &&
        g_cf.tokens[in_s + 17].kind == TOK_SEMI) {
        CfStr sum_name = tok_name(&g_cf.tokens[in_s]);
        CfStr cnt_name = tok_name(&g_cf.tokens[in_s + 7]);
        int64_t key = g_cf.tokens[in_s + 15].val;
        int ai = cf_synth_find_local(sum_name);
        int ci = cf_synth_find_local(cnt_name);
        SimdArr a_arr;
        if (key >= 0 && key <= 255 && ai >= 0 && ci >= 0 && ai != ci &&
            resolve_simd_arr(n0, iv_loc, bound_loc, &a_arr) && a_arr.base_ty == TY_U8) {
            LocalVar *sum_loc = &s_locals[ai], *cnt_loc = &s_locals[ci];
            bool sum_int = sum_loc->type.ptr_depth == 0 && !sum_loc->type.is_array &&
                           (sum_loc->type.base == TY_I32 || sum_loc->type.base == TY_U32 ||
                            sum_loc->type.base == TY_I64 || sum_loc->type.base == TY_U64);
            bool cnt_int = cnt_loc->type.ptr_depth == 0 && !cnt_loc->type.is_array &&
                           (cnt_loc->type.base == TY_I32 || cnt_loc->type.base == TY_U32 ||
                            cnt_loc->type.base == TY_I64 || cnt_loc->type.base == TY_U64);
            if (!sum_loc->on_stack && !cnt_loc->on_stack && sum_int && cnt_int &&
                sum_loc != iv_loc && sum_loc != bound_loc &&
                cnt_loc != iv_loc && cnt_loc != bound_loc) {
                int step_e = a_arr.lanes * 2; /* 32 bytes/iter */
                int p0_slot = alloc_temp_int_slot();
                int e_slot  = alloc_temp_int_slot();
                int va0_sl = alloc_temp_vec_slot(), va1_sl = alloc_temp_vec_slot();
                int vc0_sl = alloc_temp_vec_slot(), vk_sl  = alloc_temp_vec_slot();
                uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

                uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                uint16_t kst = emit_const_int(step_e - 1);
                uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
                uint16_t iv0 = read_flop(iv_loc->slot);
                uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
                flush_dirty_flops();
                emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                uint16_t z32 = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_I32x4,
                                         emit_const_int(0), WIRE_NONE, WIRE_NONE, 0);
                uint16_t kv  = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_I8x16,
                                         emit_const_int(key), WIRE_NONE, WIRE_NONE, 0);
                uint16_t ab  = emit_simd_arr_base(&a_arr);
                uint16_t siv = emit_simd_scaled_iv(iv0, a_arr.elem_sh);
                uint16_t slm = emit_simd_scaled_iv(lim, a_arr.elem_sh);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, z32, WIRE_NONE, WIRE_NONE, va0_sl);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, z32, WIRE_NONE, WIRE_NONE, va1_sl);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, z32, WIRE_NONE, WIRE_NONE, vc0_sl);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, kv,  WIRE_NONE, WIRE_NONE, vk_sl);
                emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ab, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p0_slot);
                emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ab, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
                flush_and_invalidate_flops();

                emit_label(lbl_vec);
                {
                    uint16_t p0  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                    uint16_t ac0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va0_sl);
                    uint16_t ac1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va1_sl);
                    uint16_t cc0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vc0_sl);
                    uint16_t ksv = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vk_sl);
                    uint16_t a0  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, p0, WIRE_NONE, WIRE_NONE, 0);
                    uint16_t a1  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, p0, WIRE_NONE, WIRE_NONE, 16);
                    ac0 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, ac0, a0, WIRE_NONE, 0);
                    ac1 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, ac1, a1, WIRE_NONE, 0);
                    uint16_t x0 = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 2, a0, ksv, WIRE_NONE, 0);
                    uint16_t x1 = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 2, a1, ksv, WIRE_NONE, 0);
                    uint16_t m0 = emit_node(OP_VCMPEQZ, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, x0, WIRE_NONE, WIRE_NONE, 0);
                    uint16_t m1 = emit_node(OP_VCMPEQZ, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, x1, WIRE_NONE, WIRE_NONE, 0);
                    cc0 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, cc0, m0, WIRE_NONE, 0);
                    cc0 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, cc0, m1, WIRE_NONE, 0);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac0, WIRE_NONE, WIRE_NONE, va0_sl);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac1, WIRE_NONE, WIRE_NONE, va1_sl);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, cc0, WIRE_NONE, WIRE_NONE, vc0_sl);
                    uint16_t k32 = emit_const_int(32);
                    uint16_t np0 = emit_node(OP_ADD, FLAG_PURE, 0, p0, k32, WIRE_NONE, 0);
                    emit_node(OP_FFLOP_WR, 0, 0, np0, WIRE_NONE, WIRE_NONE, p0_slot);
                    uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                    uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, np0, ep, WIRE_NONE, 0);
                    emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
                }
                flush_and_invalidate_flops();
                {
                    uint16_t ac0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va0_sl);
                    uint16_t ac1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va1_sl);
                    uint16_t vsm = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_I32x4, ac0, ac1, WIRE_NONE, 0);
                    uint16_t hsm = emit_node(OP_VHSUM, FLAG_PURE, VEC_I32x4, vsm, WIRE_NONE, WIRE_NONE, 0);
                    uint16_t cur = read_flop(sum_loc->slot);
                    uint16_t na  = emit_node(OP_ADD, FLAG_PURE, 0, cur, hsm, WIRE_NONE, 0);
                    if (sum_loc->type.base == TY_I32)
                        na = emit_node(OP_SXTW, FLAG_PURE, 0, na, WIRE_NONE, WIRE_NONE, 0);
                    write_flop(sum_loc->slot, na);

                    uint16_t cc0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vc0_sl);
                    uint16_t hc  = emit_node(OP_VHSUM, FLAG_PURE, VEC_I32x4, cc0, WIRE_NONE, WIRE_NONE, 0);
                    /* Each match contributed 0xFF per byte; the total is 255x. */
                    uint16_t hits = emit_node(OP_UDIV, FLAG_PURE | FLAG_NONNEG, 0, hc,
                                              emit_const_int(255), WIRE_NONE, 0);
                    uint16_t curc = read_flop(cnt_loc->slot);
                    uint16_t nc   = emit_node(OP_ADD, FLAG_PURE, 0, curc, hits, WIRE_NONE, 0);
                    if (cnt_loc->type.base == TY_I32)
                        nc = emit_node(OP_SXTW, FLAG_PURE, 0, nc, WIRE_NONE, WIRE_NONE, 0);
                    write_flop(cnt_loc->slot, nc);

                    uint16_t p0   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                    uint16_t ab2  = emit_simd_arr_base(&a_arr);
                    uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, p0, ab2, WIRE_NONE, 0);
                    write_flop(iv_loc->slot, emit_node(OP_LSR_IMM, FLAG_PURE, a_arr.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0));
                    flush_dirty_flops();
                }
                flush_and_invalidate_flops();
                emit_simd_tail_loop_stmts(body_pos, 2, iv_loc, bound_is_const, bound_c, bound_loc,
                                          lbl_rem_check, lbl_end);
                return true;
            }
        }
    }

    /* --- V8: SIMD complex dot accumulation (DFT butterfly shape) -----------
     * Matches a PAIR of scalar accumulations sharing one loaded element pair:
     *
     *   sr += A[iv] * x - B[iv] * y;    (16 tokens)
     *   si += A[iv] * y + B[iv] * x;
     *
     * x, y are loop-invariant scalars (splat once); A, B same-type FP arrays.
     * Matched TOGETHER so the (A,B) pair loads once: two accumulators, two
     * VFMA per lane per chunk, same 32-byte skeleton as V5.
     *
     * NOTE: an array-factor variant (x/y as same-iv arrays, for fissioned
     * twiddle tables) was implemented and measured: 1.29ms vs 1.16ms scalar
     * per-iter on the DFT accumulation loop. The 4-load form has no ALU
     * advantage over scalar once pointer traffic is counted. Removed. */
    if (bound_is_const && in_len == 32) {
        uint32_t s2 = simd_split_pair2(in_s, in_e);
        if (s2 == in_s + 16 &&
            g_cf.tokens[in_s].kind == TOK_IDENT &&
            g_cf.tokens[in_s + 1].kind == TOK_PLUSEQ &&
            g_cf.tokens[s2].kind == TOK_IDENT &&
            g_cf.tokens[s2 + 1].kind == TOK_PLUSEQ &&
            tok_is_arr_iv(in_s + 2, iv_name, &n0) &&
            g_cf.tokens[in_s + 6].kind == TOK_STAR &&
            g_cf.tokens[in_s + 7].kind == TOK_IDENT &&
            g_cf.tokens[in_s + 8].kind == TOK_MINUS &&
            tok_is_arr_iv(in_s + 9, iv_name, &n1) &&
            g_cf.tokens[in_s + 13].kind == TOK_STAR &&
            g_cf.tokens[in_s + 14].kind == TOK_IDENT &&
            g_cf.tokens[in_s + 15].kind == TOK_SEMI &&
            tok_is_arr_iv(s2 + 2, iv_name, &n2) &&
            g_cf.tokens[s2 + 6].kind == TOK_STAR &&
            g_cf.tokens[s2 + 7].kind == TOK_IDENT &&
            g_cf.tokens[s2 + 8].kind == TOK_PLUS &&
            tok_is_arr_iv(s2 + 9, iv_name, &n1) &&
            g_cf.tokens[s2 + 13].kind == TOK_STAR &&
            g_cf.tokens[s2 + 14].kind == TOK_IDENT &&
            g_cf.tokens[s2 + 15].kind == TOK_SEMI) {
            CfStr acc0 = tok_name(&g_cf.tokens[in_s]);
            CfStr acc1 = tok_name(&g_cf.tokens[s2]);
            CfStr xa = tok_name(&g_cf.tokens[in_s + 7]);
            CfStr xb = tok_name(&g_cf.tokens[in_s + 14]);
            CfStr ya = tok_name(&g_cf.tokens[s2 + 7]);
            CfStr yb = tok_name(&g_cf.tokens[s2 + 14]);
            CfStr an0 = tok_name(&g_cf.tokens[in_s + 2]);
            CfStr an1 = tok_name(&g_cf.tokens[in_s + 9]);
            CfStr bn0 = tok_name(&g_cf.tokens[s2 + 2]);
            CfStr bn1 = tok_name(&g_cf.tokens[s2 + 9]);
            if (!cf_str_eq(acc0, acc1) &&
                cf_str_eq(an0, bn0) && cf_str_eq(an1, bn1) &&
                cf_str_eq(xa, yb) && cf_str_eq(xb, ya)) {
                SimdArr x_arr, y_arr;
                LocalVar *sx_loc = NULL, *sy_loc = NULL;
                LocalVar *a0_loc = NULL, *a1_loc = NULL;
                int ai0 = cf_synth_find_local(acc0), ai1 = cf_synth_find_local(acc1);
                if (ai0 >= 0) a0_loc = &s_locals[ai0];
                if (ai1 >= 0) a1_loc = &s_locals[ai1];
                if (a0_loc && a1_loc && a0_loc != iv_loc && a1_loc != iv_loc &&
                    a0_loc != bound_loc && a1_loc != bound_loc &&
                    !a0_loc->on_stack && !a1_loc->on_stack &&
                    a0_loc->type.ptr_depth == 0 && a1_loc->type.ptr_depth == 0 &&
                    !a0_loc->type.is_array && !a1_loc->type.is_array &&
                    resolve_simd_arr(an0, iv_loc, bound_loc, &x_arr) &&
                    resolve_simd_arr(an1, iv_loc, bound_loc, &y_arr) &&
                    x_arr.base_ty == y_arr.base_ty &&
                    (x_arr.base_ty == TY_F32 || x_arr.base_ty == TY_F64) &&
                    a0_loc->type.base == x_arr.base_ty && a1_loc->type.base == x_arr.base_ty &&
                    simd_scalar_local(xa, iv_loc, bound_loc, x_arr.base_ty, &sx_loc) &&
                    simd_scalar_local(xb, iv_loc, bound_loc, x_arr.base_ty, &sy_loc)) {
                    /* V8EMIT-1: prologue: bounds, splats, pointers. */
                    int step_e = x_arr.lanes * 2;
                    int p0_slot = alloc_temp_int_slot();
                    int p1_slot = alloc_temp_int_slot();
                    int e_slot  = alloc_temp_int_slot();
                    int vr_sl = alloc_temp_vec_slot();
                    int vi_sl = alloc_temp_vec_slot();
                    int vx_sl = alloc_temp_vec_slot();
                    int vy_sl = alloc_temp_vec_slot();
                    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();
                    uint16_t bw0 = emit_const_int(bound_c);
                    uint16_t kst = emit_const_int(step_e - 1);
                    uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
                    uint16_t iv0 = read_flop(iv_loc->slot);
                    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);
                    uint8_t f32f = (x_arr.base_ty == TY_F32) ? FLAG_F32 : 0;
                    uint16_t vz = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT | f32f, x_arr.vec_kind,
                                            x_arr.base_ty == TY_F32 ? emit_const_f32(0.0f) : emit_const_f64(0),
                                            WIRE_NONE, WIRE_NONE, 0);
                    uint16_t xb = emit_simd_arr_base(&x_arr);
                    uint16_t yb = emit_simd_arr_base(&y_arr);
                    uint16_t siv = emit_simd_scaled_iv(iv0, x_arr.elem_sh);
                    uint16_t slm = emit_simd_scaled_iv(lim, x_arr.elem_sh);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vz, WIRE_NONE, WIRE_NONE, vr_sl);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vz, WIRE_NONE, WIRE_NONE, vi_sl);
                    {
                        uint16_t sxw = coerce_wire(read_flop(sx_loc->slot), sx_loc->type, make_type(x_arr.base_ty));
                        uint16_t syw = coerce_wire(read_flop(sy_loc->slot), sy_loc->type, make_type(x_arr.base_ty));
                        uint16_t vvx = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT | f32f, x_arr.vec_kind, sxw, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t vvy = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT | f32f, x_arr.vec_kind, syw, WIRE_NONE, WIRE_NONE, 0);
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vvx, WIRE_NONE, WIRE_NONE, vx_sl);
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vvy, WIRE_NONE, WIRE_NONE, vy_sl);
                    }
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, xb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p0_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, yb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p1_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, xb, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
                    flush_and_invalidate_flops();
                    emit_label(lbl_vec);
                    {
                        uint16_t p0 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                        uint16_t p1 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p1_slot);
                        uint16_t ac0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vr_sl);
                        uint16_t ac1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vi_sl);
                        uint16_t vx = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vx_sl);
                        uint16_t vy = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vy_sl);
                        uint16_t xr = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, p0, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t yr = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, p1, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t t0 = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, xr, vx, ac0, 0);
                        uint16_t m0 = emit_node(OP_VMUL, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, yr, vy, WIRE_NONE, 0);
                        ac0 = emit_node(OP_VSUB, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, t0, m0, WIRE_NONE, 0);
                        uint16_t s0 = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, xr, vy, ac1, 0);
                        ac1 = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, yr, vx, s0, 0);
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac0, WIRE_NONE, WIRE_NONE, vr_sl);
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac1, WIRE_NONE, WIRE_NONE, vi_sl);
                        uint16_t k16 = emit_const_int(16);
                        emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, p0, k16, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p0_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, p1, k16, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p1_slot);
                        uint16_t ep = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                        uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, p0, ep, WIRE_NONE, 0);
                        emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
                    }
                    flush_and_invalidate_flops();
                    {
                        uint8_t hfl = FLAG_PURE | FLAG_FLOAT | f32f;
                        uint16_t ac0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vr_sl);
                        uint16_t ac1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vi_sl);
                        uint16_t h0 = emit_node(OP_VHSUM, hfl, x_arr.vec_kind, ac0, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t h1 = emit_node(OP_VHSUM, hfl, x_arr.vec_kind, ac1, WIRE_NONE, WIRE_NONE, 0);
                        write_flop(a0_loc->slot, emit_node(OP_FADD, hfl, 0, read_flop(a0_loc->slot), h0, WIRE_NONE, 0));
                        write_flop(a1_loc->slot, emit_node(OP_FADD, hfl, 0, read_flop(a1_loc->slot), h1, WIRE_NONE, 0));
                        uint16_t p0 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                        uint16_t xb2 = emit_simd_arr_base(&x_arr);
                        uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, p0, xb2, WIRE_NONE, 0);
                        write_flop(iv_loc->slot, emit_node(OP_LSR_IMM, FLAG_PURE, x_arr.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0));
                        flush_dirty_flops();
                    }
                    flush_and_invalidate_flops();
                    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
                    return true;
                }
            }
        }
    }

    /* --- V7: SIMD two-term FMA update (integrator shape) -------------------
     * Matches a floating-point array update whose right-hand side is a sum of
     * two scaled terms - the body of a symplectic/velocity integrator:
     *
     *   (a) dst[iv] += x[iv] * s1 (+|-) y[iv] * s2;    (19 tokens)
     *   (b) dst[iv] += (x[iv] (+|-) y[iv]) * s;        (19 tokens)
     *
     * s / s1 / s2 are loop-invariant scalars broadcast once before the vector
     * loop, so the body is two fused multiply-adds.  Combined with the 16-byte
     * step above, a 3-element loop (which could never reach a 32B step) now
     * emits one vector iteration plus the exact scalar tail.
     * float and double arrays; `-=` on the destination stays scalar. */
    if (in_len == 19 && tok_is_arr_iv(in_s, iv_name, &n0) &&
        g_cf.tokens[in_s + 4].kind == TOK_PLUSEQ) {
        bool form_b = (g_cf.tokens[in_s + 5].kind == TOK_LPAREN);
        CfStr xa = {0}, ya = {0}, sa = {0}, sb = {0};
        bool sub_term = false, shape_ok = false;
        if (form_b) {
            shape_ok = tok_is_arr_iv(in_s + 6, iv_name, &xa) &&
                       (g_cf.tokens[in_s + 10].kind == TOK_PLUS ||
                        g_cf.tokens[in_s + 10].kind == TOK_MINUS) &&
                       tok_is_arr_iv(in_s + 11, iv_name, &ya) &&
                       g_cf.tokens[in_s + 15].kind == TOK_RPAREN &&
                       g_cf.tokens[in_s + 16].kind == TOK_STAR &&
                       g_cf.tokens[in_s + 17].kind == TOK_IDENT &&
                       g_cf.tokens[in_s + 18].kind == TOK_SEMI;
            if (shape_ok) {
                sub_term = (g_cf.tokens[in_s + 10].kind == TOK_MINUS);
                sa = tok_name(&g_cf.tokens[in_s + 17]);
            }
        } else {
            shape_ok = tok_is_arr_iv(in_s + 5, iv_name, &xa) &&
                       g_cf.tokens[in_s + 9].kind == TOK_STAR &&
                       g_cf.tokens[in_s + 10].kind == TOK_IDENT &&
                       (g_cf.tokens[in_s + 11].kind == TOK_PLUS ||
                        g_cf.tokens[in_s + 11].kind == TOK_MINUS) &&
                       tok_is_arr_iv(in_s + 12, iv_name, &ya) &&
                       g_cf.tokens[in_s + 16].kind == TOK_STAR &&
                       g_cf.tokens[in_s + 17].kind == TOK_IDENT &&
                       g_cf.tokens[in_s + 18].kind == TOK_SEMI;
            if (shape_ok) {
                sub_term = (g_cf.tokens[in_s + 11].kind == TOK_MINUS);
                sa = tok_name(&g_cf.tokens[in_s + 10]);
                sb = tok_name(&g_cf.tokens[in_s + 17]);
            }
        }
        SimdArr d_arr, x_arr, y_arr;
        LocalVar *s1_loc = NULL, *s2_loc = NULL;
        if (shape_ok &&
            resolve_simd_arr(n0, iv_loc, bound_loc, &d_arr) &&
            resolve_simd_arr(xa, iv_loc, bound_loc, &x_arr) &&
            resolve_simd_arr(ya, iv_loc, bound_loc, &y_arr) &&
            d_arr.base_ty == x_arr.base_ty && d_arr.base_ty == y_arr.base_ty &&
            (d_arr.base_ty == TY_F32 || d_arr.base_ty == TY_F64) &&
            simd_scalar_local(sa, iv_loc, bound_loc, d_arr.base_ty, &s1_loc) &&
            (form_b || simd_scalar_local(sb, iv_loc, bound_loc, d_arr.base_ty, &s2_loc))) {
            int step_e = simd_step_elems(bound_is_const, bound_c, d_arr.lanes, 2);
            int chunks = step_e / d_arr.lanes;
            int d_slot = alloc_temp_int_slot();
            int x_slot = alloc_temp_int_slot();
            int y_slot = alloc_temp_int_slot();
            int e_slot = alloc_temp_int_slot();
            int vs1_sl = alloc_temp_vec_slot();
            int vs2_sl = form_b ? -1 : alloc_temp_vec_slot();
            uint8_t f32f = (d_arr.base_ty == TY_F32) ? FLAG_F32 : 0;
            uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();
            uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
            uint16_t kst = emit_const_int(step_e - 1);
            uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
            uint16_t iv0 = read_flop(iv_loc->slot);
            uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
            flush_dirty_flops();
            emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

            uint16_t db = emit_simd_arr_base(&d_arr);
            uint16_t xb = emit_simd_arr_base(&x_arr);
            uint16_t yb = emit_simd_arr_base(&y_arr);
            if (!(d_arr.is_glob && x_arr.is_glob && d_arr.id != x_arr.id)) {
                emit_simd_alias_guard(db, xb, chunks * 16, lbl_rem_check);
            }
            if (!(d_arr.is_glob && y_arr.is_glob && d_arr.id != y_arr.id)) {
                emit_simd_alias_guard(db, yb, chunks * 16, lbl_rem_check);
            }
            {
                uint16_t s1w = coerce_wire(read_flop(s1_loc->slot), s1_loc->type, make_type(d_arr.base_ty));
                uint16_t v1  = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT | f32f, d_arr.vec_kind,
                                         s1w, WIRE_NONE, WIRE_NONE, 0);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, v1, WIRE_NONE, WIRE_NONE, vs1_sl);
                if (!form_b) {
                    uint16_t s2w = coerce_wire(read_flop(s2_loc->slot), s2_loc->type, make_type(d_arr.base_ty));
                    if (sub_term) {
                        s2w = emit_node(OP_FNEG, FLAG_PURE | FLAG_FLOAT | f32f, 0, s2w, WIRE_NONE, WIRE_NONE, 0);
                    }
                    uint16_t v2 = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT | f32f, d_arr.vec_kind,
                                            s2w, WIRE_NONE, WIRE_NONE, 0);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, v2, WIRE_NONE, WIRE_NONE, vs2_sl);
                }
            }
            uint16_t siv = emit_simd_scaled_iv(iv0, d_arr.elem_sh);
            uint16_t slm = emit_simd_scaled_iv(lim, d_arr.elem_sh);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, db, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, d_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, xb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, x_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, yb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, y_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, xb, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
            flush_and_invalidate_flops();
            emit_label(lbl_vec);
            {
                uint16_t dp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
                uint16_t xp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, x_slot);
                uint16_t yp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, y_slot);
                uint16_t vs1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vs1_sl);
                uint16_t vs2 = form_b ? WIRE_NONE
                             : emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vs2_sl);
                for (int u = 0; u < chunks; u++) {
                    int32_t off = u * 16;
                    uint16_t vd = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, dp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vx = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, xp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vy = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, yp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vr;
                    if (form_b) {
                        uint16_t sum = emit_node(sub_term ? OP_VSUB : OP_VADD,
                                                 FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, vx, vy, WIRE_NONE, 0);
                        vr = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, sum, vs1, vd, 0);
                    } else {
                        /* vd + x*s1, then + y*s2 (s2 pre-negated for '-') */
                        uint16_t t = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, vx, vs1, vd, 0);
                        vr = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, vy, vs2, t, 0);
                    }
                    emit_node(OP_VSTORE, 0, d_arr.vec_kind, dp, WIRE_NONE, vr, off);
                }
                uint16_t kstp = emit_const_int(chunks * 16);
                uint16_t ndp = emit_node(OP_ADD, FLAG_PURE, 0, dp, kstp, WIRE_NONE, 0);
                uint16_t nxp = emit_node(OP_ADD, FLAG_PURE, 0, xp, kstp, WIRE_NONE, 0);
                uint16_t nyp = emit_node(OP_ADD, FLAG_PURE, 0, yp, kstp, WIRE_NONE, 0);
                uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                emit_node(OP_FFLOP_WR, 0, 0, ndp, WIRE_NONE, WIRE_NONE, d_slot);
                emit_node(OP_FFLOP_WR, 0, 0, nxp, WIRE_NONE, WIRE_NONE, x_slot);
                emit_node(OP_FFLOP_WR, 0, 0, nyp, WIRE_NONE, WIRE_NONE, y_slot);
                uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, nxp, ep, WIRE_NONE, 0);
                emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
            }
            flush_and_invalidate_flops();
            {
                uint16_t xp   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, x_slot);
                uint16_t xb2  = emit_simd_arr_base(&x_arr);
                uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, xp, xb2, WIRE_NONE, 0);
                write_flop(iv_loc->slot, emit_node(OP_LSR_IMM, FLAG_PURE, d_arr.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0));
                flush_dirty_flops();
            }
            flush_and_invalidate_flops();
            emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
            return true;
        }
    }

    return false;
}

/* --- V6: 32B/iter SIMD Conditional Min/Max Relaxation ---
 * Matches:
 *   1) T tmp = scalar + src[iv]; if (tmp < dst[iv]) dst[iv] = tmp;   (also src[iv]+scalar, >)
 *   2) if (src[iv] < dst[iv]) dst[iv] = src[iv];                     (also >)
 * Supports int32_t (VEC_I32x4), float (VEC_F32x4), double (VEC_F64x2). */
/* CF_SIMD_DEBUG=1 reports every loop the vectoriser is offered, and whether a
 * template claimed it.  The templates match on token count and shape, so the
 * only useful question is "why did this loop not match" - and a loop that does
 * not match is otherwise completely invisible.  This is the tool that answers
 * it: run it over a benchmark and read off the shapes that were rejected. */
static bool try_synth_simd_for(uint32_t in_s, uint32_t in_e, uint32_t body_pos,
                               CfStr iv_name, LocalVar *iv_loc,
                               bool bound_is_const, int64_t bound_c, LocalVar *bound_loc) {
    static int dbg = -1;
    if (dbg < 0) dbg = getenv("CF_SIMD_DEBUG") ? 1 : 0;
    /* CF_NO_SIMD=1 disables vectorisation entirely, so the value of the SIMD
     * templates can be measured instead of assumed. */
    static int no_simd = -1;
    if (no_simd < 0) no_simd = getenv("CF_NO_SIMD") ? 1 : 0;
    if (no_simd) return false;
    bool ok = try_synth_simd_for_impl(in_s, in_e, body_pos, iv_name, iv_loc,
                                      bound_is_const, bound_c, bound_loc);
    if (dbg) {
        uint32_t in_len = (in_e > in_s) ? (in_e - in_s) : 0;
        uint32_t line = (in_s < g_cf.tok_count) ? g_cf.tokens[in_s].line : 0u;
        fprintf(stderr, "[simd] %-8s L%-4u in_len=%-3u arch=%d bound_const=%d | ",
                ok ? "MATCH" : "no match", line, in_len, (int)g_cf.target_arch,
                (int)bound_is_const);
        for (uint32_t k = in_s; k < in_e && k < in_s + 14u; k++) {
            const Token *t = &g_cf.tokens[k];
            if (t->kind == TOK_IDENT || t->kind == TOK_INT)
                fprintf(stderr, "%.*s ", CF_STR_FMT(tok_text(t)));
            else
                fprintf(stderr, "<k%u> ", (unsigned)t->kind);
        }
        fprintf(stderr, "\n");
    }
    return ok;
}

static bool try_synth_simd_minmax_for(uint32_t in_s, uint32_t in_e, uint32_t body_pos,
                                      CfStr iv_name, LocalVar *iv_loc,
                                      bool bound_is_const, int64_t bound_c, LocalVar *bound_loc) {
    if (getenv("CF_NO_SIMD")) return false;   /* CF_NO_SIMD must cover EVERY vector path,
                                               * not just try_synth_simd_for, or the tool
                                               * reports "identical code" for benchmarks
                                               * whose vector ops come from here. */
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    if (g_cf.target_arch == ARCH_RV64 || g_cf.target_arch == ARCH_XTENSA ||
        g_cf.target_arch == ARCH_WASM) return false;
    if (g_cf.target_arch == ARCH_X64 && (g_cf.cli_flags & CLI_BARE_METAL)) return false;
    if (s_cur_core->num_locals + 10 >= MAX_LOCALS) return false;
    uint32_t in_len = (in_e > in_s) ? (in_e - in_s) : 0;

    CfStr dst_name = {0}, src_name = {0}, sc_name = {0};
    bool has_scalar = false;
    bool is_max = false;
    bool matched = false;

    /* Shape 1: T tmp = scalar + src[iv]; if (tmp <| > dst[iv]) dst[iv] = tmp; (26 tokens) */
    if (in_len == 26 &&
        g_cf.tokens[in_s + 1].kind == TOK_IDENT &&
        g_cf.tokens[in_s + 2].kind == TOK_ASSIGN &&
        g_cf.tokens[in_s + 9].kind == TOK_SEMI &&
        g_cf.tokens[in_s + 10].kind == TOK_KW_IF &&
        g_cf.tokens[in_s + 11].kind == TOK_LPAREN) {
        CfStr tmp_name = tok_name(&g_cf.tokens[in_s + 1]);
        bool lhs_sc = (g_cf.tokens[in_s + 3].kind == TOK_IDENT &&
                       g_cf.tokens[in_s + 4].kind == TOK_PLUS &&
                       tok_is_arr_iv(in_s + 5, iv_name, &src_name));
        bool rhs_sc = (!lhs_sc && tok_is_arr_iv(in_s + 3, iv_name, &src_name) &&
                       g_cf.tokens[in_s + 7].kind == TOK_PLUS &&
                       g_cf.tokens[in_s + 8].kind == TOK_IDENT);
        if (lhs_sc || rhs_sc) {
            sc_name = tok_name(&g_cf.tokens[lhs_sc ? (in_s + 3) : (in_s + 8)]);
            uint16_t cmpk = g_cf.tokens[in_s + 13].kind;
            CfStr dst2 = {0};
            if (tok_is_ident_eq(&g_cf.tokens[in_s + 12], tmp_name) &&
                (cmpk == TOK_LT || cmpk == TOK_GT) &&
                tok_is_arr_iv(in_s + 14, iv_name, &dst_name) &&
                g_cf.tokens[in_s + 18].kind == TOK_RPAREN &&
                tok_is_arr_iv(in_s + 19, iv_name, &dst2) &&
                cf_str_eq(dst_name, dst2) &&
                g_cf.tokens[in_s + 23].kind == TOK_ASSIGN &&
                tok_is_ident_eq(&g_cf.tokens[in_s + 24], tmp_name) &&
                g_cf.tokens[in_s + 25].kind == TOK_SEMI) {
                has_scalar = true;
                is_max = (cmpk == TOK_GT);
                matched = true;
            }
        }
    }
    /* Shape 2: if (src[iv] <|> dst[iv]) dst[iv] = src[iv]; (22 tokens) */
    if (!matched && in_len == 22 &&
        g_cf.tokens[in_s].kind == TOK_KW_IF &&
        g_cf.tokens[in_s + 1].kind == TOK_LPAREN &&
        tok_is_arr_iv(in_s + 2, iv_name, &src_name) &&
        (g_cf.tokens[in_s + 6].kind == TOK_LT || g_cf.tokens[in_s + 6].kind == TOK_GT) &&
        tok_is_arr_iv(in_s + 7, iv_name, &dst_name) &&
        g_cf.tokens[in_s + 11].kind == TOK_RPAREN) {
        CfStr dst2 = {0}, src2 = {0};
        if (tok_is_arr_iv(in_s + 12, iv_name, &dst2) && cf_str_eq(dst_name, dst2) &&
            g_cf.tokens[in_s + 16].kind == TOK_ASSIGN &&
            tok_is_arr_iv(in_s + 17, iv_name, &src2) && cf_str_eq(src_name, src2) &&
            g_cf.tokens[in_s + 21].kind == TOK_SEMI) {
            is_max = (g_cf.tokens[in_s + 6].kind == TOK_GT);
            matched = true;
        }
    }
    if (!matched) return false;

    SimdArr dst_arr, src_arr;
    if (!resolve_simd_arr(dst_name, iv_loc, bound_loc, &dst_arr) ||
        !resolve_simd_arr(src_name, iv_loc, bound_loc, &src_arr)) return false;
    if (dst_arr.base_ty != src_arr.base_ty) return false;
    if (dst_arr.base_ty != TY_I32 && dst_arr.base_ty != TY_F32 && dst_arr.base_ty != TY_F64) return false;

    LocalVar *sc_loc = NULL;
    if (has_scalar) {
        int si = cf_synth_find_local(sc_name);
        if (si < 0 || s_locals[si].on_stack || s_locals[si].type.ptr_depth != 0 ||
            s_locals[si].type.is_array || &s_locals[si] == iv_loc || &s_locals[si] == bound_loc)
            return false;
        bool is_fp = (dst_arr.base_ty == TY_F32 || dst_arr.base_ty == TY_F64);
        if (is_fp != ty_is_float(s_locals[si].type)) return false;
        sc_loc = &s_locals[si];
    }

    int step_e = dst_arr.lanes * 2; /* 32 bytes/iter */
    int d_slot = alloc_temp_int_slot();
    int s_slot = alloc_temp_int_slot();
    int e_slot = alloc_temp_int_slot();
    int v_slot = has_scalar ? alloc_temp_vec_slot() : -1;
    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

    uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
    uint16_t kst = emit_const_int(step_e - 1);
    uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
    uint16_t iv0 = read_flop(iv_loc->slot);
    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
    flush_dirty_flops();
    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

    uint16_t db = emit_simd_arr_base(&dst_arr);
    uint16_t sb = emit_simd_arr_base(&src_arr);
    if (!(dst_arr.is_glob && src_arr.is_glob && dst_arr.id != src_arr.id)) {
        emit_simd_alias_guard(db, sb, 32, lbl_rem_check);
    }
    if (has_scalar) {
        uint16_t sw = coerce_wire(read_flop(sc_loc->slot), sc_loc->type, make_type(dst_arr.base_ty));
        uint16_t vs = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sw, WIRE_NONE, WIRE_NONE, 0);
        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vs, WIRE_NONE, WIRE_NONE, v_slot);
    }
    uint16_t siv = emit_simd_scaled_iv(iv0, dst_arr.elem_sh);
    uint16_t slm = emit_simd_scaled_iv(lim, dst_arr.elem_sh);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, db, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, d_slot);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, sb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, s_slot);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, sb, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
    flush_and_invalidate_flops();

    emit_label(lbl_vec);
    uint16_t dp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
    uint16_t sp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
    uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
    uint16_t v0  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sp, WIRE_NONE, WIRE_NONE, 0);
    uint16_t v1  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sp, WIRE_NONE, WIRE_NONE, 16);
    if (has_scalar) {
        uint16_t vs = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, v_slot);
        v0 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, v0, vs, WIRE_NONE, 0);
        v1 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, v1, vs, WIRE_NONE, 0);
    }
    uint16_t d0  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, dp, WIRE_NONE, WIRE_NONE, 0);
    uint16_t d1  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, dp, WIRE_NONE, WIRE_NONE, 16);
    uint8_t  mop = is_max ? OP_VMAX : OP_VMIN;
    d0 = emit_node(mop, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, v0, d0, WIRE_NONE, 0);
    d1 = emit_node(mop, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, v1, d1, WIRE_NONE, 0);
    emit_node(OP_VSTORE, 0, dst_arr.vec_kind, dp, WIRE_NONE, d0, 0);
    emit_node(OP_VSTORE, 0, dst_arr.vec_kind, dp, WIRE_NONE, d1, 16);
    uint16_t k32 = emit_const_int(32);
    uint16_t dpn = emit_node(OP_ADD, FLAG_PURE, 0, dp, k32, WIRE_NONE, 0);
    uint16_t spn = emit_node(OP_ADD, FLAG_PURE, 0, sp, k32, WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, 0, 0, dpn, WIRE_NONE, WIRE_NONE, d_slot);
    emit_node(OP_FFLOP_WR, 0, 0, spn, WIRE_NONE, WIRE_NONE, s_slot);
    uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, spn, ep, WIRE_NONE, 0);
    emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
    /* Recover final scalar iv = (spn - sb) >> elem_sh */
    uint16_t sb2 = emit_simd_arr_base(&src_arr);
    uint16_t df  = emit_node(OP_SUB, FLAG_PURE, 0, spn, sb2, WIRE_NONE, 0);
    uint16_t fiv = (dst_arr.elem_sh > 0)
                 ? emit_node(OP_LSR_IMM, FLAG_PURE, 0, df, WIRE_NONE, WIRE_NONE, dst_arr.elem_sh)
                 : df;
    write_flop(iv_loc->slot, fiv);
    flush_dirty_flops();
    flush_and_invalidate_flops();
    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
    return true;
}

/* --- V6b: 32B/iter shifted-index max/min relaxation ------------------------
 * Matches the DP/update shape
 *     dst[iv] = max_int(c + src[iv - k], dst[iv]);
 * where c and k are scalar locals that the loop body does not modify and
 * src/dst are unit-stride int32/f32/f64 arrays.  Both the shift and the
 * broadcast addend are loop-invariant, so a 16-byte load from src + (iv - k)
 * is the lane-for-lane counterpart of the scalar access; the vector loop
 * stops at bound - (step-1), keeping every shifted lane in bounds. */
static bool try_synth_simd_shift_max_for(uint32_t in_s, uint32_t in_e, uint32_t body_pos,
                                         CfStr iv_name, LocalVar *iv_loc,
                                         bool bound_is_const, int64_t bound_c, LocalVar *bound_loc) {
    if (getenv("CF_NO_SIMD")) return false;
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    if (g_cf.target_arch == ARCH_RV64 || g_cf.target_arch == ARCH_XTENSA ||
        g_cf.target_arch == ARCH_WASM) return false;
    if (g_cf.target_arch == ARCH_X64 && (g_cf.cli_flags & CLI_BARE_METAL)) return false;
    if (s_cur_core->num_locals + 10 >= MAX_LOCALS) return false;
    if (in_e <= in_s || in_e - in_s > 24) return false;

    const Token *t = g_cf.tokens;
    CfStr dst_name = {0}, src_name = {0}, cmp_name = {0}, c_name = {0}, k_name = {0};
    bool is_max = false;
    uint32_t p = in_s;

    /* dst[iv] = name( ... ) ; */
    if (t[p].kind == TOK_IDENT) dst_name = tok_name(&t[p]); else return false;
    p++;
    if (t[p].kind != TOK_LBRACK || !tok_is_ident_eq(&t[p + 1], iv_name) ||
        t[p + 2].kind != TOK_RBRACK) return false;
    p += 3;
    if (t[p++].kind != TOK_ASSIGN) return false;
    if (t[p].kind != TOK_IDENT) return false;
    CfStr fn = tok_name(&t[p]);
    is_max = cf_str_eq(fn, CF_STR_LIT("max")) || cf_str_eq(fn, CF_STR_LIT("max_int")) ||
             cf_str_eq(fn, CF_STR_LIT("max_i32"));
    bool is_min = cf_str_eq(fn, CF_STR_LIT("min")) || cf_str_eq(fn, CF_STR_LIT("min_int"));
    if (!is_max && !is_min) return false;
    p++;
    if (t[p++].kind != TOK_LPAREN) return false;

    /* c + src[iv - k], or the commutative src[iv - k] + c */
    bool sc_first = (t[p].kind == TOK_IDENT && t[p + 1].kind == TOK_PLUS);
    if (sc_first) {
        c_name = tok_name(&t[p]);
        p += 2;
    }
    if (t[p].kind != TOK_IDENT || t[p + 1].kind != TOK_LBRACK ||
        !tok_is_ident_eq(&t[p + 2], iv_name) || t[p + 3].kind != TOK_MINUS ||
        t[p + 4].kind != TOK_IDENT || t[p + 5].kind != TOK_RBRACK) return false;
    src_name = tok_name(&t[p]);
    k_name = tok_name(&t[p + 4]);
    p += 6;
    if (sc_first) {
        if (t[p++].kind != TOK_COMMA) return false;
    } else {
        if (t[p++].kind != TOK_PLUS) return false;
        c_name = tok_name(&t[p++]);
        if (t[p++].kind != TOK_COMMA) return false;
    }
    /* The compared array need not be the stored-to array: knapsack writes
     * row[w] but takes max(..., prev[w]). */
    if (t[p].kind != TOK_IDENT) return false;
    cmp_name = tok_name(&t[p]);
    p++;
    if (t[p].kind != TOK_LBRACK || !tok_is_ident_eq(&t[p + 1], iv_name) ||
        t[p + 2].kind != TOK_RBRACK) return false;
    p += 3;
    if (t[p++].kind != TOK_RPAREN || t[p++].kind != TOK_SEMI || p != in_e) return false;

    SimdArr dst_arr, src_arr, cmp_arr;
    if (!resolve_simd_arr(dst_name, iv_loc, bound_loc, &dst_arr) ||
        !resolve_simd_arr(src_name, iv_loc, bound_loc, &src_arr) ||
        !resolve_simd_arr(cmp_name, iv_loc, bound_loc, &cmp_arr)) return false;
    if (dst_arr.base_ty != src_arr.base_ty || dst_arr.base_ty != cmp_arr.base_ty) return false;
    if (dst_arr.base_ty != TY_I32 && dst_arr.base_ty != TY_F32 && dst_arr.base_ty != TY_F64) return false;

    int ci = cf_synth_find_local(c_name), ki = cf_synth_find_local(k_name);
    if (ci < 0 || ki < 0) return false;
    LocalVar *c_loc = &s_locals[ci], *k_loc = &s_locals[ki];
    if (c_loc->on_stack || c_loc->type.ptr_depth != 0 || c_loc->type.is_array ||
        c_loc == iv_loc || c_loc == bound_loc) return false;
    if (k_loc->on_stack || k_loc->type.ptr_depth != 0 || k_loc->type.is_array ||
        k_loc == iv_loc || k_loc == bound_loc || ty_is_float(k_loc->type)) return false;
    bool is_fp = (dst_arr.base_ty == TY_F32 || dst_arr.base_ty == TY_F64);
    if (is_fp != ty_is_float(c_loc->type)) return false;
    if (ident_modified_in_tokens(in_s, in_e, c_name) ||
        ident_modified_in_tokens(in_s, in_e, k_name)) return false;

    int step_e = dst_arr.lanes * 2; /* 32 bytes/iter */
    int d_slot = alloc_temp_int_slot(), s_slot = alloc_temp_int_slot();
    int e_slot = alloc_temp_int_slot(), c_slot = alloc_temp_int_slot();
    int v_slot = alloc_temp_vec_slot();
    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

    uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
    uint16_t kst = emit_const_int(step_e - 1);
    uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
    uint16_t iv0 = read_flop(iv_loc->slot);
    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
    flush_dirty_flops();
    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

    uint16_t db = emit_simd_arr_base(&dst_arr);
    uint16_t sb = emit_simd_arr_base(&src_arr);
    uint16_t cb = emit_simd_arr_base(&cmp_arr);
    if (!(dst_arr.is_glob && src_arr.is_glob && dst_arr.id != src_arr.id)) {
        emit_simd_alias_guard(db, sb, 32, lbl_rem_check);
    }
    if (!(dst_arr.is_glob && cmp_arr.is_glob && dst_arr.id != cmp_arr.id)) {
        emit_simd_alias_guard(db, cb, 32, lbl_rem_check);
    }
    uint16_t sw = coerce_wire(read_flop(c_loc->slot), c_loc->type, make_type(dst_arr.base_ty));
    uint16_t vs = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sw, WIRE_NONE, WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vs, WIRE_NONE, WIRE_NONE, v_slot);

    uint16_t kv  = read_flop(k_loc->slot);
    uint16_t siv = emit_simd_scaled_iv(iv0, dst_arr.elem_sh);
    uint16_t slm = emit_simd_scaled_iv(lim, dst_arr.elem_sh);
    uint16_t skv = emit_simd_scaled_iv(kv, dst_arr.elem_sh);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, db, siv, WIRE_NONE, 0),
              WIRE_NONE, WIRE_NONE, d_slot);
    uint16_t sbase = emit_node(OP_ADD, FLAG_PURE, 0, sb, siv, WIRE_NONE, 0);
    uint16_t ebase = emit_node(OP_ADD, FLAG_PURE, 0, sb, slm, WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_SUB, FLAG_PURE, 0, sbase, skv, WIRE_NONE, 0),
              WIRE_NONE, WIRE_NONE, s_slot);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_SUB, FLAG_PURE, 0, ebase, skv, WIRE_NONE, 0),
              WIRE_NONE, WIRE_NONE, e_slot);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, cb, siv, WIRE_NONE, 0),
              WIRE_NONE, WIRE_NONE, c_slot);
    flush_and_invalidate_flops();

    emit_label(lbl_vec);
    uint16_t dp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
    uint16_t sp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
    uint16_t ep = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
    uint16_t cp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, c_slot);
    uint16_t a0 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sp, WIRE_NONE, WIRE_NONE, 0);
    uint16_t a1 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sp, WIRE_NONE, WIRE_NONE, 16);
    uint16_t bc = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, v_slot);
    a0 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, a0, bc, WIRE_NONE, 0);
    a1 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, a1, bc, WIRE_NONE, 0);
    uint16_t d0 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, cp, WIRE_NONE, WIRE_NONE, 0);
    uint16_t d1 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, cp, WIRE_NONE, WIRE_NONE, 16);
    uint8_t mop = is_max ? OP_VMAX : OP_VMIN;
    d0 = emit_node(mop, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, a0, d0, WIRE_NONE, 0);
    d1 = emit_node(mop, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, a1, d1, WIRE_NONE, 0);
    emit_node(OP_VSTORE, 0, dst_arr.vec_kind, dp, WIRE_NONE, d0, 0);
    emit_node(OP_VSTORE, 0, dst_arr.vec_kind, dp, WIRE_NONE, d1, 16);
    uint16_t k32 = emit_const_int(32);
    uint16_t dpn = emit_node(OP_ADD, FLAG_PURE, 0, dp, k32, WIRE_NONE, 0);
    uint16_t spn = emit_node(OP_ADD, FLAG_PURE, 0, sp, k32, WIRE_NONE, 0);
    uint16_t cpn = emit_node(OP_ADD, FLAG_PURE, 0, cp, k32, WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, 0, 0, dpn, WIRE_NONE, WIRE_NONE, d_slot);
    emit_node(OP_FFLOP_WR, 0, 0, spn, WIRE_NONE, WIRE_NONE, s_slot);
    emit_node(OP_FFLOP_WR, 0, 0, cpn, WIRE_NONE, WIRE_NONE, c_slot);
    uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, spn, ep, WIRE_NONE, 0);
    /* Advance the induction variable inside the loop body, before the back edge,
     * so the scalar tail starts at the first element the vector loop did not do. */
    uint16_t ivr = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, iv_loc->slot);
    uint16_t kstep = emit_const_int(step_e);
    uint16_t niv = emit_node(OP_ADD, FLAG_PURE, 0, ivr, kstep, WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, 0, 0, niv, WIRE_NONE, WIRE_NONE, iv_loc->slot);
    emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
    flush_and_invalidate_flops();
    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
    if (getenv("CF_SIMD_DEBUG")) {
        fprintf(stderr, "[simd] V6b MATCH L%u: %.*s[%.*s - k] max\n",
                g_cf.tokens[in_s].line, CF_STR_FMT(dst_name), CF_STR_FMT(src_name));
    }
    return true;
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
    CF_CHECK_STACK();
    if (peek_kind() == TOK_LPAREN && expr_has_short_circuit(cf_token_pos + 1, TOK_RPAREN)) {
        uint32_t p = cf_token_pos + 1;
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
            cf_token_pos++;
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
        cf_token_pos++;
        synth_branch_atom(false, false_lbl);
    }
}

static void synth_branch_true_and(uint32_t true_lbl) {
    if (!scan_next_top_op(cf_token_pos, TOK_LOR, TOK_LAND)) {
        synth_branch_atom(true, true_lbl);
        return;
    }
    uint32_t lbl_skip = alloc_label();
    while (scan_next_top_op(cf_token_pos, TOK_LOR, TOK_LAND)) {
        synth_branch_atom(false, lbl_skip);
        expect_tok(TOK_LAND, "'&&'");
    }
    synth_branch_atom(true, true_lbl);
    emit_label(lbl_skip);
}

static void synth_branch_false_or(uint32_t false_lbl) {
    if (!scan_next_top_op(cf_token_pos, TOK_RPAREN, TOK_LOR)) {
        synth_branch_false_and(false_lbl);
        return;
    }
    uint32_t lbl_true = alloc_label();
    while (scan_next_top_op(cf_token_pos, TOK_RPAREN, TOK_LOR)) {
        synth_branch_true_and(lbl_true);
        expect_tok(TOK_LOR, "'||'");
    }
    synth_branch_false_and(false_lbl);
    emit_label(lbl_true);
}

static void synth_branch_true_or(uint32_t true_lbl) {
    synth_branch_true_and(true_lbl);
    while (peek_kind() == TOK_LOR) {
        cf_token_pos++;
        synth_branch_true_and(true_lbl);
    }
}

static UserLabel *get_or_alloc_user_label(CfStr name) {
    for (uint32_t i = 0; i < s_user_lbl_count; i++) {
        if (cf_str_eq(s_user_lbls[i].name, name)) return &s_user_lbls[i];
    }
    uint32_t label = alloc_label();
    if (s_user_lbl_count == s_user_lbl_capacity) {
        uint32_t capacity = s_user_lbl_capacity ? s_user_lbl_capacity * 2 : 32;
        UserLabel *labels = realloc(s_user_lbls, (size_t)capacity * sizeof(*labels));
        if (!labels) cf_die((int)cur_line(), "cannot grow goto label table");
        s_user_lbls = labels;
        s_user_lbl_capacity = capacity;
    }
    UserLabel *ul = &s_user_lbls[s_user_lbl_count++];
    *ul = (UserLabel){.name = name, .lbl_id = label};
    s_user_lbl_highwater = g_cf.label_count;
    return ul;
}

static void check_computed_goto_target(void) {
    if ((g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL)) ||
        (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64 &&
         g_cf.target_arch != ARCH_RV64))
        cf_die((int)cur_line(), "computed goto requires a hosted ARM64, x86-64 or RV64 target");
}

static uint32_t parse_label_address(void) {
    check_computed_goto_target();
    if (!s_cur_core) cf_die((int)cur_line(), "label address used outside a function");
    cf_token_pos++;
    if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected label name after &&");
    UserLabel *ul = get_or_alloc_user_label(tok_name(cur_tok()));
    cf_token_pos++;
    ul->address_taken = true;
    s_cur_core->label_addresses = 1;
    return ul->lbl_id;
}

static CfStr asm_string(void) {
    if (peek_kind() != TOK_STR) cf_die((int)cur_line(), "expected assembly string");
    const Token *t = cur_tok();
    cf_token_pos++;
    return cf_str(g_cf.str_pool + t->val, t->len);
}

#include "c_inline_asm.inc"

/* The key of a case constant is exactly the wire value the dispatch compares:
 * narrow types truncate (the coerced constant goes through the SXT/UXT
 * extension ops), 64-bit types keep all bits. The key is stored *biased*:
 * signed values have their sign bit flipped so the whole uint64 space sorts
 * in value order and every comparison (sort, dedupe, overlap) can be plain
 * unsigned. switch_case_plain() undoes the bias for emission. */
#define CF_SWITCH_KEY_BIAS UINT64_C(0x8000000000000000)

static uint64_t switch_case_key(int64_t value, CType type, bool is_unsigned) {
    uint64_t key;
    switch (type.base) {
    case TY_BOOL: key = value != 0; break;
    case TY_U8:   key = (uint8_t)value; break;
    case TY_I8:   key = (uint64_t)(int64_t)(int8_t)value; break;
    case TY_U16:  key = (uint16_t)value; break;
    case TY_I16:  key = (uint64_t)(int64_t)(int16_t)value; break;
    case TY_U32:  key = (uint32_t)value; break;
    case TY_I32:  key = (uint64_t)(int64_t)(int32_t)value; break;
    default:      key = (uint64_t)value; break;
    }
    return is_unsigned ? key : key ^ CF_SWITCH_KEY_BIAS;
}

static int64_t switch_case_plain(uint64_t key, bool is_unsigned) {
    return is_unsigned ? (int64_t)key : (int64_t)(key ^ CF_SWITCH_KEY_BIAS);
}

static int switch_case_cmp(const void *a, const void *b) {
    const SwitchCase *x = (const SwitchCase *)a, *y = (const SwitchCase *)b;
    if (x->lo != y->lo) return x->lo < y->lo ? -1 : 1;
    return x->seq < y->seq ? -1 : 1;
}

/* One sorted interval as a leaf: EQ for singletons, the two-compare range
 * check otherwise. Both fall through to the default label on a miss. */
static void emit_switch_tree_leaf(const SwitchCase *c, uint16_t value, CType type,
                                  bool is_unsigned, uint32_t default_label) {
    uint16_t lo = coerce_wire(emit_const_int(switch_case_plain(c->lo, is_unsigned)),
                              word_int_type(false), type);
    uint16_t cmp;
    if (c->lo == c->hi) {
        cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, value, lo, WIRE_NONE, 0);
    } else {
        uint16_t hi = coerce_wire(emit_const_int(switch_case_plain(c->hi, is_unsigned)),
                                  word_int_type(false), type);
        cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, is_unsigned ? CC_HS : CC_GE, value, lo, WIRE_NONE, 0);
        uint16_t upper = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, is_unsigned ? CC_LS : CC_LE,
                                   value, hi, WIRE_NONE, 0);
        cmp = emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, cmp, upper, WIRE_NONE, 0);
    }
    emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)c->label);
    emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)default_label);
}

/* Emit [lo..hi] of the sorted, pairwise-disjoint interval array. The right
 * half falls through; the left half is behind a label. Splits compare against
 * the first key of the right half, so `value < split` proves the left half is
 * the only place the value can match. */
static void emit_switch_tree(uint32_t lo, uint32_t hi, uint16_t value, CType type,
                             bool is_unsigned, uint32_t default_label) {
    if (lo == hi) {
        emit_switch_tree_leaf(&s_switch_sorted[lo], value, type, is_unsigned, default_label);
        return;
    }
    uint32_t m = lo + (hi - lo + 1) / 2;
    uint16_t split = coerce_wire(emit_const_int(switch_case_plain(s_switch_sorted[m].lo, is_unsigned)),
                                 word_int_type(false), type);
    uint16_t ge = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, is_unsigned ? CC_HS : CC_GE,
                            value, split, WIRE_NONE, 0);
    uint32_t left_lbl = alloc_label();
    emit_node(OP_BRZ, 0, 0, ge, WIRE_NONE, WIRE_NONE, (int32_t)left_lbl);
    emit_switch_tree(m, hi, value, type, is_unsigned, default_label);
    emit_label(left_lbl);
    emit_switch_tree(lo, m - 1, value, type, is_unsigned, default_label);
}

static void synth_stmt(void) {
    synth_stmt_value(NULL);
}

/* return f(args); in f itself, as a jump back to the body when the arguments
 * fit in registers.  Emits nothing and returns false otherwise. */
static CF_NOINLINE bool synth_self_tail_call(void) {
    uint32_t tail_pos = cf_token_pos;  /* the function name: bail-out point */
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
    cf_token_pos += 2; /* skip name and '(' */
    ExprVal args[MAX_CALL_ARGS];
    uint16_t nargs = 0;
    if (peek_kind() != TOK_RPAREN) {
        for (;;) {
            if (nargs >= MAX_CALL_ARGS) cf_die((int)cur_line(), "too many call arguments (max %d)", MAX_CALL_ARGS);
            args[nargs++] = synth_assign();
            if (peek_kind() == TOK_COMMA) { cf_token_pos++; continue; }
            break;
        }
    }
    expect_tok(TOK_RPAREN, "')'");
    expect_tok(TOK_SEMI, "';'");
    check_call_arity((int)cur_line(), symbol_name(SYM_CORE, s_cur_core_id), (unsigned)nargs,
                     s_cur_core->num_params, s_cur_core->is_variadic != 0);
    uint16_t coerced[MAX_CALL_ARGS];
    CType ptypes[MAX_CALL_ARGS];
    for (uint16_t i = 0; i < nargs; i++) {
        CType pty = (i < s_cur_core->num_params)
                    ? g_cf.param_types[s_cur_core->param_offset + i] : variadic_arg_type(args[i].type);
        ptypes[i] = pty;
        coerced[i] = convert_value(args[i].wire, args[i].type, pty);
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
    bool stack_args = s_cur_core->local_mem_bytes || s_cur_core->dynamic_stack;
    for (uint16_t i = 0; i < nargs; i++) {
        if (ty_is_float(ptypes[i])) {
            if (n_fp++ >= 8) stack_args = true;
        } else {
            if (n_int++ >= int_regs) stack_args = true;
        }
    }
    if (!stack_args) {
        uint8_t int_idx = 0, fp_idx = 0;
        for (uint16_t i = 0; i < nargs; i++) {
            uint8_t fl = type_wire_flags(ptypes[i]);
            uint8_t ridx = (fl & FLAG_FLOAT) ? fp_idx++ : int_idx++;
            uint16_t an = emit_node(OP_ARG, fl, ridx, coerced[i], WIRE_NONE, WIRE_NONE, 0);
            g_cf.nodes[an].next = 0xFFFFu;
        }
        emit_node(OP_CORE_TAIL, 0, (uint8_t)nargs,
                  WIRE_NONE, WIRE_NONE, WIRE_NONE, s_cur_core_id);
        s_cur_core->has_tail_call = 1;
        g_cf.stat_tail_calls++;
        flush_and_invalidate_flops();
        return true;
    }
    /* Rewind so the ordinary `return expr;` path re-parses the
     * statement, and discard everything the speculative attempt
     * emitted. */
    g_cf.node_count  = saved_nodes;
    g_cf.const_count = saved_consts;
    g_cf.label_count = saved_labels > s_user_lbl_highwater ? saved_labels : s_user_lbl_highwater;
    s_cur_core->local_mem_bytes = 0;
    if (s_cur_core) s_cur_core->num_locals = saved_locals;
    memcpy(s_var_wire, save_vw, sizeof(save_vw));
    memcpy(s_var_dirty, save_vd, sizeof(save_vd));
    cf_token_pos = tail_pos;
    return false;
}

static void synth_stmt_value(ExprVal *value) {
    CF_CHECK_STACK();
    uint16_t k = peek_kind();
    if (k == TOK_KW_CASE || k == TOK_KW_DEFAULT) {
        do {
            if (!s_switch_body || s_switch_body->next == s_switch_body->end ||
                s_switch_labels[s_switch_body->next].token != cf_token_pos)
                cf_die((int)cur_line(), "case or default label outside switch body");
            const SwitchLabel *label = &s_switch_labels[s_switch_body->next++];
            flush_and_invalidate_flops();
            emit_label(label->label);
            cf_token_pos = label->statement;
            k = peek_kind();
        } while (k == TOK_KW_CASE || k == TOK_KW_DEFAULT);
        if (k == TOK_RBRACE) return;
        if (cf_is_type_start(cf_token_pos)) { synth_local_decl(); return; }
    }

    /* The break/continue stacks are fixed at 32 entries and none of the eight
     * push sites checked the depth, so a 33rd nested loop or switch wrote past
     * s_break_lbl[]/s_cont_lbl[]/s_loop_is_switch[] into adjacent .bss.  Every
     * push is reached from one of these four statement keywords, and
     * synth_parallel_sites() re-seeds s_loop_sp to 0 before its own push, so
     * checking here covers all eight. */
    if (s_loop_sp >= 32 &&
        (k == TOK_KW_FOR || k == TOK_KW_WHILE || k == TOK_KW_DO || k == TOK_KW_SWITCH))
        cf_die((int)cur_line(), "nested loops/switches exceed %d", 32);

    if (k == TOK_SEMI) { cf_token_pos++; return; }
    if (k == TOK_LBRACE) { synth_block(NULL); return; }
    const Token *next = cur_tok() + 1;
    if (tok_is_ident_eq(cur_tok(), CF_STR_LIT("__asm__")) ||
        tok_is_ident_eq(cur_tok(), CF_STR_LIT("__asm")) ||
        (tok_is_ident_eq(cur_tok(), CF_STR_LIT("asm")) &&
         (next->kind == TOK_LPAREN || next->kind == TOK_KW_VOLATILE ||
          tok_is_ident_eq(next, CF_STR_LIT("__volatile__")) ||
          tok_is_ident_eq(next, CF_STR_LIT("__volatile"))))) {
        synth_inline_asm();
        return;
    }

    /* User label: `ident: stmt` */
    if (k == TOK_IDENT && g_cf.tokens[cf_token_pos + 1].kind == TOK_COLON) {
        CfStr lname = tok_name(cur_tok());
        cf_token_pos += 2;
        flush_and_invalidate_flops();
        UserLabel *ul = get_or_alloc_user_label(lname);
        if (ul->def_node) cf_die((int)cur_line(), "duplicate label '%.*s'", CF_STR_FMT(lname));
        ul->def_node = g_cf.node_count + 1;
        emit_label(ul->lbl_id);
        if (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
            synth_stmt();
        }
        return;
    }

    if (k == TOK_KW_GOTO) {
        cf_token_pos++;
        if (peek_kind() == TOK_STAR) {
            check_computed_goto_target();
            cf_token_pos++;
            ExprVal address = synth_expr();
            if (!ty_is_ptr_or_arr(address.type)) cf_die((int)cur_line(), "computed goto requires a pointer");
            expect_tok(TOK_SEMI, "';' after computed goto");
            flush_and_invalidate_flops();
            emit_node(OP_JMP_IND, 0, 0, address.wire, WIRE_NONE, WIRE_NONE, 0);
            s_cur_core->label_addresses = 1;
            return;
        }
        if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected label name after goto");
        CfStr lname = tok_name(cur_tok());
        cf_token_pos++;
        expect_tok(TOK_SEMI, "';' after goto");
        uint32_t lid = get_or_alloc_user_label(lname)->lbl_id;
        flush_and_invalidate_flops();
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lid);
        return;
    }

    /* return [expr]; (with automatic O(1) self-tail-call optimization!) */
    if (k == TOK_KW_RETURN) {
        cf_token_pos++;
        if (peek_kind() == TOK_SEMI) {
            cf_token_pos++;
            flush_dirty_flops();
            emit_node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
            flush_and_invalidate_flops();
            return;
        }
        /* Check for direct self-tail-call: return <cur_core_name>(args); */
        if (peek_kind() == TOK_IDENT &&
            tok_is_ident_eq(cur_tok(), symbol_name(SYM_CORE, s_cur_core_id)) &&
            g_cf.tokens[cf_token_pos + 1].kind == TOK_LPAREN &&
            s_cur_core->local_mem_bytes == 0 &&
            !((CF_ABI_DARWIN || cf_target_windows()) && g_cf.target_arch == ARCH_ARM64 &&
              s_cur_core->is_variadic) &&
            !cf_preemptible_function(s_cur_core) && !cf_core_has_quad_abi(s_cur_core) &&
            !ty_is_struct(s_cur_core->ret_type)) {
            uint32_t p = cf_token_pos + 2;
            int depth = 1;
            while (g_cf.tokens[p].kind != TOK_EOF && depth > 0) {
                if (g_cf.tokens[p].kind == TOK_LPAREN) depth++;
                else if (g_cf.tokens[p].kind == TOK_RPAREN) depth--;
                p++;
            }
            if (g_cf.tokens[p].kind == TOK_SEMI && synth_self_tail_call()) return;
        }
        ExprVal rv = synth_expr();
        expect_tok(TOK_SEMI, "';' after return");
        uint16_t rw = convert_value(rv.wire, rv.type, s_cur_core->ret_type);
        flush_dirty_flops();
        emit_node(OP_RET, type_wire_flags(s_cur_core->ret_type), ty_is_quad(s_cur_core->ret_type) ? ARG_QUAD : 0,
                  rw, WIRE_NONE, WIRE_NONE, ty_is_wide_int(s_cur_core->ret_type) ? 8 : 0);
        flush_and_invalidate_flops();
        return;
    }

    /* if (cond) stmt [else stmt] — with automatic Branchless OP_MUX & direct short-circuit! */
    if (k == TOK_KW_IF) {
        cf_token_pos++;
        expect_tok(TOK_LPAREN, "'(' after if");
        if (expr_has_short_circuit(cf_token_pos, TOK_RPAREN)) {
            uint32_t lbl_else = alloc_label();
            uint32_t lbl_end  = alloc_label();
            synth_branch_false_or(lbl_else);
            expect_tok(TOK_RPAREN, "')' after if condition");
            synth_stmt();
            flush_and_invalidate_flops();
            if (peek_kind() == TOK_KW_ELSE) {
                cf_token_pos++;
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
        uint32_t probe = cf_token_pos;
        if (0 && g_cf.target_arch != ARCH_RV64 && g_cf.target_arch != ARCH_XTENSA &&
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
                    cf_token_pos++;
                    while (peek_kind() != TOK_RBRACE) synth_stmt();
                    cf_token_pos++;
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
                    cf_token_pos++;
                    while (peek_kind() != TOK_RBRACE) synth_stmt();
                    cf_token_pos++;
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
                        if (s_cur_core->slots[sl].is_fp) {
                            fl |= FLAG_FLOAT | (s_cur_core->slots[sl].is_f32 ? FLAG_F32 : 0);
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
            cf_token_pos++;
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
        cf_token_pos++;
        uint32_t lbl_top  = alloc_label();
        uint32_t lbl_cont = alloc_label();
        uint32_t lbl_end  = alloc_label();

        expect_tok(TOK_LPAREN, "'(' after while");
        uint32_t cond_pos = cf_token_pos;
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
        uint32_t after_body = cf_token_pos;
        cf_token_pos = cond_pos;
        if (sc_cond) {
            synth_branch_true_or(lbl_top);
            cf_token_pos = after_body;
        } else {
            ExprVal cond2 = synth_expr();
            cf_token_pos = after_body;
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
        cf_token_pos++;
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
        if (expr_has_short_circuit(cf_token_pos, TOK_RPAREN)) {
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

        cf_token_pos++;
        uint32_t prev_locals = s_local_count;
        expect_tok(TOK_LPAREN, "'(' after for");
        /* Record init token range and synthesize init */
        uint32_t init_start = cf_token_pos;
        if (peek_kind() == TOK_SEMI) {
            cf_token_pos++;
        } else if (cf_is_type_start(cf_token_pos)) {
            /* The iteration statement is its own scope: `int i;` followed by
             * `for (int i = ...)` is legal shadowing.  The body block gets a
             * nested scope of its own from synth_block(). */
            uint32_t outer_scope = s_scope_current;
            s_scope_current = ++s_scope_next;
            synth_local_decl();
            s_scope_current = outer_scope;
        } else {
            synth_expr();
            expect_tok(TOK_SEMI, "';' in for init");
        }
        uint32_t init_end = cf_token_pos; /* token just after ';' */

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
            } else if (init_end >= init_start + 6 &&
                       g_cf.tokens[init_end - 2].kind == TOK_INT &&
                       (g_cf.tokens[init_end - 3].kind == TOK_PLUS ||
                        g_cf.tokens[init_end - 3].kind == TOK_MINUS) &&
                       g_cf.tokens[init_end - 4].kind == TOK_IDENT &&
                       g_cf.tokens[init_end - 5].kind == TOK_ASSIGN &&
                       g_cf.tokens[init_end - 6].kind == TOK_IDENT) {
                /* Affine init: `iv = <ident> +/- K`.  Folds to a constant when
                 * <ident> currently holds a literal, i.e. when this loop sits
                 * inside an outer loop that is being unrolled.  Triangular
                 * patterns like the 3-body `for (j = i + 1; j < 3; j++)` only
                 * unroll (and therefore only constant-fold their array indices)
                 * this way. */
                CfStr src_name = tok_name(&g_cf.tokens[init_end - 4]);
                int src_idx = cf_synth_find_local(src_name);
                int64_t base = 0;
                if (src_idx >= 0 && slot_const_value(s_locals[src_idx].slot, &base)) {
                    int64_t k = (int64_t)g_cf.tokens[init_end - 2].val;
                    init_iv_name = tok_name(&g_cf.tokens[init_end - 6]);
                    init_c0 = (g_cf.tokens[init_end - 3].kind == TOK_MINUS) ? base - k : base + k;
                    has_const_init = true;
                }
            }
            (void)eq_p;
        }

        /* Pre-scan cond, step, and body boundaries to detect general unrollable counted loops */
        uint32_t cond_pos = cf_token_pos;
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
        uint16_t cond_kind = (cond_end - cond_pos == 3) ? g_cf.tokens[cond_pos + 1].kind : 0;
        bool cond_ne = (cond_kind == TOK_NE);
        if (body_end > body_pos && cond_end - cond_pos == 3 &&
            g_cf.tokens[cond_pos].kind == TOK_IDENT &&
            (cond_kind == TOK_LT || cond_ne) &&
            s_cur_core->num_locals + 4 < MAX_LOCALS &&
            g_cf.node_count + 1024 < MAX_NODES) {
            CfStr iv_name = tok_name(&g_cf.tokens[cond_pos]);
            int iv_idx = cf_synth_find_local(iv_name);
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
                int b_idx = cf_synth_find_local(bound_name);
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
                    int s_idx = cf_synth_find_local(step_name);
                    step_loc = (s_idx >= 0) ? &s_locals[s_idx] : NULL;
                    if (is_unroll_int_var(step_loc) && step_loc != iv_loc) step_is_var = true;
                }
            }

            bool has_nested, has_ctrl, has_cont, has_branch, has_call, has_decl, has_jump;
            scan_for_body_features(body_pos, body_end,
                                   &has_nested, &has_ctrl, &has_cont,
                                   &has_branch, &has_call, &has_decl, &has_jump);

            bool iv_ok = is_unroll_int_var(iv_loc) &&
                         !has_nested && !has_jump &&
                         !ident_modified_in_tokens(body_pos, body_end, iv_name) &&
                         (!bound_is_var || !ident_modified_in_tokens(body_pos, body_end, bound_name)) &&
                         (!step_is_var  || !ident_modified_in_tokens(body_pos, body_end, step_name));
            bool const_init_match = has_const_init && cf_str_eq(init_iv_name, iv_name);
            uint32_t body_len = body_end - body_pos;

            /* Record parallelizability for the generic path (after the fast paths). */
            par_eligible = !cond_ne && !has_jump && is_unroll_int_var(iv_loc) && const_init_match &&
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

            /* Masked blit (V8): a ternary byte select inside a pointer-walk
             * loop.  Its body is too branchy for the templates below, so it
             * gets its own matcher first.  The ternary's ':' trips the
             * has_jump label heuristic, and the exact body match below is a
             * stronger check than that heuristic anyway. */
            bool iv_ok_blit = is_unroll_int_var(iv_loc) && !has_nested &&
                              !ident_modified_in_tokens(body_pos, body_end, iv_name) &&
                              (!bound_is_var || !ident_modified_in_tokens(body_pos, body_end, bound_name)) &&
                              (!step_is_var  || !ident_modified_in_tokens(body_pos, body_end, step_name));
            if (has_branch && !has_ctrl && !has_call && !has_decl &&
                iv_ok_blit && step_is_const && step_c == 1 && const_init_match &&
                (!cond_ne || init_c0 == 0) &&
                (bound_is_const || bound_is_var)) {
                uint32_t in_s = body_pos, in_e = body_end;
                if (in_e >= in_s + 2 &&
                    g_cf.tokens[in_s].kind == TOK_LBRACE &&
                    g_cf.tokens[in_e - 1].kind == TOK_RBRACE) {
                    in_s++;
                    in_e--;
                }
                if (try_synth_simd_blit(in_s, in_e, body_pos, iv_loc,
                                        bound_is_const, bound_c, bound_loc)) {
                    cf_token_pos = body_end;
                    s_local_count = prev_locals;
                    return;
                }
            }

            /* SIMD before unroll.  Both paths are profitable, but unrolling
             * destroys the loop the vectorizer needs, and one 2-lane iteration
             * is cheaper than the equivalent unrolled scalar bodies.  Without
             * this ordering a 3-trip integrator loop - the shape that dominates
             * N-body kernels - is always unrolled and never vectorised. */
            /* 34 covers a braced two-statement FP pair body (2x16 + braces). */
            if (iv_ok && !cond_ne && !has_branch && !has_ctrl && !has_call && !has_decl &&
                body_len <= 34 && (bound_is_const || bound_is_var) &&
                step_is_const && step_c == 1) {
                uint32_t in_s = body_pos, in_e = body_end;
                if (in_e >= in_s + 2 &&
                    g_cf.tokens[in_s].kind == TOK_LBRACE &&
                    g_cf.tokens[in_e - 1].kind == TOK_RBRACE) {
                    in_s++;
                    in_e--;
                }
                if (try_synth_simd_for(in_s, in_e, body_pos, iv_name, iv_loc,
                                       bound_is_const, bound_c, bound_loc)) {
                    cf_token_pos = body_end;
                    s_local_count = prev_locals;
                    return;
                }
            }

            /* Case A: Full unroll small constant-trip inner loops (1..4 trips, 5..12 call-free trips
             * within size budget, or tiny 1..4-trip call-free nested loops like 3x3/3-body). */
            bool iv_ok_nested = is_unroll_int_var(iv_loc) && !has_jump &&
                                !ident_modified_in_tokens(body_pos, body_end, iv_name);
            if (!cond_ne && (iv_ok || (iv_ok_nested && has_nested)) &&
                const_init_match && bound_is_const && step_is_const && step_c > 0 &&
                bound_c > init_c0 && body_len <= 160) {
                int64_t trips = (bound_c - init_c0 + step_c - 1) / step_c;
                bool full_unroll_ok =
                    (iv_ok && trips >= 1 && trips <= 4) ||
                    (iv_ok && trips >= 5 && trips <= 12 && !has_call &&
                     (uint64_t)trips * (uint64_t)body_len <= 420) ||
                    (iv_ok_nested && has_nested && trips >= 1 && trips <= 4 &&
                     body_len <= 160);
                if (full_unroll_ok) {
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
                        cf_token_pos = body_pos;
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

                    cf_token_pos = body_end;
                    s_local_count = prev_locals;
                    return;
                }
            }

            /* Zero-trip counted loop: the init and the bound are both folded
             * constants and the init already reaches/passes the bound, so the
             * body never runs.  Emit nothing.  This matters beyond the usual
             * dead-code argument: the residual loop's body still *synthesizes*
             * its indexed array accesses (here `px[j]` with a runtime `j`),
             * and those accesses taint the array's stack base, which stops
             * pass_sroa from promoting the array into Flip-Flops even though
             * the loop can never execute. */
            if ((iv_ok || (iv_ok_nested && has_nested)) &&
                const_init_match && bound_is_const && step_is_const && step_c > 0 &&
                init_c0 >= bound_c) {
                flush_dirty_flops();
                cf_token_pos = body_end;
                s_local_count = prev_locals;
                return;
            }

            /* Case B: 4x/2x unroll constant-trip inner loops (e.g. Mandelbrot i < 64, peer scans) */
            if (getenv("CF_UNROLL_DEBUG") && bound_is_const && bound_c >= 1000)
                fprintf(stderr, "[unroll] L%u iv_ok=%d init_match=%d step_const=%d body_len=%u has_call=%d has_cont=%d\n",
                        cur_line(), (int)iv_ok, (int)const_init_match, (int)step_is_const,
                        body_len, (int)has_call, (int)has_cont);
            /* CF_UNROLL2=1 experiments with 2x unrolling of loops Case B refuses:
             * bodies containing nested loops or calls (the 3-Body step loop has
             * both, and the call is inlined later, so the front end cannot know
             * it will disappear).  Capped at 2 so code growth stays bounded. */
            bool unroll_b2 = false;
            if (!(iv_ok && body_len <= 90) && !getenv("CF_NO_UNROLL2") &&
                iv_ok_nested && const_init_match && bound_is_const && step_is_const &&
                step_c > 0 && bound_c > init_c0 && body_len <= 260 &&
                /* Two gates learned by measurement, both needed:
                 *  - a call in the body (it is inlined later and brings the
                 *    div/sqrt with it);
                 *  - a LONG trip count, because unrolling is paid for by many
                 *    iterations.  Without the trip gate this fired on
                 *    Navier-Stokes' 8-trip `it` loop and duplicated the whole
                 *    triple-nested sweep: -43%.  Without the call gate it fired
                 *    on tight arithmetic stencils and bloated them: -41%. */
                has_call) {
                int64_t rtrips = (bound_c - init_c0 + step_c - 1) / step_c;
                if (rtrips >= 1000) unroll_b2 = true;
            }
            if (unroll_b2) {
                unroll_b2 = true;
            }
            if (unroll_b2 ||
                (iv_ok && const_init_match && bound_is_const && step_is_const && step_c > 0 &&
                 bound_c > init_c0 && !has_call && body_len <= 90)) {
                int64_t trips = (bound_c - init_c0 + step_c - 1) / step_c;
                int uf = 0;
                if (!unroll_b2 && trips >= 8 && (trips % 4) == 0 &&
                    init_c0 + trips * step_c == bound_c && body_len <= 80 && !has_cont) {
                    uf = 4;
                } else if (trips >= 8 && (trips % 2) == 0 && init_c0 + trips * step_c == bound_c) {
                    uf = 2;
                }
                if (uf > 0) {
                    uint32_t lbl_top = alloc_label();
                    uint32_t lbl_end = alloc_label();

                    flush_and_invalidate_flops();
                    emit_label(lbl_top);

                    uint16_t saved_nloc = s_cur_core->num_locals;
                    uint16_t saved_nif  = s_cur_core->num_int_flops;
                    uint16_t saved_nff  = s_cur_core->num_fp_flops;
                    uint32_t saved_lmem = s_cur_core->local_mem_bytes;

                    for (int u = 0; u < uf; u++) {
                        if (u > 0 && s_cur_core->local_mem_bytes == saved_lmem) {
                            /* Reuse block-local Flip-Flop slots across unrolled copies (0 extra regs!) */
                            for (uint16_t s = saved_nloc; s < s_cur_core->num_locals; s++) {
                                s_var_wire[s]  = WIRE_NONE;
                                s_var_dirty[s] = 0;
                            }
                            s_cur_core->num_locals    = saved_nloc;
                            s_cur_core->num_int_flops = saved_nif;
                            s_cur_core->num_fp_flops  = saved_nff;
                        }
                        uint32_t lbl_cont = alloc_label();
                        s_break_lbl[s_loop_sp]      = lbl_end;
                        s_cont_lbl[s_loop_sp]       = lbl_cont;
                        s_loop_is_switch[s_loop_sp] = 0;
                        s_loop_sp++;
                        cf_token_pos = body_pos;
                        synth_stmt();
                        s_loop_sp--;
                        if (has_cont) {
                            flush_dirty_flops();
                            emit_label(lbl_cont);
                            flush_and_invalidate_flops();
                        }
                        uint16_t cur = read_flop(iv_loc->slot);
                        uint16_t sw  = emit_const_int(step_c);
                        uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, cur, sw, WIRE_NONE, 0);
                        write_flop(iv_loc->slot, nxt);
                        if (u == uf - 1) {
                            uint16_t bw  = emit_const_int(bound_c);
                            uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nxt, bw, WIRE_NONE, 0);
                            flush_dirty_flops();
                            emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_top);
                            flush_and_invalidate_flops();
                        }
                    }
                    emit_label(lbl_end);

                    cf_token_pos = body_end;
                    s_local_count = prev_locals;
                    return;
                }
            }

            /* Case C0b: V6b shifted-index max/min relaxation (DP updates with a
             * max_int()/min_int() helper, which the other gates exclude). */
            if (!has_nested && !has_ctrl && !has_jump &&
                step_is_const && step_c == 1 && body_len <= 26 &&
                (bound_is_const || bound_is_var)) {
                uint32_t in_s = body_pos, in_e = body_end;
                if (in_e >= in_s + 2 &&
                    g_cf.tokens[in_s].kind == TOK_LBRACE &&
                    g_cf.tokens[in_e - 1].kind == TOK_RBRACE) {
                    in_s++;
                    in_e--;
                }
                if (try_synth_simd_shift_max_for(in_s, in_e, body_pos, iv_name, iv_loc,
                                                 bound_is_const, bound_c, bound_loc)) {
                    cf_token_pos = body_end;
                    s_local_count = prev_locals;
                    return;
                }
            }

            /* Case C0: 128-bit SIMD Conditional Min/Max Relaxation (Floyd-Warshall, DP, clamping) */
            if (iv_ok && has_branch && !has_ctrl && !has_call &&
                step_is_const && step_c == 1 && body_len <= 36 &&
                (bound_is_const || bound_is_var)) {
                uint32_t in_s = body_pos, in_e = body_end;
                if (in_e >= in_s + 2 &&
                    g_cf.tokens[in_s].kind == TOK_LBRACE &&
                    g_cf.tokens[in_e - 1].kind == TOK_RBRACE) {
                    in_s++;
                    in_e--;
                }
                if (try_synth_simd_minmax_for(in_s, in_e, body_pos, iv_name, iv_loc,
                                              bound_is_const, bound_c, bound_loc)) {
                    cf_token_pos = body_end;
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
                    cf_token_pos = body_end;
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
                    int p_idx = cf_synth_find_local(p_name);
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
                        int v_idx = cf_synth_find_local(v_name);
                        val_loc = (v_idx >= 0) ? &s_locals[v_idx] : NULL;
                        if (is_unroll_int_var(val_loc) && val_loc != iv_loc) val_is_v = true;
                    }
                    bool ptr_byte = ptr_loc && !ptr_loc->on_stack &&
                                    ptr_loc->type.ptr_depth == 1 && !ptr_loc->type.is_array &&
                                    !ptr_loc->type.volatile_quals &&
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
                        cf_token_pos = body_pos;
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

                        cf_token_pos = body_end;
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
                        cf_token_pos = body_pos;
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

                        cf_token_pos = body_end;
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
                    int a_idx = cf_synth_find_local(a_name);
                    int p_idx = cf_synth_find_local(p_name);
                    LocalVar *acc_loc = (a_idx >= 0) ? &s_locals[a_idx] : NULL;
                    LocalVar *ptr_loc = (p_idx >= 0) ? &s_locals[p_idx] : NULL;
                    bool acc_ok = acc_loc && !acc_loc->on_stack &&
                                  acc_loc->type.ptr_depth == 0 && !acc_loc->type.is_array &&
                                  (acc_loc->type.base == TY_I64 || acc_loc->type.base == TY_U64 ||
                                   acc_loc->type.base == TY_I32) &&
                                  acc_loc != iv_loc && acc_loc != bound_loc;
                    bool ptr_u8 = ptr_loc && !ptr_loc->on_stack &&
                                  ptr_loc->type.ptr_depth == 1 && !ptr_loc->type.is_array &&
                                  !ptr_loc->type.volatile_quals &&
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
                        cf_token_pos = body_pos;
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

                        cf_token_pos = body_end;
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
                        cf_token_pos = body_pos;
                        synth_stmt();
                    }
                    uint16_t k4  = emit_const_int(4 * step_c);
                    uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, iv_base, k4, WIRE_NONE, 0);
                    write_flop(iv_loc->slot, nxt);
                } else {
                    for (int u = 0; u < 4; u++) {
                        cf_token_pos = body_pos;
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
                cf_token_pos = body_pos;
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

                cf_token_pos = body_end;
                s_local_count = prev_locals;
                return;
            }
        }

        uint32_t lbl_top  = alloc_label();
        uint32_t lbl_step = alloc_label();
        uint32_t lbl_end  = alloc_label();

        uint16_t hls_unroll_uf = 0;
        if ((g_cf.cli_flags & CLI_VERILOG) &&
            cf_hls_pragma_take(cur_line(), CF_HLS_PRAGMA_UNROLL, &hls_unroll_uf) &&
            hls_unroll_uf > 1) {
            par_unroll_lanes = (int)hls_unroll_uf;
        }

        /* RTL / explicit spatial unroll: N datapath lanes in one FSM state. */
        if (par_eligible && (g_cf.par_threads > 1 || hls_unroll_uf > 1) && par_unroll_lanes > 0 &&
            !(g_cf.cli_flags & CLI_BARE_METAL) &&
            ((g_cf.cli_flags & CLI_VERILOG) || g_cf.par_unroll) &&
            try_synth_unroll_for(body_pos, body_end, par_iv_loc,
                                 par_bound_const, par_bound_c, par_bound_loc,
                                 par_step_c, par_unroll_lanes)) {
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
            cf_token_pos = body_end;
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
        step_pos = cf_token_pos;
        bool has_step = (peek_kind() != TOK_RPAREN);
        if (has_step) {
            int depth = 0;
            while (peek_kind() != TOK_EOF) {
                if (peek_kind() == TOK_LPAREN) depth++;
                else if (peek_kind() == TOK_RPAREN) {
                    if (depth == 0) break;
                    depth--;
                }
                cf_token_pos++;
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
        uint32_t after_body = cf_token_pos;
        if (has_step) {
            cf_token_pos = step_pos;
            synth_expr();
        }
        if (has_cond) {
            cf_token_pos = cond_pos;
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
        cf_token_pos = after_body;
        emit_label(lbl_end);

        s_local_count = prev_locals;
        return;
    }

    if (k == TOK_KW_SWITCH) {
        cf_token_pos++;
        expect_tok(TOK_LPAREN, "'(' after switch");
        ExprVal test = synth_expr();
        expect_tok(TOK_RPAREN, "')'");
        uint32_t body = cf_token_pos;
        expect_tok(TOK_LBRACE, "'{' after switch");

        CType type = promote_vararg(test.type);
        uint16_t value = coerce_wire(test.wire, test.type, type);
        flush_and_invalidate_flops();
        uint32_t end_label = alloc_label(), default_label = end_label;
        uint32_t first = s_switch_label_count;
        bool is_unsigned = ty_is_unsigned(type);

        /* Case labels belong to this switch even inside blocks or if arms.
         * Skip the bodies of nested switches. The pre-scan collects the case
         * intervals; dispatch IR is emitted after it, so the collector can
         * sort before deciding between the decision tree and the linear
         * compare chain. */
        uint32_t n_cases = 0;
        bool case_overflow = false;
        int depth = 1;
        for (uint32_t p = cf_token_pos; depth && g_cf.tokens[p].kind != TOK_EOF;) {
            uint16_t tk = g_cf.tokens[p].kind;
            if (tk == TOK_KW_SWITCH) {
                uint32_t close = paren_group_close(p + 1);
                if (!close || g_cf.tokens[close + 1].kind != TOK_LBRACE)
                    cf_die((int)g_cf.tokens[p].line, "expected compound body for nested switch");
                p = skip_for_body_stmt(close + 1);
                if (!p) cf_die((int)cur_line(), "unterminated nested switch");
            } else if (tk == TOK_KW_CASE || tk == TOK_KW_DEFAULT) {
                uint32_t label = alloc_label();
                cf_token_pos = p + 1;
                if (tk == TOK_KW_CASE) {
                    uint64_t lo = switch_case_key(cf_parse_const_expr(), type, is_unsigned);
                    uint64_t hi = lo;
                    if (peek_kind() == TOK_ELLIPSIS) {
                        cf_token_pos++;
                        hi = switch_case_key(cf_parse_const_expr(), type, is_unsigned);
                    }
                    if (n_cases < CF_SWITCH_MAX_TREE_CASES) {
                        uint32_t seq = n_cases;
                        s_switch_cases[seq] = (SwitchCase){lo, hi, seq, label};
                        n_cases = seq + 1;
                    } else {
                        case_overflow = true;
                    }
                } else {
                    if (default_label != end_label) cf_die((int)cur_line(), "duplicate default label");
                    default_label = label;
                }
                expect_tok(TOK_COLON, "':' after switch label");
                s_switch_labels[s_switch_label_count++] = (SwitchLabel){p, cf_token_pos, label};
                p = cf_token_pos;
            } else {
                if (tk == TOK_LBRACE) depth++;
                if (tk == TOK_RBRACE) depth--;
                p++;
            }
        }

        /* The decision tree needs pairwise-disjoint intervals: sorted, a
         * split on the first key of the right half must prove which half can
         * hold the value. Overlapping ranges (or duplicate constants with
         * distinct labels) fall back to the linear chain, which keeps the
         * first-match-in-source-order behaviour. Identical duplicate
         * singletons are dropped instead: the earliest label wins there too,
         * and dropping keeps common `case X: case X:` noise on the fast path. */
        bool use_tree = n_cases > 0 && !case_overflow;
        if (use_tree) {
            memcpy(s_switch_sorted, s_switch_cases, n_cases * sizeof(*s_switch_sorted));
            qsort(s_switch_sorted, n_cases, sizeof(*s_switch_sorted), switch_case_cmp);
            uint32_t kept = 0;
            for (uint32_t i = 0; i < n_cases; i++) {
                if (kept && s_switch_sorted[kept - 1].lo == s_switch_sorted[i].lo &&
                    s_switch_sorted[kept - 1].hi == s_switch_sorted[i].hi)
                    continue;   /* identical duplicate: first label wins */
                if (kept && s_switch_sorted[kept - 1].hi >= s_switch_sorted[i].lo) {
                    use_tree = false;   /* overlapping intervals */
                    break;
                }
                s_switch_sorted[kept++] = s_switch_sorted[i];
            }
            /* Only adopt the compacted count when the whole array is usable;
             * on overlap the source-order fallback still needs every case. */
            if (use_tree) n_cases = kept;
        }

        if (use_tree) {
            bool emitted_tbl = false;
            if (g_cf.target_arch == ARCH_ARM64 && !(g_cf.cli_flags & CLI_VERILOG) &&
                !is_unsigned && n_cases >= 6 &&
                g_cf.switch_tbl_count < MAX_SWITCH_TABLES) {
                int64_t lo_v = switch_case_plain(s_switch_sorted[0].lo, is_unsigned);
                int64_t hi_v = switch_case_plain(s_switch_sorted[n_cases - 1].hi, is_unsigned);
                uint64_t span = (hi_v >= lo_v) ? ((uint64_t)(hi_v - lo_v) + 1ULL) : 0ULL;
                if (span >= 6ULL && span <= 256ULL &&
                    g_cf.switch_lbl_count + span <= MAX_SWITCH_ENTRIES) {
                    uint64_t covered = 0;
                    for (uint32_t ci = 0; ci < n_cases; ci++) {
                        int64_t clo = switch_case_plain(s_switch_sorted[ci].lo, is_unsigned);
                        int64_t chi = switch_case_plain(s_switch_sorted[ci].hi, is_unsigned);
                        covered += (uint64_t)(chi - clo) + 1ULL;
                    }
                    if (covered * 2ULL >= span) {
                        uint32_t tid = g_cf.switch_tbl_count++;
                        uint32_t off = g_cf.switch_lbl_count;
                        g_cf.switch_lbl_count += (uint32_t)span;
                        g_cf.switch_tables[tid].entry_offset = off;
                        g_cf.switch_tables[tid].count        = (uint32_t)span;
                        g_cf.switch_tables[tid].default_lbl  = default_label;
                        g_cf.switch_tables[tid].min_val      = lo_v;
                        for (uint32_t k2 = 0; k2 < (uint32_t)span; k2++) {
                            g_cf.switch_labels[off + k2] = default_label;
                        }
                        for (uint32_t ci = 0; ci < n_cases; ci++) {
                            int64_t clo = switch_case_plain(s_switch_sorted[ci].lo, is_unsigned);
                            int64_t chi = switch_case_plain(s_switch_sorted[ci].hi, is_unsigned);
                            for (int64_t v2 = clo; v2 <= chi; v2++) {
                                g_cf.switch_labels[off + (uint32_t)(v2 - lo_v)] = s_switch_sorted[ci].label;
                            }
                        }
                        flush_dirty_flops();
                        emit_node(OP_SWITCH_TBL, 0, 0, value, WIRE_NONE, WIRE_NONE, (int32_t)tid);
                        flush_and_invalidate_flops();
                        s_cur_core->no_inline = 1;
                        emitted_tbl = true;
                    }
                }
            }
            if (!emitted_tbl) {
                emit_switch_tree(0, n_cases - 1, value, type, is_unsigned, default_label);
            }
        } else if (case_overflow) {
            /* More cases than the tree table holds: rewind and emit the
             * linear chain from the tokens, exactly as before. Labels and
             * table entries from the first pass are discarded unused. */
            s_switch_label_count = first;
            default_label = end_label;
            cf_token_pos = body;
            for (uint32_t p = cf_token_pos, depth2 = 1;
                 depth2 && g_cf.tokens[p].kind != TOK_EOF;) {
                uint16_t tk = g_cf.tokens[p].kind;
                if (tk == TOK_KW_SWITCH) {
                    uint32_t close = paren_group_close(p + 1);
                    p = skip_for_body_stmt(close + 1);
                } else if (tk == TOK_KW_CASE || tk == TOK_KW_DEFAULT) {
                    uint32_t label = alloc_label();
                    cf_token_pos = p + 1;
                    if (tk == TOK_KW_CASE) {
                        uint16_t constant = emit_const_int(cf_parse_const_expr());
                        constant = coerce_wire(constant, word_int_type(false), type);
                        bool range = peek_kind() == TOK_ELLIPSIS;
                        uint8_t cc = range ? (is_unsigned ? CC_HS : CC_GE) : CC_EQ;
                        uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc,
                                                 value, constant, WIRE_NONE, 0);
                        if (range) {
                            cf_token_pos++;
                            uint16_t end = emit_const_int(cf_parse_const_expr());
                            end = coerce_wire(end, word_int_type(false), type);
                            uint8_t upper_cc = is_unsigned ? CC_LS : CC_LE;
                            uint16_t upper = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL,
                                                       upper_cc, value, end, WIRE_NONE, 0);
                            cmp = emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, cmp, upper, WIRE_NONE, 0);
                        }
                        emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)label);
                    } else {
                        if (default_label != end_label) cf_die((int)cur_line(), "duplicate default label");
                        default_label = label;
                    }
                    expect_tok(TOK_COLON, "':' after switch label");
                    s_switch_labels[s_switch_label_count++] = (SwitchLabel){p, cf_token_pos, label};
                    p = cf_token_pos;
                } else {
                    if (tk == TOK_LBRACE) depth2++;
                    if (tk == TOK_RBRACE) depth2--;
                    p++;
                }
            }
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)default_label);
        } else {
            /* Overlapping intervals in source order: the linear chain is the
             * only form that keeps first-match semantics. */
            for (uint32_t i = 0; i < n_cases; i++) {
                const SwitchCase *c = &s_switch_cases[i];
                uint16_t lo = coerce_wire(emit_const_int(switch_case_plain(c->lo, is_unsigned)),
                                          make_type(TY_I64), type);
                bool range = c->lo != c->hi;
                uint8_t cc = range ? (is_unsigned ? CC_HS : CC_GE) : CC_EQ;
                uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, value, lo, WIRE_NONE, 0);
                if (range) {
                    uint16_t hi = coerce_wire(emit_const_int(switch_case_plain(c->hi, is_unsigned)),
                                              make_type(TY_I64), type);
                    uint16_t upper = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL,
                                               is_unsigned ? CC_LS : CC_LE, value, hi, WIRE_NONE, 0);
                    cmp = emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, cmp, upper, WIRE_NONE, 0);
                }
                emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)c->label);
            }
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)default_label);
        }

        SwitchBody labels = {first, s_switch_label_count};
        SwitchBody *outer = s_switch_body;
        s_switch_body = &labels;
        s_break_lbl[s_loop_sp] = end_label;
        s_loop_is_switch[s_loop_sp++] = 1;
        cf_token_pos = body;
        synth_block(NULL);
        s_loop_sp--;
        s_switch_body = outer;
        s_switch_label_count = first;
        flush_and_invalidate_flops();
        emit_label(end_label);
        return;
    }

    if (k == TOK_KW_BREAK) {
        cf_token_pos++;
        expect_tok(TOK_SEMI, "';'");
        if (s_loop_sp <= 0) cf_die((int)cur_line(), "break outside loop/switch");
        flush_and_invalidate_flops();
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)s_break_lbl[s_loop_sp - 1]);
        return;
    }
    if (k == TOK_KW_CONTINUE) {
        cf_token_pos++;
        expect_tok(TOK_SEMI, "';'");
        int sp = s_loop_sp - 1;
        while (sp >= 0 && s_loop_is_switch[sp]) sp--;
        if (sp < 0) cf_die((int)cur_line(), "continue outside loop");
        flush_and_invalidate_flops();
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)s_cont_lbl[sp]);
        return;
    }

    /* Expression statement */
    ExprVal expression = synth_expr();
    expect_tok(TOK_SEMI, "';'");
    if (value) *value = expression;
}

/* ============================================================================
 * Mini `addr_taken` Escape Prescan for Function Body
 * ============================================================================ */
/* Tokens allowed inside a cast's parenthesized specifier, beyond the keyword
 * set covered by cf_is_type_start: pointers and array suffixes. Nested parens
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
     * cf_is_type_start (keywords or typedefs), pointers, array suffixes, and
     * struct/union/enum tags. */
    for (uint32_t i = open + 1; i < close; i++) {
        uint16_t k = g_cf.tokens[i].kind;
        if (k == TOK_LPAREN) return false;
        if (cf_is_type_start(i)) continue;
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
    reset_escaped_names();
    uint32_t p = body_tok;
    int depth = 0;
    while (g_cf.tokens[p].kind != TOK_EOF) {
        uint16_t k = g_cf.tokens[p].kind;
        if (k == TOK_LBRACE) depth++;
        else if (k == TOK_RBRACE) { depth--; if (depth == 0) break; }
        else if (tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("__builtin_alloca")) &&
                 g_cf.tokens[p + 1].kind == TOK_LPAREN) s_cur_core->dynamic_stack = true;
        else if (k == TOK_AMP) {
            /* Unary '&ident' or '&(ident)' / '&((ident))': check predecessor
             * isn't an expression end. A preceding ')' is *either* binary
             * `(expr) & x` *or* a cast like `(void *)&x`; decide by whether the
             * parens enclose a type.  The parenthesized forms matter because
             * macro expansions routinely produce `&(B)`. */
            uint16_t prev = (p > 0) ? g_cf.tokens[p - 1].kind : TOK_SEMI;
            bool is_unary = (prev != TOK_IDENT && prev != TOK_INT && prev != TOK_CHAR &&
                             prev != TOK_FLOAT && prev != TOK_RBRACK);
            if (prev == TOK_RPAREN) is_unary = parens_are_cast(p - 1);
            if (is_unary) {
                uint32_t q = p + 1, open = 0;
                while (g_cf.tokens[q].kind == TOK_LPAREN) { open++; q++; }
                if (g_cf.tokens[q].kind == TOK_IDENT) {
                    bool wrapped = true;
                    for (uint32_t k = 0; k < open; k++) {
                        if (g_cf.tokens[q + 1 + k].kind != TOK_RPAREN) { wrapped = false; break; }
                    }
                    if (wrapped) record_escaped_name(tok_name(&g_cf.tokens[q]));
                }
            }
        }
        p++;
    }
}

/* ============================================================================
 * Two-Pass Top-Level Translation Unit Synthesizer
 * ============================================================================ */
static void record_glob_init(uint32_t off, uint8_t mk, int64_t val) {
    bool object = (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0;
    uint32_t width = cf_mem_width(mk);
    /* The object writer groups initializers by aligned 8-byte words. */
    if (object && (off & 7u) + width > 8) {
        for (uint32_t i = 0; i < width; i++) {
            uint8_t byte = (uint8_t)((uint64_t)val >> (8 * i));
            cf_record_global_initializer((GlobalInit){off + i, MEM_U8, INIT_VALUE, 0, byte});
        }
        return;
    }
    cf_record_global_initializer((GlobalInit){off, mk, INIT_VALUE, 0, val});
}

static int64_t parse_const_val_for_type(CType ty);

static void parse_global_bitfield(uint32_t off, const StructField *field) {
    int line = (int)cur_line();
    ConstInt value = parse_const_cond(true);
    if (const_is_fp(value.type)) value = convert_const(value, field->type, true, line);
    unsigned width = field->bit_size - 1, shift = field->bit_shift;
    if (s_check_overflow && width && field->type.base != TY_BOOL && !ty_is_unsigned(field->type))
        check_const_signed_range(value, width, line);
    uint64_t val = field->type.base == TY_BOOL ? value.bits != 0 : value.bits;
    while (width) {
        unsigned count = 8 - shift;
        if (count > width) count = width;
        uint8_t mask = (uint8_t)(bit_mask(count) << shift);
        uint8_t bits = (uint8_t)((val << shift) & mask);
        cf_record_global_initializer((GlobalInit){off++, MEM_U8, INIT_MASKED_BYTE, mask, bits});
        val >>= count;
        width -= count;
        shift = 0;
    }
}

/* Assign storage after the enclosing initializer has established its size. */
static uint16_t defer_static_literal(void) {
    if (s_cur_core) cf_die((int)cur_line(), "block-scope compound literal is not a static initializer");
    if (g_cf.global_count >= MAX_GLOBALS) cf_die((int)cur_line(), "too many global variables");
    cf_token_pos++;
    CType type = cf_parse_type_name();
    expect_tok(TOK_RPAREN, "')' before compound literal initializer");
    uint16_t id = (uint16_t)g_cf.global_count++;
    GlobalVar *var = &g_cf.globals[id];
    memset(var, 0, sizeof(*var));
    var->is_static = var->has_init = 1;
    var->type = type;
    var->data_off = cf_token_pos;
    s_static_literals[s_static_literal_count++] = id;
    uint32_t depth = 0;
    do {
        uint16_t k = peek_kind();
        if (k == TOK_EOF) cf_die((int)cur_line(), "unterminated compound literal initializer");
        if (k == TOK_LBRACE) depth++;
        if (k == TOK_RBRACE) depth--;
        cf_token_pos++;
    } while (depth);
    return id;
}

static bool has_static_conditional(void) {
    unsigned depth = 0;
    for (uint32_t p = cf_token_pos; p < g_cf.tok_count; p++) {
        uint16_t k = g_cf.tokens[p].kind;
        if (!depth) {
            if (k == TOK_QUEST) return true;
            if (k == TOK_COMMA || k == TOK_SEMI || k == TOK_COLON || k == TOK_EOF) break;
        }
        if (k == TOK_LPAREN || k == TOK_LBRACK || k == TOK_LBRACE) depth++;
        else if (k == TOK_RPAREN || k == TOK_RBRACK || k == TOK_RBRACE) {
            if (!depth) break;
            depth--;
        }
    }
    return false;
}

static bool parse_static_address(GlobalInit *init, CType *type, bool addressed, bool unary) {
    CF_CHECK_STACK();
    uint32_t start = cf_token_pos;
    if (!unary && !addressed && has_static_conditional()) {
        bool take_yes = const_truth(parse_const_prec(1, true));
        expect_tok(TOK_QUEST, "'?' in constant conditional expression");
        GlobalInit yes = *init, no = *init;
        CType yes_type = {0}, no_type = {0};
        if (!parse_static_address(&yes, &yes_type, false, false))
            yes.val = (int64_t)parse_const_cond(take_yes).bits;
        expect_tok(TOK_COLON, "':' in constant conditional expression");
        if (!parse_static_address(&no, &no_type, false, false))
            no.val = (int64_t)parse_const_cond(!take_yes).bits;
        *init = take_yes ? yes : no;
        *type = take_yes ? yes_type : no_type;
        return true;
    } else if (peek_kind() == TOK_LPAREN && !is_compound_literal(cf_token_pos)) {
        cf_token_pos++;
        if (cf_is_type_start(cf_token_pos)) {
            CType cast = cf_parse_type_name();
            expect_tok(TOK_RPAREN, "')' after constant pointer cast");
            if (!cast.ptr_depth || !parse_static_address(init, type, false, true)) goto no_address;
            *type = cast;
        } else {
            if (!parse_static_address(init, type, addressed, false)) goto no_address;
            expect_tok(TOK_RPAREN, "')' after constant address");
        }
    } else if (peek_kind() == TOK_AMP && !addressed) {
        cf_token_pos++;
        if (!parse_static_address(init, type, true, true)) goto no_address;
    } else {
        CType object = {0};
        if (peek_kind() == TOK_LAND) {
            init->sym_kind = INIT_LABEL;
            init->sym_id = parse_label_address();
            *type = addr_of_type(make_type(TY_VOID));
        } else if (is_string_token(cur_tok())) {
            init->sym_kind = INIT_STRING;
            init->val = string_pool_offset(cur_tok());
            object = string_element_type(cur_tok());
            cf_decl_apply_dims(&object, cur_tok()->len + 1u);
            cf_token_pos++;
        } else if (is_compound_literal(cf_token_pos)) {
            init->sym_kind = INIT_GLOBAL;
            init->sym_id = defer_static_literal();
            object = g_cf.globals[init->sym_id].type;
        } else if (peek_kind() == TOK_IDENT) {
            CfStr name = tok_name(cur_tok());
            int local = cf_synth_find_local(name);
            int id = local >= 0 ? s_locals[local].global_idx : cf_synth_find_symbol(SYM_GLOBAL, name);
            if (local >= 0 && id < 0) goto no_address;
            if (id >= 0) {
                cf_token_pos++;
                if (g_cf.globals[id].thread_local)
                    cf_die((int)cur_line(), "thread-local address is not a constant initializer");
                init->sym_kind = INIT_GLOBAL;
                init->sym_id = (uint16_t)id;
                object = g_cf.globals[id].type;
                init->val = parse_subobject_offset(&object, false);
            } else if ((id = cf_synth_find_symbol(SYM_CORE, name)) >= 0) {
                cf_token_pos++;
                init->sym_kind = INIT_CORE;
                init->sym_id = (uint16_t)id;
            } else if ((id = cf_synth_find_symbol(SYM_EXTERN, name)) >= 0) {
                cf_token_pos++;
                if (g_cf.externs[id].thread_local)
                    cf_die((int)cur_line(), "thread-local address is not a constant initializer");
                init->sym_kind = INIT_EXTERN;
                init->sym_id = (uint16_t)id;
                if (g_cf.externs[id].is_var) {
                    object = g_cf.externs[id].ret_type;
                    init->val = parse_subobject_offset(&object, false);
                }
            }
        }
        if (!init->sym_kind) goto no_address;
        if (addressed && object.base) *type = addr_of_type(object);
        else if (object.is_array && !object.ptr_to_arr) *type = cf_ptr_to(object);
    }
    while (!unary && (peek_kind() == TOK_PLUS || peek_kind() == TOK_MINUS)) {
        uint16_t op = peek_kind();
        if (addressed || !type->ptr_depth)
            cf_die((int)cur_line(), "constant pointer arithmetic requires an object pointer");
        cf_token_pos++;
        uint64_t delta = parse_const_prec(binop_prec(op) + 1, true).bits;
        delta *= cf_type_size(cf_deref_type(*type));
        init->val = (int64_t)((uint64_t)init->val + (op == TOK_MINUS ? -delta : delta));
    }
    return true;

no_address:
    cf_token_pos = start;
    return false;
}

static void parse_glob_scalar_init(uint32_t off, CType ty) {
    uint8_t addr_mk = ((ty.fn_sig || ty.ptr_depth) && cf_target_ilp32()) ? MEM_U32 : MEM_I64;
    GlobalInit init = {.data_off = off, .mem_kind = addr_mk};
    CType address_type = {0};
    if ((ty.fn_sig || ty.ptr_depth) && parse_static_address(&init, &address_type, false, false)) {
        cf_record_global_initializer(init);
        return;
    }
    if (ty_is_quad(ty)) {
        int line = (int)cur_line();
        long double value = convert_const(parse_const_cond(true), ty, true, line).fp;
        int64_t bits[2] = {0, 0};
        memcpy(bits, &value, sizeof(value));
        if (cf_uses_x87_quad()) bits[1] &= 0xFFFF;   /* exponent+sign; zero padding */
        record_glob_init(off, MEM_I64, bits[0]);
        record_glob_init(off + 8, MEM_I64, bits[1]);
        return;
    }
    int64_t val = parse_const_val_for_type(ty);
    record_glob_init(off, type_to_mem_kind(ty), val);
}

static uint32_t parse_glob_init_into(uint32_t data_off, CType *ty, bool standalone) {
    CF_CHECK_STACK();
    bool flexible = standalone && ty_is_struct(*ty);
    uint32_t extent = 0;
    if (ty_is_struct(*ty) && is_compound_literal(cf_token_pos)) {
        cf_token_pos++;
        CType literal = cf_parse_type_name();
        expect_tok(TOK_RPAREN, "')' before record literal initializer");
        if (!ty_is_struct(literal) || literal.base != ty->base)
            cf_die((int)cur_line(), "record initializer has a different type from its object");
        flexible = false;
    }
    const Token *string = array_init_string(*ty);
    if (string) {
        consume_array_init_string(string);
        CType element = cf_array_element(*ty);
        uint32_t count = string->len + 1u, unit = cf_type_size(element);
        if (!ty->array_len) ty->array_len = count;
        for (uint32_t i = 0; i < count && i < ty->array_len; i++)
            record_glob_init(data_off + i * unit, type_to_mem_kind(element), string_unit(string, i));
    } else if (peek_kind() == TOK_LBRACE && (is_init_array(*ty) || ty_is_struct(*ty))) {
        InitCursor cursor = open_init_cursor(*ty, data_off);
        cursor.allow_flexible = flexible;
        cf_token_pos++;
        while (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
            InitSlot slot = init_next_slot(&cursor);
            if (peek_kind() != TOK_LBRACE) {
                CType value = make_type(TY_VOID);
                if ((is_init_array(slot.type) || ty_is_struct(slot.type)) && is_compound_literal(cf_token_pos)) {
                    uint32_t saved = cf_token_pos++;
                    value = cf_parse_type_name();
                    cf_token_pos = saved;
                }
                slot = init_elide_braces(&cursor, slot, value);
            }
            bool bitfield = slot.field && slot.field->bit_size;
            uint32_t size = bitfield ? (slot.field->bit_shift + slot.field->bit_size + 6u) / 8u
                                     : cf_type_size(slot.type);
            uint64_t last = (uint64_t)slot.offset + (uint64_t)slot.repeat * slot.stride;
            if (last + size > DATA_ARENA_SIZE)
                cf_die((int)cur_line(), "global data arena overflow");
            uint32_t start = g_cf.global_init_count;
            if (bitfield) parse_global_bitfield(slot.offset, slot.field);
            else size = parse_glob_init_into(slot.offset, &slot.type, false);
            if (last + size > DATA_ARENA_SIZE)
                cf_die((int)cur_line(), "global data arena overflow");
            if (flexible && last + size - data_off > extent)
                extent = (uint32_t)(last + size - data_off);
            uint32_t end = g_cf.global_init_count;
            for (uint32_t i = 1; i <= slot.repeat; i++) {
                for (uint32_t j = start; j < end; j++) {
                    GlobalInit init = g_cf.global_inits[j];
                    init.data_off += i * slot.stride;
                    if (init.sym_kind == INIT_VALUE) record_glob_init(init.data_off, init.mem_kind, init.val);
                    else cf_record_global_initializer(init);
                }
            }
            if (peek_kind() != TOK_COMMA) break;
            cf_token_pos++;
        }
        expect_tok(TOK_RBRACE, "'}'");
        close_init_cursor();
        if (is_init_array(*ty) && !ty->array_len) ty->array_len = cursor.count;
    } else if (peek_kind() == TOK_LBRACE) {
        cf_token_pos++;
        parse_glob_scalar_init(data_off, *ty);
        if (peek_kind() == TOK_COMMA) cf_token_pos++;
        expect_tok(TOK_RBRACE, "'}' after scalar initializer");
    } else {
        parse_glob_scalar_init(data_off, *ty);
    }
    uint32_t nominal = cf_type_size(*ty);
    return extent > nominal ? extent : nominal;
}

static int64_t parse_const_val_for_type(CType ty) {
    int line = (int)cur_line();
    ConstInt value = convert_const(parse_const_cond(true), ty, true, line);
    if (ty_is_f32(ty)) {
        float fv = (float)value.fp;
        uint32_t bits = 0;
        memcpy(&bits, &fv, 4);
        return (int64_t)(uint64_t)bits;
    }
    if (ty_is_float(ty)) {
        double dv = (double)value.fp;
        int64_t bits = 0;
        memcpy(&bits, &dv, 8);
        return bits;
    }
    return (int64_t)value.bits;
}

static void retain_body(uint16_t index, uint16_t *queue, uint32_t *count) {
    if (index == UINT16_MAX || s_func_bodies[index].reachable) return;
    s_func_bodies[index].reachable = true;
    queue[(*count)++] = index;
}

static CF_SCRATCH(uint16_t, s_object_by_core, MAX_CORES);
static CF_SCRATCH(uint16_t, s_object_queue, MAX_CORES);

static CF_NOINLINE void find_object_bodies(void) {
    uint64_t static_names[256] = {0};
    uint32_t count = 0;
    memset(s_object_by_core, 0xff, MAX_CORES * sizeof(*s_object_by_core));
    for (uint32_t i = 0; i < s_func_body_count; i++) {
        FuncBodyInfo *body = &s_func_bodies[i];
        s_object_by_core[body->core_id] = (uint16_t)i;
        if (!g_cf.cores[body->core_id].is_static || body->core_id == g_cf.main_core_id) {
            retain_body((uint16_t)i, s_object_queue, &count);
            continue;
        }
        /* Retain definitions with static locals as their initialization also
         * emits data and may refer to other internal symbols. */
        for (uint32_t j = body->body_tok; j < body->body_end; j++) {
            if (g_cf.tokens[j].kind == TOK_KW_STATIC) {
                retain_body((uint16_t)i, s_object_queue, &count);
                break;
            }
        }
        if (!body->reachable) {
            CfStr name = symbol_name(SYM_CORE, body->core_id);
            static_names[(uint8_t)name.ptr[0]] |= UINT64_C(1) << (name.len % 64);
        }
    }
    for (uint32_t i = 0; i < g_cf.global_init_count; i++) {
        const GlobalInit *init = &g_cf.global_inits[i];
        if (init->sym_kind == INIT_CORE) retain_body(s_object_by_core[init->sym_id], s_object_queue, &count);
    }
    /* A matching identifier is enough to retain an internal definition. This
     * includes taking its address as well as a direct call. */
    for (uint32_t i = 0; i < count && count < s_func_body_count; i++) {
        const FuncBodyInfo *body = &s_func_bodies[s_object_queue[i]];
        for (uint32_t j = body->body_tok; j < body->body_end; j++) {
            const Token *token = &g_cf.tokens[j];
            if (token->kind != TOK_IDENT) continue;
            CfStr name = tok_name(token);
            /* Most names cannot refer to an unvisited static definition. */
            if (!(static_names[(uint8_t)name.ptr[0]] & (UINT64_C(1) << (name.len % 64)))) continue;
            int cid = cf_synth_find_symbol(SYM_CORE, name);
            if (cid >= 0) retain_body(s_object_by_core[cid], s_object_queue, &count);
        }
    }
}

/* Keep 16-bit wire indexes local to each function until it is loaded into a
 * batch. Calls, labels and native relocations keep their translation-unit IDs. */
static void save_object_ir(FuncBodyInfo *body) {
#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
    uint32_t body_index = (uint32_t)(body - s_func_bodies);
    cf_arm64_object_pipeline_body(body_index, g_cf.node_count);
#endif
    size_t required = s_object_ir_used + g_cf.node_count;
    if (required > s_object_ir_capacity) {
        size_t capacity = s_object_ir_capacity ? s_object_ir_capacity * 2 : 4096;
        while (capacity < required) capacity *= 2;
        if (capacity > SIZE_MAX / sizeof(*s_object_ir)) cf_die(0, "object netlist overflow");
        Node *nodes = realloc(s_object_ir, capacity * sizeof(*nodes));
        if (!nodes) cf_die(0, "cannot save object netlist");
        s_object_ir = nodes;
        s_object_ir_capacity = capacity;
    }
    body->ir_offset = s_object_ir_used;
    body->ir_count = g_cf.node_count;
    memcpy(s_object_ir + s_object_ir_used, g_cf.nodes, g_cf.node_count * sizeof(*g_cf.nodes));
    s_object_ir_used = required;
    g_cf.node_count = 0;
}

#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
void cf_seek_object_batch(uint32_t start) {
    s_object_ir_next = start;
    s_object_ir_limit = 0;
    s_object_batches_loaded = 0;
    g_cf.partial_object_ir = cf_batches_object_ir();
}
#endif

bool cf_load_object_batch(void) {
    uint32_t limit = s_object_ir_limit ? s_object_ir_limit : s_func_body_count;
    while (s_object_ir_next < limit && !s_func_bodies[s_object_ir_next].ir_count)
        s_object_ir_next++;
    if (s_object_ir_next == limit) return false;

    for (uint32_t c = 0; c < g_cf.core_count; c++)
        g_cf.cores[c].start_node = g_cf.cores[c].end_node = 0;
    g_cf.node_count = 0;
    for (; s_object_ir_next < limit; s_object_ir_next++) {
        const FuncBodyInfo *body = &s_func_bodies[s_object_ir_next];
        if (!body->ir_count) continue;
        uint32_t start = g_cf.node_count, end = start + body->ir_count;
        if (end > MAX_NODES) break;
        IPCore *core = &g_cf.cores[body->core_id];
        core->start_node = start;
        core->end_node = end;
        for (uint32_t i = 0; i < body->ir_count; i++) {
            Node node = s_object_ir[body->ir_offset + i];
            if (node.in0 != WIRE_NONE) node.in0 += (uint16_t)start;
            if (node.in1 != WIRE_NONE) node.in1 += (uint16_t)start;
            if (node.in2 != WIRE_NONE) node.in2 += (uint16_t)start;
            g_cf.nodes[start + i] = node;
        }
        g_cf.node_count = end;
    }
    while (s_object_ir_next < limit && !s_func_bodies[s_object_ir_next].ir_count)
        s_object_ir_next++;
    g_cf.partial_object_ir = s_object_batches_loaded != 0 ||
                             s_object_ir_next != limit || s_object_ir_limit != 0;
    s_object_batches_loaded++;
    return true;
}

static void reset_synthesis(void) {
    s_call_arg_count   = 0;
    s_var_snapshot_count = 0;
    close_all_init_cursors();
    s_switch_body      = NULL;
    s_switch_label_count = 0;
    s_enum_count       = 0;
    s_func_body_count  = 0;
    s_object_ir_used   = 0;
    s_object_ir_next   = 0;
    s_object_ir_limit  = 0;
    s_object_batches_loaded = 0;
    g_cf.partial_object_ir = cf_batches_object_ir();
    s_static_literal_count = 0;
    s_cur_core = NULL;
    s_local_count = s_user_lbl_count = s_user_lbl_highwater = 0;
    s_scope_next = s_scope_current = 0;
    s_scope_count = 0;
    s_parameter_scope = 0;
    s_static_local_seq = 0;
    cf_token_pos              = 0;

    /* The name indexes must be cleared with the tables they describe. */
    sym_index_clear_all();
    cf_decl_reset();
}

static uint32_t parse_function_asm_label(void) {
    if (!tok_is_ident_eq(cur_tok(), CF_STR_LIT("__asm__")) &&
        !tok_is_ident_eq(cur_tok(), CF_STR_LIT("__asm")) &&
        !tok_is_ident_eq(cur_tok(), CF_STR_LIT("asm"))) return 0;
    if (!(g_cf.cli_flags & CLI_HOSTED_OBJ))
        cf_die((int)cur_line(), "function assembler labels require native object output");
    cf_token_pos++;
    expect_tok(TOK_LPAREN, "'(' before function assembler label");
    uint32_t label = (uint32_t)cur_tok()->val + 1;
    CfStr text = asm_string();
    if (!text.len || isdigit((unsigned char)text.ptr[0]))
        cf_die((int)cur_line(), "invalid function assembler label");
    for (size_t i = 0; i < text.len; i++) {
        unsigned char c = (unsigned char)text.ptr[i];
        if (!isalnum(c) && c != '_' && c != '.' && c != '$')
            cf_die((int)cur_line(), "invalid function assembler label");
    }
    expect_tok(TOK_RPAREN, "')' after function assembler label");
    return label;
}

/* C99 6.7.5.3: repeated declarations must agree.  An empty parameter list
 * (num_params == 0) is unspecified, so it does not constrain the arity. */
static bool fn_signature_matches(CType old_ret, uint8_t old_np, uint32_t old_off, bool old_va,
                                 CType new_ret, uint8_t new_np, uint32_t new_off, bool new_va) {
    if (!cf_type_compatible(old_ret, new_ret)) return false;
    if (old_va != new_va) return false;
    if (old_np && new_np) {
        if (old_np != new_np) return false;
        for (uint8_t i = 0; i < old_np; i++)
            if (!cf_type_compatible(g_cf.param_types[old_off + i],
                                    g_cf.param_types[new_off + i]))
                return false;
    }
    return true;
}

static void register_function_prototype(CfStr name, FnSig sig, DeclAttributes attrs, uint32_t label) {
    int eid = cf_synth_find_symbol(SYM_EXTERN, name);
    if (eid < 0) {
        if (g_cf.extern_count >= MAX_EXTERNS) cf_die((int)cur_line(), "too many externs");
        eid = (int)g_cf.extern_count++;
        memset(&g_cf.externs[eid], 0, sizeof(g_cf.externs[eid]));
        sym_index_add(SYM_EXTERN, eid, name);
    }
    ExternFn *ef = &g_cf.externs[eid];
    /* Virtual-header declarations may be redeclared with a user signature;
     * only an object/function kind clash is invalid. */
    if (ef->name[0] && ef->is_var)
        cf_die((int)cur_line(), "redefinition of '%.*s' as a different kind of symbol",
               CF_STR_FMT(name));
    uint8_t visibility = cf_merge_visibility(ef->visibility, attrs.visibility);
    bool no_inline = ef->no_inline || attrs.no_inline;
    bool weak = ef->weak || attrs.weak;
    FnNullability nullability = function_nullability(sig, &attrs);
    merge_function_nullability(&nullability, &ef->nullability);
    if (ef->asm_label) {
        if (label && strcmp(g_cf.str_pool + label - 1, g_cf.str_pool + ef->asm_label - 1))
            cf_die((int)cur_line(), "conflicting assembler labels for '%.*s'", CF_STR_FMT(name));
        label = ef->asm_label;
    }
    memset(ef, 0, sizeof(*ef));
    ef->asm_label = label;
    cf_str_terminate(ef->name, name);
    ef->ret_type = sig.ret_type;
    ef->param_offset = sig.param_offset;
    ef->num_params = sig.num_params;
    ef->is_variadic = sig.is_variadic;
    ef->visibility = visibility;
    ef->no_inline = no_inline;
    ef->weak = weak;
    ef->nullability = nullability;
    int cid = cf_synth_find_symbol(SYM_CORE, name);
    if (cid >= 0) {
        g_cf.cores[cid].no_inline |= no_inline;
        g_cf.cores[cid].weak |= weak;
        merge_function_nullability(&g_cf.cores[cid].nullability, &nullability);
    }
}

/* ============================================================================
 * Read-only by-value aggregate parameter demotion.
 *
 * C requires a by-value struct parameter to be a distinct object, so the
 * prologue copies the caller's aggregate into the callee's frame.  When the
 * body never writes that copy and never lets its address escape, the copy is
 * unobservable -- but it is not free: pixel_draw() takes the canvas clip Rect
 * by value and is called once per pixel, so the copy (and the field reloads it
 * forces) dominates line_draw.  Aliasing is only safe when nothing in the body
 * can observe the difference either, so this bails on any store outside the
 * copy, any call (which could mutate the caller's object through an alias) and
 * any non-memory use of the private frame slot.  The caller's object is then
 * read directly and the copy stores are dropped.
 * ========================================================================== */
static bool param_base_is(uint16_t w, uint8_t op, int32_t imm) {
    if (w == WIRE_NONE || w >= g_cf.node_count) return false;
    const Node *n = &g_cf.nodes[w];
    return !(n->flags & FLAG_DEAD) && n->op == op && n->imm == imm;
}

static void demote_readonly_struct_param(uint32_t start, uint32_t end,
                                         uint32_t off, uint32_t sz, uint16_t addr_slot) {
    uint16_t src_addr = WIRE_NONE;
    uint32_t copy_stores = 0;

    /* Pass 1: validate that the private slot is only read, and that every
     * write to it is the prologue copy from the incoming address. */
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        uint8_t op = n->op;
        if (op == OP_CORE_CALL || op == OP_CORE_TAIL || op == OP_EXTERN_CALL ||
            op == OP_CALL_IND || op == OP_MEM_BLOCK || op == OP_TLS_ADDR ||
            cf_op_is_atomic(op)) {
            /* A call may write the caller's object through another alias, so the
             * by-value copy would be observable.  Give up. */
            return;
        }
        uint16_t ops[3] = { n->in0, n->in1, n->in2 };
        for (int k = 0; k < 3; k++) {
            uint16_t w = ops[k];
            if (!param_base_is(w, OP_STACK_ADDR, (int32_t)off)) continue;
            if (k != 0 || n->in1 != WIRE_NONE || n->imm < 0 || (uint32_t)n->imm >= sz)
                return;                       /* address escapes / out-of-object use */
            if (op == OP_MEM_LD) continue;      /* plain read of the object */
            if (op != OP_MEM_ST || n->in2 == WIRE_NONE) return;
            const Node *v = &g_cf.nodes[n->in2];
            if (v->op != OP_MEM_LD || v->in1 != WIRE_NONE || v->imm != n->imm ||
                !param_base_is(v->in0, OP_FFLOP_RD, (int32_t)addr_slot))
                return;                       /* write that is not the prologue copy */
            if (src_addr == WIRE_NONE) src_addr = v->in0;
            copy_stores++;
        }
        if (op == OP_MEM_ST || op == OP_POKE8 || op == OP_POKE32 || op == OP_POKE64 ||
            op == OP_VSTORE || op == OP_ATOMIC_ST) {
            /* Any store outside the copy could mutate the caller's object (if the
             * base aliases it) and make the by-value semantics observable. */
            if (op != OP_MEM_ST || !param_base_is(n->in0, OP_STACK_ADDR, (int32_t)off)) return;
        }
    }
    if (src_addr == WIRE_NONE || copy_stores == 0) return;

    /* Pass 2: rewrite reads onto the caller's object and drop the copy. */
    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_MEM_LD && param_base_is(n->in0, OP_STACK_ADDR, (int32_t)off)) {
            n->in0 = src_addr;
        } else if (n->op == OP_MEM_ST && param_base_is(n->in0, OP_STACK_ADDR, (int32_t)off)) {
            n->op = OP_NOP;
            n->in0 = n->in1 = n->in2 = WIRE_NONE;
            n->flags |= FLAG_DEAD;
        }
    }
}

static void synth_body_range(uint32_t first, uint32_t end, bool compact_object, bool batch_object) {
    for (uint32_t f = first; f < end; f++) {
        FuncBodyInfo *fb = &s_func_bodies[f];
        uint32_t saved_consts = g_cf.const_count;
        uint32_t saved_labels = g_cf.label_count;
        uint32_t saved_strings = g_cf.str_used;
        s_cur_core_id = fb->core_id;
        s_cur_core    = &g_cf.cores[fb->core_id];
        s_cur_core->start_node      = g_cf.node_count;
        s_cur_core->num_locals      = 0;
        s_cur_core->num_int_flops   = 0;
        s_cur_core->num_fp_flops    = 0;
        s_cur_core->local_mem_bytes = 0;

        {
            uint32_t fn_line = g_cf.tokens[fb->body_tok].line;
            if (cf_hls_pragma_take(fn_line, CF_HLS_PRAGMA_KERNEL, NULL)) {
                s_cur_core->hls_kernel = 1;
            }
            uint16_t ii_val = 0;
            if (cf_hls_pragma_take(fn_line, CF_HLS_PRAGMA_PIPELINE, &ii_val)) {
                s_cur_core->hls_pipeline_ii = (uint8_t)(ii_val ? ii_val : 1u);
            }
            uint8_t rbits = 64;
            bool runs = false;
            c_type_hls_info(s_cur_core->ret_type, &rbits, &runs);
            s_cur_core->hls_ret_bits = rbits;
            s_cur_core->hls_ret_unsigned = runs ? 1u : 0u;
        }

        s_local_count    = 0;
        s_scope_next     = 0;
        s_scope_current  = 0;
        s_current_scope  = 0;
        s_loop_sp        = 0;
        s_user_lbl_count = s_user_lbl_highwater = 0;
        for (uint32_t i = 0; i < MAX_LOCALS; i++) {
            s_var_wire[i]  = WIRE_NONE;
            s_var_dirty[i] = 0;
        }

        prescan_escaped_locals(fb->body_tok);

        /* Struct params whose private frame copy is a candidate for demotion. */
        uint32_t demote_off[MAX_CALL_ARGS];
        uint32_t demote_sz[MAX_CALL_ARGS];
        uint16_t demote_slot[MAX_CALL_ARGS];
        uint8_t  demote_n = 0;

        /* Allocate Flip-Flops for parameters (and spill to stack if &param taken) */
        for (uint8_t p = 0; p < s_cur_core->num_params; p++) {
            CType pty = g_cf.param_types[s_cur_core->param_offset + p];
            if (p < 16) {
                uint8_t pbits = 64;
                bool puns = false;
                c_type_hls_info(pty, &pbits, &puns);
                s_cur_core->hls_param_bits[p] = pbits;
                s_cur_core->hls_param_unsigned[p] = puns ? 1u : 0u;
            }
            FunctionParam *param = &g_cf.body_params[s_cur_core->body_param_offset + p];
            bool is_fp = ty_is_float(pty);
            uint16_t slot = cf_add_core_slot(s_cur_core, (FlopSlot){
                .is_fp = is_fp, .is_f32 = ty_is_f32(pty),
            });
            if (!ty_is_quad(pty) && !ty_is_wide_int(pty)) cf_flop_count(s_cur_core, is_fp);

            LocalVar *lv = push_local(param->name);
            lv->type        = pty;
            lv->global_idx  = -1;

            if (ty_is_quad(pty) || ty_is_wide_int(pty)) {
                lv->on_stack = 1;
                lv->stack_off = reserve_local_storage(pty, 0);
                param->quad_offset = lv->stack_off;
            } else if (atomic_object(pty) || cf_volatile_qualified(pty) ||
                       is_escaped_name(param->name) || ty_is_struct(pty)) {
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
                    emit_object_copy(sa, pw, sz, volatile_mem_aux(pty), 0);
                    if (!cf_volatile_qualified(pty) && demote_n < MAX_CALL_ARGS) {
                        demote_off[demote_n]  = lv->stack_off;
                        demote_sz[demote_n]   = sz;
                        demote_slot[demote_n] = slot;
                        demote_n++;
                    }
                } else {
                    LVal slv = { LV_MEM, 0, sa, WIRE_NONE, 0, 0, pty };
                    emit_mem_store(slv, pw);
                }
            } else {
                lv->on_stack = 0;
                lv->slot     = slot;
                if (!is_fp && !ty_is_ptr_or_arr(pty) && cf_type_size(pty) < 8) {
                    uint16_t pw = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                            (int32_t)slot);
                    s_var_wire[slot] = normalize_incoming(pw, pty);
                    s_var_dirty[slot] = 1;
                }
            }
        }

        uint32_t saved_type_scope = s_current_scope;
        s_current_scope = fb->param_scope;
        cf_token_pos = fb->body_tok;
        synth_block_in_scope(NULL, true);   /* parameters share the body scope */
        s_current_scope = saved_type_scope;
        flush_dirty_flops();

        if (!g_cf.no_opt) {
            for (uint8_t d = 0; d < demote_n; d++) {
                demote_readonly_struct_param(s_cur_core->start_node, g_cf.node_count,
                                             demote_off[d], demote_sz[d], demote_slot[d]);
            }
        }

        for (uint32_t ul = 0; ul < s_user_lbl_count; ul++) {
            UserLabel *label = &s_user_lbls[ul];
            if (!label->def_node) {
                cf_die(0, "undefined goto label '%.*s' in function '%s'",
                       CF_STR_FMT(label->name), s_cur_core->name);
            }
            g_cf.nodes[label->def_node - 1].aux = label->address_taken;
        }

        /* Ensure implicit return at end of function */
        if (g_cf.node_count == s_cur_core->start_node ||
            g_cf.nodes[g_cf.node_count - 1].op != OP_RET) {
            if (s_cur_core->ret_type.base == TY_VOID && s_cur_core->ret_type.ptr_depth == 0) {
                emit_node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
            } else if (ty_is_quad(s_cur_core->ret_type)) {
                CType type = s_cur_core->ret_type;
                uint16_t zero = quad_result_slot(type);
                emit_zero_stack_bytes((uint32_t)g_cf.nodes[zero].imm, 16);
                emit_node(OP_RET, 0, ARG_QUAD, zero, WIRE_NONE, WIRE_NONE, 0);
            } else if (ty_is_wide_int(s_cur_core->ret_type)) {
                uint16_t zero = wide_from_const(0);
                emit_node(OP_RET, 0, 0, zero, WIRE_NONE, WIRE_NONE, 8);
            } else {
                uint16_t z = ty_is_f32(s_cur_core->ret_type) ? emit_const_f32(0.0f)
                           : (ty_is_float(s_cur_core->ret_type) ? emit_const_f64(0) : emit_const_int(0));
                emit_node(OP_RET, type_wire_flags(s_cur_core->ret_type), 0, z, WIRE_NONE, WIRE_NONE, 0);
            }
        }

        /* 16-byte align local_mem_bytes */
        s_cur_core->local_mem_bytes = (s_cur_core->local_mem_bytes + 15u) & ~15u;
        s_cur_core->end_node = g_cf.node_count;
        if (compact_object && !fb->reachable) {
            /* Keep validation of unused definitions without retaining their IR. */
            g_cf.node_count = s_cur_core->start_node;
            g_cf.const_count = saved_consts;
            g_cf.label_count = saved_labels;
            g_cf.str_used = saved_strings;
            s_cur_core->is_defined = 0;
        } else if (batch_object) {
            save_object_ir(fb);
        }
    }
}

#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
static enum ObjectBodyKind object_body_kind(const FuncBodyInfo *body) {
    enum ObjectBodyKind result = OBJECT_BODY_WORKER;
    for (uint32_t i = body->body_tok; i < body->body_end; i++) {
        uint16_t kind = g_cf.tokens[i].kind;
        if (kind == TOK_IDENT && g_cf.tokens[i].len >= 5 &&
            !memcmp(tok_name(&g_cf.tokens[i]).ptr, "__sl_", 5)) return OBJECT_BODY_UNSAFE;
        if (kind == TOK_KW_STATIC) result = OBJECT_BODY_STATIC;
        if (kind == TOK_KW_EXTERN || kind == TOK_KW_TYPEDEF) return OBJECT_BODY_BARRIER;
        if (kind != TOK_KW_STRUCT && kind != TOK_KW_UNION && kind != TOK_KW_ENUM) continue;

        /* Bare references to a record known at the start of the region do
         * not change type lookup. Parse all definitions in source order. */
        const Token *tag = &g_cf.tokens[i + 1];
        const Token *after = tag + 1;
        if (tag->kind != TOK_IDENT || is_attribute(tag) || is_attribute(after) ||
            after->kind == TOK_LBRACE ||
            (kind != TOK_KW_ENUM && cf_synth_find_symbol(SYM_STRUCT, tok_name(tag)) < 0))
            return OBJECT_BODY_BARRIER;
    }
    return result;
}

bool cf_synth_object_body_span(uint32_t first, uint32_t end) {
    uint32_t externs = g_cf.extern_count, globals = g_cf.global_count;
    uint32_t records = g_cf.struct_count, enums = s_enum_count;
    s_check_span_declarations = true;
    for (uint32_t i = first; i < end; i++) {
        FuncBodyInfo *body = &s_func_bodies[i];
        body->ir_count = 0;
        if (body->object_kind == OBJECT_BODY_WORKER)
            synth_body_range(i, i + 1, true, true);
    }
    s_object_ir_next = first;
    s_object_ir_limit = end;
    return !s_object_span_mutates_decls && externs == g_cf.extern_count &&
           globals == g_cf.global_count && records == g_cf.struct_count &&
           enums == s_enum_count && !cf_decl_warned_about_attributes();
}

typedef struct {
    uint32_t first, end, tokens;
} ObjectSourceSpan;

static int compare_source_spans(const void *ap, const void *bp) {
    const ObjectSourceSpan *a = ap, *b = bp;
    if (a->tokens != b->tokens) return a->tokens > b->tokens ? -1 : 1;
    return (a->first > b->first) - (a->first < b->first);
}

static void dispatch_source_spans(ObjectSourceSpan *spans, unsigned count) {
    /* Dispatch the longest work first to shorten the tail of the batch. */
    qsort(spans, count, sizeof(*spans), compare_source_spans);
    for (unsigned i = 0; i < count; i++)
        cf_arm64_object_source_span(spans[i].first, spans[i].end, false);
}

static CF_NOINLINE bool synth_object_source_spans(void) {
    unsigned jobs = cf_arm64_object_source_jobs();
    if (!jobs || cf_decl_warned_about_attributes()) return false;
    for (uint32_t i = 0; i < g_cf.global_count; i++)
        if (!g_cf.globals[i].byte_size) return false;
    uint32_t worker_tokens = 0;
    unsigned barriers = 0;
    for (uint32_t i = 0; i < s_func_body_count; i++) {
        FuncBodyInfo *body = &s_func_bodies[i];
        enum ObjectBodyKind kind = object_body_kind(body);
        if (kind == OBJECT_BODY_UNSAFE) return false;
        body->object_kind = kind;
        if (kind == OBJECT_BODY_BARRIER) barriers++;
        if (kind == OBJECT_BODY_WORKER) {
            worker_tokens += body->body_end - body->body_tok;
        } else {
            /* Leave diagnostics from serial declarations in source order. */
            for (uint32_t j = body->body_tok; j < body->body_end; j++)
                if (is_attribute(&g_cf.tokens[j])) return false;
        }
    }
    if (barriers > 8 || worker_tokens < 50000) return false;
    uint32_t target = worker_tokens / jobs;
    uint32_t start = 0, pending = 0;
    ObjectSourceSpan spans[MAX_CORES];
    unsigned span_count = 0;
    bool have_parent_ir = false;
    /* Each region ends before a declaration that can affect later syntax. */
    cf_arm64_object_source_begin();
    for (uint32_t i = 0; i < s_func_body_count; i++) {
        FuncBodyInfo *body = &s_func_bodies[i];
        if (body->object_kind == OBJECT_BODY_WORKER) {
            uint32_t tokens = body->body_end - body->body_tok;
            if (pending && pending + tokens > target && (pending >= target / 2 || tokens >= target)) {
                spans[span_count++] = (ObjectSourceSpan){start, i, pending};
                start = i;
                pending = 0;
            }
            pending += tokens;
        } else {
            if (body->object_kind == OBJECT_BODY_BARRIER) {
                if (pending) spans[span_count++] = (ObjectSourceSpan){start, i, pending};
                dispatch_source_spans(spans, span_count);
                span_count = 0;
                start = i + 1;
                pending = 0;
            }
            uint32_t globals = g_cf.global_count;
            /* A body with a static local can also declare a function with
             * block scope. Preserve source order for that declaration. */
            s_check_span_declarations = body->object_kind == OBJECT_BODY_STATIC;
            s_object_span_mutates_decls = false;
            synth_body_range(i, i + 1, true, true);
            s_check_span_declarations = false;
            if (s_object_span_mutates_decls) {
                s_object_span_mutates_decls = false;
                cf_arm64_object_source_cancel();
                return true;
            }
            for (uint32_t g = globals; g < g_cf.global_count; g++) {
                if (!g_cf.globals[g].byte_size) {
                    cf_arm64_object_source_cancel();
                    return true;
                }
            }
            have_parent_ir |= body->ir_count != 0;
        }
    }
    if (pending) spans[span_count++] = (ObjectSourceSpan){start, s_func_body_count, pending};
    dispatch_source_spans(spans, span_count);
    if (have_parent_ir) cf_arm64_object_source_span(0, s_func_body_count, true);
    for (uint32_t i = 0; i < s_func_body_count; i++) {
        const FuncBodyInfo *body = &s_func_bodies[i];
        if (!body->reachable) g_cf.cores[body->core_id].is_defined = 0;
    }
    return true;
}
#endif

void cf_synth_program(bool check_overflow, bool generated_source) {
    s_check_overflow = check_overflow;
    s_generated_source = generated_source;
    cf_reset_ir();
    g_cf.object_ir_batched = cf_batches_object_ir();
    reset_synthesis();
    s_cur_core_id = -1;
    (void)cf_const_expr_in_array_bound(false);

    /* ---- Pass A: Top-level declarations (types, globals, externs, func headers) ---- */
    while (peek_kind() != TOK_EOF) {
        if (peek_kind() == TOK_SEMI) { cf_token_pos++; continue; }
        if (cf_is_static_assert()) { cf_parse_static_assert(); continue; }

        if (peek_kind() == TOK_VIRTUAL_EXTERN) {
            const VirtualPrototype *proto = (const VirtualPrototype *)(uintptr_t)cur_tok()->val;
            FnSig sig;
            if (cf_virtual_signature(proto, &sig)) {
                CfStr name = tok_name(cur_tok() + proto->name_token);
                cf_token_pos += proto->token_count;
                register_function_prototype(name, sig, (DeclAttributes){0}, 0);
                continue;
            }
        }

        if (peek_kind() == TOK_KW_TYPEDEF) {
            cf_parse_typedef_decl();
            continue;
        }

        bool is_ext = false, is_stat = false;
        DeclAttributes common = {0};
        CType base = cf_parse_type_spec_attrs(&is_ext, &is_stat, &common);
        if (peek_kind() == TOK_SEMI) {
            /* Standalone `struct S { ... };`, `union U { ... };`, or `enum E { ... };` */
            cf_token_pos++;
            continue;
        }

        CType ty = base;
        cf_parse_pointer_stars(&ty);
        CfStr name;
        CfStr pnames[MAX_CALL_ARGS];
        bool is_fn_ptr_var = false, nested_function = false;
        if (is_fn_ptr_declarator()) {
            CType fpt;
            cf_try_parse_fn_ptr_decl(ty, &name, &fpt, pnames);
            ty = fpt;
            nested_function = is_function_type(ty);
            is_fn_ptr_var = !nested_function;
            if (!name.len) cf_die((int)cur_line(), "expected declaration identifier");
        } else {
            name = cf_parse_declarator_name(&ty, false);
            if (!name.len) cf_die((int)cur_line(), "expected declaration identifier");
        }
        DeclAttributes attrs = common;
        parse_attributes(&attrs);

        if (!is_fn_ptr_var && (peek_kind() == TOK_LPAREN || is_function_type(ty))) {
            if (attrs.thread_local)
                cf_die((int)cur_line(), "_Thread_local requires an object declaration");
            if (attrs.alignment || attrs.packed)
                cf_die((int)cur_line(), "object alignment attributes require an object declaration");
            FnSig sig = nested_function ? g_cf.fn_sigs[ty.fn_sig - 1] : cf_parse_fn_parameters(ty, pnames);
            ty = sig.ret_type;
            uint8_t nparams = sig.num_params;
            bool is_va = sig.is_variadic;
            uint32_t asm_label = parse_function_asm_label();
            parse_attributes(&attrs);
            if (asm_label && (is_stat || peek_kind() != TOK_SEMI || cf_synth_find_symbol(SYM_CORE, name) >= 0))
                cf_die((int)cur_line(), "assembler labels are supported on external function declarations");

            if (is_stat && attrs.weak)
                cf_die((int)cur_line(), "weak function requires external linkage");
            if (peek_kind() == TOK_SEMI) {
                cf_token_pos++;
                /* Reserve core storage for definitions and internal declarations. */
                if (!is_stat || is_ext) {
                    register_function_prototype(name, sig, attrs, asm_label);
                } else {
                    /* Forward declaration of internal function */
                    int cid = cf_synth_find_symbol(SYM_CORE, name);
                    if (cid < 0) {
                        if (g_cf.core_count >= MAX_CORES) cf_die((int)cur_line(), "too many functions");
                        cid = (int)g_cf.core_count++;
                        IPCore *c = &g_cf.cores[cid];
                        cf_reset_core(c);
                        cf_str_terminate(c->name, name);
                        sym_index_add(SYM_CORE, cid, name);
                        c->ret_type    = ty;
                        c->param_offset = sig.param_offset;
                        c->num_params  = nparams;
                        c->is_variadic = is_va ? 1 : 0;
                        c->is_static   = 1;
                    }
                    g_cf.cores[cid].no_inline |= attrs.no_inline;
                    FnNullability nullability = function_nullability(sig, &attrs);
                    merge_function_nullability(&g_cf.cores[cid].nullability, &nullability);
                }
            } else if (peek_kind() == TOK_LBRACE) {
                int cid = cf_synth_find_symbol(SYM_CORE, name);
                int eid = cf_synth_find_symbol(SYM_EXTERN, name);
                if (cf_synth_find_symbol(SYM_GLOBAL, name) >= 0)
                    cf_die((int)cur_line(), "redefinition of '%.*s' as a different kind of symbol",
                           CF_STR_FMT(name));
                if (cid >= 0) {
                    IPCore *old = &g_cf.cores[cid];
                    if (old->is_defined)
                        cf_die((int)cur_line(), "redefinition of function '%.*s'", CF_STR_FMT(name));
                    if (old->is_static != (is_stat ? 1 : 0))
                        cf_die((int)cur_line(), "%s declaration of '%.*s' follows %s declaration",
                               is_stat ? "static" : "non-static", CF_STR_FMT(name),
                               is_stat ? "non-static" : "static");
                    if (!fn_signature_matches(old->ret_type, old->num_params, old->param_offset,
                                              old->is_variadic != 0, ty, nparams, sig.param_offset,
                                              is_va != 0))
                        cf_die((int)cur_line(), "conflicting types for '%.*s'", CF_STR_FMT(name));
                }
                if (eid >= 0) {
                    ExternFn *ef = &g_cf.externs[eid];
                    if (ef->is_var)
                        cf_die((int)cur_line(), "redefinition of '%.*s' as a different kind of symbol",
                               CF_STR_FMT(name));
                    if (is_stat)
                        cf_die((int)cur_line(), "static declaration of '%.*s' follows non-static declaration",
                               CF_STR_FMT(name));
                    if (!fn_signature_matches(ef->ret_type, ef->num_params, ef->param_offset,
                                              ef->is_variadic != 0, ty, nparams, sig.param_offset,
                                              is_va != 0))
                        cf_die((int)cur_line(), "conflicting types for '%.*s'", CF_STR_FMT(name));
                }
                bool internal = is_stat || (cid >= 0 && g_cf.cores[cid].is_static);
                if (eid >= 0 && g_cf.externs[eid].asm_label)
                    cf_die((int)cur_line(), "assembler label on a function definition is unsupported");
                uint8_t visibility = cf_merge_visibility(eid >= 0 ? g_cf.externs[eid].visibility : 0,
                                                      attrs.visibility);
                bool no_inline = attrs.no_inline || (cid >= 0 && g_cf.cores[cid].no_inline) ||
                                 (eid >= 0 && g_cf.externs[eid].no_inline);
                FnNullability nullability = function_nullability(sig, &attrs);
                if (cid >= 0) merge_function_nullability(&nullability, &g_cf.cores[cid].nullability);
                if (eid >= 0) merge_function_nullability(&nullability, &g_cf.externs[eid].nullability);
                if (cid < 0) {
                    if (g_cf.core_count >= MAX_CORES) cf_die((int)cur_line(), "too many functions");
                    cid = (int)g_cf.core_count++;
                    sym_index_add(SYM_CORE, cid, name);
                }
                IPCore *c = &g_cf.cores[cid];
                cf_reset_core(c);
                cf_str_terminate(c->name, name);
                c->ret_type    = ty;
                c->param_offset = sig.param_offset;
                c->body_param_offset = cf_save_body_params(pnames, nparams);
                c->num_params  = nparams;
                c->is_variadic = is_va ? 1 : 0;
                c->is_defined  = 1;
                c->is_static  = internal;
                c->private_abi = s_generated_source && internal && nparams &&
                                 cf_str_eq(pnames[0], CF_STR_LIT(CF_TFORTH_RESULT_LENGTH));
                c->visibility = visibility;
                c->no_inline = no_inline;
                c->weak = attrs.weak || (eid >= 0 && g_cf.externs[eid].weak);
                c->nullability = nullability;

                if (cf_str_eq(name, CF_STR_LIT("main")) || cf_str_eq(name, CF_STR_LIT("kmain"))) {
                    g_cf.main_core_id = cid;
                }

                FuncBodyInfo *fb = &s_func_bodies[s_func_body_count++];
                fb->core_id  = cid;
                fb->body_tok = cf_token_pos;
                fb->param_scope = cf_synth_parameter_scope();
                fb->reachable = false;
                fb->ir_count = 0;

                /* Skip balanced { ... } body */
                int depth = 0;
                while (peek_kind() != TOK_EOF) {
                    if (peek_kind() == TOK_LBRACE) depth++;
                    else if (peek_kind() == TOK_RBRACE) { depth--; cf_token_pos++; if (depth == 0) break; continue; }
                    cf_token_pos++;
                }
                fb->body_end = cf_token_pos;
            } else {
                cf_die((int)cur_line(), "expected ';' or '{' after function header");
            }
            continue;
        }

        /* Global variable declaration(s) */
        for (;;) {
            cf_parse_array_dimensions(&ty, false);
            parse_attributes(&attrs);
            if (attrs.packed)
                cf_die((int)cur_line(), "packed attribute must be applied to a struct, union or field");
            if (g_cf.global_count >= MAX_GLOBALS) cf_die((int)cur_line(), "too many global variables");

            /* `extern int x;` with no initializer declares an object that lives
             * in another translation unit (or libc, e.g. stdout/stderr).  Do
             * not reserve arena space for it: register it as an extern and
             * load the real object through dlsym at each use site. */
            if (is_ext && peek_kind() != TOK_ASSIGN) {
                register_extern_var(name, ty, attrs);
                if (peek_kind() == TOK_COMMA) {
                    cf_token_pos++;
                    ty = base;
                    attrs = common;
                    cf_parse_pointer_stars(&ty);
                    if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected global name");
                    name = tok_name(cur_tok());
                    cf_token_pos++;
                    continue;
                }
                break;
            }

            uint32_t gi = g_cf.global_count++;
            GlobalVar *gv = &g_cf.globals[gi];
            memset(gv, 0, sizeof(*gv));
            /* Repeated file-scope declarations are tentative definitions or
             * redefinitions.  Resolve them through the symbol table in every
             * output mode, not only the native-object writer. */
            int prior = cf_synth_find_symbol(SYM_GLOBAL, name);
            int decl = cf_synth_find_symbol(SYM_EXTERN, name);
            if (decl >= 0 && !g_cf.externs[decl].is_var)
                cf_die((int)cur_line(), "redefinition of '%.*s' as a different kind of symbol",
                       CF_STR_FMT(name));
            /* An `extern` declaration before the first definition has external
             * linkage; a later `static` definition of the same object would
             * change it.  `static int g; extern int g;` stays legal. */
            if (decl >= 0 && is_stat && prior < 0 && g_cf.externs[decl].is_var)
                cf_die((int)cur_line(), "static declaration of '%.*s' follows non-static declaration",
                       CF_STR_FMT(name));
            if ((decl >= 0 && g_cf.externs[decl].thread_local != attrs.thread_local) ||
                (prior >= 0 && g_cf.globals[prior].thread_local != attrs.thread_local))
                cf_die((int)cur_line(), "conflicting thread storage for '%.*s'", CF_STR_FMT(name));
            gv->thread_local = attrs.thread_local;
            gv->weak = attrs.weak || (decl >= 0 && g_cf.externs[decl].weak) ||
                       (prior >= 0 && g_cf.globals[prior].weak);
            if (is_stat && gv->weak)
                cf_die((int)cur_line(), "weak object requires external linkage");
            gv->visibility = cf_merge_visibility(decl >= 0 ? g_cf.externs[decl].visibility : 0,
                                               attrs.visibility);
            if (prior >= 0)
                gv->visibility = cf_merge_visibility(g_cf.globals[prior].visibility, gv->visibility);
            cf_str_terminate(gv->name, name);
            sym_index_add(SYM_GLOBAL, gi, name);
            gv->is_static = is_stat ? 1 : 0;
            gv->has_init = peek_kind() == TOK_ASSIGN;
            if (prior >= 0 && g_cf.globals[prior].is_static != gv->is_static)
                cf_die((int)cur_line(), "%s declaration of '%s' follows %s declaration",
                       gv->is_static ? "static" : "non-static", gv->name,
                       gv->is_static ? "non-static" : "static");

            /* Parse optional initializer first if unsized array `int a[] = {1,2,3};` */
            uint32_t al = object_alignment(ty, attrs.alignment);
            if (prior >= 0 && g_cf.globals[prior].alignment > al)
                al = g_cf.globals[prior].alignment;
            gv->alignment = (uint8_t)al;
            g_cf.data_used = (g_cf.data_used + al - 1) & ~(al - 1);
            gv->data_off = g_cf.data_used;

            /* Publish the type before the initializer: an initializer may
             * refer to the object being defined (`&S_sfx[i]` inside S_sfx[]). */
            gv->type = ty;
            CType storage_type = ty;
            /* A tentative definition of an incomplete array has one element at
             * the end of the translation unit; keep the declared type
             * incomplete so a later complete declaration stays compatible. */
            if (!gv->has_init && storage_type.is_array && !storage_type.array_len)
                storage_type.array_len = 1;
            if (gv->has_init) {
                cf_token_pos++;
                gv->byte_size = parse_glob_init_into(gv->data_off, &ty, true);
            } else {
                gv->byte_size = cf_type_size(storage_type);
            }
            gv->type      = ty;
            /* An initializer may complete a previously incomplete array type,
             * so compare the finalized type with every earlier declaration. */
            if (prior >= 0 && !cf_type_compatible(g_cf.globals[prior].type, ty))
                cf_die((int)cur_line(), "redefinition of '%s' with a different type",
                       gv->name);
            if (decl >= 0 && !cf_type_compatible(g_cf.externs[decl].ret_type, ty))
                cf_die((int)cur_line(), "conflicting types for '%s'", gv->name);
            if (gv->byte_size > DATA_ARENA_SIZE - g_cf.data_used)
                cf_die((int)cur_line(), "global data arena overflow");
            g_cf.data_used += gv->byte_size;

            if (prior >= 0) {
                GlobalVar *prev = &g_cf.globals[prior];
                if (prev->has_init && gv->has_init)
                    cf_die((int)cur_line(), "multiple definitions of '%s'", gv->name);
                if (gv->has_init || (!prev->has_init && gv->byte_size > prev->byte_size))
                    prev->replacement = (uint16_t)(gi + 1);
                else {
                    gv->replacement = (uint16_t)(prior + 1);
                    prev->alignment = gv->alignment;
                    prev->visibility = gv->visibility;
                    prev->weak = gv->weak;
                }
            }

            if (peek_kind() == TOK_COMMA) {
                cf_token_pos++;
                ty = base;
                attrs = common;
                cf_parse_pointer_stars(&ty);
                if (is_fn_ptr_declarator()) {
                    CType fpt;
                    cf_try_parse_fn_ptr_decl(ty, &name, &fpt, NULL);
                    ty = fpt;
                    if (is_function_type(ty))
                        cf_die((int)cur_line(), "a function must be declared in a declaration of its own");
                } else {
                    name = cf_parse_declarator_name(&ty, false);
                    if (!name.len) cf_die((int)cur_line(), "expected global name");
                }
                continue;
            }
            break;
        }
        expect_tok(TOK_SEMI, "';' after global declaration");
    }

    for (uint32_t i = 0; i < s_static_literal_count; i++) {
        GlobalVar *var = &g_cf.globals[s_static_literals[i]];
        cf_token_pos = var->data_off;
        uint32_t align = cf_type_align(var->type);
        var->data_off = (g_cf.data_used + align - 1) & ~(align - 1);
        var->byte_size = parse_glob_init_into(var->data_off, &var->type, false);
        if (var->byte_size > DATA_ARENA_SIZE - var->data_off)
            cf_die((int)cur_line(), "global data arena overflow");
        g_cf.data_used = var->data_off + var->byte_size;
    }

    /* Register undefined function declarations as externs before Pass B. */
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        if (g_cf.cores[i].is_defined || cf_synth_find_symbol(SYM_EXTERN, symbol_name(SYM_CORE, i)) >= 0)
            continue;
        if (g_cf.extern_count >= MAX_EXTERNS) continue;
        {
            uint32_t eid = g_cf.extern_count++;
            ExternFn *ef = &g_cf.externs[eid];
            memset(ef, 0, sizeof(*ef));
            cf_str_terminate(ef->name, symbol_name(SYM_CORE, i));
            sym_index_add(SYM_EXTERN, eid, symbol_name(SYM_CORE, i));
            ef->ret_type   = g_cf.cores[i].ret_type;
            ef->param_offset = g_cf.cores[i].param_offset;
            ef->num_params = g_cf.cores[i].num_params;
            ef->nullability = g_cf.cores[i].nullability;
        }
    }
    /* ---- Pass B: Synthesize every defined IP Core ---- */
    bool compact_object = (g_cf.cli_flags & CLI_HOSTED_OBJ) && !g_cf.par_threads;
    bool batch_object = cf_batches_object_ir();
    if (compact_object) find_object_bodies();
    bool parallel_source = false;
#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
    if (batch_object && cf_arm64_object_source_jobs()) parallel_source = synth_object_source_spans();
#endif
    if (!parallel_source)
        synth_body_range(0, s_func_body_count, compact_object, batch_object);

    /* ---- Synthesize any outlined parallel loop bodies ---- */
    if (s_par_site_count > 0) synth_parallel_sites();

    /* Bind initializer addresses after seeing all definitions. Hosted objects
     * resolve data references through linker relocations. */
    for (uint32_t i = 0; i < g_cf.global_init_count; i++) {
        GlobalInit *init = &g_cf.global_inits[i];
        if (init->sym_kind != INIT_EXTERN) continue;
        bool is_var = g_cf.externs[init->sym_id].is_var;
        if (is_var && (g_cf.cli_flags & CLI_HOSTED_OBJ)) continue;
        CfStr name = symbol_name(SYM_EXTERN, init->sym_id);
        int id = cf_synth_find_symbol(is_var ? SYM_GLOBAL : SYM_CORE, name);
        if (id < 0 || (!is_var && !g_cf.cores[id].is_defined)) continue;
        init->sym_kind = is_var ? INIT_GLOBAL : INIT_CORE;
        init->sym_id = (uint16_t)id;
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
            ei = cf_synth_find_symbol(SYM_EXTERN, symbol_name(SYM_CORE, n->imm));
            if (ei >= 0) {
                n->aux = 1;
                n->imm = (int32_t)ei;
            }
            continue;
        }
        if (n->op != OP_CORE_CALL && n->op != OP_CORE_TAIL) continue;
        if (n->imm < 0 || n->imm >= (int32_t)g_cf.core_count) continue;
        if (g_cf.cores[n->imm].is_defined) continue;
        ei = cf_synth_find_symbol(SYM_EXTERN, symbol_name(SYM_CORE, n->imm));
        if (ei >= 0) {
            n->op = OP_EXTERN_CALL;   /* extern tail == plain call + epilogue */
            n->imm = (int32_t)ei;
        }
    }

    cf_function_gc_prepare(true);

    /* ---- Emit __cf_init_globals core (covers globals + static function locals!) ---- */
    if (g_cf.global_init_count > 0 && !(g_cf.cli_flags & CLI_HOSTED_OBJ) &&
        !cf_function_gc_discovering()) {
        if (g_cf.core_count >= MAX_CORES) cf_die(0, "too many functions for global initializer");
        int icid = (int)g_cf.core_count++;
        IPCore *ic = &g_cf.cores[icid];
        cf_reset_core(ic);
        CfStr name = CF_STR_LIT("__cf_init_globals");
        cf_str_terminate(ic->name, name);
        sym_index_add(SYM_CORE, icid, name);
        ic->ret_type   = make_type(TY_VOID);
        ic->is_defined = 1;
        ic->start_node = g_cf.node_count;
        for (uint32_t i = 0; i < g_cf.global_init_count; i++) {
            const GlobalInit *init = &g_cf.global_inits[i];
            if (!cf_function_gc_init_live(init->data_off)) continue;
            uint16_t ga = emit_node(OP_GLOB_ADDR, FLAG_PURE, 0,
                                    WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)init->data_off);
            uint8_t mk = init->mem_kind;
            uint16_t vw;
            if (init->sym_kind == INIT_CORE || init->sym_kind == INIT_EXTERN) {
                vw = emit_node(OP_CORE_ADDR, FLAG_PURE, init->sym_kind == INIT_EXTERN,
                               WIRE_NONE, WIRE_NONE, WIRE_NONE, init->sym_id);
                if (init->val)
                    vw = emit_node(OP_ADD, FLAG_PURE, 0, vw, emit_const_int(init->val), WIRE_NONE, 0);
            } else if (init->sym_kind == INIT_STRING) {
                vw = emit_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                               (int32_t)init->val);
            } else if (init->sym_kind == INIT_GLOBAL) {
                uint32_t id = cf_global_definition(init->sym_id);
                vw = emit_node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                               (int32_t)(g_cf.globals[id].data_off + init->val));
            } else if (init->sym_kind == INIT_LABEL) {
                vw = emit_node(OP_LABEL_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, init->sym_id);
            } else if (init->sym_kind == INIT_MASKED_BYTE) {
                uint16_t old = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_U8, 0),
                                         ga, WIRE_NONE, WIRE_NONE, 0);
                uint16_t keep = mask_wire(old, (uint8_t)~init->sym_id);
                vw = emit_node(OP_OR, FLAG_PURE, 0, keep, emit_const_int(init->val), WIRE_NONE, 0);
            } else if (mk == MEM_F64) {
                vw = emit_const_f64(init->val);
            } else if (mk == MEM_F32) {
                vw = emit_node(OP_CONST, FLAG_PURE | FLAG_FLOAT | FLAG_F32, 0,
                               WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const(init->val));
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

    if (g_cf.cli_flags & CLI_HOSTED_OBJ) {
        for (uint32_t i = 0; i < g_cf.extern_count; i++) {
            ExternFn *external = &g_cf.externs[i];
            if (!external->weak) continue;
            CfStr name = cf_str_cstr(external->name);
            external->weak_undefined =
                cf_synth_find_symbol(SYM_CORE, name) < 0 && cf_synth_find_symbol(SYM_GLOBAL, name) < 0;
        }
    }
}

#ifdef CF_EMBED
/* Returns the heap memory the C frontend keeps between translation units. */
void cf_embed_synth_release(void) {
    for (int i = 0; s_symbols && i < SYM_COUNT; i++) free(s_symbols[i].entries);
    free(s_enum_values);
    s_enum_values = NULL;
    free(s_scope_parent);
    s_scope_parent = NULL;
    s_scope_capacity = 0;
    free(s_user_lbls);
    s_user_lbls = NULL;
    s_user_lbl_capacity = 0;
    free(s_object_ir);
    s_object_ir = NULL;
    s_object_ir_capacity = 0;
    free(s_call_args);
    s_call_args = NULL;
    s_call_arg_capacity = 0;
    free(s_var_snapshots);
    s_var_snapshots = NULL;
    s_var_snapshot_count = s_var_snapshot_capacity = 0;
    close_all_init_cursors();
    while (s_spare_init_blocks) {
        InitFrameBlock *block = s_spare_init_blocks;
        s_spare_init_blocks = block->next;
        free(block);
    }
}
#endif

#ifdef CF_EMBED
const CfScratch cf_scratch_c_synth[] = {
    CF_SCRATCH_ENTRY(s_func_bodies),
    CF_SCRATCH_ENTRY(s_local_names),
    CF_SCRATCH_ENTRY(s_locals),
    CF_SCRATCH_ENTRY(s_escaped_names),
    CF_SCRATCH_ENTRY(s_switch_labels),
    CF_SCRATCH_ENTRY(s_switch_cases),
    CF_SCRATCH_ENTRY(s_switch_sorted),
    CF_SCRATCH_ENTRY(s_static_literals),
    CF_SCRATCH_ENTRY(s_symbols),
    CF_SCRATCH_ENTRY(s_object_by_core),
    CF_SCRATCH_ENTRY(s_object_queue),
    {NULL, 0}
};
#endif
