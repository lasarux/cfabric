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
#include "c_synth_expr.inc"
#include "c_synth_init.inc"
#include "c_synth_par.inc"
#include "c_synth_stmt.inc"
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
            if (cf_hls_pragma_take(fn_line, CF_HLS_PRAGMA_STREAM, NULL)) {
                s_cur_core->hls_stream = 1;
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
            s_cur_core->state = CF_CORE_PRUNED;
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
        if (!body->reachable) {
            g_cf.cores[body->core_id].is_defined = 0;
            g_cf.cores[body->core_id].state = CF_CORE_PRUNED;
        }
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
                c->state       = CF_CORE_SYNTHESIZED;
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

    bool preinit_scalars = cf_jit_preinit_scalars();
    uint32_t dynamic_inits = 0;
    if (preinit_scalars) {
        for (uint32_t i = 0; i < g_cf.global_init_count; i++) {
            const GlobalInit *init = &g_cf.global_inits[i];
            if (init->sym_kind != INIT_VALUE && cf_function_gc_init_live(init->data_off))
                dynamic_inits++;
        }
    } else {
        dynamic_inits = g_cf.global_init_count;
    }

    /* ---- Emit __cf_init_globals core (covers globals + static function locals!) ---- */
    if (dynamic_inits > 0 && !(g_cf.cli_flags & CLI_HOSTED_OBJ) &&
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
        ic->state      = CF_CORE_SYNTHESIZED;
        ic->start_node = g_cf.node_count;
        for (uint32_t i = 0; i < g_cf.global_init_count; i++) {
            const GlobalInit *init = &g_cf.global_inits[i];
            if (preinit_scalars && init->sym_kind == INIT_VALUE) continue;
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
    cf_unit_transition(CF_UNIT_SYNTHESIZED);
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
