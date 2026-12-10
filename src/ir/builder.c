#include "cfabric_ir.h"

#include <stdlib.h>

static uint32_t     s_param_type_count, s_body_param_count;
static size_t       s_param_type_capacity, s_body_param_capacity;

uint16_t cf_ir_update_refcount(uint16_t address, int32_t offset, bool retain, uint32_t overflow) {
    bool guard = retain && overflow != UINT32_MAX;
    if (g_cf.node_count > MAX_NODES - 4u - guard) cf_die(0, "netlist node limit exceeded");
    uint16_t count = cf_ir_append(OP_MEM_LD, FLAG_PURE, MEM_I64, address, WIRE_NONE, WIRE_NONE, offset);
    uint16_t one = cf_ir_append(OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(1));
    count = cf_ir_append(retain ? OP_ADD : OP_SUB, FLAG_PURE, 0, count, one, WIRE_NONE, 0);
    if (guard) cf_ir_append(OP_BRZ, 0, 0, count, WIRE_NONE, WIRE_NONE, overflow);
    cf_ir_append(OP_MEM_ST, 0, MEM_I64, address, WIRE_NONE, count, offset);
    return count;
}

uint16_t cf_ir_i64_overflow(uint8_t op, uint16_t left, uint16_t right, uint16_t result) {
    if (g_cf.node_count > MAX_NODES - 5u) cf_die(0, "netlist node limit exceeded");
    if (op == OP_MUL) {
        /* The signed high half of the product must extend the low half's sign. */
        uint16_t high = cf_ir_append(OP_SMULH, FLAG_PURE, 0, left, right, WIRE_NONE, 0);
        uint16_t sign = cf_ir_append(OP_ASR_IMM, FLAG_PURE, 63, result, WIRE_NONE, WIRE_NONE, 0);
        return cf_ir_append(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, high, sign, WIRE_NONE, 0);
    }
    uint16_t x = cf_ir_append(OP_XOR, FLAG_PURE, 0, left, op == OP_ADD ? result : right, WIRE_NONE, 0);
    uint16_t y = cf_ir_append(OP_XOR, FLAG_PURE, 0, op == OP_ADD ? right : left, result, WIRE_NONE, 0);
    uint16_t signs = cf_ir_append(OP_AND, FLAG_PURE, 0, x, y, WIRE_NONE, 0);
    uint16_t zero = cf_ir_append(OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                 WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(0));
    return cf_ir_append(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, signs, zero, WIRE_NONE, 0);
}

uint16_t cf_ir_div_overflow(uint16_t left, uint16_t right, int64_t minimum) {
    if (g_cf.node_count > MAX_NODES - 5u) cf_die(0, "netlist node limit exceeded");
    uint16_t min = cf_ir_append(OP_CONST, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(minimum));
    uint16_t neg1 = cf_ir_append(OP_CONST, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(-1));
    uint16_t is_min = cf_ir_append(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, left, min, WIRE_NONE, 0);
    uint16_t is_neg1 = cf_ir_append(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, right, neg1, WIRE_NONE, 0);
    return cf_ir_append(OP_AND, FLAG_PURE | FLAG_BOOL, 0, is_min, is_neg1, WIRE_NONE, 0);
}

bool cf_ir_uses_arm_va_record(void) {
    return g_cf.target_arch == ARCH_ARM64 && !CF_ABI_DARWIN && !cf_target_windows();
}

static uint32_t va_record_size(void) {
    if (g_cf.target_arch == ARCH_X64 && !cf_target_windows()) return 24;
    return cf_ir_uses_arm_va_record() ? sizeof(ArmVaList) : 0;
}

static void check_va_space(uint32_t count, int line) {
    if (g_cf.node_count > MAX_NODES - count) cf_die(line, "netlist node limit exceeded");
}

static uint16_t va_int(int64_t value) {
    return cf_ir_append(OP_CONST, FLAG_PURE | (value >= 0 ? FLAG_NONNEG : 0), 0,
                        WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(value));
}

static uint16_t va_base(enum VaArea area, uint32_t offset) {
    return cf_ir_append(OP_VA_BASE, FLAG_PURE, area, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)offset);
}

static uint16_t va_load(uint16_t list, uint32_t offset, uint8_t kind) {
    return cf_ir_append(OP_MEM_LD, FLAG_PURE | (kind == MEM_U32 ? FLAG_NONNEG : 0), kind,
                        list, WIRE_NONE, WIRE_NONE, (int32_t)offset);
}

static void va_store(uint16_t list, uint32_t offset, uint8_t kind, uint16_t value) {
    cf_ir_append(OP_MEM_ST, 0, kind, list, WIRE_NONE, value, (int32_t)offset);
}

static uint16_t va_add(uint16_t left, uint16_t right) {
    return cf_ir_append(OP_ADD, FLAG_PURE, 0, left, right, WIRE_NONE, 0);
}

static uint16_t va_mux(uint16_t a, uint16_t b, uint16_t condition) {
    return cf_ir_append(OP_MUX, FLAG_PURE, 0, a, b, condition, 0);
}

static uint16_t va_storage(IPCore *core, uint16_t storage, uint32_t size, int line) {
    if (storage != WIRE_NONE) return storage;
    uint32_t offset = (core->local_mem_bytes + 7u) & ~7u;
    if ((uint64_t)offset + size > INT32_MAX - 16u) cf_die(line, "local frame too large for va_list");
    core->local_mem_bytes = offset + size;
    return cf_ir_append(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)offset);
}

/* Stack words an IA-32 argument occupies: cdecl pushes everything, floating
 * point included, and the emitter counts 64-bit integers and fp64 as two
 * words.  Structs travel as their address (one word). */
static unsigned x86_arg_words(CType type) {
    if (ty_is_struct(type)) return 1;
    if (ty_is_float(type)) return ty_is_f32(type) ? 1u : 2u;
    if (ty_is_wide_int(type)) return 2;
    return 1;
}

uint16_t cf_ir_va_start(IPCore *core, uint16_t storage, int line) {
    check_va_space(13, line);
    if (g_cf.target_arch == ARCH_X86) {
        /* Every named argument is a stack word (no register bank): the first
         * variadic argument starts right after them.  va_list is a plain
         * pointer into the argument area. */
        unsigned words = 0;
        for (uint8_t i = 0; i < core->num_params; i++)
            words += x86_arg_words(g_cf.param_types[core->param_offset + i]);
        return va_base(VA_STACK, words * 4u);
    }
    if (cf_target_windows()) {
        /* Windows: va_list points at 8-byte argument slots, the homed
         * register arguments first; the named parameters take the first. */
        core->uses_va_start = true;
        return va_base(VA_STACK, 8u * core->num_params);
    }
    unsigned gp = 0, fp = 0, on_stack = 0;
    bool x64 = g_cf.target_arch == ARCH_X64;
    unsigned gp_limit = x64 ? 6 : 8;
    for (uint8_t i = 0; i < core->num_params; i++) {
        CType type = g_cf.param_types[core->param_offset + i];
        /* Walk x86-64 named arguments in order, as in the prologue. The
         * x87 memory class consumes stack space and leaves both banks alone. */
        if (x64 && ty_is_quad(type)) {
            on_stack = ((on_stack + 15u) & ~15u) + 16;
        } else if (ty_is_float(type) || ty_is_quad(type)) {
            if (fp < 8) fp++;
            else if (x64) on_stack += 8;
        } else {
            if (gp < gp_limit) gp++;
            else if (x64) on_stack += 8;
        }
    }
    /* ARM64 derives the stack cursor from the incoming parameter layout. */
    uint16_t stack = va_base(VA_STACK, on_stack);
    uint32_t size = va_record_size();
    if (!size) return stack;
    core->uses_va_start = true;
    uint16_t list = va_storage(core, storage, size, line);
    if (x64) {
        va_store(list, 0, MEM_U32, va_int((int)gp * 8));
        va_store(list, 4, MEM_U32, va_int(48 + (int)fp * 16));
        va_store(list, 8, MEM_I64, stack);
        va_store(list, 16, MEM_I64, va_base(VA_GR_TOP, 0));
    } else {
        va_store(list, offsetof(ArmVaList, stack), MEM_I64, stack);
        va_store(list, offsetof(ArmVaList, gr_top), MEM_I64, va_base(VA_GR_TOP, 0));
        va_store(list, offsetof(ArmVaList, vr_top), MEM_I64, va_base(VA_VR_TOP, 0));
        va_store(list, offsetof(ArmVaList, gr_offs), MEM_I32, va_int(((int)gp - 8) * 8));
        va_store(list, offsetof(ArmVaList, vr_offs), MEM_I32, va_int(((int)fp - 8) * 16));
    }
    return list;
}

uint16_t cf_ir_va_copy(IPCore *core, uint16_t storage, uint16_t source, int line) {
    uint32_t size = va_record_size();
    if (!size) return source;
    check_va_space(1 + size / 4, line);
    uint16_t list = va_storage(core, storage, size, line);
    for (uint32_t off = 0; off < size; off += 8)
        va_store(list, off, MEM_I64, va_load(source, off, MEM_I64));
    return list;
}

uint16_t cf_ir_va_arg(uint16_t list, CType type, uint16_t *next_list, int line) {
    check_va_space(22, line);
    *next_list = WIRE_NONE;
    if (!va_record_size()) {
        *next_list = va_add(list, va_int(g_cf.target_arch == ARCH_X86 ? x86_arg_words(type) * 4u : 8u));
        return list;
    }
    bool arm = cf_ir_uses_arm_va_record();
    /* AAPCS64 passes binary128 in the vector registers, and 16-aligned on
     * the stack. */
    bool quad = arm && ty_is_quad(type);
    bool fp = ty_is_float(type) || quad;
    uint32_t stack_at = arm ? offsetof(ArmVaList, stack) : 8;
    if (g_cf.target_arch == ARCH_X64 && ty_is_quad(type)) {
        /* SysV x87 arguments always occupy an aligned overflow slot. */
        uint16_t stack = va_load(list, stack_at, MEM_I64);
        uint16_t unaligned = va_add(stack, va_int(15));
        uint16_t aligned = cf_ir_append(OP_AND, FLAG_PURE, 0, unaligned, va_int(-16), WIRE_NONE, 0);
        va_store(list, stack_at, MEM_I64, va_add(aligned, va_int(16)));
        return aligned;
    }
    uint32_t offset_at = arm ? (fp ? offsetof(ArmVaList, vr_offs) : offsetof(ArmVaList, gr_offs)) : fp ? 4 : 0;
    uint32_t reg_at = arm ? (fp ? offsetof(ArmVaList, vr_top) : offsetof(ArmVaList, gr_top)) : 16;
    uint8_t offset_type = arm ? MEM_I32 : MEM_U32;
    uint16_t offset = va_load(list, offset_at, offset_type);
    uint16_t next = va_add(offset, va_int(fp ? 16 : 8));
    uint16_t bound = va_int(arm ? 0 : fp ? 160 : 40);
    uint16_t from_reg = cf_ir_append(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE,
                                    arm ? next : offset, bound, WIRE_NONE, 0);
    uint16_t cursor = va_load(list, stack_at, MEM_I64);
    uint16_t stack = cursor;
    if (quad)
        stack = cf_ir_append(OP_AND, FLAG_PURE, 0, va_add(cursor, va_int(15)), va_int(-16), WIRE_NONE, 0);
    uint32_t stride = quad ? 16 : arm ? 8 : ((cf_type_size(type) + 7u) & ~7u);
    uint16_t advanced = va_add(stack, va_int(stride));
    va_store(list, offset_at, offset_type, va_mux(next, offset, from_reg));
    va_store(list, stack_at, MEM_I64, va_mux(cursor, advanced, from_reg));
    uint16_t reg = va_add(va_load(list, reg_at, MEM_I64), offset);
    return va_mux(reg, stack, from_reg);
}

typedef struct {
    uint32_t length, next;
} ArrayDimension;

static ArrayDimension *s_array_shape;
static uint32_t s_array_shapes;
static size_t s_array_capacity;

void cf_reset_ir(void) {
    g_cf.node_count = 0;
    g_cf.const_count = 0;
    g_cf.label_count = 0;
    g_cf.switch_tbl_count = 0;
    g_cf.switch_lbl_count = 0;
    g_cf.struct_count = 0;
    g_cf.global_count = 0;
    g_cf.global_init_count = 0;
    g_cf.data_used = 0;
    g_cf.static_bss_size = 0;
    g_cf.extern_count = 0;
    g_cf.required_libraries = 0;
    g_cf.core_count = 0;
    g_cf.init_core_id = -1;
    g_cf.main_core_id = -1;
    g_cf.fn_sig_count = 0;
    g_cf.stat_mux_gates = 0;
    g_cf.stat_tail_calls = 0;
    g_cf.object_ir_batched = false;
    g_cf.function_gc_prepared = false;
    g_cf.partial_object_ir = false;
    s_param_type_count = 0;
    s_body_param_count = 0;
    s_array_shapes = 0;
    cf_hls_pragma_take(UINT32_MAX, CF_HLS_PRAGMA_NONE, NULL);
}

void cf_reset_core(IPCore *core) {
    *core = (IPCore){.slots = core->slots, .slot_capacity = core->slot_capacity};
}

typedef struct {
    uint32_t line;
    uint8_t  kind;
    uint16_t value;
    uint8_t  used;
} CfHlsPragmaEntry;

static CfHlsPragmaEntry s_hls_pragmas[256];
static uint32_t         s_hls_pragma_count;

void cf_hls_pragma_add(uint32_t line, uint8_t kind, uint16_t value) {
    if (kind == CF_HLS_PRAGMA_NONE) return;
    if (s_hls_pragma_count < 256) {
        s_hls_pragmas[s_hls_pragma_count++] = (CfHlsPragmaEntry){
            .line = line, .kind = kind, .value = value, .used = 0
        };
    }
}

bool cf_hls_pragma_take(uint32_t max_line, uint8_t kind, uint16_t *out_value) {
    if (kind == CF_HLS_PRAGMA_NONE) {
        s_hls_pragma_count = 0;
        return false;
    }
    for (uint32_t i = 0; i < s_hls_pragma_count; i++) {
        CfHlsPragmaEntry *e = &s_hls_pragmas[i];
        if (!e->used && e->kind == kind && e->line <= max_line && (max_line - e->line) <= 4u) {
            e->used = 1;
            if (out_value) *out_value = e->value;
            return true;
        }
    }
    return false;
}

const GlobalInit *cf_global_initializers(uint32_t *count) {
    *count = g_cf.global_init_count;
    return g_cf.global_inits;
}

void cf_record_global_initializer(GlobalInit init) {
    static size_t allocated;
    if (!g_cf.global_inits) allocated = 0;
    if (g_cf.global_init_count == allocated) {
        size_t capacity = allocated ? 2 * allocated : 1024;
        if (capacity > UINT32_MAX || capacity > SIZE_MAX / sizeof(*g_cf.global_inits))
            cf_die(0, "global initializer table overflow");
        GlobalInit *inits = realloc(g_cf.global_inits, capacity * sizeof(*inits));
        if (!inits) cf_die(0, "cannot grow global initializer table");
        g_cf.global_inits = inits;
        allocated = capacity;
    }
    g_cf.global_inits[g_cf.global_init_count++] = init;
}

uint32_t cf_add_const(int64_t value) {
    static size_t capacity;
    if (!g_cf.consts) capacity = 0;
    if (g_cf.const_count == capacity) {
        size_t next = capacity ? capacity * 2 : 1024;
        if (next > INT32_MAX || next > SIZE_MAX / sizeof(*g_cf.consts))
            cf_die(0, "constant pool overflow");
        int64_t *consts = realloc(g_cf.consts, next * sizeof(*consts));
        if (!consts) cf_die(0, "cannot grow constant pool");
        g_cf.consts = consts;
        capacity = next;
    }
    uint32_t id = g_cf.const_count++;
    g_cf.consts[id] = value;
    return id;
}

uint32_t cf_reserve_literal(size_t length) {
    static size_t capacity;
    if (!g_cf.str_pool) capacity = 0;
    uint32_t offset = g_cf.str_used;
    if (length > INT32_MAX - offset) cf_die(0, "literal pool overflow");
    size_t required = offset + length;
    if (required > capacity) {
        size_t next = capacity ? capacity * 2 : 4096;
        if (next < required || next > INT32_MAX) next = required;
        char *pool = realloc(g_cf.str_pool, next);
        if (!pool) cf_die(0, "cannot grow literal pool");
        g_cf.str_pool = pool;
        capacity = next;
    }
    g_cf.str_used = (uint32_t)required;
    return offset;
}

uint32_t cf_store_literal(const void *data, size_t length) {
    uint32_t offset = cf_reserve_literal(length);
    memcpy(g_cf.str_pool + offset, data, length);
    return offset;
}

static void *grow_param_pool(void *entries, size_t *capacity, size_t needed, size_t entry_size) {
    size_t next = *capacity ? *capacity * 2 : 256;
    if (next < needed) next = needed;
    if (next > SIZE_MAX / entry_size) cf_die(0, "function parameter table overflow");
    void *grown = realloc(entries, next * entry_size);
    if (!grown) cf_die(0, "cannot grow function parameter table");
    *capacity = next;
    return grown;
}

uint32_t cf_reserve_param_types(uint8_t count) {
    uint32_t offset = s_param_type_count;
    if (count > UINT32_MAX - offset) cf_die(0, "function parameter table overflow");
    uint32_t needed = offset + count;
    if (needed > s_param_type_capacity) {
        g_cf.param_types = grow_param_pool(g_cf.param_types, &s_param_type_capacity,
                                         needed, sizeof(*g_cf.param_types));
    }
    s_param_type_count = needed;
    return offset;
}

uint16_t cf_append_fn_sig(FnSig sig, int line) {
    static uint32_t capacity;
    if (!g_cf.fn_sigs) capacity = 0;
    if (g_cf.fn_sig_count == capacity) {
        if (capacity == UINT16_MAX) cf_die(line, "too many function pointer signatures");
        uint32_t next = capacity ? capacity * 2 : 64;
        if (next > UINT16_MAX) next = UINT16_MAX;
        FnSig *signatures = realloc(g_cf.fn_sigs, next * sizeof(*signatures));
        if (!signatures) cf_die(line, "cannot grow function signature table");
        g_cf.fn_sigs = signatures;
        capacity = next;
    }
    g_cf.fn_sigs[g_cf.fn_sig_count++] = sig;
    return (uint16_t)g_cf.fn_sig_count;
}

uint32_t cf_save_body_params(const CfStr *names, uint8_t count) {
    uint32_t offset = s_body_param_count;
    /* At most MAX_CORES functions with MAX_CALL_ARGS parameters per unit. */
    uint32_t needed = offset + count;
    if (needed > s_body_param_capacity) {
        g_cf.body_params = grow_param_pool(g_cf.body_params, &s_body_param_capacity,
                                         needed, sizeof(*g_cf.body_params));
    }
    for (uint8_t i = 0; i < count; i++) {
        g_cf.body_params[offset + i] = (FunctionParam){.name = names[i]};
    }
    s_body_param_count = needed;
    return offset;
}

uint32_t cf_array_dimension(uint32_t length, uint32_t next, int line) {
    for (uint32_t i = 0; i < s_array_shapes; i++) {
        if (s_array_shape[i].length == length && s_array_shape[i].next == next) return i + 1;
    }
    if (s_array_shapes == s_array_capacity) {
        size_t capacity = s_array_capacity ? 2 * s_array_capacity : 32;
        if (capacity > UINT32_MAX || capacity > SIZE_MAX / sizeof(*s_array_shape))
            cf_die(line, "array shape table overflow");
        ArrayDimension *shape = realloc(s_array_shape, capacity * sizeof(*shape));
        if (!shape) cf_die(line, "cannot grow array shape table");
        s_array_shape = shape;
        s_array_capacity = capacity;
    }
    s_array_shape[s_array_shapes++] = (ArrayDimension){length, next};
    return s_array_shapes;
}

CType cf_array_element(CType t) {
    if (t.inner_shape) {
        ArrayDimension dim = s_array_shape[t.inner_shape - 1];
        t.array_len = dim.length;
        t.inner_shape = dim.next;
    } else {
        t.is_array = 0;
        t.array_len = 0;
    }
    return t;
}

#ifdef CF_EMBED
/* Returns the IR pools; those in g_cf go with the compiler state. */
void cf_embed_builder_release(void) {
    free(s_array_shape);
    s_array_shape = NULL;
    s_array_shapes = 0;
    s_array_capacity = 0;
    s_param_type_count = s_body_param_count = 0;
    s_param_type_capacity = s_body_param_capacity = 0;
}
#endif
