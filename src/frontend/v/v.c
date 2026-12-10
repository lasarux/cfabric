#include "frontend/frontend.h"
#include "cfabric_ir.h"
#include "cf_vec.h"
#include "cbridge.h"
#include "lexer.h"
#include "module.h"
#include "pkgconfig/pkgconfig.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach_time.h>
#endif

/* Strings are immutable, NUL-terminated literals. Arrays are borrowed
 * descriptors over immutable elements stored in the creating frame. */
enum {
    VT_VOID = TY_VOID, VT_INT = TY_I32, VT_BOOL = TY_BOOL, VT_STRING = TY_I8,
    VT_F32 = TY_F32, VT_F64 = TY_F64, VT_USIZE = TY_U64, VT_BYTE = TY_U8, VT_RUNE = TY_U32,
    VT_I16 = TY_I16, VT_U16 = TY_U16, VT_I64 = TY_I64,
    VT_C_STRING = 16, VT_POINTER, VT_NIL, VT_ERROR, VT_I8, VT_NONE,
    VT_RECORD_BASE = 32, VT_ARRAY_VIEW = VT_RECORD_BASE + 1, VT_ALIAS_BASE = VT_RECORD_BASE + 1024,
    VT_CHANNEL_BASE = 4096, VT_RESULT_BASE = 8192, VT_POINTER_BASE = 16384, VT_CALLBACK_BASE = 32768,
    VT_ARRAY_BASE = UINT16_MAX + 1,
};
enum {
    V_MAX_TYPE_PARAMS = 8, V_MAX_TUPLE_ITEMS = 8, V_MAX_DEPTH = 128, V_MAX_SUM_VARIANTS = 32,
    V_MAX_RECORDS = VT_ALIAS_BASE - VT_RECORD_BASE, V_RECORD_BLOCK = 32,
    V_ARRAY_LENGTH = 8, V_ARRAY_CAPACITY = 12, V_ARRAY_FLAGS = 16, V_ARRAY_ELEMENT_SIZE = 20,
    V_ARRAY_OFFSET = 24, V_ARRAY_DESCRIPTOR_SIZE = 32,
    V_ARRAY_FIELD_OWNER = V_ARRAY_DESCRIPTOR_SIZE, V_ARRAY_FIELD_WRITER = 40,
    V_ARRAY_SLICE_MARKER = 48, V_ARRAY_HAS_SLICES = 56, V_ARRAY_HEADER = 64,
    V_ARRAY_NOSLICES = 1 << 0, V_ARRAY_NOGROW = 1 << 2, V_ARRAY_NOFREE = 1 << 3,
    V_ARRAY_MANAGED = 1 << 4, V_ARRAY_NOSCAN_DATA = 1 << 5, V_ARRAY_IS_SLICE = 1 << 6,
    V_C_NAMESPACE = V_MAX_MODULES + 1, V_BUILTIN_NAMESPACE = V_MAX_MODULES + 2,
    V_STRING_MEMBER = UINT16_MAX,
};
typedef uint32_t VType;
typedef enum { V_ASSIGN_STATEMENT, V_FOR_INIT, V_FOR_POST } VAssignment;

typedef struct {
    CfStr names[V_MAX_TYPE_PARAMS];
    VLexer constraints[V_MAX_TYPE_PARAMS];
    uint8_t count;
} VTypeParams;

typedef struct {
    VTypeParams params;
    VType types[V_MAX_TYPE_PARAMS];
} VTypeBindings;

typedef struct {
    VType type;
    uint16_t wire, string_binding;
    uint16_t string_size; /* Byte-count wire plus one, or zero when absent. */
    uint16_t string_address; /* Address of a string binding, plus one. */
    uint16_t array_binding; /* Wire to a writable array header, plus one. */
    uint16_t buffer_storage; /* Optional wire to the allocating frame's buffer metadata, plus one. */
    uint16_t buffer_capacity; /* Remaining capacity of a byte array address, plus one. */
    bool writable, terminates, shared_owner, borrowed_array;
} VValue;

typedef struct {
    CfStr name;
    int previous;
    VType type;
    uint32_t string_offset;
    uint16_t buffer_slot, string_size;
    bool mutable, element_ref, borrowed_array, array_binding;
} VLocal;

typedef struct VLoop {
    struct VLoop *outer;
    CfStr name;
    uint32_t step, end;
    unsigned defer_base;
    bool has_break;
} VLoop;

typedef struct {
    VLexer body;
    int locals;
    bool unsafe;
} VDefer;

typedef struct {
    VToken name;
    uint32_t label;
    bool defined;
} VLabel;

typedef struct {
    VLexer lex;
    IPCore *core;
    VProgram *program;
    CfPkgConfig *packages;
    uint16_t file, bindings;
    bool bridge_context;
    VLocal locals[MAX_LOCALS];
    int local;
    VLoop *loop;
    VDefer defers[V_MAX_DEPTH];
    VDefer function_defers[V_MAX_DEPTH], root_defers[V_MAX_DEPTH];
    VLabel labels[MAX_LOCALS];
    unsigned defer_count, function_defer_count, root_defer_count, label_count, depth, block_depth;
    uint32_t return_label, return_targets[V_MAX_DEPTH];
    uint32_t exit_label;
    unsigned return_count;
    uint16_t function_defer_base, return_slot, resume_slot;
    uint16_t exit_slot, array_owner_slot;
    VType exit_type;
    VValue array_scope;
    int startup_core;
    uint32_t arguments_offset, allocations_offset, strings_offset;
    VType result_type, expected_enum;
    bool in_defer, in_constant, unsafe, tests, declaring_records, direct_array_access, noreturn;
    bool scanning_static, saving_static, array_scope_used;
} VParser;

typedef struct {
    uint16_t slot, buffer_slot, string_size_slot;
    VType type;
    uint32_t offset;
    bool has_string_size;
} VJoin;

typedef struct {
    CfStr message, deadline;
    bool present;
} VDeprecation;

typedef struct {
    uint64_t words[CF_PARAM_WORDS];
} VParameterMask;

static void set_parameter_mutable(VParameterMask *mask, unsigned index) {
    mask->words[index / 64] |= UINT64_C(1) << (index % 64);
}

static bool parameter_is_mutable(VParameterMask mask, unsigned index) {
    return (mask.words[index / 64] & (UINT64_C(1) << (index % 64))) != 0;
}

static bool same_parameter_mask(VParameterMask a, VParameterMask b) {
    return !memcmp(a.words, b.words, sizeof(a.words));
}

static bool has_mutable_parameters(VParameterMask mask) {
    return !same_parameter_mask(mask, (VParameterMask){0});
}

typedef struct {
    CfStr name, owner;
    VLexer body;
    uint16_t file, generic, bindings;
    VType result, receiver, params[MAX_CALL_ARGS];
    VParameterMask mutable_params;
    uint8_t param_count;
    bool public, direct_array_access, unsafe_call, inactive, borrow_receiver, noreturn, variadic;
    VDeprecation deprecated;
} VFunction;

typedef struct {
    VType result, params[MAX_CALL_ARGS];
    VParameterMask mutable_params;
    uint16_t c_signature;
    uint8_t count;
    bool variadic;
} VCallback;

typedef struct {
    VType payload;
    char name[CF_IDENT_SIZE + 1];
} VResultType;

typedef struct {
    VType element;
    char name[CF_IDENT_SIZE];
} VChannelType;

typedef struct {
    char name[CF_IDENT_SIZE + 4];
    VType target;
    uint8_t depth;
    bool c_typedef;
} VPointerType;

typedef struct {
    CfStr name;
    uint16_t id, header_file;
    VType result;
    uint32_t param_offset;
    int line;
    uint8_t count;
    bool variadic, c_extern, constant, noreturn;
} VForeign;

typedef union {
    int64_t integer;
    double real;
    uint32_t string;
} VScalar;

typedef struct {
    CfStr name;
    uint32_t offset, default_expression;
    VType type;
    bool public, mutable, embedded, inline_array, array_binding, required;
    bool has_default;
    VScalar initial;
} VField;

typedef struct {
    char name[CF_IDENT_SIZE];
    VLexer body;
    VField *fields;
    size_t field_capacity;
    uint32_t size, alignment, field_count;
    VType type;
    uint16_t module, file, generic, bindings;
    uint8_t pack;
    bool public, has_array, params, noinit, laid_out, laying_out;
    bool is_union, is_sum, is_option, is_interface, is_map, is_tuple, opaque_c;
} VRecord;

typedef struct {
    CfStr name;
    VTypeParams type_params;
    VLexer body;
    uint16_t module, file;
    uint8_t pack;
    bool public, params, noinit;
} VGenericRecord;

typedef struct {
    VType element;
    uint32_t length;
    char *name;
} VArrayType;

typedef struct {
    char name[CF_IDENT_SIZE];
    VLexer target;
    VType base;
    uint16_t module, file;
    size_t enum_first, enum_count;
    bool public, resolving;
} VNamedType;

typedef struct {
    CfStr name;
    int64_t value;
} VEnumMember;

typedef struct {
    VType type;
    bool untyped_float, repeated;
    VScalar value;
    uint32_t first, count;
} VStaticValue;

typedef struct {
    CfStr name;
    VScalar value;
    VToken initializer, reference;
    VLexer expression, static_initializer;
    CfStr qualifier;
    VType type;
    uint16_t module, file, initializer_id, getter;
    uint32_t value_offset, state_offset;
    uint32_t array_first, array_count;
    size_t aliased_constant;
    bool public, process_arguments, resolving, markused, untyped_float, array_repeated;
} VConstant;

typedef struct {
    CfStr name;
    VToken initializer, c_type, c_initializer;
    VStaticValue initial;
    VType type;
    uint16_t module, file, initializer_id, c_address;
    uint32_t offset;
    int line;
} VGlobal;

typedef struct {
    VLexer expression;
    uint16_t function;
} VFieldDefault;

static VProgram program;
static VFunction functions[MAX_CORES];
static VForeign foreign_functions[MAX_EXTERNS];
static CF_VEC(VType) foreign_params;
static unsigned foreign_count;
/* Layout can register more types while retaining pointers to earlier records. */
static VRecord *record_blocks[V_MAX_RECORDS / V_RECORD_BLOCK];
static unsigned record_count;
static CF_VEC(VFieldDefault) field_defaults;
static CF_VEC(bool) initialized_fields;
static CF_VEC(VGenericRecord) generic_records;
static CF_VEC(VTypeBindings) type_bindings;
static CF_VEC(VArrayType) arrays;
static CF_VEC(VNamedType) named_types;
static CF_VEC(VEnumMember) enum_members;
static VType array_flags_type;
static CF_VEC(uint64_t) enum_cases;
static CF_VEC(VConstant) constants;
static CF_VEC(VStaticValue) array_constants;
static CF_VEC(VStaticValue) static_array_items;
static CF_VEC(VValue) array_items;
static CF_VEC(VGlobal) globals;
static CF_VEC(VCallback) callbacks;
static CF_VEC(VResultType) results;
static CF_VEC(VChannelType) channels;
static CF_VEC(VPointerType) pointer_types;
static CF_VEC(uint16_t) deferred_functions;
static uint32_t empty_array_offset, empty_string_offset;
static const char *output_path;
static bool cli_input, cli_object;
static CF_VEC(char *) link_artifacts;
static CF_VEC(char *) source_cflags;

void v_set_output_path(const char *path, bool object) {
    output_path = path;
    cli_input = true;
    cli_object = object;
}

char *const *v_link_artifacts(size_t *count) {
    *count = link_artifacts.count;
    return link_artifacts.data;
}

char *const *v_source_cflags(size_t *count) {
    *count = source_cflags.count;
    return source_cflags.data;
}

static uint16_t current_module(const VParser *p) { return p->program->files[p->file].module; }
static bool alias_type(VType type) { return type >= VT_ALIAS_BASE && type < VT_CHANNEL_BASE; }
static const VNamedType *alias_of(VType type) { return &named_types.data[type - VT_ALIAS_BASE]; }
static bool enum_type(VType type) { return alias_type(type) && alias_of(type)->enum_count != 0; }
static VType underlying(VType type) { return alias_type(type) ? alias_of(type)->base : type; }
static bool record_type(VType type) {
    type = underlying(type);
    return type >= VT_RECORD_BASE && type < VT_ALIAS_BASE;
}
static VRecord *record_of(VType type) {
    unsigned index = underlying(type) - VT_RECORD_BASE;
    return &record_blocks[index / V_RECORD_BLOCK][index % V_RECORD_BLOCK];
}
static VRecord *add_record(int at) {
    if (record_count == V_MAX_RECORDS) cf_die(at, "V: too many concrete record types");
    unsigned block = record_count / V_RECORD_BLOCK;
    if (!record_blocks[block]) {
        record_blocks[block] = malloc(V_RECORD_BLOCK * sizeof(VRecord));
        if (!record_blocks[block]) cf_die(at, "V: cannot allocate record types");
    }
    VType type = VT_RECORD_BASE + record_count++;
    VRecord *record = record_of(type);
    *record = (VRecord){.type = type};
    return record;
}

static VField *add_field(VRecord *record, VField field, int at) {
    if (record->field_count == INT_MAX) cf_die(at, "V: too many fields in '%s'", record->name);
    VField *data = cf_vec_reserve(record->fields, &record->field_capacity,
                                  (size_t)record->field_count + 1, sizeof(*data));
    if (!data) cf_die(at, "V: cannot allocate fields for '%s'", record->name);
    record->fields = data;
    data[record->field_count] = field;
    return &data[record->field_count++];
}

/* Nested literals may grow this buffer. Keep offsets into it while parsing. */
static size_t begin_field_set(const VRecord *record, int at) {
    size_t base = initialized_fields.count;
    if (!record->field_count) return base;
    size_t end = base + record->field_count;
    bool *data = cf_vec_reserve(initialized_fields.data, &initialized_fields.capacity, end, sizeof(*data));
    if (!data) cf_die(at, "V: cannot track initialized fields");
    initialized_fields.data = data;
    initialized_fields.count = end;
    memset(data + base, 0, (end - base) * sizeof(*data));
    return base;
}

static void mark_field_initialized(const VRecord *record, size_t position, int at) {
    if (initialized_fields.data[position]) cf_die(at, "V: duplicate field in '%s' literal", record->name);
    initialized_fields.data[position] = true;
}
static bool option_type(VType type) { return record_type(type) && record_of(type)->is_option; }
static bool interface_type(VType type) { return record_type(type) && record_of(type)->is_interface; }
static bool map_type(VType type) { return record_type(type) && record_of(type)->is_map; }
static bool tuple_type(VType type) { return record_type(type) && record_of(type)->is_tuple; }
static bool sum_type(VType type) {
    return record_type(type) && record_of(type)->is_sum && !record_of(type)->is_option;
}
static bool embeds_error(VType type) {
    if (!record_type(type)) return false;
    const VRecord *record = record_of(type);
    if (underlying(type) == VT_RECORD_BASE) return true;
    for (uint32_t i = 0; i < record->field_count; i++)
        if (record->fields[i].embedded && embeds_error(record->fields[i].type)) return true;
    return false;
}

static bool array_type(VType type) {
    return underlying(type) >= VT_ARRAY_BASE;
}
static bool channel_type(VType type) {
    type = underlying(type);
    return type >= VT_CHANNEL_BASE && type < VT_RESULT_BASE;
}
static const VChannelType *channel_of(VType type) { return &channels.data[underlying(type) - VT_CHANNEL_BASE]; }
/* Layout can intern more array types while using an existing descriptor. */
static VArrayType array_of(VType type) { return arrays.data[underlying(type) - VT_ARRAY_BASE]; }
static bool pointer_type(VType type) {
    type = underlying(type);
    return type >= VT_POINTER_BASE && type < VT_CALLBACK_BASE;
}
static VType single_pointer_target(VType type) {
    if (!pointer_type(type)) return VT_VOID;
    const VPointerType *pointer = &pointer_types.data[underlying(type) - VT_POINTER_BASE];
    return pointer->depth == 1 ? pointer->target : VT_VOID;
}

static bool byte_pointer(VType type) {
    return underlying(single_pointer_target(type)) == VT_BYTE;
}
static bool byte_buffer_pointer(VType type) {
    return underlying(type) == VT_POINTER || byte_pointer(type);
}
static VType array_pointer_target(VType type) {
    VType target = single_pointer_target(type);
    return array_type(target) ? target : VT_VOID;
}
static bool string_reference(VType type) {
    return underlying(single_pointer_target(type)) == VT_STRING;
}
static bool callback_type(VType type) {
    type = underlying(type);
    return type >= VT_CALLBACK_BASE && type < VT_ARRAY_BASE;
}
static const VCallback *callback_of(VType type) { return &callbacks.data[underlying(type) - VT_CALLBACK_BASE]; }
static bool result_type(VType type) { return type >= VT_RESULT_BASE && type < VT_POINTER_BASE; }
static VType result_payload_type(VType type) { return results.data[type - VT_RESULT_BASE].payload; }
static bool indirect_result(VType type) { return record_type(type) || result_type(type); }
static bool borrows_array(VType type) {
    return array_type(type) || (record_type(type) && record_of(type)->has_array);
}
static bool owns_array_result(VType type) {
    return borrows_array(result_type(type) ? result_payload_type(type) : type);
}

static uint8_t native_parameter_count(VType result, uint8_t count, int at) {
    unsigned total = count + indirect_result(result) + owns_array_result(result);
    if (total > MAX_CALL_ARGS) cf_die(at, "V: too many parameters with implicit return storage");
    return (uint8_t)total;
}

static VRecord *find_record(uint16_t module, CfStr name) {
    for (VType type = VT_RECORD_BASE; type < VT_RECORD_BASE + record_count; type++) {
        VRecord *record = record_of(type);
        if (!record->generic && record->module == module && cf_str_eq(cf_str_cstr(record->name), name))
            return record;
    }
    return NULL;
}

static int find_generic_record(uint16_t module, CfStr name) {
    for (size_t i = 0; i < generic_records.count; i++) {
        const VGenericRecord *record = &generic_records.data[i];
        if (record->module == module && cf_str_eq(record->name, name)) return (int)i;
    }
    return -1;
}

static VType bound_type(const VParser *p, CfStr name) {
    if (!p->bindings) return VT_VOID;
    const VTypeBindings *bindings = &type_bindings.data[p->bindings - 1];
    for (uint8_t i = 0; i < bindings->params.count; i++)
        if (cf_str_eq(name, bindings->params.names[i])) return bindings->types[i];
    return VT_VOID;
}

static uint16_t save_type_bindings(const VTypeBindings *bindings, int at) {
    if (type_bindings.count == UINT16_MAX) cf_die(at, "V: too many generic instances");
    VTypeBindings *data = cf_vec_reserve(type_bindings.data, &type_bindings.capacity,
                                          type_bindings.count + 1, sizeof(*data));
    if (!data) cf_die(at, "V: cannot allocate generic type arguments");
    type_bindings.data = data;
    data[type_bindings.count++] = *bindings;
    return (uint16_t)type_bindings.count;
}

static VType record_tag(const VRecord *record) { return record->type; }

static VType find_alias(uint16_t module, CfStr name) {
    for (size_t i = 0; i < named_types.count; i++) {
        const VNamedType *alias = &named_types.data[i];
        if (alias->module == module && cf_str_eq(cf_str_cstr(alias->name), name))
            return (VType)(VT_ALIAS_BASE + i);
    }
    return VT_VOID;
}

static VType callback_tag(VType result, const VType *params, uint8_t count, VParameterMask mutable_params,
                          bool variadic, int at) {
    for (size_t i = 0; i < callbacks.count; i++) {
        const VCallback *type = &callbacks.data[i];
        if (type->result == result && type->count == count && same_parameter_mask(type->mutable_params, mutable_params) &&
            type->variadic == variadic &&
            !memcmp(type->params, params, count * sizeof(*params)))
            return (VType)(VT_CALLBACK_BASE + i);
    }
    if (callbacks.count >= VT_ARRAY_BASE - VT_CALLBACK_BASE) cf_die(at, "V: too many callback types");
    VCallback *data = cf_vec_reserve(callbacks.data, &callbacks.capacity, callbacks.count + 1, sizeof(*data));
    if (!data) cf_die(at, "V: cannot allocate callback types");
    callbacks.data = data;
    VCallback *type = &data[callbacks.count];
    *type = (VCallback){.result = result, .count = count, .mutable_params = mutable_params, .variadic = variadic};
    memcpy(type->params, params, count * sizeof(*params));
    return (VType)(VT_CALLBACK_BASE + callbacks.count++);
}

static VToken token(const VParser *p) { return p->lex.token; }
static int kind(const VParser *p) { return p->lex.token.kind; }
static int line(const VParser *p) { return p->lex.token.line; }

static bool take(VParser *p, int k) {
    if (kind(p) != k) return false;
    v_advance(&p->lex);
    return true;
}

static VToken expect(VParser *p, int k, const char *what) {
    VToken found = token(p);
    if (!take(p, k)) cf_die(found.line, "V: expected %s", what);
    return found;
}

static bool word_token(VToken name) {
    return name.kind == V_NAME || (name.kind >= V_MODULE && name.kind <= V_AS &&
           name.text.len && isalpha((unsigned char)name.text.ptr[0]));
}

static VToken expect_member_name(VParser *p, const char *what) {
    VToken name = token(p);
    if (!word_token(name)) return expect(p, V_NAME, what);
    v_advance(&p->lex);
    return name;
}

static int peek(const VParser *p) {
    VLexer next = p->lex;
    v_advance(&next);
    return next.token.kind;
}

static void skip_block(VLexer *lex) {
    int start = lex->token.line;
    unsigned depth = 1;
    do {
        v_advance(lex);
        switch (lex->token.kind) {
        case '{': depth++; break;
        case '}': depth--; break;
        case 0: cf_die(start, "V: unterminated block");
        }
    } while (depth);
    v_advance(lex);
}

static void enter(VParser *p) {
    if (++p->depth > V_MAX_DEPTH) cf_die(line(p), "V: nesting limit exceeded");
}

static uint16_t emit(VParser *p, uint8_t op, uint8_t flags, uint8_t aux,
                     uint16_t a, uint16_t b, uint16_t c, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES) cf_die(line(p), "V: netlist node limit exceeded");
    return cf_ir_append(op, flags, aux, a, b, c, imm);
}

static bool floating(VType type) {
    type = underlying(type);
    return type == VT_F32 || type == VT_F64;
}
static bool narrow_integer(VType type) {
    return type == VT_I8 || type == VT_BYTE || type == VT_I16 || type == VT_U16;
}

static unsigned integer_width(VType type) {
    switch (type) {
    case VT_I8: case VT_BYTE: return 8;
    case VT_I16: case VT_U16: return 16;
    case VT_INT: case VT_RUNE: return 32;
    case VT_I64: case VT_USIZE: return 64;
    default: return 0;
    }
}

static bool unsigned_integer(VType type) {
    return type == VT_BYTE || type == VT_U16 || type == VT_RUNE || type == VT_USIZE;
}

static bool fits_narrow_integer(VType type, int64_t value, bool explicit) {
    if (type == VT_I8) return value >= INT8_MIN && value <= INT8_MAX;
    if (type == VT_I16) return value >= INT16_MIN && value <= INT16_MAX;
    int64_t max = type == VT_U16 ? UINT16_MAX : UINT8_MAX;
    return value >= (explicit ? -max - 1 : 0) && value <= max;
}

static int64_t narrow_integer_value(VType type, int64_t value) {
    if (type == VT_I8 || type == VT_I16) return value;
    return type == VT_U16 ? (uint16_t)value : (uint8_t)value;
}

static bool c_pointer(VType type) {
    type = underlying(type);
    return type == VT_POINTER || type == VT_C_STRING || type == VT_NIL || pointer_type(type);
}

static uint8_t flags(VType type) {
    type = underlying(type);
    if (type == VT_F32) return FLAG_FLOAT | FLAG_F32;
    if (type == VT_F64) return FLAG_FLOAT;
    return type == VT_BOOL ? FLAG_BOOL : 0;
}

static uint16_t op(VParser *p, uint8_t code, uint16_t a, uint16_t b) {
    return emit(p, code, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
}

static VValue constant(VParser *p, VType type, int64_t n) {
    uint8_t attrs = FLAG_PURE | flags(type) | (!floating(type) && n >= 0 ? FLAG_NONNEG : 0);
    return (VValue){.type = type, .wire = emit(p, OP_CONST, attrs,
                                             0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(n))};
}

static VValue float_constant(VParser *p, VType type, double value) {
    if (underlying(type) == VT_F32) {
        float narrow = (float)value;
        uint32_t bits;
        memcpy(&bits, &narrow, sizeof(bits));
        return constant(p, type, bits);
    }
    int64_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return constant(p, type, bits);
}

static uint32_t label(VParser *p) { return cf_new_label(line(p)); }

static void branch(VParser *p, uint8_t code, uint16_t cond, uint32_t dest) {
    emit(p, code, 0, 0, cond, WIRE_NONE, WIRE_NONE, (int32_t)dest);
}

static void jump(VParser *p, uint32_t dest) { branch(p, OP_JMP, WIRE_NONE, dest); }
static void mark(VParser *p, uint32_t dest) { branch(p, OP_LABEL, WIRE_NONE, dest); }

static uint16_t typed_slot(VParser *p, VType type) {
    if (p->core->num_locals >= MAX_LOCALS) cf_die(line(p), "V: too many local slots");
    bool fp = floating(type);
    cf_flop_count(p->core, fp);
    return cf_add_core_slot(p->core, (FlopSlot){.is_fp = fp, .is_f32 = underlying(type) == VT_F32});
}

static uint16_t slot(VParser *p) { return typed_slot(p, VT_INT); }

static VValue read_slot(VParser *p, VType type, uint16_t index) {
    return (VValue){.type = type, .wire = emit(p, OP_FFLOP_RD, FLAG_PURE | flags(type), 0,
                                             WIRE_NONE, WIRE_NONE, WIRE_NONE, index)};
}

static void write_slot(VParser *p, uint16_t index, VValue value) {
    emit(p, OP_FFLOP_WR, flags(value.type), 0, value.wire, WIRE_NONE, WIRE_NONE, index);
}

static const char *type_name(VType type) {
    if (alias_type(type)) return alias_of(type)->name;
    if (record_type(type)) return record_of(type)->name;
    if (array_type(type)) return array_of(type).name;
    if (channel_type(type)) return channel_of(type)->name;
    if (callback_type(type)) return "function";
    if (result_type(type)) return results.data[type - VT_RESULT_BASE].name;
    if (pointer_type(type)) return pointer_types.data[type - VT_POINTER_BASE].name;
    switch (type) {
    case VT_INT: return "int";
    case VT_BOOL: return "bool";
    case VT_STRING: return "string";
    case VT_F32: return "f32";
    case VT_F64: return "f64";
    case VT_USIZE: return "usize";
    case VT_I8: return "i8";
    case VT_BYTE: return "u8";
    case VT_I16: return "i16";
    case VT_U16: return "u16";
    case VT_I64: return "i64";
    case VT_RUNE: return "rune";
    case VT_C_STRING: return "&char";
    case VT_POINTER: return "voidptr";
    case VT_NIL: return "nil";
    case VT_ERROR: return "IError";
    case VT_NONE: return "none";
    default: return "void";
    }
}

static VType result_tag(VType payload, int at) {
    for (size_t i = 0; i < results.count; i++)
        if (results.data[i].payload == payload) return (VType)(VT_RESULT_BASE + i);
    if (results.count == VT_POINTER_BASE - VT_RESULT_BASE) cf_die(at, "V: too many result types");
    VResultType *data = cf_vec_reserve(results.data, &results.capacity, results.count + 1, sizeof(*data));
    if (!data) cf_die(at, "V: cannot allocate result types");
    results.data = data;
    VResultType *result = &data[results.count];
    result->payload = payload;
    snprintf(result->name, sizeof(result->name), "!%s", payload == VT_VOID ? "" : type_name(payload));
    return (VType)(VT_RESULT_BASE + results.count++);
}

static VType channel_tag(VType element, int at) {
    for (size_t i = 0; i < channels.count; i++)
        if (channels.data[i].element == element) return (VType)(VT_CHANNEL_BASE + i);
    if (channels.count == VT_RESULT_BASE - VT_CHANNEL_BASE) cf_die(at, "V: too many channel types");
    VChannelType *data = cf_vec_reserve(channels.data, &channels.capacity, channels.count + 1, sizeof(*data));
    if (!data) cf_die(at, "V: cannot allocate channel types");
    channels.data = data;
    VChannelType *channel = &data[channels.count];
    channel->element = element;
    int n = snprintf(channel->name, sizeof(channel->name), "chan %s", type_name(element));
    if (n < 0 || (size_t)n >= sizeof(channel->name)) cf_die(at, "V: channel type name is too long");
    return (VType)(VT_CHANNEL_BASE + channels.count++);
}

static VType pointer_tag(VToken name_token, unsigned depth, bool opaque, VType target) {
    char name[sizeof(pointer_types.data[0].name)];
    int n = snprintf(name, sizeof(name), "%s%s%.*s", depth == 2 ? "&&" : "&", opaque ? "C." : "",
                     CF_STR_FMT(name_token.text));
    if (n < 0 || (size_t)n >= sizeof(name)) cf_die(name_token.line, "V: pointer type name is too long");
    for (size_t i = 0; i < pointer_types.count; i++) {
        const VPointerType *type = &pointer_types.data[i];
        if (type->target == target && type->depth == depth && !strcmp(type->name, name))
            return (VType)(VT_POINTER_BASE + i);
    }
    if (pointer_types.count >= VT_CALLBACK_BASE - VT_POINTER_BASE) cf_die(name_token.line, "V: too many pointer types");
    VPointerType *data = cf_vec_reserve(pointer_types.data, &pointer_types.capacity, pointer_types.count + 1,
                                       sizeof(*data));
    if (!data) cf_die(name_token.line, "V: cannot allocate pointer types");
    pointer_types.data = data;
    data[pointer_types.count] = (VPointerType){.target = target, .depth = (uint8_t)depth};
    strcpy(data[pointer_types.count].name, name);
    return (VType)(VT_POINTER_BASE + pointer_types.count++);
}

static VType typed_pointer_tag(VType target, unsigned depth, int at) {
    const VRecord *shape = record_type(target) ? record_of(target) : NULL;
    if (shape && shape->module == V_C_NAMESPACE) {
        VToken name = {cf_str_cstr(shape->name + 2), V_NAME, at};
        VType pointer = pointer_tag(name, depth, true, VT_VOID);
        if (shape->opaque_c) pointer_types.data[pointer - VT_POINTER_BASE].c_typedef = true;
        return pointer;
    }
    VToken name = {cf_str_cstr(type_name(target)), V_NAME, at};
    return pointer_tag(name, depth, false, target);
}

static VType array_tag(VType element, uint32_t length, int at) {
    if (element == VT_VOID || element == VT_NIL || element == VT_NONE || result_type(element))
        cf_die(at, "V: unsupported array element type '%s'", type_name(element));
    for (size_t i = 0; i < arrays.count; i++)
        if (arrays.data[i].element == element && arrays.data[i].length == length) return (VType)(VT_ARRAY_BASE + i);
    if (arrays.count > UINT32_MAX - VT_ARRAY_BASE) cf_die(at, "V: too many array types");
    VArrayType *data = cf_vec_reserve(arrays.data, &arrays.capacity, arrays.count + 1, sizeof(*data));
    if (!data) cf_die(at, "V: cannot allocate array types");
    arrays.data = data;
    const char *element_name = type_name(element);
    char prefix[sizeof("[4294967295]")] = "[]";
    if (length) snprintf(prefix, sizeof(prefix), "[%u]", length);
    size_t size = strlen(prefix) + strlen(element_name) + 1;
    char *name = malloc(size);
    if (!name) cf_die(at, "V: cannot allocate array type name");
    snprintf(name, size, "%s%s", prefix, element_name);
    data[arrays.count] = (VArrayType){.element = element, .length = length, .name = name};
    return (VType)(VT_ARRAY_BASE + arrays.count++);
}

static const VField map_owner_field = {.type = VT_POINTER, .offset = 16};

static VType map_tag(VType key, VType value, int at) {
    if (!integer_width(underlying(key)) && underlying(key) != VT_STRING)
        cf_die(at, "V: unsupported map key type '%s'", type_name(key));
    VType keys = array_tag(key, 0, at), values = array_tag(value, 0, at);
    for (VType type = VT_RECORD_BASE; type < VT_RECORD_BASE + record_count; type++) {
        const VRecord *map = record_of(type);
        if (map->is_map && map->fields[0].type == keys && map->fields[1].type == values) return type;
    }
    VRecord *map = add_record(at);
    *map = (VRecord){.type = map->type, .size = 24, .alignment = 8, .module = V_MAX_MODULES,
                     .public = true, .has_array = true, .laid_out = true, .is_map = true};
    int n = snprintf(map->name, sizeof(map->name), "map[%s]%s", type_name(key), type_name(value));
    if (n < 0 || (size_t)n >= sizeof(map->name)) cf_die(at, "V: map type name is too long");
    add_field(map, (VField){.type = keys}, at);
    add_field(map, (VField){.type = values, .offset = 8}, at);
    add_field(map, map_owner_field, at);
    return map->type;
}

static void require_type(int at, VType expected, VValue value) {
    if (value.type != expected) cf_die(at, "V: expected %s, got %s", type_name(expected), type_name(value.type));
}

static bool is_int_zero(VValue value) {
    if (value.type != VT_INT) return false;
    const Node *node = &g_cf.nodes[value.wire];
    return node->op == OP_CONST && g_cf.consts[node->imm] == 0;
}

static VValue normalize_register(VParser *p, VValue value);
static bool c_abi_type(VType type);
static int find_function(const VParser *p, uint16_t module, CfStr name, VType receiver);
static int field_index(const VRecord *record, CfStr name);
static VValue pack_sum(VParser *p, VType type, VValue value, int at);
static VValue pack_option(VParser *p, VType type, VValue value, int at);
static VValue pack_interface(VParser *p, VType type, VValue value, int at);
static VValue borrow_array_view(VParser *p, VType type, VValue array);

static VValue coerce(VParser *p, VType type, VValue value, int at, bool explicit) {
    if (value.type == type) return value;
    if (underlying(type) == VT_ERROR && value.type == VT_NONE) return constant(p, type, 0);
    if ((record_type(type) || channel_type(type)) && underlying(type) == underlying(value.type)) {
        value.type = type;
        return value;
    }
    if (record_type(type) && underlying(type) == underlying(single_pointer_target(value.type))) {
        value.type = type;
        value.writable = false;
        return value;
    }
    if (underlying(type) == VT_ARRAY_VIEW && array_type(value.type) && !array_of(value.type).length)
        return borrow_array_view(p, type, value);
    if (array_type(type) && array_type(value.type)) {
        VArrayType expected = array_of(type), actual = array_of(value.type);
        if (expected.length == actual.length && record_type(expected.element) &&
            underlying(expected.element) == underlying(actual.element)) {
            value.type = type;
            return value;
        }
    }
    if (pointer_type(type) && pointer_type(value.type)) {
        const VPointerType *expected = &pointer_types.data[underlying(type) - VT_POINTER_BASE];
        const VPointerType *actual = &pointer_types.data[underlying(value.type) - VT_POINTER_BASE];
        if (expected->target && expected->depth == actual->depth &&
            underlying(expected->target) == underlying(actual->target)) {
            value.type = type;
            return value;
        }
    }
    if (option_type(type)) return pack_option(p, type, value, at);
    if (sum_type(type)) return pack_sum(p, type, value, at);
    if (interface_type(type)) return pack_interface(p, type, value, at);
    if (callback_type(type) &&
        (underlying(type) == underlying(value.type) || value.type == VT_NIL ||
         (explicit && underlying(value.type) == VT_POINTER && c_abi_type(type)))) {
        value.type = type;
        return value;
    }
    if (type == VT_POINTER && explicit && callback_type(value.type) && c_abi_type(value.type)) {
        value.type = type;
        return value;
    }
    if (explicit && enum_type(type) && !p->unsafe)
        cf_die(at, "V: conversions to enum types require unsafe");
    if (explicit && (alias_type(type) || alias_type(value.type))) {
        value.type = underlying(value.type);
        value = coerce(p, underlying(type), value, at, true);
        value.type = type;
        return value;
    }
    if (type == VT_INT && narrow_integer(value.type)) {
        value.type = VT_INT;
        return value;
    }
    if (explicit && (type == VT_I64 || type == VT_USIZE) && c_pointer(value.type)) {
        value.type = type;
        return value;
    }
    if (type == VT_I64 && (value.type == VT_INT || narrow_integer(value.type) ||
                          value.type == VT_RUNE || (explicit && value.type == VT_USIZE))) {
        value.type = type;
        return value;
    }
    if (type == VT_RUNE &&
        (value.type == VT_INT || narrow_integer(value.type) || (explicit && value.type == VT_I64))) {
        const Node *node = &g_cf.nodes[value.wire];
        if (explicit || unsigned_integer(value.type) || (node->op == OP_CONST && g_cf.consts[node->imm] >= 0))
            return (VValue){.type = VT_RUNE, .wire = op(p, OP_UXTW, value.wire, WIRE_NONE)};
    }
    if (type == VT_INT && value.type == VT_RUNE) {
        const Node *node = &g_cf.nodes[value.wire];
        if (node->op == OP_CONST && g_cf.consts[node->imm] <= INT32_MAX) {
            value.type = VT_INT;
            return value;
        }
    }
    if (type == VT_INT && explicit &&
        (value.type == VT_RUNE || value.type == VT_I64 || value.type == VT_USIZE))
        return (VValue){.type = VT_INT, .wire = op(p, OP_SXTW, value.wire, WIRE_NONE)};
    if (narrow_integer(type) && (value.type == VT_INT || value.type == VT_RUNE ||
        (explicit && (narrow_integer(value.type) || value.type == VT_USIZE || value.type == VT_I64)))) {
        const Node *node = &g_cf.nodes[value.wire];
        if ((value.type == VT_INT || (value.type == VT_RUNE && !explicit)) && node->op == OP_CONST) {
            int64_t n = g_cf.consts[node->imm];
            if (!fits_narrow_integer(type, n, explicit))
                cf_die(at, "V: integer literal overflows %s", type_name(type));
            return constant(p, type, narrow_integer_value(type, n));
        }
        if (explicit)
            return normalize_register(p, (VValue){.type = type, .wire = value.wire});
    }
    uint8_t code;
    if ((type == VT_F32 || type == VT_F64) && integer_width(value.type))
        code = unsigned_integer(value.type) ? OP_UTOF : OP_ITOF;
    else if (type == VT_F64 && value.type == VT_F32) code = OP_F32_TO_F64;
    else if (type == VT_F32 && value.type == VT_F64 &&
             (explicit || g_cf.nodes[value.wire].op == OP_CONST)) code = OP_F64_TO_F32;
    else if (type == VT_USIZE && integer_width(value.type) &&
             (explicit || unsigned_integer(value.type) ||
              (value.type != VT_I64 && g_cf.nodes[value.wire].op == OP_CONST &&
               g_cf.consts[g_cf.nodes[value.wire].imm] >= 0))) {
        value.type = type;
        return value;
    } else if ((type == VT_POINTER && c_pointer(value.type)) ||
               ((pointer_type(type) || underlying(type) == VT_C_STRING) && underlying(value.type) == VT_POINTER) ||
               (c_pointer(type) && (value.type == VT_NIL || (explicit && is_int_zero(value))))) {
        value.type = type;
        return value;
    }
    else if (integer_width(type) && floating(value.type) && explicit) {
        uint8_t convert = unsigned_integer(type) ? OP_FTOU : OP_FTOI;
        uint16_t wide = emit(p, convert, FLAG_PURE | (flags(value.type) & FLAG_F32), 0,
                             value.wire, WIRE_NONE, WIRE_NONE, 0);
        return normalize_register(p, (VValue){.type = type, .wire = wide});
    } else {
        require_type(at, type, value);
        return value;
    }
    return (VValue){.type = type, .wire = emit(p, code, FLAG_PURE | flags(type), 0,
                                              value.wire, WIRE_NONE, WIRE_NONE, 0)};
}

static CType abi_type(VType type) {
    type = underlying(type);
    if (indirect_result(type) || array_type(type) || channel_type(type) || callback_type(type) || pointer_type(type) ||
        type == VT_POINTER || type == VT_NIL || type == VT_ERROR)
        return (CType){.base = TY_VOID, .ptr_depth = 1};
    if (type == VT_C_STRING) return (CType){.base = TY_I8, .ptr_depth = 1};
    if (type == VT_I8) return (CType){.base = TY_I8};
    return (CType){.base = type, .ptr_depth = type == VT_STRING};
}

static CType foreign_abi_type(VType type, int at) {
    CType abi = abi_type(type);
    if (!callback_type(type)) return abi;
    VCallback *callback = &callbacks.data[underlying(type) - VT_CALLBACK_BASE];
    if (!callback->c_signature) {
        FnSig signature = {.ret_type = abi_type(callback->result), .num_params = callback->count,
                           .param_offset = cf_reserve_param_types(callback->count)};
        for (uint8_t i = 0; i < callback->count; i++)
            g_cf.param_types[signature.param_offset + i] = abi_type(callback->params[i]);
        callback->c_signature = cf_append_fn_sig(signature, at);
    }
    abi.fn_sig = callback->c_signature;
    return abi;
}

static VValue normalize_register(VParser *p, VValue value) {
    VType type = underlying(value.type);
    if (type == VT_INT) value.wire = op(p, OP_SXTW, value.wire, WIRE_NONE);
    if (type == VT_I8) value.wire = op(p, OP_SXTB, value.wire, WIRE_NONE);
    if (type == VT_I16) value.wire = op(p, OP_SXTH, value.wire, WIRE_NONE);
    if (type == VT_U16) value.wire = op(p, OP_UXTH, value.wire, WIRE_NONE);
    if (type == VT_RUNE) value.wire = op(p, OP_UXTW, value.wire, WIRE_NONE);
    if (type == VT_BOOL || type == VT_BYTE) {
        unsigned mask = type == VT_BOOL ? 1 : UINT8_MAX;
        value.wire = emit(p, OP_AND_IMM, FLAG_PURE | flags(type), 0,
                          value.wire, WIRE_NONE, WIRE_NONE, cf_add_const(mask));
    }
    return value;
}

static uint32_t reserve_stack(VParser *p, uint32_t size, uint32_t alignment) {
    uint32_t offset = (p->core->local_mem_bytes + alignment - 1) & ~(alignment - 1);
    if ((uint64_t)offset + size > INT32_MAX - 16u) cf_die(line(p), "V: local frame too large");
    p->core->local_mem_bytes = offset + size;
    return offset;
}

static VValue stack_value(VParser *p, VType type, uint32_t offset) {
    return (VValue){.type = type, .wire = emit(p, OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE,
                                              WIRE_NONE, WIRE_NONE, (int32_t)offset)};
}

static VValue new_record(VParser *p, VType type) {
    const VRecord *record = record_of(type);
    return stack_value(p, type, reserve_stack(p, record->size, record->alignment));
}

static uint8_t field_memory(VType type) {
    switch (underlying(type)) {
    case VT_F32: return MEM_F32;
    case VT_F64: return MEM_F64;
    case VT_INT: return MEM_I32;
    case VT_I8: return MEM_I8;
    case VT_I16: return MEM_I16;
    case VT_U16: return MEM_U16;
    case VT_RUNE: return MEM_U32;
    case VT_BOOL: case VT_BYTE: return MEM_U8;
    default: return MEM_I64; /* Word-sized values and borrowed pointers. */
    }
}

static VValue record_at(VParser *p, VValue base, VType type, uint32_t offset) {
    uint16_t wire = offset ? op(p, OP_ADD, base.wire, constant(p, VT_INT, offset).wire) : base.wire;
    return (VValue){.type = type, .wire = wire};
}

static uint32_t element_stride(VType element);
static uint16_t array_data(VParser *p, VValue array);
static void init_array(VParser *p, VValue array, uint16_t data, VValue length);
static VValue snapshot_array(VParser *p, VValue array);
static void store_array_binding(VParser *p, VValue binding, VValue array, VValue owner);
static VValue native_call(VParser *p, const char *name, VType result,
                          const VValue *args, uint8_t count, uint8_t fixed);

static VValue load_field(VParser *p, VValue base, const VField *field) {
    if (field->array_binding) {
        VValue binding = record_at(p, base, field->type, field->offset);
        VValue value = snapshot_array(p, binding);
        value.writable = base.writable && field->mutable;
        if (value.writable) value.array_binding = binding.wire + 1;
        return value;
    }
    if (field->inline_array) {
        VValue value = stack_value(p, field->type, reserve_stack(p, V_ARRAY_HEADER, 8));
        VValue data = record_at(p, base, VT_POINTER, field->offset);
        init_array(p, value, data.wire, constant(p, VT_INT, array_of(field->type).length));
        value.writable = base.writable && field->mutable;
        return value;
    }
    if (record_type(field->type)) {
        VValue value = record_at(p, base, field->type, field->offset);
        value.writable = base.writable && field->mutable;
        return value;
    }
    uint16_t wire = emit(p, OP_MEM_LD, FLAG_PURE | flags(field->type), field_memory(field->type),
                         base.wire, WIRE_NONE, WIRE_NONE, (int32_t)field->offset);
    VValue value = {.type = field->type, .wire = wire,
                    .writable = array_type(field->type) && base.writable && field->mutable};
    if (underlying(field->type) == VT_STRING)
        value.string_address = record_at(p, base, VT_POINTER, field->offset).wire + 1;
    return value;
}

static void copy_record(VParser *p, VValue to, VValue from);

static void copy_bytes(VParser *p, VValue to, VValue from, uint32_t size) {
    to.type = from.type = VT_POINTER;
    VValue args[] = {to, from, constant(p, VT_USIZE, size)};
    native_call(p, "memmove", VT_POINTER, args, 3, 3);
}

static void store_field(VParser *p, VValue base, const VField *field, VValue value) {
    if (field->array_binding) {
        p->array_scope_used = true;
        store_array_binding(p, record_at(p, base, field->type, field->offset), value, p->array_scope);
        return;
    }
    if (field->inline_array) {
        VArrayType array = array_of(field->type);
        VValue to = record_at(p, base, VT_POINTER, field->offset);
        VValue from = {.type = VT_POINTER, .wire = array_data(p, value)};
        copy_bytes(p, to, from, array.length * element_stride(array.element));
        return;
    }
    if (record_type(field->type)) {
        copy_record(p, record_at(p, base, field->type, field->offset), value);
        return;
    }
    emit(p, OP_MEM_ST, flags(field->type), field_memory(field->type), base.wire,
         WIRE_NONE, value.wire, (int32_t)field->offset);
}

static const VField array_field_owner = {.type = VT_POINTER, .offset = V_ARRAY_FIELD_OWNER};
static const VField array_field_writer = {.type = VT_POINTER, .offset = V_ARRAY_FIELD_WRITER};
static const VField array_element_size = {.type = VT_INT, .offset = V_ARRAY_ELEMENT_SIZE};
static const VField array_offset_field = {.type = VT_USIZE, .offset = V_ARRAY_OFFSET};
static const VField array_slice_marker = {.type = VT_POINTER, .offset = V_ARRAY_SLICE_MARKER};
static const VField array_has_slices = {.type = VT_BOOL};

static void copy_record(VParser *p, VValue to, VValue from) {
    const VRecord *record = record_of(to.type);
    if (record->type == VT_ARRAY_VIEW || record->is_sum || record->is_union || record->is_interface ||
        record->module == V_C_NAMESPACE || record->pack) {
        copy_bytes(p, to, from, record->size);
        return;
    }
    for (uint32_t i = 0; i < record->field_count; i++) {
        const VField *field = &record->fields[i];
        if (field->array_binding) {
            VValue source = record_at(p, from, field->type, field->offset);
            VValue target = record_at(p, to, field->type, field->offset);
            store_array_binding(p, target, source, load_field(p, source, &array_field_owner));
        } else {
            store_field(p, to, field, load_field(p, from, field));
        }
    }
}

static const VField sum_tag_field = {.type = VT_INT};
static const VField interface_data_field = {.type = VT_POINTER, .offset = 8};

static VType interface_tag(VType type) {
    if (pointer_type(type)) {
        const VPointerType *pointer = &pointer_types.data[underlying(type) - VT_POINTER_BASE];
        if (pointer->depth == 1 && record_type(pointer->target)) return pointer->target;
    }
    return type;
}

static VValue interface_value(VParser *p, VType type, VType tag, VValue payload) {
    VValue value = new_record(p, type);
    store_field(p, value, &sum_tag_field, constant(p, VT_INT, tag));
    VField field = {.type = payload.type, .offset = 8};
    if (cf_type_size(abi_type(payload.type)) < 8)
        store_field(p, value, &interface_data_field, constant(p, VT_POINTER, 0));
    store_field(p, value, &field, payload);
    return value;
}

static VValue project_interface(VParser *p, VType type, VValue source, int at) {
    const VRecord *target = record_of(type), *original = record_of(source.type);
    VValue value = new_record(p, type);
    store_field(p, value, &sum_tag_field, load_field(p, source, &sum_tag_field));
    store_field(p, value, &interface_data_field, load_field(p, source, &interface_data_field));
    for (uint32_t i = 0; i < target->field_count; i++) {
        const VField *method = &target->fields[i];
        int index = field_index(original, method->name);
        const VField *match = index < 0 ? NULL : &original->fields[index];
        if (!match || match->type != method->type || match->mutable != method->mutable)
            cf_die(at, "V: '%s' does not implement %s.%.*s", original->name, target->name, CF_STR_FMT(method->name));
        store_field(p, value, method, load_field(p, source, match));
    }
    value.writable = source.writable;
    return value;
}

static VValue pack_interface(VParser *p, VType type, VValue payload, int at) {
    if (interface_type(payload.type)) return project_interface(p, type, payload, at);
    if (record_type(payload.type) || array_type(payload.type) || result_type(payload.type) ||
        payload.type == VT_VOID || payload.type == VT_NIL || payload.type == VT_NONE)
        cf_die(at, "V: interface '%s' requires a scalar or an existing pointer", type_name(type));
    VType tag = interface_tag(payload.type);
    VValue value = interface_value(p, type, tag, payload);
    const VRecord *interface = record_of(type);
    for (uint32_t i = 0; i < interface->field_count; i++) {
        const VField *method = &interface->fields[i];
        if (!record_type(tag) || tag == payload.type)
            cf_die(at, "V: interface '%s' requires a pointer to a struct with methods", interface->name);
        int id = find_function(p, record_of(tag)->module, method->name, tag);
        const VCallback *signature = callback_of(method->type);
        const VFunction *function = id < 0 ? NULL : &functions[id];
        VParameterMask expected = signature->mutable_params;
        if (method->mutable) set_parameter_mutable(&expected, 0);
        if (!function || function->result != signature->result || function->param_count != signature->count ||
            function->variadic != signature->variadic ||
            !same_parameter_mask(function->mutable_params, expected) ||
            function->inactive || function->unsafe_call ||
            memcmp(function->params + 1, signature->params + 1, (signature->count - 1) * sizeof(VType)))
            cf_die(at, "V: '%s' does not implement %s.%.*s", type_name(payload.type), interface->name,
                   CF_STR_FMT(method->name));
        VValue callable = {.type = method->type,
            .wire = emit(p, OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, id)};
        store_field(p, value, method, callable);
    }
    return value;
}

static int sum_variant_index(const VRecord *sum, VType type, int at) {
    int match = -1;
    for (uint8_t i = 0; i < sum->field_count; i++) {
        if (sum->fields[i].type != type) continue;
        if (match >= 0)
            cf_die(at, "V: variants of '%s' share the native type '%s'", sum->name, type_name(type));
        match = i;
    }
    return match;
}

static VValue sum_value(VParser *p, VType type, VValue payload, int variant) {
    VValue value = new_record(p, type);
    store_field(p, value, &sum_tag_field, constant(p, VT_INT, variant));
    store_field(p, value, &record_of(type)->fields[variant], payload);
    return value;
}

static VValue pack_sum(VParser *p, VType type, VValue payload, int at) {
    const VRecord *sum = record_of(type);
    int variant = sum_variant_index(sum, payload.type, at);
    if (variant < 0) cf_die(at, "V: '%s' is not a variant of '%s'", type_name(payload.type), sum->name);
    return sum_value(p, type, payload, variant);
}

static VValue pack_option(VParser *p, VType type, VValue payload, int at) {
    const VField *field = &record_of(type)->fields[0];
    bool present = payload.type != VT_NONE;
    if (present) payload = coerce(p, field->type, payload, at, false);
    VValue value = new_record(p, type);
    store_field(p, value, &sum_tag_field, constant(p, VT_INT, present));
    if (present) store_field(p, value, field, payload);
    return value;
}

static const VField result_error_field = {.type = VT_ERROR};

static VField result_payload_field(VType payload) {
    return (VField){.type = payload, .offset = 8};
}

static VValue result_record_payload(VParser *p, VValue result, VType payload) {
    return record_at(p, result, payload, 8);
}

static VValue load_result_payload(VParser *p, VValue result) {
    VType payload = result_payload_type(result.type);
    if (payload == VT_VOID) return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
    if (record_type(payload)) return result_record_payload(p, result, payload);
    VField field = result_payload_field(payload);
    return load_field(p, result, &field);
}

static void store_result_payload(VParser *p, VValue result, VValue payload) {
    if (payload.type == VT_VOID) return;
    if (record_type(payload.type)) {
        copy_record(p, result_record_payload(p, result, payload.type), payload);
    } else {
        VField field = result_payload_field(payload.type);
        store_field(p, result, &field, payload);
    }
}

static VValue new_result(VParser *p, VType type) {
    VType payload = result_payload_type(type);
    uint32_t size = record_type(payload) ? record_of(payload)->size : cf_type_size(abi_type(payload));
    return stack_value(p, type, reserve_stack(p, 8 + size, 8));
}

static VValue snapshot_record(VParser *p, VValue from) {
    VValue to = new_record(p, from.type);
    copy_record(p, to, from);
    return to;
}

static int find_local(const VParser *p, CfStr name) {
    for (int i = p->local; i >= 0; i = p->locals[i].previous)
        if (cf_str_eq(name, p->locals[i].name)) return i;
    return -1;
}

static uint16_t add_local(VParser *p, VToken name, VType type, bool mutable) {
    if (find_local(p, name.text) >= 0)
        cf_die(name.line, "V: redefinition of '%.*s'", CF_STR_FMT(name.text));
    uint16_t index = typed_slot(p, type);
    if (!cf_str_eq(name.text, CF_STR_LIT("_"))) {
        p->locals[index] = (VLocal){.name = name.text, .previous = p->local, .type = type, .mutable = mutable};
        p->local = index;
    }
    return index;
}

static void write_buffer_storage(VParser *p, uint16_t slot, VValue value) {
    VValue storage = value.buffer_storage ? (VValue){.type = VT_POINTER, .wire = value.buffer_storage - 1}
                                         : constant(p, VT_POINTER, 0);
    write_slot(p, slot - 1, storage);
}

static void write_string_size(VParser *p, uint16_t slot, VValue value) {
    VValue size = value.string_size ? (VValue){.type = VT_INT, .wire = value.string_size - 1}
                                    : constant(p, VT_INT, -1);
    write_slot(p, slot - 1, size);
}

static VValue local_value(VParser *p, int index) {
    const VLocal *local = &p->locals[index];
    VValue value = local->element_ref || underlying(local->type) == VT_STRING
        ? load_field(p, read_slot(p, VT_POINTER, index), &(VField){.type = local->type})
        : read_slot(p, local->type, index);
    /* A later mutation can update the binding's header in place. */
    if (local->array_binding || local->borrowed_array) {
        uint16_t binding = value.wire;
        value = snapshot_array(p, value);
        value.array_binding = binding + 1;
    }
    value.borrowed_array = local->borrowed_array;
    if (underlying(local->type) == VT_STRING) {
        value.string_binding = (uint16_t)index + 1;
        if (local->string_size)
            value.string_size = read_slot(p, VT_INT, local->string_size - 1).wire + 1;
    }
    if (local->buffer_slot) value.buffer_storage = read_slot(p, VT_POINTER, local->buffer_slot - 1).wire + 1;
    value.writable = local->mutable;
    return value;
}

static VValue transfer_array_value(VParser *p, VValue value, VValue owner);

static void init_string_local(VParser *p, uint16_t index, VValue value) {
    uint32_t offset = reserve_stack(p, 8, 8);
    p->locals[index].string_offset = offset;
    VValue storage = stack_value(p, VT_POINTER, offset);
    store_field(p, storage, &(VField){.type = value.type}, value);
    write_slot(p, index, storage);
    VLocal *local = &p->locals[index];
    if (local->mutable || value.string_size) {
        local->string_size = typed_slot(p, VT_INT) + 1;
        write_string_size(p, local->string_size, value);
    }
}

static void store_local(VParser *p, VToken name, bool mutable, VValue value) {
    if (value.type == VT_VOID) cf_die(name.line, "V: declaration needs a value");
    if (result_type(value.type)) cf_die(name.line, "V: handle the result with or or !");
    if (value.type == VT_NONE) cf_die(name.line, "V: none requires an option type");
    if (cf_str_eq(name.text, CF_STR_LIT("_"))) return;
    uint16_t index = add_local(p, name, value.type, mutable);
    if (underlying(value.type) == VT_STRING) {
        init_string_local(p, index, value);
        return;
    }
    if (mutable && map_type(value.type)) {
        value = transfer_array_value(p, value, p->array_scope);
        p->array_scope_used = true;
    } else if (mutable && array_type(value.type) && !array_of(value.type).length) {
        VValue binding = stack_value(p, value.type, reserve_stack(p, V_ARRAY_HEADER, 8));
        store_array_binding(p, binding, value, p->array_scope);
        p->locals[index].array_binding = true;
        p->array_scope_used = true;
        value = binding;
    } else if (record_type(value.type)) {
        value = snapshot_record(p, value);
    }
    if (byte_buffer_pointer(value.type) && g_cf.main_core_id >= 0) {
        p->locals[index].buffer_slot = typed_slot(p, VT_POINTER) + 1;
        write_buffer_storage(p, p->locals[index].buffer_slot, value);
    }
    write_slot(p, index, value);
}

static VValue literal(VParser *p, uint32_t offset) {
    return (VValue){.type = VT_STRING, .wire = emit(p, OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE,
                                                   WIRE_NONE, WIRE_NONE, (int32_t)offset)};
}

static VValue string_constant(VParser *p, const char *s) {
    if (!*s) {
        if (empty_string_offset == UINT32_MAX) empty_string_offset = cf_store_literal("", 1);
        return literal(p, empty_string_offset);
    }
    return literal(p, cf_store_literal(s, strlen(s) + 1));
}

static uint32_t vexeroot_literal(VParser *p, int at) {
    const char *root = v_library_root(p->program);
    if (!*root) cf_die(at, "V: cannot expand @VEXEROOT");
    return cf_store_literal(root, strlen(root) + 1);
}

static VValue scalar_value(VParser *p, VType type, VScalar initial) {
    if (underlying(type) == VT_STRING) {
        VValue value = literal(p, initial.string);
        value.type = type;
        return value;
    }
    if (floating(type)) return float_constant(p, type, initial.real);
    return constant(p, type, initial.integer);
}

static VStaticValue c_integer_constant(VToken name) {
#define V_C_INT(symbol) {CF_STR_INIT(#symbol), (int64_t)(symbol)}
    static const struct { CfStr name; int64_t value; } entries[] = {
        V_C_INT(EACCES), V_C_INT(EAGAIN), V_C_INT(EBADF), V_C_INT(EEXIST), V_C_INT(EINPROGRESS), V_C_INT(EINTR),
        V_C_INT(EINVAL), V_C_INT(EIO), V_C_INT(ENOENT), V_C_INT(ENOMEM), V_C_INT(ENOSYS),
        V_C_INT(ENOTDIR), V_C_INT(EPERM), V_C_INT(EPIPE), V_C_INT(EWOULDBLOCK),
        V_C_INT(STDIN_FILENO), V_C_INT(STDOUT_FILENO), V_C_INT(STDERR_FILENO),
        V_C_INT(SIGHUP), V_C_INT(SIGINT), V_C_INT(SIGPIPE), V_C_INT(SIGSTOP), V_C_INT(SIGTERM),
        V_C_INT(SIGTSTP), V_C_INT(SIGWINCH), V_C_INT(WNOHANG),
        V_C_INT(F_GETFL), V_C_INT(F_SETFL), V_C_INT(O_NONBLOCK),
        V_C_INT(O_RDONLY), V_C_INT(O_WRONLY), V_C_INT(O_RDWR), V_C_INT(O_CREAT),
        V_C_INT(O_EXCL), V_C_INT(O_NOCTTY), V_C_INT(O_TRUNC), V_C_INT(O_APPEND), V_C_INT(O_SYNC),
        V_C_INT(POLLIN), V_C_INT(POLLOUT), V_C_INT(POLLERR), V_C_INT(POLLHUP),
        V_C_INT(CLOCK_REALTIME), V_C_INT(CLOCK_MONOTONIC),
        V_C_INT(SOCK_DGRAM), V_C_INT(SOCK_STREAM), V_C_INT(SOCK_SEQPACKET), V_C_INT(SOCK_RAW),
        V_C_INT(AF_UNIX), V_C_INT(AF_INET), V_C_INT(AF_INET6), V_C_INT(AF_UNSPEC),
        V_C_INT(IPPROTO_ICMP), V_C_INT(IPPROTO_TCP), V_C_INT(IPPROTO_UDP), V_C_INT(IPPROTO_IPV6),
        V_C_INT(IPPROTO_RAW), V_C_INT(IPPROTO_ICMPV6), V_C_INT(IPV6_V6ONLY),
        V_C_INT(SO_BROADCAST), V_C_INT(SO_DEBUG), V_C_INT(SO_DONTROUTE), V_C_INT(SO_ERROR),
        V_C_INT(SO_KEEPALIVE), V_C_INT(SO_LINGER), V_C_INT(SO_OOBINLINE), V_C_INT(SO_REUSEADDR),
        V_C_INT(SO_RCVBUF), V_C_INT(SO_RCVLOWAT), V_C_INT(SO_RCVTIMEO), V_C_INT(SO_SNDBUF),
        V_C_INT(SO_SNDLOWAT), V_C_INT(SO_SNDTIMEO), V_C_INT(SO_TYPE),
#ifdef MSG_NOSIGNAL
        V_C_INT(MSG_NOSIGNAL),
#endif
#ifdef MSG_DONTWAIT
        V_C_INT(MSG_DONTWAIT),
#endif
        V_C_INT(_IOFBF), V_C_INT(_IOLBF), V_C_INT(_IONBF),
#ifdef _SC_PAGESIZE
        V_C_INT(_SC_PAGESIZE),
#endif
        V_C_INT(BRKINT), V_C_INT(ICANON), V_C_INT(ICRNL), V_C_INT(INPCK), V_C_INT(ISTRIP),
        V_C_INT(IXON), V_C_INT(ECHO), V_C_INT(IEXTEN), V_C_INT(ISIG), V_C_INT(CS8),
        V_C_INT(VMIN), V_C_INT(VTIME), V_C_INT(TCSAFLUSH), V_C_INT(TCSANOW),
        V_C_INT(TCIFLUSH), V_C_INT(TCOFLUSH), V_C_INT(TIOCGWINSZ), V_C_INT(TIOCSWINSZ), V_C_INT(TIOCSCTTY),
    };
#undef V_C_INT
    if (g_cf.target_arch == HOST_ARCH && !strcmp(v_target_platform(), v_host_platform())) {
        for (size_t i = 0; i < sizeof(entries) / sizeof(*entries); i++) {
            if (!cf_str_eq(name.text, entries[i].name)) continue;
            int64_t value = entries[i].value;
            VType type = value < INT32_MIN || value > INT32_MAX ? VT_USIZE : VT_INT;
            return (VStaticValue){.type = type, .value.integer = value};
        }
    }
    cf_die(name.line, "V: unknown C integer constant '%.*s' for this target", CF_STR_FMT(name.text));
}

static void save_constant(VConstant value, int at) {
    VConstant *data = cf_vec_reserve(constants.data, &constants.capacity, constants.count + 1, sizeof(*data));
    if (!data) cf_die(at, "V: cannot allocate constants");
    constants.data = data;
    data[constants.count++] = value;
}

static void register_builtin_constants(void) {
#define V_LIMIT(label, value_type, bits) { .name = CF_STR_INIT(#label), .type = value_type, \
                                         .value.integer = bits, .module = V_BUILTIN_NAMESPACE, .public = true }
    static const VConstant limits[] = {
        V_LIMIT(min_i8, VT_I8, INT8_MIN), V_LIMIT(max_i8, VT_I8, INT8_MAX),
        V_LIMIT(min_i16, VT_I16, INT16_MIN), V_LIMIT(max_i16, VT_I16, INT16_MAX),
        V_LIMIT(min_i32, VT_INT, INT32_MIN), V_LIMIT(max_i32, VT_INT, INT32_MAX),
        V_LIMIT(min_i64, VT_I64, INT64_MIN), V_LIMIT(max_i64, VT_I64, INT64_MAX),
        V_LIMIT(min_int, VT_INT, INT32_MIN), V_LIMIT(max_int, VT_INT, INT32_MAX),
        V_LIMIT(min_u8, VT_BYTE, 0), V_LIMIT(max_u8, VT_BYTE, UINT8_MAX),
        V_LIMIT(min_u16, VT_U16, 0), V_LIMIT(max_u16, VT_U16, UINT16_MAX),
        V_LIMIT(min_u32, VT_RUNE, 0), V_LIMIT(max_u32, VT_RUNE, UINT32_MAX),
        V_LIMIT(min_u64, VT_USIZE, 0), V_LIMIT(max_u64, VT_USIZE, -1),
    };
#undef V_LIMIT
    for (size_t i = 0; i < sizeof(limits) / sizeof(*limits); i++) save_constant(limits[i], 0);
}

static const VConstant *find_constant(uint16_t module, CfStr name) {
    for (size_t i = 0; i < constants.count; i++) {
        const VConstant *value = &constants.data[i];
        if (value->module == module && cf_str_eq(value->name, name)) return value;
    }
    return NULL;
}

static const VConstant *accessible_constant(VParser *p, int module, VToken name) {
    if (module < 0) return NULL;
    const VConstant *value = find_constant((uint16_t)module, name.text);
    if (value && module != current_module(p) && !value->public)
        cf_die(name.line, "V: constant '%.*s' is private", CF_STR_FMT(name.text));
    return value;
}

static const VConstant *unqualified_constant(VParser *p, VToken name, int imported) {
    const VConstant *value = find_constant(current_module(p), name.text);
    if (!value) value = accessible_constant(p, imported, name);
    return value ? value : find_constant(V_BUILTIN_NAMESPACE, name.text);
}

static VConstant *constant_reference(VParser *p, CfStr qualifier, VToken name) {
    const VFile *scope = &p->program->files[p->file];
    const VConstant *target = qualifier.len ? accessible_constant(p, v_find_import(scope, qualifier, false), name)
        : unqualified_constant(p, name, v_find_import(scope, name.text, true));
    if (!target) cf_die(name.line, "V: unknown constant '%.*s'", CF_STR_FMT(name.text));
    return &constants.data[target - constants.data];
}

static int find_qualified_function(const VParser *p, uint16_t module, CfStr name, VType receiver, CfStr owner) {
    for (uint32_t i = 0; i < g_cf.core_count; i++)
        if (!functions[i].generic && functions[i].receiver == receiver &&
            p->program->files[functions[i].file].module == module &&
            cf_str_eq(owner, functions[i].owner) &&
            cf_str_eq(name, functions[i].name))
            return (int)i;
    return -1;
}

static int find_function(const VParser *p, uint16_t module, CfStr name, VType receiver) {
    return find_qualified_function(p, module, name, receiver, (CfStr){0});
}

static VValue call(VParser *p, uint8_t code, int id, VType result,
                   const VValue *args, uint8_t count, uint8_t fixed) {
    uint8_t gp = 0, fp = 0;
    for (uint8_t i = 0; i < count; i++) {
        uint8_t index = floating(args[i].type) ? fp++ : gp++;
        uint16_t arg = emit(p, OP_ARG, flags(args[i].type), index, args[i].wire, WIRE_NONE, WIRE_NONE,
                            (int32_t)cf_type_size(abi_type(args[i].type)));
        g_cf.nodes[arg].next = i < fixed ? UINT16_MAX : i - fixed;
    }
    uint8_t result_flags = (code == OP_EXTERN_CALL || code == OP_CALL_IND) && underlying(result) == VT_BOOL
        ? 0 : flags(result);
    uint16_t target = code == OP_CALL_IND ? (uint16_t)id : WIRE_NONE;
    if (code == OP_CALL_IND)
        id = result == VT_VOID ? 0 : result_flags & FLAG_F32 ? 3 : result_flags & FLAG_FLOAT ? 2 : 1;
    uint16_t wire = emit(p, code, result_flags, count, target, WIRE_NONE, WIRE_NONE, id);
    g_cf.nodes[wire].next = count - fixed;
    p->core->has_calls = true;
    return normalize_register(p, (VValue){.type = result, .wire = wire});
}

static VValue program_arguments(VParser *p);
static VValue lower_static_value(VParser *p, VStaticValue value);
static void initialize_fields(VParser *p, const VRecord *record, VValue value, size_t initialized);
static VValue default_value(VParser *p, VType type);

static bool runtime_constant(const VConstant *value) {
    return value->initializer.kind || value->expression.token.kind;
}

static VValue constant_value(VParser *p, const VConstant *value) {
    if (value->aliased_constant) value = &constants.data[value->aliased_constant - 1];
    if (value->process_arguments) return program_arguments(p);
    if (runtime_constant(value)) {
        VValue result = call(p, OP_CORE_CALL, value->getter, value->type, NULL, 0, 0);
        if (borrows_array(result.type)) {
            p->array_scope_used = true;
            result = transfer_array_value(p, result, p->array_scope);
        }
        return result;
    }
    if (array_type(value->type) || map_type(value->type))
        return lower_static_value(p, (VStaticValue){.type = value->type, .first = value->array_first,
                                                  .count = value->array_count, .repeated = value->array_repeated});
    return scalar_value(p, value->type, value->value);
}

static bool same_abi_type(CType a, CType b) {
    if (a.base != b.base || a.ptr_depth != b.ptr_depth) return false;
    if (a.fn_sig == b.fn_sig) return true;
    if (!a.fn_sig || !b.fn_sig) return false;
    FnSig left = g_cf.fn_sigs[a.fn_sig - 1], right = g_cf.fn_sigs[b.fn_sig - 1];
    if (left.num_params != right.num_params || left.is_variadic != right.is_variadic ||
        !same_abi_type(left.ret_type, right.ret_type)) return false;
    for (uint8_t i = 0; i < left.num_params; i++)
        if (!same_abi_type(g_cf.param_types[left.param_offset + i], g_cf.param_types[right.param_offset + i]))
            return false;
    return true;
}

static uint16_t declare_external(VParser *p, CfStr name, VType result,
                                 const VType *params, uint8_t count, bool variadic) {
    uint32_t id = 0;
    while (id < g_cf.extern_count && !cf_str_eq(name, cf_str_cstr(g_cf.externs[id].name))) id++;
    int at = line(p);
    CType return_type = foreign_abi_type(result, at);
    CType param_types[MAX_CALL_ARGS];
    for (uint8_t i = 0; i < count; i++) param_types[i] = foreign_abi_type(params[i], at);
    if (id == g_cf.extern_count) {
        if (id >= MAX_EXTERNS) cf_die(line(p), "V: too many external functions");
        uint32_t param = cf_reserve_param_types(count);
        if (count) memcpy(g_cf.param_types + param, param_types, count * sizeof(*param_types));
        g_cf.externs[id] = (ExternFn){.ret_type = return_type, .num_params = count,
                                      .param_offset = param, .is_variadic = variadic};
        cf_str_terminate(g_cf.externs[id].name, name);
        g_cf.extern_count++;
    } else {
        const ExternFn *existing = &g_cf.externs[id];
        bool matches = same_abi_type(existing->ret_type, return_type) &&
                       existing->num_params == count && existing->is_variadic == variadic;
        for (uint8_t i = 0; matches && i < count; i++)
            matches = same_abi_type(g_cf.param_types[existing->param_offset + i], param_types[i]);
        if (!matches) cf_die(line(p), "V: conflicting C ABI signatures for '%.*s'", CF_STR_FMT(name));
    }
    return (uint16_t)id;
}

static VValue native_call(VParser *p, const char *name, VType result,
                          const VValue *args, uint8_t count, uint8_t fixed) {
    VType params[MAX_CALL_ARGS];
    for (uint8_t i = 0; i < fixed; i++) params[i] = args[i].type;
    uint16_t id = declare_external(p, cf_str_cstr(name), result, params, fixed, fixed != count);
    return call(p, OP_EXTERN_CALL, id, result, args, count, fixed);
}

static VForeign *find_foreign(CfStr name) {
    for (unsigned i = 0; i < foreign_count; i++)
        if (cf_str_eq(name, foreign_functions[i].name)) return &foreign_functions[i];
    return NULL;
}

static void save_foreign(VParser *p, VForeign signature, const VType *params);

static VForeign *resolve_foreign_call(VParser *p, VToken symbol) {
    VForeign *function = find_foreign(symbol.text);
    if (function) return function;
    /* V exposes this libc declaration through its implicit builtin module. */
    if (cf_str_eq(symbol.text, CF_STR_LIT("memset"))) {
        const VType params[] = {VT_POINTER, VT_INT, VT_USIZE};
        save_foreign(p, (VForeign){.name = symbol.text, .line = symbol.line, .count = 3,
                                   .result = VT_POINTER, .c_extern = true}, params);
        return find_foreign(symbol.text);
    }
    return NULL;
}

static uint16_t float_compare(VParser *p, uint8_t cc, VValue a, VValue b) {
    if (cc == CC_LT || cc == CC_LE) {
        VValue swap = a;
        a = b;
        b = swap;
        cc = cc == CC_LT ? CC_GT : CC_GE;
    }
    uint8_t cmp_flags = FLAG_PURE | FLAG_BOOL | (flags(a.type) & FLAG_F32);
    if (cc == CC_EQ || cc == CC_NE) {
        /* GE is ordered on both backends. Test both directions for equality. */
        uint16_t le = emit(p, OP_FCMP, cmp_flags, CC_GE, b.wire, a.wire, WIRE_NONE, 0);
        uint16_t ge = emit(p, OP_FCMP, cmp_flags, CC_GE, a.wire, b.wire, WIRE_NONE, 0);
        uint16_t equal = op(p, OP_AND, le, ge);
        return cc == CC_EQ ? equal : op(p, OP_LNOT, equal, WIRE_NONE);
    }
    return emit(p, OP_FCMP, cmp_flags, cc, a.wire, b.wire, WIRE_NONE, 0);
}

static VValue compare(VParser *p, uint8_t cc, VValue a, VValue b) {
    a.type = underlying(a.type);
    b.type = underlying(b.type);
    if (floating(a.type)) return (VValue){.type = VT_BOOL, .wire = float_compare(p, cc, a, b)};
    if (a.type == VT_STRING) {
        VValue args[] = {a, b};
        a = native_call(p, "strcmp", VT_INT, args, 2, 2);
        b = constant(p, VT_INT, 0);
    }
    if (a.type == VT_USIZE) {
        switch (cc) {
        case CC_LT: cc = CC_LO; break;
        case CC_LE: cc = CC_LS; break;
        case CC_GT: cc = CC_HI; break;
        case CC_GE: cc = CC_HS; break;
        }
    }
    return (VValue){.type = VT_BOOL, .wire = emit(p, OP_CMP, FLAG_PURE | FLAG_BOOL, cc, a.wire,
                                                 b.wire, WIRE_NONE, 0)};
}

static VValue int_op(VParser *p, uint8_t code, VValue a, VValue b) {
    if (a.type == VT_USIZE) {
        if (code == OP_SDIV) code = OP_UDIV;
        if (code == OP_SMOD) code = OP_UMOD;
        if (code == OP_ASR) code = OP_LSR;
        return (VValue){.type = VT_USIZE, .wire = op(p, code, a.wire, b.wire)};
    }
    if (a.type == VT_I64) return (VValue){.type = VT_I64, .wire = op(p, code, a.wire, b.wire)};
    uint16_t input = code == OP_LSR ? op(p, OP_UXTW, a.wire, WIRE_NONE) : a.wire;
    uint16_t result = op(p, code, input, b.wire);
    return (VValue){.type = VT_INT, .wire = op(p, OP_SXTW, result, WIRE_NONE)};
}

static uint8_t arith_op(int k) {
    switch (k) {
    case '+': case V_ADD_ASSIGN: case V_INC: return OP_ADD;
    case '-': case V_SUB_ASSIGN: case V_DEC: return OP_SUB;
    case '*': case V_MUL_ASSIGN: return OP_MUL;
    case '/': case V_DIV_ASSIGN: return OP_SDIV;
    case '%': case V_MOD_ASSIGN: return OP_SMOD;
    case '&': case V_AND_ASSIGN: return OP_AND;
    case '|': case V_OR_ASSIGN: return OP_OR;
    case '^': case V_XOR_ASSIGN: return OP_XOR;
    case V_SHL: case V_SHL_ASSIGN: return OP_SHL;
    case V_SHR: case V_SHR_ASSIGN: return OP_ASR;
    case V_USHR: case V_USHR_ASSIGN: return OP_LSR;
    default: return 0;
    }
}

static VValue offset_byte_pointer(VParser *p, VValue pointer, VValue offset, uint8_t arithmetic, int at) {
    if (!p->unsafe) cf_die(at, "V: byte pointer arithmetic requires unsafe");
    if (arithmetic != OP_ADD && arithmetic != OP_SUB)
        cf_die(at, "V: byte pointer arithmetic requires addition or subtraction");
    if (!integer_width(underlying(offset.type)))
        cf_die(at, "V: byte pointer offset must be an integer");
    return (VValue){.type = pointer.type, .wire = op(p, arithmetic, pointer.wire, offset.wire)};
}

static VType numeric_width(VValue a, VValue b) {
    if (a.type == VT_F64 && !(b.type == VT_F32 && g_cf.nodes[a.wire].op == OP_CONST)) return VT_F64;
    if (b.type == VT_F64 && !(a.type == VT_F32 && g_cf.nodes[b.wire].op == OP_CONST)) return VT_F64;
    if (a.type == VT_F32 || b.type == VT_F32) return VT_F32;
    if (a.type == VT_USIZE || b.type == VT_USIZE) return VT_USIZE;
    if (a.type == VT_I64 || b.type == VT_I64) return VT_I64;
    if (a.type == b.type && narrow_integer(a.type)) return a.type;
    if (narrow_integer(b.type)) {
        VValue swap = a;
        a = b;
        b = swap;
    }
    if (narrow_integer(a.type) && b.type == VT_INT && g_cf.nodes[b.wire].op == OP_CONST) {
        int64_t n = g_cf.consts[g_cf.nodes[b.wire].imm];
        if (fits_narrow_integer(a.type, n, false)) return a.type;
    }
    return VT_INT;
}

static VValue float_op(VParser *p, uint8_t code, VValue a, uint16_t b) {
    return (VValue){.type = a.type, .wire = emit(p, code, FLAG_PURE | flags(a.type), 0,
                                                a.wire, b, WIRE_NONE, 0)};
}

static VValue numeric_op(VParser *p, uint8_t code, VValue a, VValue b, int at) {
    if (!floating(a.type)) {
        VValue result = int_op(p, code, a, b);
        if (narrow_integer(a.type)) {
            result.type = a.type;
            return normalize_register(p, result);
        }
        return result;
    }
    switch (code) {
    case OP_ADD: code = OP_FADD; break;
    case OP_SUB: code = OP_FSUB; break;
    case OP_MUL: code = OP_FMUL; break;
    case OP_SDIV: code = OP_FDIV; break;
    default: cf_die(at, "V: unsupported floating-point operator");
    }
    return float_op(p, code, a, b.wire);
}

static int precedence(int k) {
    switch (k) {
    case V_ARROW: case V_OR: return 1;
    case V_AND: return 2;
    case V_EQ: case V_NE: case '<': case '>': case V_LE: case V_GE:
    case V_IN: case V_NOT_IN: case V_IS: case V_NOT_IS: return 3;
    case '+': case '-': case '|': case '^': return 4;
    case '*': case '/': case '%': case V_SHL: case V_SHR: case V_USHR: case '&': return 5;
    default: return 0;
    }
}

static uint8_t comparison(int k) {
    switch (k) {
    case V_EQ: return CC_EQ;
    case V_NE: return CC_NE;
    case '<': return CC_LT;
    case '>': return CC_GT;
    case V_LE: return CC_LE;
    default: return CC_GE;
    }
}

static VValue expression(VParser *p, int min_prec);
static VValue typed_expression(VParser *p, int min_prec, VType expected) {
    VType before = p->expected_enum;
    p->expected_enum = enum_type(expected) ? expected : VT_VOID;
    VValue value = expression(p, min_prec);
    p->expected_enum = before;
    return value;
}

static const VEnumMember *lookup_enum_member(VType type, CfStr name) {
    const VNamedType *named = alias_of(type);
    for (size_t i = named->enum_first; i < named->enum_first + named->enum_count; i++)
        if (cf_str_eq(name, enum_members.data[i].name)) return &enum_members.data[i];
    return NULL;
}

static int64_t find_enum_member(VType type, VToken name) {
    const VEnumMember *member = lookup_enum_member(type, name.text);
    if (!member) cf_die(name.line, "V: unknown enum member '%.*s' of '%s'", CF_STR_FMT(name.text), alias_of(type)->name);
    return member->value;
}
static bool block(VParser *p, VJoin *join);
static bool if_control(VParser *p, VJoin *join);
static bool match_control(VParser *p, VJoin *join);
static bool comptime_control(VParser *p, VJoin *join, bool file_scope);
static bool statement(VParser *p);
static void register_declarations(VParser *p);
static VType builtin_type(VToken name);
static VType parse_type(VParser *p);
static void check_mutable_parameter(VType type, int at);
static VType option_tag(VParser *p, VType payload, int at);
static VStaticValue parse_sizeof(VParser *p, int at);
static VStaticValue parse_static_value(VParser *p, CfStr name);
static VStaticValue parse_define_value(VParser *p, int at);
static VStaticValue cast_static_value(VStaticValue value, VType type, int at);
static void resolve_alias_type(VParser *p, VType type);
static uint16_t register_function_literal(VParser *p, int at);
static VValue parse_function_literal(VParser *p, int at);
static VValue function_reference(VParser *p, int id, VToken name);
static void failure_exit(VParser *p, const char *prefix, VValue detail);
static void guard_or_panic(VParser *p, uint16_t valid, const char *message);
static uint32_t reserve_global_storage(VType type, uint32_t size, int at);
static void lock_word(VParser *p, VValue address);
static void unlock_word(VParser *p, VValue address);

static const VField allocation_link = {.type = VT_POINTER};
static const VField owned_string_buffer = {.type = VT_POINTER, .offset = 8};
static const VField owned_string_external = {.type = VT_BOOL, .offset = 16};
enum { V_OWNED_STRING_HEADER = 24 };
static const VField raw_buffer_address = {.type = VT_POINTER};
static const VField raw_buffer_capacity = {.type = VT_USIZE, .offset = 8};
static const VField raw_buffer_adopted = {.type = VT_BOOL, .offset = 16};

static VValue shared_allocation_list(VParser *p, uint32_t *offset, int at) {
    if (*offset == UINT32_MAX) *offset = reserve_global_storage(VT_POINTER, 8, at);
    return (VValue){.type = VT_POINTER, .shared_owner = true,
        .wire = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, *offset)};
}

static VValue application_allocations(VParser *p, int at) {
    return shared_allocation_list(p, &p->allocations_offset, at);
}

static VValue allocate_bytes(VParser *p, VValue size, const char *failure) {
    VValue allocation = native_call(p, "malloc", VT_POINTER, &size, 1, 1);
    VValue present = compare(p, CC_NE, allocation, constant(p, VT_POINTER, 0));
    guard_or_panic(p, present.wire, failure);
    return allocation;
}

static VValue allocate_linked(VParser *p, VValue head, VValue capacity, const char *failure) {
    VValue size = int_op(p, OP_ADD, capacity, constant(p, VT_USIZE, 8));
    VValue allocation = allocate_bytes(p, size, failure);
    if (head.shared_owner) {
        /* Application storage can be allocated by callbacks on different threads. */
        VValue expected = stack_value(p, VT_POINTER, reserve_stack(p, 8, 8));
        VValue previous = {.type = VT_POINTER, .wire = emit(p, OP_ATOMIC_LD, 0, MEM_I64,
                           head.wire, WIRE_NONE, WIRE_NONE, ATOMIC_RELAXED)};
        store_field(p, expected, &allocation_link, previous);
        uint32_t retry = label(p);
        mark(p, retry);
        store_field(p, allocation, &allocation_link, load_field(p, expected, &allocation_link));
        uint16_t linked = emit(p, OP_ATOMIC_CAS, FLAG_BOOL, MEM_I64, head.wire, expected.wire,
                               allocation.wire, ATOMIC_RELEASE | (ATOMIC_RELAXED << ATOMIC_ORDER_BITS));
        branch(p, OP_BRZ, linked, retry);
    } else {
        store_field(p, allocation, &allocation_link, load_field(p, head, &allocation_link));
        store_field(p, head, &allocation_link, allocation);
    }
    return record_at(p, allocation, VT_POINTER, 8);
}

/* Buffers that can escape their creating function live until application exit. */
static VValue allocate_application(VParser *p, VValue capacity, const char *what, int at) {
    if (g_cf.main_core_id < 0) cf_die(at, "V: runtime %s require a V application or test entry point", what);
    return allocate_linked(p, application_allocations(p, at), capacity, "cannot allocate V application storage");
}

static VValue string_allocations(VParser *p, int at) {
    if (g_cf.main_core_id < 0) cf_die(at, "V: runtime strings require a V application or test entry point");
    if (p->strings_offset == UINT32_MAX) p->strings_offset = reserve_global_storage(VT_POINTER, 16, at);
    return shared_allocation_list(p, &p->strings_offset, at);
}

static VValue register_string_allocation(VParser *p, VValue capacity, VValue adopted, int at) {
    VValue size = int_op(p, OP_ADD, capacity, constant(p, VT_USIZE, V_OWNED_STRING_HEADER));
    VValue allocation = allocate_bytes(p, size, "cannot allocate V string storage");
    bool external = adopted.type != VT_VOID;
    VValue buffer = external ? adopted : record_at(p, allocation, VT_POINTER, V_OWNED_STRING_HEADER);
    store_field(p, allocation, &owned_string_buffer, buffer);
    store_field(p, allocation, &owned_string_external, constant(p, VT_BOOL, external));
    VValue head = string_allocations(p, at), lock = record_at(p, head, VT_POINTER, 8);
    lock_word(p, lock);
    store_field(p, allocation, &allocation_link, load_field(p, head, &allocation_link));
    store_field(p, head, &allocation_link, allocation);
    unlock_word(p, lock);
    buffer.type = VT_STRING;
    return buffer;
}

static VValue allocate_string(VParser *p, VValue capacity, int at) {
    return register_string_allocation(p, capacity, (VValue){0}, at);
}

static void adopt_raw_buffer(VParser *p, VValue buffer, VValue storage, int at) {
    uint32_t done = label(p);
    branch(p, OP_BRNZ, load_field(p, storage, &raw_buffer_adopted).wire, done);
    register_string_allocation(p, constant(p, VT_USIZE, 0), buffer, at);
    store_field(p, storage, &raw_buffer_adopted, constant(p, VT_BOOL, 1));
    mark(p, done);
}

static VValue allocate_string_reference(VParser *p, VValue value, VType type, int at) {
    VValue storage = allocate_application(p, constant(p, VT_USIZE, 8), "string references", at);
    store_field(p, storage, &(VField){.type = value.type}, value);
    storage.type = type;
    return storage;
}

static VValue address_string_local(VParser *p, uint16_t index, int at) {
    const VLocal *local = &p->locals[index];
    if (local->element_ref) cf_die(at, "V: references to mutable string iteration elements are unsupported");
    VType type = typed_pointer_tag(local->type, 1, at);
    VValue storage = read_slot(p, VT_POINTER, index);
    VValue initial = stack_value(p, VT_POINTER, local->string_offset);
    /* A reference can outlive this frame. Move the string's pointer cell
     * into application-owned storage the first time its address is taken. */
    uint32_t ready = label(p);
    branch(p, OP_BRNZ, compare(p, CC_NE, storage, initial).wire, ready);
    VValue current = load_field(p, storage, &(VField){.type = local->type});
    write_slot(p, index, allocate_string_reference(p, current, type, at));
    mark(p, ready);
    return read_slot(p, type, index);
}

static VValue concatenate_strings(VParser *p, VValue left, VValue right, int at) {
    left.type = right.type = VT_STRING;
    VValue first = native_call(p, "strlen", VT_USIZE, &left, 1, 1);
    VValue second = native_call(p, "strlen", VT_USIZE, &right, 1, 1);
    second = int_op(p, OP_ADD, second, constant(p, VT_USIZE, 1));
    VValue value = allocate_string(p, int_op(p, OP_ADD, first, second), at);
    left.type = right.type = VT_POINTER;
    VValue target = {.type = VT_POINTER, .wire = value.wire};
    VValue left_args[] = {target, left, first};
    native_call(p, "memcpy", VT_POINTER, left_args, 3, 3);
    target.wire = op(p, OP_ADD, target.wire, first.wire);
    VValue right_args[] = {target, right, second};
    native_call(p, "memcpy", VT_POINTER, right_args, 3, 3);
    return value;
}

static void release_allocations(VParser *p, VValue head) {
    uint16_t current = typed_slot(p, VT_POINTER);
    write_slot(p, current, load_field(p, head, &allocation_link));
    store_field(p, head, &allocation_link, constant(p, VT_POINTER, 0));
    uint32_t loop = label(p), done = label(p);
    mark(p, loop);
    VValue allocation = read_slot(p, VT_POINTER, current);
    branch(p, OP_BRZ, allocation.wire, done);
    write_slot(p, current, load_field(p, allocation, &allocation_link));
    native_call(p, "free", VT_VOID, &allocation, 1, 1);
    jump(p, loop);
    mark(p, done);
}

static void release_string_allocation(VParser *p, VValue allocation) {
    uint32_t inline_buffer = label(p);
    branch(p, OP_BRZ, load_field(p, allocation, &owned_string_external).wire, inline_buffer);
    VValue buffer = load_field(p, allocation, &owned_string_buffer);
    native_call(p, "free", VT_VOID, &buffer, 1, 1);
    mark(p, inline_buffer);
    native_call(p, "free", VT_VOID, &allocation, 1, 1);
}

static void release_owned_strings(VParser *p) {
    VValue head = string_allocations(p, 0), lock = record_at(p, head, VT_POINTER, 8);
    uint16_t current = typed_slot(p, VT_POINTER);
    lock_word(p, lock);
    write_slot(p, current, load_field(p, head, &allocation_link));
    store_field(p, head, &allocation_link, constant(p, VT_POINTER, 0));
    unlock_word(p, lock);
    uint32_t loop = label(p), done = label(p);
    mark(p, loop);
    VValue allocation = read_slot(p, VT_POINTER, current);
    branch(p, OP_BRZ, allocation.wire, done);
    write_slot(p, current, load_field(p, allocation, &allocation_link));
    release_string_allocation(p, allocation);
    jump(p, loop);
    mark(p, done);
}

static VValue take_string_allocation(VParser *p, VValue text, int at) {
    VValue head = string_allocations(p, at), lock = record_at(p, head, VT_POINTER, 8);
    uint16_t link_slot = typed_slot(p, VT_POINTER);
    lock_word(p, lock);
    write_slot(p, link_slot, head);
    uint32_t loop = label(p), found = label(p), unlock = label(p);
    mark(p, loop);
    VValue link = read_slot(p, VT_POINTER, link_slot);
    VValue allocation = load_field(p, link, &allocation_link);
    branch(p, OP_BRZ, allocation.wire, unlock);
    VValue buffer = load_field(p, allocation, &owned_string_buffer);
    text.type = VT_POINTER;
    branch(p, OP_BRNZ, compare(p, CC_EQ, text, buffer).wire, found);
    write_slot(p, link_slot, allocation);
    jump(p, loop);
    mark(p, found);
    store_field(p, link, &allocation_link, load_field(p, allocation, &allocation_link));
    mark(p, unlock);
    unlock_word(p, lock);
    return allocation;
}

static void begin_array_scope(VParser *p) {
    p->array_scope = stack_value(p, VT_POINTER, reserve_stack(p, 8, 8));
    store_field(p, p->array_scope, &allocation_link, constant(p, VT_POINTER, 0));
    p->array_scope_used = false;
}

static void end_array_scope(VParser *p) {
    if (p->array_scope_used) release_allocations(p, p->array_scope);
}

static VValue empty_array(VParser *p, VType type) {
    if (empty_array_offset == UINT32_MAX) {
        size_t padding = (8 - g_cf.str_used % 8) % 8;
        uint32_t offset = cf_reserve_literal(padding + V_ARRAY_HEADER);
        memset(g_cf.str_pool + offset, 0, padding + V_ARRAY_HEADER);
        empty_array_offset = offset + (uint32_t)padding;
    }
    VValue value = literal(p, empty_array_offset);
    value.type = type;
    return value;
}

static VValue array_length(VParser *p, VValue array) {
    uint32_t length = array_of(array.type).length;
    if (length) return constant(p, VT_INT, length);
    uint16_t wire = emit(p, OP_MEM_LD, FLAG_PURE, MEM_I32, array.wire,
                         WIRE_NONE, WIRE_NONE, V_ARRAY_LENGTH);
    return (VValue){.type = VT_INT, .wire = wire};
}

static VValue array_capacity(VParser *p, VValue array) {
    uint32_t length = array_of(array.type).length;
    if (length) return constant(p, VT_INT, length);
    return load_field(p, array, &(VField){.type = VT_INT, .offset = V_ARRAY_CAPACITY});
}

static uint16_t array_data(VParser *p, VValue array) {
    return emit(p, OP_MEM_LD, FLAG_PURE, MEM_I64, array.wire, WIRE_NONE, WIRE_NONE, 0);
}

static VValue array_flags(VParser *p, VValue array) {
    return load_field(p, array, &(VField){.type = array_flags_type, .offset = V_ARRAY_FLAGS});
}

static void store_array_flags(VParser *p, VValue array, VValue flags) {
    store_field(p, array, &(VField){.type = array_flags_type, .offset = V_ARRAY_FLAGS}, flags);
}

static VValue owned_array_flags(VParser *p, VValue array) {
    VValue value = array_flags(p, array);
    value.wire = op(p, OP_AND, value.wire, constant(p, array_flags_type, (uint32_t)~V_ARRAY_IS_SLICE).wire);
    return value;
}

static void init_array_capacity(VParser *p, VValue array, uint16_t data, VValue length, VValue capacity,
                                VValue offset, VValue flags) {
    emit(p, OP_MEM_ST, 0, MEM_I64, array.wire, WIRE_NONE, data, 0);
    emit(p, OP_MEM_ST, 0, MEM_I32, array.wire, WIRE_NONE, length.wire, V_ARRAY_LENGTH);
    emit(p, OP_MEM_ST, 0, MEM_I32, array.wire, WIRE_NONE, capacity.wire, V_ARRAY_CAPACITY);
    store_array_flags(p, array, flags);
    store_field(p, array, &array_offset_field, offset);
    if (array_type(array.type))
        store_field(p, array, &array_element_size, constant(p, VT_INT, element_stride(array_of(array.type).element)));
}

static void init_array_owner(VParser *p, VValue array, VValue owner) {
    store_field(p, array, &array_field_owner, owner);
    store_field(p, array, &array_field_writer, constant(p, VT_POINTER, 0));
}

static void init_array_slice_marker(VParser *p, VValue array) {
    VValue marker = record_at(p, array, VT_POINTER, V_ARRAY_HAS_SLICES);
    store_field(p, marker, &array_has_slices, constant(p, VT_BOOL, 0));
    store_field(p, array, &array_slice_marker, marker);
}

static void share_array_slice_marker(VParser *p, VValue to, VValue from) {
    store_field(p, to, &array_slice_marker, load_field(p, from, &array_slice_marker));
}

static void init_array(VParser *p, VValue array, uint16_t data, VValue length) {
    init_array_capacity(p, array, data, length, length, constant(p, VT_USIZE, 0), constant(p, array_flags_type, 0));
    init_array_owner(p, array, constant(p, VT_POINTER, 0));
    init_array_slice_marker(p, array);
}

static VValue snapshot_array(VParser *p, VValue array) {
    VValue copy = stack_value(p, array.type, reserve_stack(p, V_ARRAY_HEADER, 8));
    init_array_capacity(p, copy, array_data(p, array), array_length(p, array), array_capacity(p, array),
                        load_field(p, array, &array_offset_field), array_flags(p, array));
    init_array_owner(p, copy, constant(p, VT_POINTER, 0));
    share_array_slice_marker(p, copy, array);
    return copy;
}

static void store_array_binding(VParser *p, VValue binding, VValue array, VValue owner) {
    init_array_capacity(p, binding, array_data(p, array), array_length(p, array), array_capacity(p, array),
                        load_field(p, array, &array_offset_field), array_flags(p, array));
    init_array_owner(p, binding, owner);
    share_array_slice_marker(p, binding, array);
}

static VValue borrow_array_view(VParser *p, VType type, VValue array) {
    VValue view = new_record(p, type);
    uint16_t data = array_data(p, array);
    VValue length = array_length(p, array), capacity = array_capacity(p, array);
    init_array_capacity(p, view, data, length, capacity, load_field(p, array, &array_offset_field), array_flags(p, array));
    init_array_owner(p, view, constant(p, VT_POINTER, 0));
    share_array_slice_marker(p, view, array);
    VValue size = constant(p, VT_INT, element_stride(array_of(array.type).element));
    store_field(p, view, &array_element_size, size);
    return view;
}

static const VGlobal *find_global(uint16_t module, CfStr name) {
    for (size_t i = 0; i < globals.count; i++) {
        const VGlobal *global = &globals.data[i];
        if (global->module == module && cf_str_eq(global->name, name)) return global;
    }
    return NULL;
}

static VValue global_address(VParser *p, const VGlobal *global) {
    if (global->c_initializer.kind)
        return call(p, OP_EXTERN_CALL, global->c_address, global->type, NULL, 0, 0);
    return (VValue){.type = VT_POINTER,
                    .wire = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0,
                                 WIRE_NONE, WIRE_NONE, WIRE_NONE, global->offset)};
}

static VValue global_value(VParser *p, const VGlobal *global) {
    if (global->c_initializer.kind) cf_die(line(p), "V: use a C-initialized global by address");
    VValue address = global_address(p, global);
    if (!array_type(global->type)) {
        VValue value = load_field(p, address, &(VField){.type = global->type});
        return record_type(value.type) ? snapshot_record(p, value) : value;
    }
    uint32_t length = array_of(global->type).length;
    if (!length) {
        address.type = global->type;
        return snapshot_array(p, address);
    }
    VValue value = stack_value(p, global->type, reserve_stack(p, V_ARRAY_HEADER, 8));
    init_array(p, value, address.wire, constant(p, VT_INT, length));
    return value;
}

static uint32_t element_stride(VType element) {
    return record_type(element) ? record_of(element)->size : cf_type_size(abi_type(element));
}

static VValue allocate_array(VParser *p, VType type, VValue length, VValue capacity, VValue owner) {
    uint16_t stride = constant(p, VT_USIZE, element_stride(array_of(type).element)).wire;
    VValue bytes = {.type = VT_USIZE, .wire = op(p, OP_MUL, capacity.wire, stride)};
    VValue size = int_op(p, OP_ADD, bytes, constant(p, VT_USIZE, V_ARRAY_HEADER));
    VValue array = allocate_linked(p, owner, size, "cannot allocate V array");
    VValue data = record_at(p, array, VT_POINTER, V_ARRAY_HEADER);
    array.type = type;
    init_array_capacity(p, array, data.wire, length, capacity, constant(p, VT_USIZE, 0), constant(p, array_flags_type, 0));
    init_array_owner(p, array, constant(p, VT_POINTER, 0));
    init_array_slice_marker(p, array);
    return array;
}

static VValue reserve_array_literal(VParser *p, VType type, uint32_t count) {
    uint32_t stride = element_stride(array_of(type).element);
    if (count > (INT32_MAX - V_ARRAY_HEADER) / stride)
        cf_die(line(p), "V: array literal is too large");
    uint32_t size = V_ARRAY_HEADER + count * stride;
    VValue array = stack_value(p, type, reserve_stack(p, size, 8));
    uint16_t data = op(p, OP_ADD, array.wire, constant(p, VT_INT, V_ARRAY_HEADER).wire);
    init_array(p, array, data, constant(p, VT_INT, count));
    return array;
}

static void store_array_literal_element(VParser *p, VValue array, uint32_t index, VValue value) {
    uint32_t offset = V_ARRAY_HEADER + index * element_stride(value.type);
    store_field(p, array, &(VField){.type = value.type, .offset = offset}, value);
}

static uint16_t offset_elements(VParser *p, uint16_t data, VValue index, VType element) {
    uint16_t bytes = op(p, OP_MUL, index.wire, constant(p, VT_USIZE, element_stride(element)).wire);
    return op(p, OP_ADD, data, bytes);
}

typedef struct {
    VLexer expression;
    const char *end;
} VArrayInitializer;

static VValue array_initial_element(VParser *p, VType type, uint16_t index, const VArrayInitializer *init) {
    if (!init) return default_value(p, type);
    VLexer after = p->lex;
    int local = p->local;
    p->locals[index] = (VLocal){.name = CF_STR_INIT("index"), .type = VT_INT, .previous = local};
    p->local = index;
    p->lex = init->expression;
    int at = line(p);
    VValue value = typed_expression(p, 1, type);
    if (token(p).text.ptr != init->end) cf_die(line(p), "V: expected the end of the array initializer");
    value = coerce(p, type, value, at, false);
    p->local = local;
    p->lex = after;
    return value;
}

static void fill_array(VParser *p, VValue array, VValue element, const VArrayInitializer *init) {
    VType type = array_of(array.type).element;
    uint16_t data = array_data(p, array), counter = slot(p);
    VValue limit = array_length(p, array), one = constant(p, VT_INT, 1);
    write_slot(p, counter, constant(p, VT_INT, 0));
    uint32_t head = label(p), done = label(p);
    mark(p, head);
    VValue index = read_slot(p, VT_INT, counter);
    branch(p, OP_BRNZ, compare(p, CC_GE, index, limit).wire, done);
    if (!element.type) {
        element = array_initial_element(p, type, counter, init);
        if (borrows_array(type)) {
            element = transfer_array_value(p, element, p->array_scope);
            p->array_scope_used = true;
        }
    }
    VValue address = {.type = VT_POINTER, .wire = offset_elements(p, data, index, type)};
    store_field(p, address, &(VField){.type = type}, element);
    write_slot(p, counter, int_op(p, OP_ADD, index, one));
    jump(p, head);
    mark(p, done);
}

static void set_local_map_owner(VParser *p, VValue map) {
    store_field(p, map, &map_owner_field, p->array_scope);
    p->array_scope_used = true;
}

static VValue lower_static_value(VParser *p, VStaticValue value) {
    if (map_type(value.type)) {
        VValue map = new_record(p, value.type);
        const VRecord *record = record_of(value.type);
        for (unsigned column = 0; column < 2; column++) {
            const VField *field = &record->fields[column];
            VValue array = value.count ? reserve_array_literal(p, field->type, value.count)
                                      : empty_array(p, field->type);
            for (uint32_t i = 0; i < value.count; i++) {
                VValue element = lower_static_value(p, array_constants.data[value.first + 2 * i + column]);
                store_array_literal_element(p, array, i, element);
            }
            store_field(p, map, field, array);
        }
        set_local_map_owner(p, map);
        return map;
    }
    if (record_type(value.type)) {
        const VRecord *record = record_of(value.type);
        VValue result = new_record(p, value.type);
        size_t initialized = begin_field_set(record, line(p));
        for (uint32_t i = 0; i < record->field_count; i++) {
            VStaticValue field = array_constants.data[value.first + i];
            if (!field.type) continue;
            initialized_fields.data[initialized + i] = true;
            store_field(p, result, &record->fields[i], lower_static_value(p, field));
        }
        initialize_fields(p, record, result, initialized);
        initialized_fields.count = initialized;
        return result;
    }
    if (!array_type(value.type)) return scalar_value(p, value.type, value.value);
    if (!value.count) return empty_array(p, value.type);
    VValue array = reserve_array_literal(p, value.type, value.count);
    if (value.repeated) {
        VStaticValue initial = array_constants.data[value.first];
        VValue element = initial.type ? lower_static_value(p, initial) : default_value(p, array_of(value.type).element);
        fill_array(p, array, element, NULL);
        return array;
    }
    for (uint32_t i = 0; i < value.count; i++) {
        VValue element = lower_static_value(p, array_constants.data[value.first + i]);
        store_array_literal_element(p, array, i, element);
    }
    return array;
}

static VValue element_address(VParser *p, VValue array, VValue index) {
    VType element = array_of(array.type).element;
    return (VValue){.type = VT_POINTER, .writable = array.writable,
                    .wire = offset_elements(p, array_data(p, array), index, element)};
}

static VValue load_element(VParser *p, VValue list, VValue index) {
    if (underlying(list.type) == VT_STRING) {
        uint16_t address = op(p, OP_ADD, list.wire, index.wire);
        return (VValue){.type = VT_BYTE, .wire = emit(p, OP_MEM_LD, FLAG_PURE, MEM_U8, address,
                                                    WIRE_NONE, WIRE_NONE, 0)};
    }
    VValue address = element_address(p, list, index);
    return load_field(p, address, &(VField){.type = array_of(list.type).element, .mutable = true});
}

static VValue transfer_array(VParser *p, VValue source, VValue owner) {
    VType element = array_of(source.type).element;
    VValue length = array_length(p, source), capacity = array_capacity(p, source);
    VValue flags = owned_array_flags(p, source);
    uint16_t result = typed_slot(p, source.type);
    uint32_t done = label(p);
    write_slot(p, result, empty_array(p, source.type));
    branch(p, OP_BRZ, op(p, OP_OR, capacity.wire, flags.wire), done);
    VValue array = allocate_array(p, source.type, length, capacity, owner);
    store_array_flags(p, array, flags);
    VValue data = record_at(p, array, VT_POINTER, V_ARRAY_HEADER);
    if (!borrows_array(element)) {
        uint32_t copied = label(p);
        branch(p, OP_BRZ, length.wire, copied);
        uint16_t stride = constant(p, VT_USIZE, element_stride(element)).wire;
        VValue bytes = {.type = VT_USIZE, .wire = op(p, OP_MUL, length.wire, stride)};
        VValue input = {.type = VT_POINTER, .wire = array_data(p, source)};
        VValue args[] = {data, input, bytes};
        native_call(p, "memcpy", VT_POINTER, args, 3, 3);
        mark(p, copied);
    } else {
        uint16_t counter = slot(p);
        uint32_t head = label(p), finish = label(p);
        write_slot(p, counter, constant(p, VT_INT, 0));
        mark(p, head);
        VValue index = read_slot(p, VT_INT, counter);
        branch(p, OP_BRNZ, compare(p, CC_GE, index, length).wire, finish);
        VValue item = transfer_array_value(p, load_element(p, source, index), owner);
        VValue dest = {.type = VT_POINTER, .wire = offset_elements(p, data.wire, index, element)};
        store_field(p, dest, &(VField){.type = element}, item);
        write_slot(p, counter, int_op(p, OP_ADD, index, constant(p, VT_INT, 1)));
        jump(p, head);
        mark(p, finish);
    }
    write_slot(p, result, array);
    mark(p, done);
    return read_slot(p, source.type, result);
}

static VValue transfer_array_value(VParser *p, VValue value, VValue owner) {
    if (!borrows_array(value.type)) return value;
    if (underlying(value.type) == VT_ARRAY_VIEW)
        cf_die(line(p), "V: an untyped array view cannot be returned");
    enter(p);
    VValue result;
    if (array_type(value.type)) {
        result = transfer_array(p, value, owner);
    } else {
        const VRecord *record = record_of(value.type);
        result = new_record(p, value.type);
        if (record->is_sum) copy_record(p, result, value);
        uint32_t count = record->field_count;
        if (record->is_map) {
            store_field(p, result, &map_owner_field, owner);
            count--;
        }
        for (uint32_t i = 0; i < count; i++) {
            const VField *field = &record->fields[i];
            uint32_t skip = 0;
            if (record->is_sum) {
                if (!borrows_array(field->type)) continue;
                VValue tag = load_field(p, value, &sum_tag_field);
                uint16_t active = compare(p, CC_EQ, tag, constant(p, VT_INT, record->is_option ? 1 : i)).wire;
                skip = label(p);
                branch(p, OP_BRZ, active, skip);
            }
            VValue item = transfer_array_value(p, load_field(p, value, field), owner);
            if (field->array_binding) {
                store_array_binding(p, record_at(p, result, field->type, field->offset), item, owner);
            } else {
                store_field(p, result, field, item);
            }
            if (record->is_sum) mark(p, skip);
        }
    }
    p->depth--;
    return result;
}

static VValue array_index_of(VParser *p, VValue value, VValue list) {
    uint16_t found = slot(p), index = slot(p);
    uint32_t head = label(p), hit = label(p), end = label(p);
    write_slot(p, found, constant(p, VT_INT, -1));
    write_slot(p, index, constant(p, VT_INT, 0));
    VValue length = array_length(p, list);
    mark(p, head);
    VValue i = read_slot(p, VT_INT, index);
    VValue available = compare(p, CC_LT, i, length);
    branch(p, OP_BRZ, available.wire, end);
    VValue equal = compare(p, CC_EQ, value, load_element(p, list, i));
    branch(p, OP_BRNZ, equal.wire, hit);
    write_slot(p, index, int_op(p, OP_ADD, i, constant(p, VT_INT, 1)));
    jump(p, head);
    mark(p, hit);
    write_slot(p, found, i);
    mark(p, end);
    return read_slot(p, VT_INT, found);
}

static bool skip_group(VLexer *lex, int open, int close);

static VArrayInitializer scan_array_initializer(VParser *p) {
    VArrayInitializer init = {.expression = p->lex};
    for (int kind; (kind = token(p).kind) && kind != ',' && kind != '}';) {
        if (kind == '(' || kind == '[' || kind == '{') {
            if (!skip_group(&p->lex, kind, kind == '(' ? ')' : kind == '[' ? ']' : '}'))
                cf_die(line(p), "V: unterminated array initializer");
        } else {
            if (kind == V_NAME && peek(p) == ':') break;
            v_advance(&p->lex);
        }
    }
    init.end = token(p).text.ptr;
    return init;
}

static VValue sized_array_literal(VParser *p, VType type) {
    int at = expect(p, '{', "'{' after array type").line;
    uint32_t fixed = array_of(type).length;
    if (take(p, '}')) return default_value(p, type);
    VArrayInitializer init = {0};
    VValue length = {0}, capacity = {0};
    do {
        VToken field = expect(p, V_NAME, "len, cap, or init in array constructor");
        expect(p, ':', "':' after array constructor field");
        if (cf_str_eq(field.text, CF_STR_LIT("init"))) {
            if (init.expression.token.kind) cf_die(field.line, "V: duplicate array init field");
            init = scan_array_initializer(p);
        } else {
            VValue *size;
            if (fixed) cf_die(field.line, "V: fixed array constructors only accept init");
            if (cf_str_eq(field.text, CF_STR_LIT("len"))) size = &length;
            else if (cf_str_eq(field.text, CF_STR_LIT("cap"))) size = &capacity;
            else cf_die(field.line, "V: expected len, cap, or init in array constructor");
            if (size->type) cf_die(field.line, "V: duplicate array size field '%.*s'", CF_STR_FMT(field.text));
            *size = expression(p, 1);
            require_type(field.line, VT_INT, *size);
            guard_or_panic(p, compare(p, CC_GE, *size, constant(p, VT_INT, 0)).wire, "negative array length or capacity");
        }
        if (!take(p, ',') && kind(p) != '}' && line(p) == field.line)
            cf_die(line(p), "V: expected ',' or '}' after array constructor field");
    } while (!take(p, '}'));
    if (fixed) {
        VValue array = reserve_array_literal(p, type, fixed);
        fill_array(p, array, (VValue){0}, &init);
        return array;
    }
    bool initialize = length.type != VT_VOID;
    const VArrayInitializer *element = init.expression.token.kind ? &init : NULL;
    if (element && !initialize) cf_die(at, "V: array init requires len");
    if (!initialize) length = constant(p, VT_INT, 0);
    if (!capacity.type) {
        capacity = length;
    } else if (initialize) {
        uint16_t enough = compare(p, CC_GE, capacity, length).wire;
        capacity.wire = emit(p, OP_MUX, FLAG_PURE, 0, capacity.wire, length.wire, enough, 0);
    }
    VValue array = allocate_array(p, type, length, capacity, p->array_scope);
    p->array_scope_used = true;
    if (initialize) fill_array(p, array, (VValue){0}, element);
    return array;
}

static void collect_array_item(VParser *p, VValue value, VType element, int at) {
    value = coerce(p, element, value, at, false);
    /* A later expression can call a function that changes a mutable record. */
    if (record_type(value.type) && value.writable) value = snapshot_record(p, value);
    VValue *data = cf_vec_reserve(array_items.data, &array_items.capacity, array_items.count + 1, sizeof(*data));
    if (!data) cf_die(at, "V: cannot collect array elements");
    array_items.data = data;
    data[array_items.count++] = value;
}

static VValue finish_array_items(VParser *p, VType type, size_t base) {
    size_t count = array_items.count - base;
    if (count > UINT32_MAX) cf_die(line(p), "V: array literal is too large");
    VValue array = count ? reserve_array_literal(p, type, (uint32_t)count) : empty_array(p, type);
    for (uint32_t i = 0; i < count; i++) store_array_literal_element(p, array, i, array_items.data[base + i]);
    array_items.count = base;
    return array;
}

static bool fixed_array_initializer(VLexer lex);

static VValue array_literal(VParser *p, VType expected) {
    if (peek(p) == ']' || fixed_array_initializer(p->lex)) {
        VType type = parse_type(p);
        if (expected && type == underlying(expected)) type = expected;
        return sized_array_literal(p, type);
    }
    int at = line(p);
    expect(p, '[', "'['");
    size_t base = array_items.count;
    VType element = expected ? array_of(expected).element : VT_VOID;
    do {
        if (!kind(p)) cf_die(at, "V: unterminated array literal");
        int element_line = line(p);
        VValue value = typed_expression(p, 1, element);
        if (!expected && array_items.count == base) element = value.type;
        collect_array_item(p, value, element, element_line);
        take(p, ',');
    } while (kind(p) != ']');
    expect(p, ']', "']'");
    size_t count = array_items.count - base;
    if (count > UINT32_MAX) cf_die(at, "V: array literal is too large");
    VType type = array_tag(element, take(p, '!') ? (uint32_t)count : 0, at);
    if (expected && type == underlying(expected)) type = expected;
    return finish_array_items(p, type, base);
}

static VValue join_value(VParser *p, VJoin join) {
    if (join.type == VT_VOID) cf_die(line(p), "V: expression has no value-producing branch");
    if (record_type(join.type)) return stack_value(p, join.type, join.offset);
    VValue value = read_slot(p, join.type, join.slot);
    if (join.buffer_slot) value.buffer_storage = read_slot(p, VT_POINTER, join.buffer_slot - 1).wire + 1;
    if (join.has_string_size) value.string_size = read_slot(p, VT_INT, join.string_size_slot - 1).wire + 1;
    return value;
}

static void store_join_value(VParser *p, VJoin *join, VValue value, int at) {
    if (join->type == VT_VOID) {
        join->type = value.type;
        if (record_type(value.type)) {
            const VRecord *record = record_of(value.type);
            join->offset = reserve_stack(p, record->size, record->alignment);
        } else {
            join->slot = typed_slot(p, value.type);
            if (byte_buffer_pointer(value.type) && g_cf.main_core_id >= 0)
                join->buffer_slot = typed_slot(p, VT_POINTER) + 1;
            if (underlying(value.type) == VT_STRING) join->string_size_slot = typed_slot(p, VT_INT) + 1;
        }
    }
    value = coerce(p, join->type, value, at, false);
    if (record_type(value.type)) copy_record(p, stack_value(p, value.type, join->offset), value);
    else write_slot(p, join->slot, value);
    if (join->buffer_slot) write_buffer_storage(p, join->buffer_slot, value);
    if (join->string_size_slot) {
        write_string_size(p, join->string_size_slot, value);
        join->has_string_size |= value.string_size != 0;
    }
}

/* A zero-capacity channel has a slot for a handoff to a waiting receiver. */
enum { V_CHANNEL_HEADER = 32 };
static const VField channel_closed = {.type = VT_BOOL, .offset = 4};
static const VField channel_cap = {.type = VT_INT, .offset = 8};
static const VField channel_len = {.type = VT_INT, .offset = 12};
static const VField channel_read = {.type = VT_INT, .offset = 16};
static const VField channel_write = {.type = VT_INT, .offset = 20};
static const VField channel_waiters = {.type = VT_INT, .offset = 24};

static VValue channel_slots(VParser *p, VValue cap) {
    VValue one = constant(p, VT_INT, 1);
    VValue buffered = compare(p, CC_GT, cap, constant(p, VT_INT, 0));
    return (VValue){.type = VT_INT, .wire = emit(p, OP_MUX, FLAG_PURE, 0, cap.wire, one.wire, buffered.wire, 0)};
}

static VValue new_channel(VParser *p, VType type, VValue cap, int at) {
    cap = coerce(p, VT_INT, cap, at, false);
    VValue valid = compare(p, CC_GE, cap, constant(p, VT_INT, 0));
    guard_or_panic(p, valid.wire, "negative channel capacity");
    VType element = channel_of(type)->element;
    VValue slots = channel_slots(p, cap);
    VValue bytes = {.type = VT_USIZE, .wire = op(p, OP_MUL, slots.wire,
                                               constant(p, VT_USIZE, element_stride(element)).wire)};
    VValue size = int_op(p, OP_ADD, bytes, constant(p, VT_USIZE, V_CHANNEL_HEADER));
    VValue channel = allocate_application(p, size, "channels", at);
    VValue args[] = {channel, constant(p, VT_INT, 0), constant(p, VT_USIZE, V_CHANNEL_HEADER)};
    native_call(p, "memset", VT_POINTER, args, 3, 3);
    store_field(p, channel, &channel_cap, cap);
    channel.type = type;
    return channel;
}

static void channel_pause(VParser *p) {
    native_call(p, cf_target_windows() ? "SwitchToThread" : "sched_yield", VT_INT, NULL, 0, 0);
}

static void lock_word(VParser *p, VValue address) {
    uint32_t retry = label(p), acquired = label(p);
    VValue one = constant(p, VT_INT, 1);
    mark(p, retry);
    uint16_t busy = emit(p, OP_ATOMIC_RMW, 0, MEM_U32, address.wire, one.wire, WIRE_NONE,
                         ATOMIC_ACQUIRE | (ATOMIC_RMW_EXCHANGE << ATOMIC_ORDER_BITS));
    branch(p, OP_BRZ, busy, acquired);
    channel_pause(p);
    jump(p, retry);
    mark(p, acquired);
}

static void unlock_word(VParser *p, VValue address) {
    VValue zero = constant(p, VT_INT, 0);
    emit(p, OP_ATOMIC_ST, 0, MEM_U32, address.wire, zero.wire, WIRE_NONE, ATOMIC_RELEASE);
}

static void channel_add(VParser *p, VValue channel, const VField *field, int delta) {
    VValue value = load_field(p, channel, field);
    store_field(p, channel, field, int_op(p, OP_ADD, value, constant(p, VT_INT, delta)));
}

static VValue channel_element_slot(VParser *p, VValue channel, const VField *cursor, VType element) {
    VValue index = load_field(p, channel, cursor);
    VValue count = channel_slots(p, load_field(p, channel, &channel_cap));
    VValue next = int_op(p, OP_ADD, index, constant(p, VT_INT, 1));
    store_field(p, channel, cursor, int_op(p, OP_SMOD, next, count));
    VValue data = record_at(p, channel, VT_POINTER, V_CHANNEL_HEADER);
    data.wire = offset_elements(p, data.wire, index, element);
    return data;
}

static void send_channel(VParser *p, VValue channel, VValue item) {
    uint32_t retry = label(p), ready = label(p);
    VValue zero = constant(p, VT_INT, 0);
    mark(p, retry);
    lock_word(p, channel);
    VValue closed = load_field(p, channel, &channel_closed);
    guard_or_panic(p, compare(p, CC_EQ, closed, constant(p, VT_BOOL, 0)).wire, "send on a closed channel");
    VValue cap = load_field(p, channel, &channel_cap);
    VValue queued = load_field(p, channel, &channel_len);
    VValue space = compare(p, CC_LT, queued, channel_slots(p, cap));
    VValue buffered = compare(p, CC_GT, cap, zero);
    VValue waiting = compare(p, CC_GT, load_field(p, channel, &channel_waiters), zero);
    uint16_t receiver = op(p, OP_OR, buffered.wire, waiting.wire);
    branch(p, OP_BRNZ, op(p, OP_AND, space.wire, receiver), ready);
    unlock_word(p, channel);
    channel_pause(p);
    jump(p, retry);
    mark(p, ready);
    VValue dest = channel_element_slot(p, channel, &channel_write, item.type);
    store_field(p, dest, &(VField){.type = item.type}, item);
    channel_add(p, channel, &channel_len, 1);
    unlock_word(p, channel);
}

static VValue receive_channel(VParser *p, VValue channel, bool optional, int at) {
    if (!channel_type(channel.type)) cf_die(at, "V: receive requires a channel");
    VType element = channel_of(channel.type)->element;
    VType option = optional ? option_tag(p, element, at) : VT_VOID;
    uint32_t retry = label(p), ready = label(p), closed = label(p), done = label(p);
    lock_word(p, channel);
    channel_add(p, channel, &channel_waiters, 1);
    mark(p, retry);
    branch(p, OP_BRNZ, load_field(p, channel, &channel_len).wire, ready);
    branch(p, OP_BRNZ, load_field(p, channel, &channel_closed).wire, closed);
    unlock_word(p, channel);
    channel_pause(p);
    lock_word(p, channel);
    jump(p, retry);
    mark(p, ready);
    VValue source = channel_element_slot(p, channel, &channel_read, element);
    VValue item = load_field(p, source, &(VField){.type = element});
    VJoin join = {.slot = WIRE_NONE};
    store_join_value(p, &join, optional ? pack_option(p, option, item, at) : item, at);
    channel_add(p, channel, &channel_len, -1);
    channel_add(p, channel, &channel_waiters, -1);
    unlock_word(p, channel);
    jump(p, done);
    mark(p, closed);
    channel_add(p, channel, &channel_waiters, -1);
    unlock_word(p, channel);
    VValue empty = optional ? pack_option(p, option, (VValue){.type = VT_NONE}, at) : default_value(p, element);
    store_join_value(p, &join, empty, at);
    mark(p, done);
    return join_value(p, join);
}

static int field_index(const VRecord *record, CfStr name) {
    if (record->is_sum) return -1;
    for (uint32_t i = 0; i < record->field_count; i++)
        if (cf_str_eq(name, record->fields[i].name)) return (int)i;
    return -1;
}

static const VRecord *select_field(const VRecord *record, VToken name, VField *field) {
    if (record->is_interface || record->is_map) return NULL;
    int direct = field_index(record, name.text);
    if (direct >= 0) {
        *field = record->fields[direct];
        return record;
    }
    if (record->is_sum) return NULL;
    const VRecord *owner = NULL;
    for (uint32_t i = 0; i < record->field_count; i++) {
        const VField *embedded = &record->fields[i];
        if (!embedded->embedded) continue;
        VField promoted;
        const VRecord *origin = select_field(record_of(embedded->type), name, &promoted);
        if (!origin) continue;
        if (owner) cf_die(name.line, "V: ambiguous embedded field '%.*s'", CF_STR_FMT(name.text));
        owner = origin;
        promoted.offset += embedded->offset;
        *field = promoted;
    }
    return owner;
}

static void check_field_access(VParser *p, const VRecord *record, const VField *field, int at) {
    if (!field->public && record->module != current_module(p))
        cf_die(at, "V: field '%.*s' of '%s' is private", CF_STR_FMT(field->name), record->name);
}

static VValue record_init(VParser *p, const VRecord *record, int end, int opening_line);

static VValue initialize_field_default(VParser *p, const VRecord *owner, const VField *field) {
    VLexer after = p->lex;
    uint16_t file = p->file, bindings = p->bindings;
    int local = p->local;
    bool unsafe = p->unsafe, direct = p->direct_array_access;
    const char *path = g_cf.diagnostic_file;
    size_t index = field->default_expression - 1;
    p->lex = field_defaults.data[index].expression;
    p->file = owner->file;
    p->bindings = owner->bindings;
    p->local = -1;
    p->unsafe = p->direct_array_access = false;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    enter(p);
    int at = line(p);
    VValue value;
    if (callback_type(field->type) && take(p, V_FN)) {
        uint16_t id = field_defaults.data[index].function;
        if (id == WIRE_NONE) {
            id = register_function_literal(p, at);
            field_defaults.data[index].function = id;
        }
        value = coerce(p, field->type, function_reference(p, id, (VToken){functions[id].name, V_FN, at}),
                       at, false);
    } else if (take(p, '{')) {
        value = record_init(p, record_of(field->type), '}', at);
    } else if (array_type(field->type) && kind(p) == '[') {
        value = coerce(p, field->type, array_literal(p, field->type), at, false);
    } else {
        value = coerce(p, field->type, typed_expression(p, 1, field->type), at, false);
    }
    p->depth--;
    g_cf.diagnostic_file = path;
    p->unsafe = unsafe;
    p->direct_array_access = direct;
    p->local = local;
    p->bindings = bindings;
    p->file = file;
    p->lex = after;
    return value;
}

static void check_required_fields(VParser *p, VType type, size_t initialized, int at) {
    if (array_type(type)) {
        VArrayType array = array_of(type);
        if (array.length) check_required_fields(p, array.element, SIZE_MAX, at);
        return;
    }
    if (!record_type(type) || option_type(type)) return;
    const VRecord *record = record_of(type);
    if (record->is_union) return;
    enter(p);
    uint32_t count = record->is_sum ? 1 : record->field_count;
    for (uint32_t i = 0; i < count; i++) {
        if (initialized != SIZE_MAX && initialized_fields.data[initialized + i]) continue;
        const VField *field = &record->fields[i];
        if (field->required)
            cf_die(at, "V: field '%s.%.*s' must be initialized", record->name, CF_STR_FMT(field->name));
        if (!field->default_expression) check_required_fields(p, field->type, SIZE_MAX, at);
    }
    p->depth--;
}

static void initialize_fields(VParser *p, const VRecord *record, VValue value, size_t initialized) {
    for (uint32_t i = 0; i < record->field_count; i++) {
        if (initialized != SIZE_MAX && initialized_fields.data[initialized + i]) continue;
        const VField *field = &record->fields[i];
        VValue initial;
        if (field->default_expression) initial = initialize_field_default(p, record, field);
        else if (field->has_default) initial = scalar_value(p, field->type, field->initial);
        else initial = default_value(p, field->type);
        store_field(p, value, field, initial);
    }
}

static void zero_record(VParser *p, const VRecord *record, VValue value) {
    value.type = VT_POINTER;
    VValue args[] = {value, constant(p, VT_INT, 0), constant(p, VT_USIZE, record->size)};
    native_call(p, "memset", VT_POINTER, args, 3, 3);
}

static VValue default_value(VParser *p, VType type) {
    if (option_type(type)) return pack_option(p, type, (VValue){.type = VT_NONE}, line(p));
    if (channel_type(type)) return new_channel(p, type, constant(p, VT_INT, 0), line(p));
    if (interface_type(type)) {
        VValue value = new_record(p, type);
        zero_record(p, record_of(type), value);
        return value;
    }
    if (record_type(type)) {
        const VRecord *record = record_of(type);
        if (record->is_sum)
            return sum_value(p, type, default_value(p, record->fields[0].type), 0);
        VValue value = new_record(p, type);
        enter(p);
        if (record->type == VT_ARRAY_VIEW || record->is_union || record->module == V_C_NAMESPACE)
            zero_record(p, record, value);
        else
            initialize_fields(p, record, value, SIZE_MAX);
        if (record->is_map) set_local_map_owner(p, value);
        p->depth--;
        return value;
    }
    if (array_type(type)) {
        VArrayType array = array_of(type);
        if (!array.length) return empty_array(p, type);
        enter(p);
        VValue value = reserve_array_literal(p, type, array.length);
        fill_array(p, value, default_value(p, array.element), NULL);
        p->depth--;
        return value;
    }
    if (underlying(type) == VT_STRING) {
        VValue result = string_constant(p, "");
        result.type = type;
        return result;
    }
    if (enum_type(type))
        return constant(p, type, enum_members.data[alias_of(type)->enum_first].value);
    return constant(p, type, 0);
}

static VValue record_init(VParser *p, const VRecord *record, int end, int opening_line) {
    if (record->is_tuple || record->is_map) cf_die(opening_line, "V: expected a struct type in literal");
    if (record->is_interface)
        cf_die(opening_line, "V: interface '%s' requires an implementing value", record->name);
    if (record->is_sum)
        cf_die(opening_line, "V: sum type '%s' requires a variant value", record->name);
    if (end == '}' && record->noinit && record->module != current_module(p))
        cf_die(opening_line, "V: @[noinit] struct '%s' can only be initialized in its own module", record->name);
    VValue value = new_record(p, record_tag(record));
    if (record->type == VT_ARRAY_VIEW || record->is_union || record->module == V_C_NAMESPACE)
        zero_record(p, record, value);
    bool spread = end == '}' && take(p, V_INCLUSIVE);
    if (spread) {
        if (record->is_union) cf_die(opening_line, "V: a union literal cannot copy a base value");
        int at = line(p);
        VValue base = coerce(p, value.type, expression(p, 1), at, false);
        copy_record(p, value, base);
        if (!take(p, ',') && kind(p) != end && line(p) == at)
            cf_die(line(p), "V: expected ',' or '}' after struct base value");
    }
    bool named = spread || end == ')' || (kind(p) == V_NAME && peek(p) == ':');
    unsigned position = 0;
    size_t initialized = begin_field_set(record, opening_line);
    while (kind(p) != end) {
        if (record->is_union && !named)
            cf_die(line(p), "V: a union literal requires a named field");
        int at = line(p), index;
        if (named) {
            VToken name = expect(p, V_NAME, "a field name");
            expect(p, ':', "':' after field name");
            index = field_index(record, name.text);
            if (index < 0) cf_die(at, "V: unknown field '%.*s' of '%s'", CF_STR_FMT(name.text), record->name);
        } else {
            if (position == record->field_count) cf_die(at, "V: too many fields in '%s' literal", record->name);
            index = (int)position++;
        }
        mark_field_initialized(record, initialized + (size_t)index, at);
        const VField *field = &record->fields[index];
        check_field_access(p, record, field, at);
        store_field(p, value, field, coerce(p, field->type, typed_expression(p, 1, field->type), at, false));
        if (!take(p, ',') && kind(p) != end && (end == ')' || !named || line(p) == at))
            cf_die(line(p), "V: expected ',' or '%c' after field value", end);
        if (record->is_union && kind(p) != end)
            cf_die(line(p), "V: a union literal can initialize only one field");
    }
    if (end == '}') expect(p, '}', "'}' after struct fields");
    if (position && position != record->field_count)
        cf_die(line(p), "V: positional '%s' literal requires all fields", record->name);
    if (!spread && !record->is_union) {
        check_required_fields(p, value.type, initialized, opening_line);
        initialize_fields(p, record, value, initialized);
    }
    initialized_fields.count = initialized;
    return value;
}

static VRecord *accessible_record(VParser *p, uint16_t module, VToken name) {
    VRecord *record = find_record(module, name.text);
    if (record && !record->public && module != current_module(p))
        cf_die(name.line, "V: struct '%s' is private", record->name);
    return record;
}

static VRecord *unqualified_record(VParser *p, VToken name) {
    VRecord *record = find_record(current_module(p), name.text);
    if (record) return record;
    int module = v_find_import(&p->program->files[p->file], name.text, true);
    if (module >= 0) return accessible_record(p, (uint16_t)module, name);
    if (cf_str_eq(name.text, CF_STR_LIT("Error"))) return record_of(VT_RECORD_BASE);
    return find_record(V_BUILTIN_NAMESPACE, name.text);
}

static int unqualified_generic_record(VParser *p, CfStr name) {
    int id = find_generic_record(current_module(p), name);
    if (id >= 0) return id;
    int module = v_find_import(&p->program->files[p->file], name, true);
    return module >= 0 ? find_generic_record((uint16_t)module, name) : -1;
}

static void parse_type_arguments(VParser *p, VTypeBindings *bindings, uint8_t first) {
    enter(p);
    expect(p, '[', "'[' before generic type arguments");
    for (uint8_t i = first; i < bindings->params.count; i++) {
        if (i != first) expect(p, ',', "',' between generic type arguments");
        bindings->types[i] = parse_type(p);
    }
    take(p, ',');
    expect(p, ']', "']' after generic type arguments");
    p->depth--;
}

static bool type_application_followed_by(VLexer lex, int suffix) {
    if (lex.token.kind != '[') return false;
    unsigned depth = 1;
    v_advance(&lex);
    while (depth) {
        if (!lex.token.kind) return false;
        if (lex.token.kind == '[') depth++;
        if (lex.token.kind == ']') depth--;
        v_advance(&lex);
    }
    return lex.token.kind == suffix;
}

static void layout_record(VParser *p, VRecord *record);

static bool satisfies_type_constraint(VParser *p, VType constraint, VType actual, bool *visited) {
    if (!sum_type(constraint)) return constraint == actual;
    VRecord *sum = record_of(constraint);
    size_t index = sum->type - VT_RECORD_BASE;
    if (visited[index]) return false;
    visited[index] = true;
    layout_record(p, sum);
    for (uint32_t i = 0; i < sum->field_count; i++)
        if (satisfies_type_constraint(p, sum->fields[i].type, actual, visited)) return true;
    return false;
}

static void check_type_constraints(VParser *p, const VTypeBindings *bindings, uint16_t file,
                                   uint16_t binding_id, int at) {
    VLexer after = p->lex;
    uint16_t caller_file = p->file, caller_bindings = p->bindings;
    const char *path = g_cf.diagnostic_file;
    for (uint8_t i = 0; i < bindings->params.count; i++) {
        VLexer constraint_source = bindings->params.constraints[i];
        if (!constraint_source.token.kind) continue;
        p->file = file;
        p->bindings = binding_id;
        p->lex = constraint_source;
        g_cf.diagnostic_file = p->program->files[file].path;
        enter(p);
        VType constraint = parse_type(p);
        p->depth--;
        g_cf.diagnostic_file = path;
        if (interface_type(constraint))
            cf_die(at, "V: interface type constraints are unsupported");
        VType actual = bindings->types[i];
        bool visited[V_MAX_RECORDS] = {0};
        if (!satisfies_type_constraint(p, constraint, actual, visited))
            cf_die(at, "V: type '%s' does not satisfy constraint '%s' for '%.*s'",
                   type_name(actual), type_name(constraint), CF_STR_FMT(bindings->params.names[i]));
    }
    p->lex = after;
    p->file = caller_file;
    p->bindings = caller_bindings;
}

static VRecord *specialize_record(VParser *p, int id, VToken name, bool layout) {
    const VGenericRecord *generic = &generic_records.data[id];
    if (!generic->public && generic->module != current_module(p))
        cf_die(name.line, "V: struct '%.*s' is private", CF_STR_FMT(name.text));
    if (kind(p) != '[') cf_die(name.line, "V: generic struct '%.*s' requires type arguments", CF_STR_FMT(name.text));
    VTypeBindings bindings = {.params = generic->type_params};
    parse_type_arguments(p, &bindings, 0);
    for (VType type = VT_RECORD_BASE; type < VT_RECORD_BASE + record_count; type++) {
        VRecord *record = record_of(type);
        if (record->generic == id + 1 &&
            !memcmp(type_bindings.data[record->bindings - 1].types, bindings.types,
                    bindings.params.count * sizeof(*bindings.types))) {
            if (layout) layout_record(p, record);
            return record;
        }
    }
    uint16_t binding_id = save_type_bindings(&bindings, name.line);
    check_type_constraints(p, &bindings, generic->file, binding_id, name.line);
    VRecord *record = add_record(name.line);
    *record = (VRecord){.type = record->type, .module = generic->module, .file = generic->file,
                        .public = generic->public, .params = generic->params, .noinit = generic->noinit,
                        .pack = generic->pack,
                        .alignment = 1, .body = generic->body, .generic = (uint16_t)(id + 1),
                        .bindings = binding_id};
    cf_str_terminate(record->name, generic->name);
    size_t length = generic->name.len;
    for (uint8_t i = 0; i < bindings.params.count; i++) {
        int n = snprintf(record->name + length, sizeof(record->name) - length,
                         "%c%s", i ? ',' : '[', type_name(bindings.types[i]));
        if (n < 0 || (size_t)n >= sizeof(record->name) - length - 1)
            cf_die(name.line, "V: generic struct name is too long");
        length += (size_t)n;
    }
    memcpy(record->name + length, "]", 2);
    if (layout) layout_record(p, record);
    return record;
}

static VType accessible_alias(VParser *p, uint16_t module, VToken name) {
    VType type = find_alias(module, name.text);
    if (type && module != current_module(p) && !alias_of(type)->public)
        cf_die(name.line, "V: type '%.*s' is private", CF_STR_FMT(name.text));
    if (type) resolve_alias_type(p, type);
    return type;
}

static VType unqualified_alias(VParser *p, VToken name) {
    VType type = accessible_alias(p, current_module(p), name);
    if (type) return type;
    int module = v_find_import(&p->program->files[p->file], name.text, true);
    if (module >= 0) type = accessible_alias(p, (uint16_t)module, name);
    return type ? type : accessible_alias(p, V_BUILTIN_NAMESPACE, name);
}

static bool declared_type(uint16_t module, CfStr name) {
    return find_alias(module, name) || find_record(module, name) || find_generic_record(module, name) >= 0;
}

static int type_member_module(const VParser *p, CfStr name) {
    uint16_t module = current_module(p);
    if (declared_type(module, name)) return module;
    int imported = v_find_import(&p->program->files[p->file], name, true);
    if (imported >= 0 && declared_type((uint16_t)imported, name)) return imported;
    return find_alias(V_BUILTIN_NAMESPACE, name) ? V_BUILTIN_NAMESPACE : -1;
}

static VType record_name_type(VParser *p, uint16_t module, VToken name) {
    bool local = module == current_module(p);
    VType alias = local ? unqualified_alias(p, name) : accessible_alias(p, module, name);
    if (record_type(alias)) return alias;
    VRecord *record = local ? unqualified_record(p, name) : accessible_record(p, module, name);
    return record ? record_tag(record) : VT_VOID;
}

static VType c_alias_type(VParser *p, VToken name) {
    VType alias = find_alias(V_C_NAMESPACE, name.text);
    if (alias) {
        resolve_alias_type(p, alias);
        return underlying(alias);
    }
    return cf_str_eq(name.text, CF_STR_LIT("ptrdiff_t")) ? VT_I64 : VT_VOID;
}

static VType host_c_record_type(VToken name) {
    if (g_cf.target_arch != HOST_ARCH || strcmp(v_target_platform(), v_host_platform())) return VT_VOID;
#define V_C_FIELD(tag, member, v_type) { .name = CF_STR_INIT(#member), .offset = offsetof(struct tag, member), \
                                        .type = v_type, .public = true, .mutable = true }
    static const VField pollfd[] = {
        V_C_FIELD(pollfd, fd, VT_INT), V_C_FIELD(pollfd, events, VT_I16), V_C_FIELD(pollfd, revents, VT_I16),
    };
    static const VField timespec[] = {
        V_C_FIELD(timespec, tv_sec, VT_I64), V_C_FIELD(timespec, tv_nsec, VT_I64),
    };
    static const VField tm[] = {
        V_C_FIELD(tm, tm_sec, VT_INT), V_C_FIELD(tm, tm_min, VT_INT), V_C_FIELD(tm, tm_hour, VT_INT),
        V_C_FIELD(tm, tm_mday, VT_INT), V_C_FIELD(tm, tm_mon, VT_INT), V_C_FIELD(tm, tm_year, VT_INT),
        V_C_FIELD(tm, tm_wday, VT_INT), V_C_FIELD(tm, tm_yday, VT_INT), V_C_FIELD(tm, tm_isdst, VT_INT),
#if defined(__APPLE__) || defined(__linux__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
        V_C_FIELD(tm, tm_gmtoff, VT_I64), V_C_FIELD(tm, tm_zone, VT_C_STRING),
#endif
    };
    static const VField winsize[] = {
        V_C_FIELD(winsize, ws_row, VT_U16), V_C_FIELD(winsize, ws_col, VT_U16),
        V_C_FIELD(winsize, ws_xpixel, VT_U16), V_C_FIELD(winsize, ws_ypixel, VT_U16),
    };
#ifdef __APPLE__
    static const VField mach_timebase_info[] = {
        V_C_FIELD(mach_timebase_info, numer, VT_RUNE), V_C_FIELD(mach_timebase_info, denom, VT_RUNE),
    };
#endif
#undef V_C_FIELD
#define V_C_LAYOUT(type) {CF_STR_INIT(#type), sizeof(type), _Alignof(type), NULL, 0}
#define V_C_RECORD(name, type, fields) {CF_STR_INIT(#name), sizeof(type), _Alignof(type), fields, \
                                        sizeof(fields) / sizeof(*fields)}
#define V_C_STRUCT(tag) V_C_RECORD(tag, struct tag, tag)
    static const struct {
        CfStr name;
        uint32_t size, alignment;
        const VField *fields;
        size_t field_count;
    } layouts[] = {
        V_C_STRUCT(pollfd), V_C_STRUCT(timespec), V_C_STRUCT(tm), V_C_STRUCT(winsize),
        V_C_LAYOUT(pthread_mutex_t), V_C_LAYOUT(pthread_mutexattr_t),
        V_C_LAYOUT(pthread_cond_t), V_C_LAYOUT(pthread_condattr_t),
        V_C_LAYOUT(pthread_rwlock_t), V_C_LAYOUT(pthread_rwlockattr_t),
        V_C_LAYOUT(pthread_attr_t), V_C_LAYOUT(sem_t), V_C_LAYOUT(atomic_uintptr_t),
#ifdef __APPLE__
        V_C_RECORD(mach_timebase_info_data_t, mach_timebase_info_data_t, mach_timebase_info),
#endif
    };
#undef V_C_STRUCT
#undef V_C_RECORD
#undef V_C_LAYOUT
    for (size_t i = 0; i < sizeof(layouts) / sizeof(*layouts); i++) {
        if (!cf_str_eq(name.text, layouts[i].name)) continue;
        for (VType type = VT_RECORD_BASE; type < VT_RECORD_BASE + record_count; type++) {
            const VRecord *record = record_of(type);
            if (record->module == V_C_NAMESPACE && cf_str_eq(name.text, cf_str_cstr(record->name + 2))) return type;
        }
        VRecord *record = add_record(name.line);
        *record = (VRecord){.type = record->type, .module = V_C_NAMESPACE, .size = layouts[i].size,
                            .alignment = layouts[i].alignment, .public = true, .laid_out = true,
                            .opaque_c = !layouts[i].field_count};
        snprintf(record->name, sizeof(record->name), "C.%.*s", CF_STR_FMT(name.text));
        for (size_t j = 0; j < layouts[i].field_count; j++) add_field(record, layouts[i].fields[j], name.line);
        return record->type;
    }
    return VT_VOID;
}

static VValue bool_string(VParser *p, VValue value) {
    VValue yes = string_constant(p, "true"), no = string_constant(p, "false");
    return (VValue){.type = VT_STRING, .wire = emit(p, OP_MUX, FLAG_PURE, 0,
                                                  yes.wire, no.wire, value.wire, 0)};
}

static VValue print_value(VParser *p, VValue value, bool newline) {
    value.type = underlying(value.type);
    if (narrow_integer(value.type)) value.type = VT_INT;
    if (value.type == VT_BOOL) value = bool_string(p, value);
    if (value.type == VT_STRING && newline) {
        native_call(p, "puts", VT_INT, &value, 1, 1);
    } else {
        const char *format;
        switch (value.type) {
        case VT_STRING: format = "%s"; break;
        case VT_INT: format = newline ? "%d\n" : "%d"; break;
        case VT_I64: format = newline ? "%" PRId64 "\n" : "%" PRId64; break;
        case VT_USIZE: format = newline ? "%" PRIu64 "\n" : "%" PRIu64; break;
        default: cf_die(line(p), "V: print expects a string, integer, or bool");
        }
        VValue args[] = {string_constant(p, format), value};
        native_call(p, "printf", VT_INT, args, 2, 1);
    }
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static VValue math_call(VParser *p, VToken name) {
    bool min = cf_str_eq(name.text, CF_STR_LIT("min"));
    bool max = cf_str_eq(name.text, CF_STR_LIT("max"));
    bool abs = cf_str_eq(name.text, CF_STR_LIT("abs"));
    bool sqrtf = cf_str_eq(name.text, CF_STR_LIT("sqrtf"));
    bool sqrt = cf_str_eq(name.text, CF_STR_LIT("sqrt"));
    bool finite = cf_str_eq(name.text, CF_STR_LIT("is_finite"));
    if (!min && !max && !abs && !sqrtf && !sqrt && !finite)
        cf_die(name.line, "V: unsupported math function '%.*s'", CF_STR_FMT(name.text));
    VValue a = expression(p, 1), b = {0};
    if (min || max) {
        expect(p, ',', "',' between math arguments");
        b = coerce(p, a.type, expression(p, 1), name.line, false);
    }
    expect(p, ')', "')' after math arguments");
    if (sqrtf || sqrt || finite) a = coerce(p, sqrtf ? VT_F32 : VT_F64, a, name.line, false);
    if (sqrtf || sqrt) return float_op(p, OP_FSQRT, a, WIRE_NONE);
    if (finite) return compare(p, CC_LT, float_op(p, OP_FABS, a, WIRE_NONE), float_constant(p, a.type, INFINITY));
    if (!floating(a.type)) require_type(name.line, VT_INT, a);
    if (abs) {
        if (floating(a.type)) return float_op(p, OP_FABS, a, WIRE_NONE);
        a.wire = op(p, OP_SXTW, op(p, OP_ABS, a.wire, WIRE_NONE), WIRE_NONE);
        return a;
    }
    VValue choose_a = compare(p, min ? CC_LT : CC_GT, a, b);
    if (floating(a.type)) {
        /* Preserve the NaN operand. When both operands are ordered and equal,
         * the reference function returns its second argument. */
        VValue a_nan = compare(p, CC_NE, a, a), b_nan = compare(p, CC_NE, b, b);
        uint16_t ordered_b = op(p, OP_LNOT, b_nan.wire, WIRE_NONE);
        choose_a.wire = op(p, OP_OR, a_nan.wire, op(p, OP_AND, ordered_b, choose_a.wire));
    }
    return (VValue){.type = a.type, .wire = emit(p, OP_MUX, FLAG_PURE | flags(a.type), 0,
                                                a.wire, b.wire, choose_a.wire, 0)};
}

/* Private V calls pass record arguments by address. The callee copies each
 * argument into its own frame and returns records to caller-owned storage. */
static VValue invoke(VParser *p, uint8_t op_code, int target, VType type, const VValue *args, uint8_t count) {
    bool indirect = indirect_result(type), owns = owns_array_result(type);
    if (!indirect && !owns) return call(p, op_code, target, type, args, count, count);
    uint8_t abi_count = native_parameter_count(type, count, line(p));
    VValue abi_args[MAX_CALL_ARGS], result = {0};
    if (indirect) {
        result = result_type(type) ? new_result(p, type) : new_record(p, type);
        abi_args[0] = result;
    }
    if (count) memcpy(abi_args + indirect, args, count * sizeof(*args));
    if (owns) {
        abi_args[abi_count - 1] = p->array_scope;
        p->array_scope_used = true;
    }
    VValue returned = call(p, op_code, target, indirect ? VT_VOID : type, abi_args, abi_count, abi_count);
    return indirect ? result : returned;
}

static void warning_prefix(const VParser *p, int at) {
    const char *path = p->program->files[p->file].path;
    if (path) fprintf(stderr, "cfabric: %s:%d: warning: V: ", path, at);
    else fprintf(stderr, "cfabric: line %d: warning: V: ", at);
}

static void report_deprecation(VParser *p, const VFunction *function, int at) {
    const VDeprecation *deprecated = &function->deprecated;
    if (!deprecated->present) return;
    if (deprecated->deadline.len) {
        time_t now = time(NULL);
        struct tm date;
        char today[11];
        if (gmtime_r(&now, &date) && strftime(today, sizeof(today), "%Y-%m-%d", &date) &&
            memcmp(today, deprecated->deadline.ptr, 10) >= 0)
            cf_die(at, "V: function '%.*s' has been deprecated since %.*s", CF_STR_FMT(function->name),
                   CF_STR_FMT(deprecated->deadline));
    }
    warning_prefix(p, at);
    fprintf(stderr, "function '%.*s' is deprecated", CF_STR_FMT(function->name));
    if (deprecated->message.len) fprintf(stderr, ", %.*s", CF_STR_FMT(deprecated->message));
    fputc('\n', stderr);
}

static VValue terminating_call(VParser *p, VValue value) {
    emit(p, OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    value.terminates = true;
    return value;
}

static VValue invoke_function(VParser *p, int id, const VValue *args, int at) {
    const VFunction *function = &functions[id];
    report_deprecation(p, function, at);
    if (function->unsafe_call && !p->unsafe) {
        warning_prefix(p, at);
        fprintf(stderr, "call to '%.*s' requires an unsafe block\n", CF_STR_FMT(function->name));
    }
    VValue value = invoke(p, OP_CORE_CALL, id, function->result, args, function->param_count);
    return function->noreturn && !function->inactive ? terminating_call(p, value) : value;
}

static int specialize_qualified_function(VParser *p, uint16_t module, VToken name, VType receiver,
                                         CfStr owner, bool explicit_types);

static int specialize_function(VParser *p, uint16_t module, VToken name, VType receiver, bool explicit_types) {
    return specialize_qualified_function(p, module, name, receiver, (CfStr){0}, explicit_types);
}

static int method_module(VType type) {
    if (!alias_type(type) && (array_type(type) || map_type(type))) {
        if (array_type(type) && array_of(type).length) return -1;
        do {
            if (array_type(type)) type = array_of(type).element;
            else if (map_type(type)) type = array_of(record_of(type)->fields[1].type).element;
            else if (option_type(type)) type = record_of(type)->fields[0].type;
            else break;
            VType target = single_pointer_target(type);
            if (target) type = target;
        } while (!alias_type(type));
    }
    if (alias_type(type)) return alias_of(type)->module;
    return record_type(type) ? record_of(type)->module : -1;
}

static int find_method(VParser *p, VValue receiver, VToken name, bool required) {
    int module = method_module(receiver.type);
    int id = module < 0 ? -1 : find_function(p, (uint16_t)module, name.text, receiver.type);
    if (id < 0 && module >= 0) id = specialize_function(p, (uint16_t)module, name, receiver.type, false);
    if (id < 0 && alias_type(receiver.type) && (record_type(receiver.type) || array_type(receiver.type))) {
        receiver.type = underlying(receiver.type);
        return find_method(p, receiver, name, required);
    }
    if (id < 0) {
        if (required) cf_die(name.line, "V: unknown method '%.*s' on '%s'", CF_STR_FMT(name.text),
                             type_name(receiver.type));
        return -1;
    }
    if (module != current_module(p) && !functions[id].public)
        cf_die(name.line, "V: method '%.*s' is private", CF_STR_FMT(name.text));
    return id;
}

static VType comparison_operand_type(VType type) {
    VType target = single_pointer_target(type);
    return record_type(target) ? target : type;
}

static int find_comparison_method(VParser *p, VValue receiver, VToken operator) {
    receiver.type = comparison_operand_type(receiver.type);
    if (!record_type(receiver.type) && !alias_type(receiver.type)) return -1;
    switch (operator.kind) {
    case V_EQ: case V_NE: operator.text = CF_STR_LIT("=="); break;
    case '<': case '>': case V_LE: case V_GE: operator.text = CF_STR_LIT("<"); break;
    default: return -1;
    }
    return find_method(p, receiver, operator, false);
}

static VValue comparison_argument(VParser *p, VType type, VValue operand, int at) {
    if (record_type(operand.type) && underlying(single_pointer_target(type)) == underlying(operand.type)) {
        operand.type = type;
        operand.writable = false;
        return operand;
    }
    return coerce(p, type, operand, at, false);
}

static VValue invoke_comparison_method(VParser *p, int id, VToken operator, VValue lhs, VValue rhs) {
    const VFunction *function = &functions[id];
    bool reference_equality = (operator.kind == V_EQ || operator.kind == V_NE) &&
        record_type(single_pointer_target(lhs.type)) && record_type(single_pointer_target(rhs.type));
    uint32_t done = 0;
    uint16_t result = WIRE_NONE;
    if (reference_equality) {
        done = label(p);
        result = typed_slot(p, VT_BOOL);
        VValue identical = compare(p, CC_EQ, lhs, rhs);
        write_slot(p, result, identical);
        branch(p, OP_BRNZ, identical.wire, done);
        branch(p, OP_BRZ, lhs.wire, done);
        branch(p, OP_BRZ, rhs.wire, done);
    }

    bool reverse = operator.kind == '>' || operator.kind == V_LE;
    VValue args[] = {
        comparison_argument(p, function->params[0], reverse ? rhs : lhs, operator.line),
        comparison_argument(p, function->params[1], reverse ? lhs : rhs, operator.line),
    };
    VValue value = invoke_function(p, id, args, operator.line);
    if (reference_equality) {
        write_slot(p, result, value);
        mark(p, done);
        value = read_slot(p, VT_BOOL, result);
    }
    if (operator.kind == V_NE || operator.kind == V_LE || operator.kind == V_GE)
        value.wire = emit(p, OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, value.wire, WIRE_NONE, WIRE_NONE, 0);
    return value;
}

static VValue parse_variadic_args(VParser *p, VType type) {
    int at = line(p);
    if (take(p, V_INCLUSIVE)) {
        VValue value = typed_expression(p, 1, type);
        take(p, ',');
        if (kind(p) != ')') cf_die(line(p), "V: a spread must supply all variadic arguments");
        if (underlying(value.type) == type) {
            value.type = type;
            return value;
        }
        return coerce(p, type, value, at, false);
    }
    size_t base = array_items.count;
    VType element = array_of(type).element;
    while (kind(p) != ')') {
        int element_line = line(p);
        if (kind(p) == V_INCLUSIVE) cf_die(element_line, "V: a spread must supply all variadic arguments");
        collect_array_item(p, typed_expression(p, 1, element), element, element_line);
        if (!take(p, ',')) break;
    }
    return finish_array_items(p, type, base);
}

static VValue mutable_argument(VValue value) {
    if (array_type(value.type) && value.array_binding) value.wire = value.array_binding - 1;
    return value;
}

static void parse_args(VParser *p, const VType *params, uint8_t first, uint8_t count, VParameterMask mutable_params,
                       bool variadic, VValue args[MAX_CALL_ARGS]) {
    uint8_t fixed = count - variadic;
    for (uint8_t i = first; i < fixed; i++) {
        VType type = params[i];
        bool mutable = parameter_is_mutable(mutable_params, i);
        const VRecord *options = !mutable && i + 1 == count && record_type(type) &&
            record_of(type)->params ? record_of(type) : NULL;
        if (i > first && !(options && kind(p) == ')')) expect(p, ',', "',' between arguments");
        int at = line(p);
        if (options && (kind(p) == ')' || (kind(p) == V_NAME && peek(p) == ':'))) {
            args[i] = record_init(p, options, ')', at);
            break;
        }
        bool marked_mutable = take(p, V_MUT);
        if (marked_mutable != mutable)
            cf_die(at, mutable ? "V: mutable parameter requires a mut argument" :
                                 "V: mut argument requires a mutable parameter");
        bool reference = string_reference(type);
        VToken argument = token(p);
        int next = reference ? peek(p) : 0;
        VValue value = typed_expression(p, 1, type);
        if (reference && underlying(value.type) == VT_STRING) {
            bool single = next == ',' || next == ')';
            if (argument.kind == V_STRING && single)
                cf_die(at, "V: a string literal cannot be passed by reference");
            if (value.string_binding == V_STRING_MEMBER)
                cf_die(at, "V: passing a string field or array element by reference is unsupported");
            if (value.string_binding) {
                value = address_string_local(p, value.string_binding - 1, at);
            } else {
                const VGlobal *global = argument.kind == V_NAME && single
                    ? find_global(current_module(p), argument.text) : NULL;
                value = global ? global_address(p, global) : allocate_string_reference(p, value, type, at);
                value.type = type;
            }
        }
        args[i] = coerce(p, type, value, at, false);
        if (mutable) {
            if (!args[i].writable) cf_die(at, "V: mut argument must be a mutable variable");
            args[i] = mutable_argument(args[i]);
        }
    }
    if (variadic) {
        if (fixed > first && kind(p) != ')') expect(p, ',', "',' before variadic arguments");
        args[fixed] = parse_variadic_args(p, params[fixed]);
    }
    expect(p, ')', "')' after function arguments");
}

static VValue parse_function_args(VParser *p, int id, const VValue *receiver) {
    const VFunction *function = &functions[id];
    uint32_t first_arg = g_cf.node_count;
    int at = line(p);
    VValue args[MAX_CALL_ARGS];
    if (receiver) {
        args[0] = *receiver;
        if (parameter_is_mutable(function->mutable_params, 0)) {
            if (!receiver->writable) cf_die(at, "V: method requires a mutable receiver");
            args[0] = mutable_argument(args[0]);
        }
        if (function->borrow_receiver) args[0].type = function->params[0];
    }
    parse_args(p, function->params, receiver ? 1 : 0, function->param_count,
               function->mutable_params, function->variadic, args);
    VValue value = invoke_function(p, id, args, at);
    /* A disabled call still checks its arguments, including their types. */
    if (function->inactive) {
        g_cf.node_count = first_arg;
        return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
    }
    return value;
}

static VValue parse_callback_args(VParser *p, VValue callable, int at) {
    if (!callback_type(callable.type)) cf_die(at, "V: value is not a function");
    /* Parsing a nested function literal in an argument may grow the type table. */
    VCallback signature = *callback_of(callable.type);
    VValue args[MAX_CALL_ARGS];
    parse_args(p, signature.params, 0, signature.count, signature.mutable_params, signature.variadic, args);
    uint16_t valid = compare(p, CC_NE, callable, constant(p, VT_POINTER, 0)).wire;
    guard_or_panic(p, valid, "cannot call a nil function");
    return invoke(p, OP_CALL_IND, callable.wire, signature.result, args, signature.count);
}

static VValue parse_interface_method(VParser *p, VValue receiver, VToken name) {
    const VRecord *interface = record_of(receiver.type);
    int index = field_index(interface, name.text);
    if (index < 0) cf_die(name.line, "V: unknown method '%.*s' on '%s'", CF_STR_FMT(name.text), interface->name);
    const VField *method = &interface->fields[index];
    if (method->mutable && !receiver.writable) cf_die(name.line, "V: method requires a mutable receiver");
    VCallback signature = *callback_of(method->type);
    VValue args[MAX_CALL_ARGS];
    args[0] = load_field(p, receiver, &interface_data_field);
    parse_args(p, signature.params, 1, signature.count, signature.mutable_params, signature.variadic, args);
    VValue tag = load_field(p, receiver, &sum_tag_field);
    guard_or_panic(p, tag.wire, "cannot call a method on an empty interface");
    VValue callable = load_field(p, receiver, method);
    return invoke(p, OP_CALL_IND, callable.wire, signature.result, args, signature.count);
}

static VValue function_reference(VParser *p, int id, VToken name) {
    const VFunction *function = &functions[id];
    if (id == g_cf.main_core_id || function->unsafe_call)
        cf_die(name.line, "V: cannot take this function as a callback");
    if (p->program->files[function->file].module != current_module(p) && !function->public)
        cf_die(name.line, "V: function '%.*s' is private", CF_STR_FMT(name.text));
    report_deprecation(p, function, name.line);
    VType type = callback_tag(function->result, function->params, function->param_count,
                              function->mutable_params, function->variadic, name.line);
    return (VValue){.type = type, .wire = emit(p, OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, id)};
}

static int find_static_method(VParser *p, uint16_t module, VToken owner, VToken name, bool generic) {
    int id = generic ? -1 : find_qualified_function(p, module, name.text, VT_VOID, owner.text);
    if (id < 0 && (generic || kind(p) == '('))
        id = specialize_qualified_function(p, module, name, VT_VOID, owner.text, generic);
    if (id >= 0 && module != current_module(p) && !functions[id].public)
        cf_die(name.line, "V: method '%.*s' is private", CF_STR_FMT(name.text));
    return id;
}

static VValue parse_type_member(VParser *p, uint16_t module, VToken owner) {
    VToken name = expect_member_name(p, "a type member name");
    bool generic = type_application_followed_by(p->lex, '(');
    bool call = generic || kind(p) == '(';
    VType type = find_alias(module, owner.text);
    if (!call && enum_type(type)) {
        const VEnumMember *member = lookup_enum_member(type, name.text);
        if (member) {
            accessible_alias(p, module, owner);
            return constant(p, type, member->value);
        }
    }
    int id = find_static_method(p, module, owner, name, generic);
    if (id < 0) {
        if (enum_type(type) && !call) find_enum_member(type, name);
        cf_die(name.line, "V: unknown static method '%.*s.%.*s'", CF_STR_FMT(owner.text), CF_STR_FMT(name.text));
    }
    if (take(p, '(')) return parse_function_args(p, id, NULL);
    return function_reference(p, id, name);
}

static bool take_wide_integer_literal(VParser *p, VType type, int64_t *value);

static VValue parse_cast(VParser *p, VToken name, VType type) {
    int64_t literal;
    if (take_wide_integer_literal(p, underlying(type), &literal)) {
        expect(p, ')', "')' after cast operand");
        return constant(p, type, literal);
    }
    VValue value = expression(p, 1);
    expect(p, ')', "')' after cast operand");
    return coerce(p, type, value, name.line, true);
}

static VType call_cast_type(VParser *p, VToken name, uint16_t module) {
    bool local = module == current_module(p);
    VType cast = local ? bound_type(p, name.text) : VT_VOID;
    if (!cast && local) cast = builtin_type(name);
    bool builtin_cast = cast == VT_INT || cast == VT_I64 || narrow_integer(cast) || cast == VT_RUNE || cast == VT_USIZE ||
                        cast == VT_POINTER || floating(cast);
    if (!builtin_cast && !cast)
        cast = local ? unqualified_alias(p, name) : accessible_alias(p, module, name);
    if (!cast) {
        VRecord *record = local ? unqualified_record(p, name) : accessible_record(p, module, name);
        if (record) cast = record_tag(record);
    }
    return builtin_cast || alias_type(cast) || record_type(cast) ? cast : VT_VOID;
}

static VValue allocate_raw_bytes(VParser *p, VValue size) {
    VValue zero = constant(p, VT_INT, 0);
    guard_or_panic(p, compare(p, CC_GE, size, zero).wire, "negative allocation size");
    VValue nonempty = compare(p, CC_NE, size, zero);
    VValue one = constant(p, VT_USIZE, 1);
    size.wire = emit(p, OP_MUX, FLAG_PURE, 0, size.wire, one.wire, nonempty.wire, 0);
    size.type = VT_USIZE;
    VValue memory = native_call(p, "malloc", VT_POINTER, &size, 1, 1);
    VValue present = compare(p, CC_NE, memory, constant(p, VT_POINTER, 0));
    guard_or_panic(p, present.wire, "cannot allocate V byte buffer");
    if (g_cf.main_core_id >= 0) {
        VValue storage = stack_value(p, VT_POINTER, reserve_stack(p, 24, 8));
        store_field(p, storage, &raw_buffer_address, memory);
        store_field(p, storage, &raw_buffer_capacity, size);
        store_field(p, storage, &raw_buffer_adopted, constant(p, VT_BOOL, 0));
        memory.buffer_storage = storage.wire + 1;
    }
    return memory;
}

static VValue parse_malloc_noscan(VParser *p, int at) {
    if (!p->unsafe) cf_die(at, "V: malloc_noscan requires unsafe");
    VValue size = coerce(p, VT_INT, typed_expression(p, 1, VT_INT), at, false);
    expect(p, ')', "')' after allocation size");
    VValue buffer = allocate_raw_bytes(p, size);
    buffer.type = typed_pointer_tag(VT_BYTE, 1, at);
    return buffer;
}

static VValue parse_memdup_noscan(VParser *p, int at) {
    if (!p->unsafe) cf_die(at, "V: memdup_noscan requires unsafe");
    const VType params[] = {VT_POINTER, VT_INT};
    VValue args[MAX_CALL_ARGS];
    parse_args(p, params, 0, 2, (VParameterMask){0}, false, args);
    VValue source = args[0], size = args[1], zero = constant(p, VT_INT, 0);
    VValue no_copy = compare(p, CC_LE, size, zero);
    VValue present = compare(p, CC_NE, source, constant(p, VT_POINTER, 0));
    guard_or_panic(p, op(p, OP_OR, no_copy.wire, present.wire), "nil memory copy source");
    if (source.buffer_capacity) {
        VValue capacity = {.type = VT_INT, .wire = source.buffer_capacity - 1};
        guard_or_panic(p, compare(p, CC_LE, size, capacity).wire, "memory copy length exceeds buffer size");
    }
    VValue buffer = allocate_raw_bytes(p, size);
    uint32_t empty = label(p), done = label(p);
    branch(p, OP_BRZ, size.wire, empty);
    size.type = VT_USIZE;
    VValue copy[] = {buffer, source, size};
    native_call(p, "memcpy", VT_POINTER, copy, 3, 3);
    jump(p, done);
    mark(p, empty);
    store_field(p, buffer, &(VField){.type = VT_BYTE}, zero);
    mark(p, done);
    return buffer;
}

static VType array_descriptor_type(VType type) {
    VType target = underlying(single_pointer_target(type));
    if (target == VT_ARRAY_VIEW || (array_type(target) && !array_of(target).length)) return target;
    return VT_VOID;
}

static void copy_array_descriptor(VParser *p, VValue to, VType to_type, VValue from, VType from_type, VValue size, int at);

static void check_memory_call(VParser *p, const VValue *pointers, unsigned count, VValue size, uint32_t done) {
    branch(p, OP_BRZ, size.wire, done);
    /* The V builtin wrappers skip null and low addresses. */
    VValue limit = constant(p, VT_USIZE, UINT16_MAX);
    for (unsigned i = 0; i < count; i++) {
        VValue address = {.type = VT_USIZE, .wire = pointers[i].wire};
        branch(p, OP_BRNZ, compare(p, CC_LE, address, limit).wire, done);
    }
    guard_or_panic(p, compare(p, CC_GE, size, constant(p, VT_INT, 0)).wire, "negative byte count");
}

static VValue copy_raw_bytes(VParser *p, VToken name, const char *symbol) {
    if (!p->unsafe) cf_die(name.line, "V: %.*s requires unsafe", CF_STR_FMT(name.text));
    VValue dest = expression(p, 1);
    expect(p, ',', "',' before memory source");
    VValue source = expression(p, 1);
    expect(p, ',', "',' before byte count");
    VValue size = coerce(p, VT_INT, typed_expression(p, 1, VT_INT), name.line, false);
    expect(p, ')', "')' after byte count");
    VType dest_type = array_descriptor_type(dest.type), source_type = array_descriptor_type(source.type);
    if (!!dest_type != !!source_type)
        cf_die(name.line, "V: array header copies require two array header pointers");
    VValue args[] = {coerce(p, VT_POINTER, dest, name.line, false),
                     coerce(p, VT_POINTER, source, name.line, false), size};

    uint32_t done = label(p);
    check_memory_call(p, args, 2, size, done);
    if (dest_type) {
        copy_array_descriptor(p, args[0], dest_type, args[1], source_type, size, name.line);
    } else {
        args[2].type = VT_USIZE;
        native_call(p, symbol, VT_POINTER, args, 3, 3);
    }
    mark(p, done);
    return args[0];
}

static VValue set_raw_bytes(VParser *p, int at) {
    if (!p->unsafe) cf_die(at, "V: vmemset requires unsafe");
    const VType params[] = {VT_POINTER, VT_INT, VT_INT};
    VValue args[MAX_CALL_ARGS];
    parse_args(p, params, 0, 3, (VParameterMask){0}, false, args);
    uint32_t done = label(p);
    check_memory_call(p, args, 1, args[2], done);
    if (args[0].buffer_capacity) {
        VValue capacity = {.type = VT_INT, .wire = args[0].buffer_capacity - 1};
        guard_or_panic(p, compare(p, CC_LE, args[2], capacity).wire, "memory fill length exceeds buffer size");
    }
    args[2].type = VT_USIZE;
    native_call(p, "memset", VT_POINTER, args, 3, 3);
    mark(p, done);
    return args[0];
}

static VValue encode_utf32_buffer(VParser *p, VToken name, bool terminate);
static VValue tos_string(VParser *p, int at);

static VValue parse_call(VParser *p, VToken name, uint16_t module) {
    if (module == V_MATH_MODULE) return math_call(p, name);
    bool local = module == current_module(p);
    if (local && cf_str_eq(name.text, CF_STR_LIT("sizeof"))) {
        VStaticValue size = parse_sizeof(p, name.line);
        return scalar_value(p, size.type, size.value);
    }
    VType cast = call_cast_type(p, name, module);
    if (cast) return parse_cast(p, name, cast);
    if (local && (cf_str_eq(name.text, CF_STR_LIT("println")) || cf_str_eq(name.text, CF_STR_LIT("print")))) {
        VValue value = expression(p, 1);
        expect(p, ')', "')' after print argument");
        return print_value(p, value, name.text.len == 7);
    }
    int id = find_function(p, module, name.text, VT_VOID);
    if (id < 0 && local) {
        int imported = v_find_import(&p->program->files[p->file], name.text, true);
        if (imported == V_MATH_MODULE) return math_call(p, name);
        if (imported >= 0) {
            id = find_function(p, (uint16_t)imported, name.text, VT_VOID);
            local = imported == current_module(p);
        }
    }
    if (id < 0) id = specialize_function(p, module, name, VT_VOID, false);
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("malloc_noscan")))
        return parse_malloc_noscan(p, name.line);
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("memdup_noscan")))
        return parse_memdup_noscan(p, name.line);
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("vmemmove")))
        return copy_raw_bytes(p, name, "memmove");
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("vmemcpy")))
        return copy_raw_bytes(p, name, "memcpy");
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("vmemset")))
        return set_raw_bytes(p, name.line);
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("tos")))
        return tos_string(p, name.line);
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("utf32_to_str_no_malloc")))
        return encode_utf32_buffer(p, name, true);
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("utf32_decode_to_buffer")))
        return encode_utf32_buffer(p, name, false);
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("arguments"))) {
        expect(p, ')', "')' after arguments");
        return program_arguments(p);
    }
    if (id < 0 && local && cf_str_eq(name.text, CF_STR_LIT("error"))) {
        VValue message = expression(p, 1);
        require_type(name.line, VT_STRING, message);
        expect(p, ')', "')' after error message");
        message.type = VT_ERROR;
        return message;
    }
    if (id < 0 || id == g_cf.main_core_id)
        cf_die(name.line, "V: unknown function '%.*s'", CF_STR_FMT(name.text));
    if (!local && !functions[id].public)
        cf_die(name.line, "V: function '%.*s' is private", CF_STR_FMT(name.text));
    return parse_function_args(p, id, NULL);
}

static VValue foreign_call(VParser *p, VToken symbol) {
    VForeign *function = resolve_foreign_call(p, symbol);
    if (!function) cf_die(symbol.line, "V: undeclared C function '%.*s'", CF_STR_FMT(symbol.text));
    if (function->constant) cf_die(symbol.line, "V: C constant '%.*s' is not callable", CF_STR_FMT(symbol.text));
    VValue args[MAX_CALL_ARGS];
    for (uint8_t i = 0; i < function->count; i++) {
        if (i) expect(p, ',', "',' between C arguments");
        int at = line(p);
        args[i] = coerce(p, foreign_params.data[function->param_offset + i], expression(p, 1), at, false);
    }
    uint8_t count = function->count;
    if (function->variadic && kind(p) != ')') {
        if (count) expect(p, ',', "',' before C variadic arguments");
        do {
            if (count == MAX_CALL_ARGS) cf_die(line(p), "V: too many C arguments");
            int at = line(p);
            VValue value = expression(p, 1);
            value.type = underlying(value.type);
            if (value.type == VT_F32) value = coerce(p, VT_F64, value, at, false);
            else if (value.type == VT_BOOL || narrow_integer(value.type)) value.type = VT_INT;
            if (value.type == VT_NIL) value.type = VT_POINTER;
            if (value.type == VT_VOID || !c_abi_type(value.type))
                cf_die(at, "V: unsupported C variadic argument of type %s", type_name(value.type));
            args[count++] = value;
        } while (take(p, ',') && kind(p) != ')');
    }
    expect(p, ')', "')' after C arguments");
    VValue value = call(p, OP_EXTERN_CALL, function->id, function->result, args, count, function->count);
    return function->noreturn ? terminating_call(p, value) : value;
}

static int64_t signed_integer_literal(VToken tok, bool negative, VType type) {
    const char *s = tok.text.ptr, *end = s + tok.text.len;
    unsigned base = 10;
    if (end - s >= 2 && s[0] == '0') {
        if (s[1] == 'x' || s[1] == 'X') base = 16;
        if (s[1] == 'o' || s[1] == 'O') base = 8;
        if (s[1] == 'b' || s[1] == 'B') base = 2;
        if (base != 10) s += 2;
    }
    uint64_t value = 0, limit = type == VT_USIZE ? UINT64_MAX : type == VT_RUNE ? UINT32_MAX
        : (uint64_t)(type == VT_I64 ? INT64_MAX : INT32_MAX) + negative;
    bool digit = false;
    for (; s < end; s++) {
        if (*s == '_' && digit && s + 1 < end && s[1] != '_') continue;
        unsigned n = *s >= '0' && *s <= '9' ? (unsigned)(*s - '0') :
                     *s >= 'a' && *s <= 'f' ? (unsigned)(*s - 'a' + 10) :
                     *s >= 'A' && *s <= 'F' ? (unsigned)(*s - 'A' + 10) : 16;
        if (n >= base) cf_die(tok.line, "V: invalid integer literal");
        if (value > (limit - n) / base) cf_die(tok.line, "V: integer literal does not fit %s", type_name(type));
        value = value * base + n;
        digit = true;
    }
    if (!digit) cf_die(tok.line, "V: invalid integer literal");
    uint64_t bits = negative ? 0 - value : value;
    if (type == VT_RUNE) return (uint32_t)bits;
    int64_t result;
    memcpy(&result, &bits, sizeof(result));
    return result;
}

static int64_t integer_literal(VToken tok, bool negative) {
    return signed_integer_literal(tok, negative, VT_INT);
}

static bool take_wide_integer_literal(VParser *p, VType type, int64_t *value) {
    if (type != VT_I64 && type != VT_USIZE && type != VT_RUNE) return false;
    VLexer after = p->lex;
    bool negative = after.token.kind == '-';
    if (negative || after.token.kind == '+') v_advance(&after);
    if (after.token.kind != V_INTEGER) return false;
    VToken number = after.token;
    v_advance(&after);
    if (after.token.kind != ')') return false;
    *value = signed_integer_literal(number, negative, type);
    p->lex = after;
    return true;
}

static double float_literal(VToken tok) {
    char text[128];
    if (tok.text.len >= sizeof(text)) cf_die(tok.line, "V: floating-point literal is too long");
    size_t count = 0;
    for (size_t i = 0; i < tok.text.len; i++) {
        char ch = tok.text.ptr[i];
        if (ch == '_') {
            if (!i || i + 1 == tok.text.len || !isdigit((unsigned char)tok.text.ptr[i - 1]) ||
                !isdigit((unsigned char)tok.text.ptr[i + 1]))
                cf_die(tok.line, "V: invalid separator in floating-point literal");
        } else {
            text[count++] = ch;
        }
    }
    text[count] = '\0';
    char *end;
    double value = strtod(text, &end);
    if (end != text + count || !isfinite(value)) cf_die(tok.line, "V: invalid or out-of-range floating-point literal");
    return value;
}

typedef struct {
    VValue args[MAX_CALL_ARGS];
    char format[8 * MAX_CALL_ARGS];
    size_t format_len;
    uint8_t count;
} VInterpolation;

static void interpolation_argument(VParser *p, VInterpolation *interpolation, VValue value, int at) {
    if (interpolation->count == MAX_CALL_ARGS)
        cf_die(at, "V: too many string interpolation parts for a native format call");
    if (enum_type(value.type)) cf_die(at, "V: string interpolation of enum values is unsupported");
    value.type = underlying(value.type);
    if (narrow_integer(value.type)) value.type = VT_INT;
    if (value.type == VT_BOOL) value = bool_string(p, value);
    const char *format;
    switch (value.type) {
    case VT_STRING: format = "%s"; break;
    case VT_INT: format = "%d"; break;
    case VT_RUNE: format = "%u"; break;
    case VT_I64: format = "%lld"; break;
    case VT_USIZE: format = "%llu"; break;
    case VT_F32:
        value = coerce(p, VT_F64, value, at, false);
        /* fall through */
    case VT_F64: format = "%g"; break;
    default: cf_die(at, "V: cannot interpolate a value of type %s", type_name(value.type));
    }
    size_t length = strlen(format);
    memcpy(interpolation->format + interpolation->format_len, format, length);
    interpolation->format_len += length;
    interpolation->args[interpolation->count++] = value;
}

static VValue interpolate_string(VParser *p, VToken text) {
    VInterpolation interpolation = {.count = 3};
    VLexer after = p->lex;
    const char *part = text.text.ptr + 1, *end = text.text.ptr + text.text.len - 1;
    int at = text.line, part_line = at;
    for (const char *s = part; s < end;) {
        if (*s != '$' || s[1] != '{') {
            if (*s == '\\' && s + 1 < end) s++;
            at += *s == '\n' || (*s == '\r' && s[1] != '\n');
            s++;
            continue;
        }
        if (s != part) {
            VValue prefix = literal(p, v_store_string_text(cf_str_between(part, s), part_line));
            interpolation_argument(p, &interpolation, prefix, part_line);
        }
        int value_line = at;
        p->lex = (VLexer){.next = s + 2, .token.line = at};
        v_advance(&p->lex);
        VValue value = expression(p, 1);
        if (kind(p) != '}') cf_die(line(p), "V: expected '}' after interpolation expression");
        s = p->lex.next;
        at = line(p);
        p->lex = after;
        interpolation_argument(p, &interpolation, value, value_line);
        part = s;
        part_line = at;
    }
    if (part != end) {
        VValue suffix = literal(p, v_store_string_text(cf_str_between(part, end), part_line));
        interpolation_argument(p, &interpolation, suffix, part_line);
    }
    interpolation.format[interpolation.format_len] = '\0';
    VValue *args = interpolation.args;
    args[0] = constant(p, VT_C_STRING, 0);
    args[1] = constant(p, VT_USIZE, 0);
    args[2] = string_constant(p, interpolation.format);
    VValue count = native_call(p, "snprintf", VT_INT, args, interpolation.count, 3);
    VValue valid = compare(p, CC_GE, count, constant(p, VT_INT, 0));
    guard_or_panic(p, valid.wire, "cannot format V string");
    count.type = VT_USIZE;
    args[1] = int_op(p, OP_ADD, count, constant(p, VT_USIZE, 1));
    VValue result = allocate_string(p, args[1], text.line);
    args[0] = result;
    native_call(p, "snprintf", VT_INT, args, interpolation.count, 3);
    return result;
}

static VValue operand(VParser *p) {
    VToken tok = token(p);
    if (tok.kind == V_NAME && cf_str_eq(tok.text, CF_STR_LIT("map")) &&
        peek(p) == '[' && find_local(p, tok.text) < 0) {
        VType type = parse_type(p);
        expect(p, '{', "'{' after map type");
        expect(p, '}', "'}' for an empty map literal");
        return default_value(p, type);
    }
    if (kind(p) == V_CHAN) {
        VType type = parse_type(p);
        expect(p, '{', "'{' after channel type");
        VValue capacity;
        if (take(p, '}')) {
            capacity = constant(p, VT_INT, 0);
        } else {
            VToken field = expect(p, V_NAME, "cap in channel constructor");
            if (!cf_str_eq(field.text, CF_STR_LIT("cap"))) cf_die(field.line, "V: expected cap in channel constructor");
            expect(p, ':', "':' after channel cap");
            capacity = expression(p, 1);
            take(p, ',');
            expect(p, '}', "'}' after channel capacity");
        }
        return new_channel(p, type, capacity, tok.line);
    }
    if (take(p, V_FN)) return parse_function_literal(p, tok.line);
    if (take(p, '.')) {
        if (!p->expected_enum) cf_die(tok.line, "V: shorthand enum member needs a known enum type");
        VToken member = expect(p, V_NAME, "an enum member");
        return constant(p, p->expected_enum, find_enum_member(p->expected_enum, member));
    }
    if (take(p, '(')) {
        VValue value = expression(p, 1);
        expect(p, ')', "')'");
        return value;
    }
    if (kind(p) == '[') return array_literal(p, VT_VOID);
    if (take(p, V_INTEGER)) return constant(p, VT_INT, integer_literal(tok, false));
    if (take(p, V_RUNE)) return constant(p, VT_RUNE, v_rune_value(tok));
    if (take(p, V_FLOAT)) return float_constant(p, VT_F64, float_literal(tok));
    if (take(p, V_STRING)) return literal(p, v_store_string(tok));
    if (take(p, V_INTERPOLATED_STRING)) return interpolate_string(p, tok);
    if (take(p, V_CT_VMOD_FILE)) return literal(p, v_manifest_literal(p->program, p->file, tok.line));
    if (take(p, V_CT_VEXEROOT)) return literal(p, vexeroot_literal(p, tok.line));
    if (take(p, V_CT_DEFINE)) {
        bool saving = p->saving_static;
        p->saving_static = true;
        VStaticValue value = parse_define_value(p, tok.line);
        p->saving_static = saving;
        return scalar_value(p, value.type, value.value);
    }
    if (take(p, V_CSTRING)) {
        tok.text = cf_str(tok.text.ptr + 1, tok.text.len - 1);
        VValue value = literal(p, v_store_string(tok));
        value.type = VT_C_STRING;
        return value;
    }
    if (take(p, V_TRUE) || take(p, V_FALSE)) return constant(p, VT_BOOL, tok.kind == V_TRUE);
    if (take(p, V_IF) || take(p, V_MATCH) || take(p, V_CT_IF) || take(p, V_UNSAFE)) {
        VJoin join = {.slot = WIRE_NONE};
        bool terminates;
        if (tok.kind == V_IF) terminates = if_control(p, &join);
        else if (tok.kind == V_MATCH) terminates = match_control(p, &join);
        else if (tok.kind == V_CT_IF) terminates = comptime_control(p, &join, false);
        else {
            bool old_unsafe = p->unsafe;
            p->unsafe = true;
            terminates = block(p, &join);
            p->unsafe = old_unsafe;
        }
        if (terminates) return (VValue){.type = VT_VOID, .wire = WIRE_NONE, .terminates = true};
        return join_value(p, join);
    }
    if (take(p, V_NAME)) {
        if (cf_str_eq(tok.text, CF_STR_LIT("none"))) return (VValue){.type = VT_NONE, .wire = WIRE_NONE};
        if (cf_str_eq(tok.text, CF_STR_LIT("nil"))) {
            if (!p->unsafe) cf_die(tok.line, "V: nil requires unsafe");
            return constant(p, VT_NIL, 0);
        }
        if (cf_str_eq(tok.text, CF_STR_LIT("C")) && take(p, '.')) {
            VToken symbol = expect(p, V_NAME, "a C symbol name");
            if (take(p, '{')) {
                VType type = host_c_record_type(symbol);
                if (!type) cf_die(symbol.line, "V: unsupported C type 'C.%.*s'", CF_STR_FMT(symbol.text));
                const VRecord *record = record_of(type);
                if (!record->opaque_c) return record_init(p, record, '}', symbol.line);
                expect(p, '}', "'}' for an opaque C initializer");
                return default_value(p, type);
            }
            if (take(p, '(')) {
                VType alias = c_alias_type(p, symbol);
                return alias ? parse_cast(p, symbol, alias) : foreign_call(p, symbol);
            }
            const VForeign *declaration = find_foreign(symbol.text);
            if (declaration && declaration->constant)
                return call(p, OP_EXTERN_CALL, declaration->id, declaration->result, NULL, 0, 0);
            VStaticValue value = c_integer_constant(symbol);
            return scalar_value(p, value.type, value.value);
        }
        int index = find_local(p, tok.text);
        if (take(p, '(')) {
            if (index >= 0) return parse_callback_args(p, local_value(p, index), tok.line);
            return parse_call(p, tok, current_module(p));
        }
        if (index < 0 && kind(p) == '{') {
            VType type = record_name_type(p, current_module(p), tok);
            if (type) {
                v_advance(&p->lex);
                VValue value = record_init(p, record_of(type), '}', tok.line);
                value.type = type;
                return value;
            }
        }
        if (index < 0 && kind(p) == '[') {
            int generic = unqualified_generic_record(p, tok.text);
            if (generic >= 0) {
                VRecord *record = specialize_record(p, generic, tok, true);
                expect(p, '{', "'{' after generic struct type");
                return record_init(p, record, '}', tok.line);
            }
            if (type_application_followed_by(p->lex, '(')) {
                int id = specialize_function(p, current_module(p), tok, VT_VOID, true);
                int imported = v_find_import(&p->program->files[p->file], tok.text, true);
                if (id < 0 && imported >= 0)
                    id = specialize_function(p, (uint16_t)imported, tok, VT_VOID, true);
                if (id >= 0) {
                    expect(p, '(', "'(' after generic function type arguments");
                    return parse_function_args(p, id, NULL);
                }
            }
        }
        if (index < 0 && kind(p) == '.') {
            int owner_module = type_member_module(p, tok.text);
            if (owner_module >= 0) {
                v_advance(&p->lex);
                return parse_type_member(p, (uint16_t)owner_module, tok);
            }
            int module = v_find_import(&p->program->files[p->file], tok.text, false);
            if (module >= 0) {
                v_advance(&p->lex);
                VToken member = expect(p, V_NAME, "a module member");
                if (take(p, '.')) return parse_type_member(p, (uint16_t)module, member);
                if (take(p, '{')) {
                    VType type = record_name_type(p, (uint16_t)module, member);
                    if (!type) cf_die(member.line, "V: unknown struct '%.*s'", CF_STR_FMT(member.text));
                    VValue value = record_init(p, record_of(type), '}', member.line);
                    value.type = type;
                    return value;
                }
                if (kind(p) == '[') {
                    int generic = find_generic_record((uint16_t)module, member.text);
                    if (generic >= 0) {
                        VRecord *record = specialize_record(p, generic, member, true);
                        expect(p, '{', "'{' after generic struct type");
                        return record_init(p, record, '}', member.line);
                    }
                    if (type_application_followed_by(p->lex, '(')) {
                        int id = specialize_function(p, (uint16_t)module, member, VT_VOID, true);
                        if (id >= 0) {
                            expect(p, '(', "'(' after generic function type arguments");
                            return parse_function_args(p, id, NULL);
                        }
                    }
                }
                if (take(p, '(')) return parse_call(p, member, (uint16_t)module);
                const VConstant *value = accessible_constant(p, module, member);
                if (value) return constant_value(p, value);
                int id = find_function(p, (uint16_t)module, member.text, VT_VOID);
                if (id >= 0) return function_reference(p, id, member);
                cf_die(member.line, "V: unknown module member '%.*s'", CF_STR_FMT(member.text));
            }
        }
        if (index < 0) {
            const VGlobal *global = find_global(current_module(p), tok.text);
            if (global) return global_value(p, global);
            int imported = v_find_import(&p->program->files[p->file], tok.text, true);
            const VConstant *value = unqualified_constant(p, tok, imported);
            if (value) return constant_value(p, value);
            int id = find_function(p, current_module(p), tok.text, VT_VOID);
            if (id < 0 && imported >= 0) id = find_function(p, (uint16_t)imported, tok.text, VT_VOID);
            if (id >= 0) return function_reference(p, id, tok);
            cf_die(tok.line, "V: unknown variable '%.*s'", CF_STR_FMT(tok.text));
        }
        return local_value(p, index);
    }
    cf_die(tok.line, "V: expected expression");
}

static VValue collection_length(VParser *p, VValue value, int at) {
    if (map_type(value.type)) value = load_field(p, value, &record_of(value.type)->fields[0]);
    if (array_type(value.type)) return array_length(p, value);
    if (underlying(value.type) == VT_STRING) {
        uint16_t result = WIRE_NONE;
        uint32_t done = 0;
        if (value.string_size) {
            VValue size = {.type = VT_INT, .wire = value.string_size - 1};
            VValue pointer = {.type = VT_POINTER, .wire = value.wire};
            VValue empty = {.type = VT_POINTER, .wire = string_constant(p, "").wire};
            uint16_t cleared = compare(p, CC_EQ, pointer, empty).wire;
            size.wire = emit(p, OP_MUX, FLAG_PURE, 0, constant(p, VT_INT, 0).wire, size.wire, cleared, 0);
            result = typed_slot(p, VT_INT);
            done = label(p);
            write_slot(p, result, size);
            branch(p, OP_BRNZ, compare(p, CC_GE, size, constant(p, VT_INT, 0)).wire, done);
        }
        VValue size = native_call(p, "strlen", TY_U64, &value, 1, 1);
        VValue length = {.type = VT_INT, .wire = op(p, OP_SXTW, size.wire, WIRE_NONE)};
        if (result == WIRE_NONE) return length;
        write_slot(p, result, length);
        mark(p, done);
        return read_slot(p, VT_INT, result);
    }
    cf_die(at, "V: expected an array or a string");
}

static void guard_or_panic(VParser *p, uint16_t valid, const char *message) {
    uint32_t ok = label(p);
    branch(p, OP_BRNZ, valid, ok);
    failure_exit(p, "V panic: ", string_constant(p, message));
    emit(p, OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    mark(p, ok);
}

static VValue interface_test(VParser *p, VValue value, VType target, VToken op) {
    if (!interface_type(value.type)) cf_die(op.line, "V: '%.*s' requires an empty interface", CF_STR_FMT(op.text));
    VValue tag = load_field(p, value, &sum_tag_field);
    return compare(p, op.kind == V_NOT_IS ? CC_NE : CC_EQ, tag, constant(p, VT_INT, interface_tag(target)));
}

static VValue interface_cast(VParser *p, VValue value, VToken op) {
    VType target = parse_type(p);
    VValue matches = interface_test(p, value, target, op);
    guard_or_panic(p, matches.wire, "interface cast failed");
    VField field = {.type = record_type(target) ? typed_pointer_tag(target, 1, op.line) : target, .offset = 8};
    VValue cast = load_field(p, value, &field);
    cast.type = target;
    return cast;
}

static VValue copy_string_part(VParser *p, VValue target, VValue text, VValue size) {
    target.type = text.type = VT_POINTER;
    VValue args[] = {target, text, size};
    native_call(p, "memcpy", VT_POINTER, args, 3, 3);
    return (VValue){.type = VT_STRING, .wire = op(p, OP_ADD, target.wire, size.wire)};
}

static VValue copy_string(VParser *p, VValue text, VValue length, int at) {
    length.type = VT_USIZE;
    VValue buffer = allocate_string(p, int_op(p, OP_ADD, length, constant(p, VT_USIZE, 1)), at);
    VValue terminator = copy_string_part(p, buffer, text, length);
    emit(p, OP_MEM_ST, 0, MEM_U8, terminator.wire, WIRE_NONE, constant(p, VT_BYTE, 0).wire, 0);
    return buffer;
}

static VValue clone_string(VParser *p, VValue text, int at) {
    expect(p, ')', "')' after clone");
    VValue length = collection_length(p, text, at);
    uint16_t result = typed_slot(p, VT_STRING);
    uint32_t done = label(p);
    write_slot(p, result, string_constant(p, ""));
    branch(p, OP_BRZ, length.wire, done);
    write_slot(p, result, copy_string(p, text, length, at));
    mark(p, done);
    VValue value = read_slot(p, VT_STRING, result);
    if (text.string_size) value.string_size = length.wire + 1;
    return value;
}

static VValue free_string(VParser *p, VValue text, int at) {
    if (!p->unsafe) cf_die(at, "V: string.free requires unsafe");
    expect(p, ')', "')' after free");
    VValue allocation = take_string_allocation(p, text, at);
    uint32_t done = label(p);
    branch(p, OP_BRZ, allocation.wire, done);
    release_string_allocation(p, allocation);
    if (text.string_address) {
        VValue storage = {.type = VT_POINTER, .wire = text.string_address - 1};
        VValue empty = string_constant(p, "");
        store_field(p, storage, &(VField){.type = text.type}, empty);
    }
    mark(p, done);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static bool take_string_clone(VParser *p) {
    VLexer after = p->lex;
    if (after.token.kind != '.') return false;
    v_advance(&after);
    if (after.token.kind != V_NAME || !cf_str_eq(after.token.text, CF_STR_LIT("clone"))) return false;
    v_advance(&after);
    if (after.token.kind != '(') return false;
    v_advance(&after);
    if (after.token.kind != ')') return false;
    v_advance(&after);
    p->lex = after;
    return true;
}

static void reuse_terminated_string(VParser *p, VValue pointer, VValue length, VValue capacity,
                                    uint16_t result, uint32_t copy, uint32_t done) {
    branch(p, OP_BRNZ, compare(p, CC_EQ, length, capacity).wire, copy);
    VValue end = {.type = VT_POINTER, .wire = op(p, OP_ADD, pointer.wire, length.wire)};
    VValue terminator = load_field(p, end, &(VField){.type = VT_BYTE});
    branch(p, OP_BRNZ, terminator.wire, copy);
    pointer.type = VT_STRING;
    write_slot(p, result, pointer);
    jump(p, done);
}

static VValue string_from_bytes(VParser *p, VValue pointer, VValue length, bool clone, bool borrow, int at) {
    VValue zero = constant(p, VT_INT, 0);
    guard_or_panic(p, compare(p, CC_GE, length, zero).wire, "negative V string length");
    VValue nonempty = compare(p, CC_NE, length, zero);
    VValue present = compare(p, CC_NE, pointer, constant(p, VT_POINTER, 0));
    uint16_t valid = borrow ? present.wire : op(p, OP_OR, present.wire, op(p, OP_LNOT, nonempty.wire, WIRE_NONE));
    guard_or_panic(p, valid, "nil V string buffer");

    length.type = VT_USIZE;
    uint16_t result = typed_slot(p, VT_STRING);
    uint32_t copy = label(p), done = label(p);
    write_slot(p, result, string_constant(p, ""));
    if (pointer.buffer_storage) {
        VValue storage = {.type = VT_POINTER, .wire = pointer.buffer_storage - 1};
        branch(p, OP_BRZ, storage.wire, copy);
        /* An allocation site in a loop can have reused its metadata slot. */
        VValue base = load_field(p, storage, &raw_buffer_address);
        branch(p, OP_BRNZ, compare(p, CC_NE, base, pointer).wire, copy);
        VValue capacity = load_field(p, storage, &raw_buffer_capacity);
        guard_or_panic(p, compare(p, CC_LE, length, capacity).wire, "V string length exceeds buffer size");
        if (!clone) {
            adopt_raw_buffer(p, pointer, storage, at);
            if (!borrow) branch(p, OP_BRZ, nonempty.wire, done);
            reuse_terminated_string(p, pointer, length, capacity, result, copy, done);
        }
    } else if (borrow && pointer.buffer_capacity) {
        VValue capacity = {.type = VT_USIZE, .wire = pointer.buffer_capacity - 1};
        guard_or_panic(p, compare(p, CC_LE, length, capacity).wire, "V string length exceeds buffer size");
        reuse_terminated_string(p, pointer, length, capacity, result, copy, done);
    }
    mark(p, copy);
    branch(p, OP_BRZ, nonempty.wire, done);
    write_slot(p, result, copy_string(p, pointer, length, at));
    mark(p, done);
    VValue value = read_slot(p, VT_STRING, result);
    value.string_size = length.wire + 1;
    return value;
}

static VValue vstring_with_len(VParser *p, VValue pointer, int at) {
    if (!p->unsafe) cf_die(at, "V: vstring_with_len requires unsafe");
    VValue length = coerce(p, VT_INT, typed_expression(p, 1, VT_INT), at, false);
    expect(p, ')', "')' after vstring_with_len length");
    /* A chained clone copies the view. Its original buffer remains caller-owned. */
    return string_from_bytes(p, pointer, length, take_string_clone(p), false, at);
}

static VValue tos_string(VParser *p, int at) {
    if (!p->unsafe) cf_die(at, "V: tos requires unsafe");
    const VType params[] = {typed_pointer_tag(VT_BYTE, 1, at), VT_INT};
    VValue args[MAX_CALL_ARGS];
    parse_args(p, params, 0, 2, (VParameterMask){0}, false, args);
    return string_from_bytes(p, args[0], args[1], false, true, at);
}

static VValue slice_string(VParser *p, VValue text, VValue start, VValue end, VValue length, bool to_end, int at) {
    VValue suffix = {.type = VT_STRING, .wire = op(p, OP_ADD, text.wire, start.wire)};
    if (text.string_size) suffix.string_size = int_op(p, OP_SUB, end, start).wire + 1;
    if (to_end) return suffix;
    uint16_t result = typed_slot(p, VT_STRING);
    uint32_t tail = label(p), done = label(p);
    write_slot(p, result, string_constant(p, ""));
    branch(p, OP_BRNZ, compare(p, CC_EQ, start, end).wire, done);
    branch(p, OP_BRNZ, compare(p, CC_EQ, end, length).wire, tail);
    VValue size = int_op(p, OP_SUB, end, start);
    write_slot(p, result, copy_string(p, suffix, size, at));
    jump(p, done);
    mark(p, tail);
    write_slot(p, result, suffix);
    mark(p, done);
    VValue value = read_slot(p, VT_STRING, result);
    value.string_size = suffix.string_size;
    return value;
}

static VValue relative_index(VParser *p, VValue index, VValue length) {
    VValue negative = compare(p, CC_LT, index, constant(p, VT_INT, 0));
    VValue from_end = int_op(p, OP_ADD, index, length);
    index.wire = emit(p, OP_MUX, FLAG_PURE, 0, from_end.wire, index.wire, negative.wire, 0);
    return index;
}

static VValue clamp_slice_bound(VParser *p, VValue bound, VValue length) {
    bound = relative_index(p, bound, length);
    VValue zero = constant(p, VT_INT, 0);
    VValue negative = compare(p, CC_LT, bound, zero);
    bound.wire = emit(p, OP_MUX, FLAG_PURE, 0, zero.wire, bound.wire, negative.wire, 0);
    VValue too_far = compare(p, CC_GT, bound, length);
    bound.wire = emit(p, OP_MUX, FLAG_PURE, 0, length.wire, bound.wire, too_far.wire, 0);
    return bound;
}

static VValue slice_collection(VParser *p, VValue array, VValue start, bool gated, int at) {
    VValue length = collection_length(p, array, at);
    bool to_end = kind(p) == ']';
    VValue end = to_end ? length : coerce(p, VT_INT, expression(p, 1), at, false);
    expect(p, ']', "']' after slice bounds");
    if (gated) {
        start = clamp_slice_bound(p, start, length);
        if (!to_end) {
            end = clamp_slice_bound(p, end, length);
            VValue reversed = compare(p, CC_LT, end, start);
            end.wire = emit(p, OP_MUX, FLAG_PURE, 0, start.wire, end.wire, reversed.wire, 0);
        }
    } else {
        uint16_t nonnegative = compare(p, CC_GE, start, constant(p, VT_INT, 0)).wire;
        uint16_t ordered = compare(p, CC_LE, start, end).wire;
        uint16_t in_range = compare(p, CC_LE, end, length).wire;
        guard_or_panic(p, op(p, OP_AND, nonnegative, op(p, OP_AND, ordered, in_range)), "slice out of range");
    }
    if (underlying(array.type) == VT_STRING) return slice_string(p, array, start, end, length, to_end, at);
    VType element = array_of(array.type).element;
    VValue relative = {.type = VT_USIZE, .wire = op(p, OP_MUL, start.wire,
                                                    constant(p, VT_USIZE, element_stride(element)).wire)};
    uint16_t data = op(p, OP_ADD, array_data(p, array), relative.wire);
    VValue offset = int_op(p, OP_ADD, load_field(p, array, &array_offset_field), relative);
    VType type = array_tag(element, 0, at);
    VValue result = stack_value(p, type, reserve_stack(p, V_ARRAY_HEADER, 8));
    VValue flags = array_flags(p, array);
    flags.wire = op(p, OP_OR, flags.wire, constant(p, array_flags_type, V_ARRAY_IS_SLICE).wire);
    VValue size = int_op(p, OP_SUB, end, start);
    init_array_capacity(p, result, data, size, size, offset, flags);
    VValue marker = load_field(p, array, &array_slice_marker);
    store_field(p, result, &array_slice_marker, marker);
    uint32_t marked = label(p);
    branch(p, OP_BRZ, marker.wire, marked);
    store_field(p, marker, &array_has_slices, constant(p, VT_BOOL, 1));
    mark(p, marked);
    result.writable = array.writable;
    init_array_owner(p, result, result.writable ? p->array_scope : constant(p, VT_POINTER, 0));
    if (result.writable) {
        result.array_binding = result.wire + 1;
        p->array_scope_used = true;
    }
    return result;
}

static void check_index_bounds(VParser *p, VValue collection, VValue index, int at) {
    if (array_type(collection.type) && p->direct_array_access) return;
    VValue length = collection_length(p, collection, at);
    VValue nonnegative = compare(p, CC_GE, index, constant(p, VT_INT, 0));
    VValue in_range = compare(p, CC_LT, index, length);
    guard_or_panic(p, op(p, OP_AND, nonnegative.wire, in_range.wire), "index out of range");
}

static VValue map_entry_value(VParser *p, VValue map, VValue key, bool optional, int at) {
    const VRecord *type = record_of(map.type);
    VValue keys = load_field(p, map, &type->fields[0]);
    VValue index = array_index_of(p, key, keys);
    VValue values = load_field(p, map, &type->fields[1]);
    VType payload = array_of(values.type).element;
    VType option = optional ? option_tag(p, payload, at) : VT_VOID;
    uint32_t missing = label(p), done = label(p);
    branch(p, OP_BRNZ, compare(p, CC_LT, index, constant(p, VT_INT, 0)).wire, missing);
    VJoin join = {.slot = WIRE_NONE};
    VValue value = load_element(p, values, index);
    store_join_value(p, &join, option ? pack_option(p, option, value, at) : value, at);
    jump(p, done);
    mark(p, missing);
    value = option ? pack_option(p, option, (VValue){.type = VT_NONE}, at) : default_value(p, payload);
    store_join_value(p, &join, value, at);
    mark(p, done);
    return join_value(p, join);
}

static VValue map_index(VParser *p, VValue map, int at) {
    VType type = array_of(record_of(map.type)->fields[0].type).element;
    VValue key = coerce(p, type, typed_expression(p, 1, type), at, false);
    expect(p, ']', "']' after map key");
    return map_entry_value(p, map, key, kind(p) == V_OR_BLOCK, at);
}

static VValue byte_pointer_index(VParser *p, VValue pointer, int at) {
    if (!p->unsafe) cf_die(at, "V: indexing a byte pointer requires unsafe");
    VValue index = expression(p, 1);
    if (!integer_width(underlying(index.type))) cf_die(at, "V: byte pointer index must be an integer");
    expect(p, ']', "']' after byte pointer index");
    return (VValue){.type = VT_POINTER, .wire = op(p, OP_ADD, pointer.wire, index.wire)};
}

static VValue indexed_value(VParser *p, VValue collection, bool gated, int at) {
    if (!gated && byte_pointer(collection.type))
        return load_field(p, byte_pointer_index(p, collection, at), &(VField){.type = VT_BYTE});
    VType target = array_pointer_target(collection.type);
    if (target) {
        if (!p->unsafe) cf_die(at, "V: indexing an array pointer requires unsafe");
        collection.type = target;
    }
    if (!gated && map_type(collection.type)) return map_index(p, collection, at);
    if (!array_type(collection.type) && underlying(collection.type) != VT_STRING)
        cf_die(at, "V: indexing requires an array or a string");
    if (take(p, V_RANGE)) return slice_collection(p, collection, constant(p, VT_INT, 0), gated, at);
    VValue index = coerce(p, VT_INT, expression(p, 1), at, false);
    if (take(p, V_RANGE)) return slice_collection(p, collection, index, gated, at);
    expect(p, ']', "']' after index");
    if (gated) index = relative_index(p, index, collection_length(p, collection, at));
    check_index_bounds(p, collection, index, at);
    VValue value = load_element(p, collection, index);
    if (underlying(value.type) == VT_STRING) value.string_binding = V_STRING_MEMBER;
    return value;
}

static VValue bytestr(VParser *p, VValue array, int at) {
    expect(p, ')', "')' after bytestr");
    VValue length = array_length(p, array);
    VValue capacity = length;
    capacity.type = VT_USIZE;
    capacity = int_op(p, OP_ADD, capacity, constant(p, VT_USIZE, 1));
    VValue result = allocate_string(p, capacity, at);
    VValue zero = constant(p, VT_INT, 0);
    uint16_t counter = slot(p);
    write_slot(p, counter, zero);
    uint32_t loop = label(p), done = label(p);
    mark(p, loop);
    VValue index = read_slot(p, VT_INT, counter);
    VValue more = compare(p, CC_LT, index, length);
    branch(p, OP_BRZ, more.wire, done);
    VValue byte = load_element(p, array, index);
    uint16_t address = op(p, OP_ADD, result.wire, index.wire);
    emit(p, OP_MEM_ST, 0, MEM_U8, address, WIRE_NONE, byte.wire, 0);
    write_slot(p, counter, int_op(p, OP_ADD, index, constant(p, VT_INT, 1)));
    jump(p, loop);
    mark(p, done);
    address = op(p, OP_ADD, result.wire, length.wire);
    emit(p, OP_MEM_ST, 0, MEM_U8, address, WIRE_NONE, zero.wire, 0);
    return result;
}

typedef enum {
    V_STRING_INDEX, V_STRING_LAST_INDEX, V_STRING_CONTAINS, V_STRING_PREFIX, V_STRING_SUFFIX,
    V_STRING_INDEX_BYTE, V_STRING_LAST_INDEX_BYTE, V_STRING_CONTAINS_BYTE,
    V_STRING_INDEX_AFTER, V_STRING_INDEX_AFTER_INT, V_STRING_NO_SEARCH
} VStringSearch;

static VStringSearch string_search_method(CfStr name) {
    static const CfStr names[V_STRING_NO_SEARCH] = {
        [V_STRING_INDEX] = CF_STR_INIT("index"), [V_STRING_LAST_INDEX] = CF_STR_INIT("last_index"),
        [V_STRING_CONTAINS] = CF_STR_INIT("contains"), [V_STRING_PREFIX] = CF_STR_INIT("starts_with"),
        [V_STRING_SUFFIX] = CF_STR_INIT("ends_with"),
        [V_STRING_INDEX_BYTE] = CF_STR_INIT("index_u8"), [V_STRING_LAST_INDEX_BYTE] = CF_STR_INIT("last_index_u8"),
        [V_STRING_CONTAINS_BYTE] = CF_STR_INIT("contains_u8"),
        [V_STRING_INDEX_AFTER] = CF_STR_INIT("index_after"), [V_STRING_INDEX_AFTER_INT] = CF_STR_INIT("index_after_"),
    };
    for (unsigned i = 0; i < V_STRING_NO_SEARCH; i++)
        if (cf_str_eq(name, names[i])) return (VStringSearch)i;
    return V_STRING_NO_SEARCH;
}

static VValue string_matches_bytes(VParser *p, VValue text, VValue needle, VValue count) {
    text.type = needle.type = VT_C_STRING;
    count.type = VT_USIZE;
    VValue args[] = {text, needle, count};
    VValue order = native_call(p, "strncmp", VT_INT, args, 3, 3);
    return compare(p, CC_EQ, order, constant(p, VT_INT, 0));
}

static VValue find_string_match(VParser *p, VValue text, VValue needle) {
    text.type = needle.type = VT_C_STRING;
    VValue args[] = {text, needle};
    VValue match = native_call(p, "strstr", VT_C_STRING, args, 2, 2);
    match.type = VT_POINTER;
    return match;
}

static VValue string_index_option(VParser *p, VValue index, VValue found, int at) {
    VType type = option_tag(p, VT_INT, at);
    VValue result = new_record(p, type);
    store_field(p, result, &sum_tag_field, found);
    store_field(p, result, &record_of(type)->fields[0], index);
    return result;
}

static VValue find_byte(VParser *p, VValue text, VValue needle, VValue length) {
    text.type = VT_POINTER;
    needle.type = VT_INT;
    length.type = VT_USIZE;
    VValue args[] = {text, needle, length};
    return native_call(p, "memchr", VT_POINTER, args, 3, 3);
}

static VValue search_string_byte(VParser *p, VValue text, VStringSearch method, int at) {
    VValue needle = coerce(p, VT_BYTE, typed_expression(p, 1, VT_BYTE), at, false);
    expect(p, ')', "')' after search byte");
    VValue length = collection_length(p, text, at);
    if (method != V_STRING_LAST_INDEX_BYTE) {
        VValue match = find_byte(p, text, needle, length);
        VValue found = compare(p, CC_NE, match, constant(p, VT_POINTER, 0));
        if (method == V_STRING_CONTAINS_BYTE) return found;
        uint16_t offset = op(p, OP_SUB, match.wire, text.wire);
        VValue missing = constant(p, VT_INT, -1);
        offset = emit(p, OP_MUX, FLAG_PURE, 0, offset, missing.wire, found.wire, 0);
        return normalize_register(p, (VValue){.type = VT_INT, .wire = offset});
    }

    VValue zero = constant(p, VT_INT, 0), one = constant(p, VT_INT, 1);
    uint16_t position = typed_slot(p, VT_INT);
    uint16_t result = typed_slot(p, VT_INT);
    uint32_t next = label(p), done = label(p);
    write_slot(p, position, length);
    write_slot(p, result, constant(p, VT_INT, -1));
    mark(p, next);
    VValue index = read_slot(p, VT_INT, position);
    branch(p, OP_BRNZ, compare(p, CC_LE, index, zero).wire, done);
    index = int_op(p, OP_SUB, index, one);
    write_slot(p, position, index);
    VValue byte = load_element(p, text, index);
    branch(p, OP_BRNZ, compare(p, CC_NE, byte, needle).wire, next);
    write_slot(p, result, index);
    mark(p, done);
    return read_slot(p, VT_INT, result);
}

static VValue search_string_after(VParser *p, VValue text, VValue needle, int at) {
    expect(p, ',', "',' before search start");
    VValue start = coerce(p, VT_INT, typed_expression(p, 1, VT_INT), at, false);
    expect(p, ')', "')' after search start");

    VValue zero = constant(p, VT_INT, 0), one = constant(p, VT_INT, 1);
    uint16_t negative = compare(p, CC_LT, start, zero).wire;
    start.wire = emit(p, OP_MUX, FLAG_PURE, 0, zero.wire, start.wire, negative, 0);
    VValue length = collection_length(p, text, at), size = collection_length(p, needle, at);
    uint16_t result = typed_slot(p, VT_INT), position = typed_slot(p, VT_INT);
    uint32_t done = label(p), empty_needle = label(p), next = label(p), found = label(p);
    write_slot(p, result, constant(p, VT_INT, -1));
    branch(p, OP_BRNZ, compare(p, CC_GE, start, length).wire, done);
    branch(p, OP_BRZ, size.wire, empty_needle);
    VValue last = int_op(p, OP_SUB, length, size);
    VValue first = load_field(p, needle, &(VField){.type = VT_BYTE});
    first.type = VT_INT;
    write_slot(p, position, start);
    mark(p, next);
    VValue index = read_slot(p, VT_INT, position);
    branch(p, OP_BRNZ, compare(p, CC_GT, index, last).wire, done);
    /* Only consider starts with enough bytes left for the entire needle. */
    VValue count = int_op(p, OP_ADD, int_op(p, OP_SUB, last, index), one);
    VValue haystack = {.type = VT_POINTER, .wire = op(p, OP_ADD, text.wire, index.wire)};
    VValue match = find_byte(p, haystack, first, count);
    branch(p, OP_BRZ, match.wire, done);
    VValue candidate = normalize_register(p, (VValue){.type = VT_INT, .wire = op(p, OP_SUB, match.wire, text.wire)});
    branch(p, OP_BRNZ, compare(p, CC_EQ, size, one).wire, found);
    VValue check[] = {match, {.type = VT_POINTER, .wire = needle.wire}, {.type = VT_USIZE, .wire = size.wire}};
    VValue order = native_call(p, "memcmp", VT_INT, check, 3, 3);
    branch(p, OP_BRZ, order.wire, found);
    write_slot(p, position, int_op(p, OP_ADD, candidate, one));
    jump(p, next);
    mark(p, found);
    write_slot(p, result, candidate);
    jump(p, done);
    mark(p, empty_needle);
    write_slot(p, result, start);
    mark(p, done);
    return read_slot(p, VT_INT, result);
}

static VValue search_string(VParser *p, VValue text, VStringSearch method, int at) {
    if (method == V_STRING_INDEX_BYTE || method == V_STRING_LAST_INDEX_BYTE || method == V_STRING_CONTAINS_BYTE)
        return search_string_byte(p, text, method, at);
    VValue needle = coerce(p, VT_STRING, typed_expression(p, 1, VT_STRING), at, false);
    if (method == V_STRING_INDEX_AFTER || method == V_STRING_INDEX_AFTER_INT) {
        VValue index = search_string_after(p, text, needle, at);
        if (method == V_STRING_INDEX_AFTER_INT) return index;
        VValue found = compare(p, CC_GE, index, constant(p, VT_INT, 0));
        return string_index_option(p, index, found, at);
    }
    expect(p, ')', "')' after search argument");
    if (method == V_STRING_INDEX || method == V_STRING_CONTAINS) {
        VValue match = find_string_match(p, text, needle);
        VValue found = compare(p, CC_NE, match, constant(p, VT_POINTER, 0));
        if (method == V_STRING_CONTAINS) return found;
        VValue index = normalize_register(p, (VValue){.type = VT_INT, .wire = op(p, OP_SUB, match.wire, text.wire)});
        return string_index_option(p, index, found, at);
    }
    VValue needle_size = collection_length(p, needle, at);
    if (method == V_STRING_PREFIX) return string_matches_bytes(p, text, needle, needle_size);
    VValue zero = constant(p, VT_INT, 0);
    VValue start = int_op(p, OP_SUB, collection_length(p, text, at), needle_size);
    uint16_t position = typed_slot(p, VT_INT), matched = typed_slot(p, VT_BOOL);
    write_slot(p, position, start);
    write_slot(p, matched, constant(p, VT_BOOL, 0));
    uint32_t search = label(p), done = label(p);
    mark(p, search);
    VValue index = read_slot(p, VT_INT, position);
    branch(p, OP_BRNZ, compare(p, CC_LT, index, zero).wire, done);
    VValue suffix = {.type = VT_STRING, .wire = op(p, OP_ADD, text.wire, index.wire)};
    VValue equal = string_matches_bytes(p, suffix, needle, needle_size);
    write_slot(p, matched, equal);
    if (method == V_STRING_LAST_INDEX) {
        branch(p, OP_BRNZ, equal.wire, done);
        write_slot(p, position, int_op(p, OP_SUB, index, constant(p, VT_INT, 1)));
        jump(p, search);
    }
    mark(p, done);
    VValue found = read_slot(p, VT_BOOL, matched);
    if (method == V_STRING_SUFFIX) return found;
    return string_index_option(p, read_slot(p, VT_INT, position), found, at);
}

static void check_utf8_continuation(VParser *p, VValue byte, uint32_t invalid) {
    VValue high = int_op(p, OP_AND, byte, constant(p, VT_USIZE, 0xc0));
    branch(p, OP_BRNZ, compare(p, CC_NE, high, constant(p, VT_USIZE, 0x80)).wire, invalid);
}

static VValue append_utf8_bits(VParser *p, VValue prefix, VValue byte) {
    byte.type = VT_USIZE;
    VValue bits = int_op(p, OP_AND, byte, constant(p, VT_USIZE, 0x3f));
    return int_op(p, OP_OR, int_op(p, OP_SHL, prefix, constant(p, VT_USIZE, 6)), bits);
}

static VValue decode_utf8(VParser *p, VValue text, VValue remaining, VValue *code) {
    /* A malformed UTF-8 sequence consumes one byte, as in V's rune decoder. */
    VValue one = constant(p, VT_USIZE, 1), two = constant(p, VT_USIZE, 2);
    uint16_t result = typed_slot(p, VT_USIZE);
    uint16_t decoded = WIRE_NONE, prefix = WIRE_NONE;
    uint32_t done = label(p);
    write_slot(p, result, one);
    VValue lead = load_element(p, text, constant(p, VT_USIZE, 0));
    if (code) {
        decoded = typed_slot(p, VT_RUNE);
        prefix = typed_slot(p, VT_USIZE);
        VValue ascii = compare(p, CC_LT, lead, constant(p, VT_BYTE, 0x80));
        VValue replacement = constant(p, VT_RUNE, 0xfffd);
        uint16_t initial = emit(p, OP_MUX, FLAG_PURE, 0, lead.wire, replacement.wire, ascii.wire, 0);
        write_slot(p, decoded, (VValue){.type = VT_RUNE, .wire = initial});
    }
    branch(p, OP_BRNZ, compare(p, CC_LT, lead, constant(p, VT_BYTE, 0xc2)).wire, done);
    branch(p, OP_BRNZ, compare(p, CC_GT, lead, constant(p, VT_BYTE, 0xf4)).wire, done);
    VValue third = compare(p, CC_GE, lead, constant(p, VT_BYTE, 0xe0));
    VValue fourth = compare(p, CC_GE, lead, constant(p, VT_BYTE, 0xf0));
    VValue width = int_op(p, OP_ADD, int_op(p, OP_ADD, two, third), fourth);
    branch(p, OP_BRNZ, compare(p, CC_LT, remaining, width).wire, done);

    VValue next = load_element(p, text, one);
    check_utf8_continuation(p, next, done);
    static const struct { uint8_t lead, limit, comparison; } bounds[] = {
        {0xe0, 0xa0, CC_LT}, {0xed, 0xa0, CC_GE}, {0xf0, 0x90, CC_LT}, {0xf4, 0x90, CC_GE},
    };
    for (size_t i = 0; i < sizeof(bounds) / sizeof(*bounds); i++) {
        VValue limited = compare(p, CC_EQ, lead, constant(p, VT_BYTE, bounds[i].lead));
        VValue outside = compare(p, bounds[i].comparison, next, constant(p, VT_BYTE, bounds[i].limit));
        branch(p, OP_BRNZ, op(p, OP_AND, limited.wire, outside.wire), done);
    }
    if (code) {
        VValue mask = int_op(p, OP_LSR, constant(p, VT_USIZE, 0x7f), width);
        lead.type = VT_USIZE;
        write_slot(p, prefix, append_utf8_bits(p, int_op(p, OP_AND, lead, mask), next));
    }
    uint32_t valid = label(p);
    branch(p, OP_BRZ, third.wire, valid);
    next = load_element(p, text, two);
    check_utf8_continuation(p, next, done);
    if (code) write_slot(p, prefix, append_utf8_bits(p, read_slot(p, VT_USIZE, prefix), next));
    branch(p, OP_BRZ, fourth.wire, valid);
    next = load_element(p, text, constant(p, VT_USIZE, 3));
    check_utf8_continuation(p, next, done);
    if (code) write_slot(p, prefix, append_utf8_bits(p, read_slot(p, VT_USIZE, prefix), next));
    mark(p, valid);
    write_slot(p, result, width);
    if (code) write_slot(p, decoded, read_slot(p, VT_RUNE, prefix));
    mark(p, done);
    if (code) *code = read_slot(p, VT_RUNE, decoded);
    return read_slot(p, VT_USIZE, result);
}

static VValue string_runes(VParser *p, VValue text, int at) {
    expect(p, ')', "')' after runes");
    VValue length = native_call(p, "strlen", VT_USIZE, &text, 1, 1);
    guard_or_panic(p, compare(p, CC_LE, length, constant(p, VT_USIZE, INT32_MAX)).wire, "rune array is too large");
    VType type = array_tag(VT_RUNE, 0, at);
    VValue zero = constant(p, VT_USIZE, 0), one = constant(p, VT_USIZE, 1);
    uint16_t result = typed_slot(p, type);
    uint32_t loop = label(p), finish = label(p), done = label(p);
    write_slot(p, result, empty_array(p, type));
    branch(p, OP_BRZ, length.wire, done);
    VValue array = allocate_array(p, type, zero, length, p->array_scope);
    p->array_scope_used = true;
    uint16_t cursor = typed_slot(p, VT_USIZE), count = typed_slot(p, VT_USIZE);
    write_slot(p, cursor, zero);
    write_slot(p, count, zero);
    mark(p, loop);
    VValue start = read_slot(p, VT_USIZE, cursor);
    branch(p, OP_BRNZ, compare(p, CC_GE, start, length).wire, finish);
    VValue part = {.type = VT_STRING, .wire = op(p, OP_ADD, text.wire, start.wire)};
    VValue rune;
    VValue width = decode_utf8(p, part, int_op(p, OP_SUB, length, start), &rune);
    VValue index = read_slot(p, VT_USIZE, count);
    store_field(p, element_address(p, array, index), &(VField){.type = VT_RUNE}, rune);
    write_slot(p, count, int_op(p, OP_ADD, index, one));
    write_slot(p, cursor, int_op(p, OP_ADD, start, width));
    jump(p, loop);
    mark(p, finish);
    store_field(p, array, &(VField){.type = VT_INT, .offset = V_ARRAY_LENGTH}, read_slot(p, VT_INT, count));
    write_slot(p, result, array);
    mark(p, done);
    return read_slot(p, type, result);
}

static VValue utf8_scalar_value(VParser *p, VValue rune) {
    rune.type = VT_USIZE;
    VValue above_max = compare(p, CC_GT, rune, constant(p, VT_USIZE, 0x10ffff));
    VValue first_surrogate = compare(p, CC_GE, rune, constant(p, VT_USIZE, 0xd800));
    VValue last_surrogate = compare(p, CC_LE, rune, constant(p, VT_USIZE, 0xdfff));
    uint16_t surrogate = op(p, OP_AND, first_surrogate.wire, last_surrogate.wire);
    uint16_t invalid = op(p, OP_OR, above_max.wire, surrogate);
    VValue replacement = constant(p, VT_USIZE, 0xfffd);
    rune.wire = emit(p, OP_MUX, FLAG_PURE, 0, replacement.wire, rune.wire, invalid, 0);
    return rune;
}

static void write_utf8_rune(VParser *p, VValue dest, VValue rune, VValue width) {
    VValue one = constant(p, VT_USIZE, 1), six = constant(p, VT_USIZE, 6);
    VValue shift = int_op(p, OP_MUL, int_op(p, OP_SUB, width, one), six);
    VValue payload = int_op(p, OP_LSR, rune, shift);
    VValue prefix = int_op(p, OP_SHL, constant(p, VT_USIZE, 0xff),
                           int_op(p, OP_SUB, constant(p, VT_USIZE, 8), width));
    VValue multibyte = compare(p, CC_GT, width, one);
    prefix.wire = emit(p, OP_MUX, FLAG_PURE, 0, prefix.wire, constant(p, VT_USIZE, 0).wire, multibyte.wire, 0);
    emit(p, OP_MEM_ST, 0, MEM_U8, dest.wire, WIRE_NONE, op(p, OP_OR, payload.wire, prefix.wire), 0);
    uint32_t done = label(p);
    for (unsigned i = 1; i < 4; i++) {
        branch(p, OP_BRNZ, compare(p, CC_LE, width, constant(p, VT_USIZE, i)).wire, done);
        shift = int_op(p, OP_SUB, shift, six);
        payload = int_op(p, OP_LSR, rune, shift);
        VValue bits = int_op(p, OP_AND, payload, constant(p, VT_USIZE, 0x3f));
        VValue byte = int_op(p, OP_OR, bits, constant(p, VT_USIZE, 0x80));
        emit(p, OP_MEM_ST, 0, MEM_U8, dest.wire, WIRE_NONE, byte.wire, i);
    }
    mark(p, done);
}

static VValue utf8_rune_width(VParser *p, VValue rune) {
    VValue one = constant(p, VT_USIZE, 1);
    VValue two = compare(p, CC_GE, rune, constant(p, VT_USIZE, 0x80));
    VValue three = compare(p, CC_GE, rune, constant(p, VT_USIZE, 0x800));
    VValue four = compare(p, CC_GE, rune, constant(p, VT_USIZE, 0x10000));
    return int_op(p, OP_ADD, int_op(p, OP_ADD, one, two), int_op(p, OP_ADD, three, four));
}

static VValue encode_utf32_buffer(VParser *p, VToken name, bool terminate) {
    if (!p->unsafe) cf_die(name.line, "V: %.*s requires unsafe", CF_STR_FMT(name.text));
    VValue code = coerce(p, VT_RUNE, typed_expression(p, 1, VT_RUNE), name.line, false);
    expect(p, ',', "',' before UTF-8 output buffer");
    expect(p, V_MUT, "'mut' before UTF-8 output buffer");
    VValue dest = expression(p, 1);
    if (!byte_pointer(dest.type) || !dest.writable)
        cf_die(name.line, "V: UTF-8 output requires a mutable byte pointer");
    expect(p, ')', "')' after UTF-8 output buffer");
    guard_or_panic(p, dest.wire, "nil UTF-8 output buffer");
    if (dest.buffer_capacity) {
        VValue capacity = {.type = VT_INT, .wire = dest.buffer_capacity - 1};
        VValue required = constant(p, VT_INT, terminate ? 5 : 4);
        guard_or_panic(p, compare(p, CC_GE, capacity, required).wire, "UTF-8 output buffer is too small");
    }
    VValue rune = utf8_scalar_value(p, code);
    VValue width = utf8_rune_width(p, rune);
    write_utf8_rune(p, dest, rune, width);
    if (!terminate) return (VValue){.type = VT_INT, .wire = width.wire};
    uint16_t end = op(p, OP_ADD, dest.wire, width.wire);
    emit(p, OP_MEM_ST, 0, MEM_U8, end, WIRE_NONE, constant(p, VT_BYTE, 0).wire, 0);
    return (VValue){.type = VT_STRING, .wire = dest.wire, .string_size = width.wire + 1};
}

static VValue runes_string(VParser *p, VValue array, int at) {
    expect(p, ')', "')' after string");
    VValue count = array_length(p, array);
    VValue zero = constant(p, VT_USIZE, 0), one = constant(p, VT_USIZE, 1);
    uint16_t result = typed_slot(p, VT_STRING), buffer = typed_slot(p, VT_STRING);
    uint16_t index = typed_slot(p, VT_USIZE), length = typed_slot(p, VT_USIZE);
    uint32_t pass = label(p), loop = label(p), advance = label(p), finish = label(p);
    uint32_t terminate = label(p), done = label(p);
    write_slot(p, result, string_constant(p, ""));
    branch(p, OP_BRZ, count.wire, done);
    count.type = VT_USIZE;
    write_slot(p, buffer, constant(p, VT_STRING, 0));
    mark(p, pass);
    write_slot(p, index, zero);
    write_slot(p, length, zero);
    mark(p, loop);
    VValue i = read_slot(p, VT_USIZE, index);
    branch(p, OP_BRNZ, compare(p, CC_GE, i, count).wire, finish);
    VValue rune = utf8_scalar_value(p, load_element(p, array, i));
    VValue width = utf8_rune_width(p, rune);
    VValue out = read_slot(p, VT_STRING, buffer), used = read_slot(p, VT_USIZE, length);
    branch(p, OP_BRZ, out.wire, advance);
    VValue dest = {.type = VT_POINTER, .wire = op(p, OP_ADD, out.wire, used.wire)};
    write_utf8_rune(p, dest, rune, width);
    mark(p, advance);
    write_slot(p, length, int_op(p, OP_ADD, used, width));
    write_slot(p, index, int_op(p, OP_ADD, i, one));
    jump(p, loop);

    /* Measure before allocating so ASCII input only needs one byte per rune. */
    mark(p, finish);
    out = read_slot(p, VT_STRING, buffer);
    used = read_slot(p, VT_USIZE, length);
    branch(p, OP_BRNZ, out.wire, terminate);
    VValue limit = constant(p, VT_USIZE, INT32_MAX);
    guard_or_panic(p, compare(p, CC_LE, used, limit).wire, "encoded rune string is too long");
    write_slot(p, buffer, allocate_string(p, int_op(p, OP_ADD, used, one), at));
    jump(p, pass);
    mark(p, terminate);
    uint16_t end = op(p, OP_ADD, out.wire, used.wire);
    emit(p, OP_MEM_ST, 0, MEM_U8, end, WIRE_NONE, zero.wire, 0);
    write_slot(p, result, out);
    mark(p, done);
    return read_slot(p, VT_STRING, result);
}

static VValue split_string(VParser *p, VValue text, int at) {
    VValue sep = coerce(p, VT_STRING, typed_expression(p, 1, VT_STRING), at, false);
    expect(p, ')', "')' after split argument");
    VValue length = native_call(p, "strlen", VT_USIZE, &text, 1, 1);
    VValue sep_size = native_call(p, "strlen", VT_USIZE, &sep, 1, 1);
    VValue zero = constant(p, VT_USIZE, 0), one = constant(p, VT_USIZE, 1);
    VType type = array_tag(VT_STRING, 0, at);
    uint16_t result = typed_slot(p, type), output = typed_slot(p, VT_STRING);
    uint16_t cursor = typed_slot(p, VT_USIZE), parts = typed_slot(p, VT_USIZE);
    uint16_t part_end = typed_slot(p, VT_USIZE);
    uint32_t pass = label(p), head = label(p), delimiter = label(p), no_match = label(p);
    uint32_t emit_part = label(p), count_part = label(p), end_pass = label(p), single = label(p), done = label(p);
    write_slot(p, result, empty_array(p, type));
    write_slot(p, output, constant(p, VT_STRING, 0));
    mark(p, pass);
    write_slot(p, cursor, zero);
    write_slot(p, parts, zero);
    mark(p, head);
    VValue start = read_slot(p, VT_USIZE, cursor);
    branch(p, OP_BRNZ, compare(p, CC_GT, start, length).wire, end_pass);
    VValue part = {.type = VT_STRING, .wire = op(p, OP_ADD, text.wire, start.wire)};
    branch(p, OP_BRNZ, sep_size.wire, delimiter);
    branch(p, OP_BRNZ, compare(p, CC_EQ, start, length).wire, end_pass);
    VValue width = decode_utf8(p, part, int_op(p, OP_SUB, length, start), NULL);
    VValue rune_end = int_op(p, OP_ADD, start, width);
    write_slot(p, part_end, rune_end);
    write_slot(p, cursor, rune_end);
    jump(p, emit_part);

    mark(p, delimiter);
    VValue match = find_string_match(p, part, sep);
    branch(p, OP_BRZ, match.wire, no_match);
    VValue match_index = {.type = VT_USIZE, .wire = op(p, OP_SUB, match.wire, text.wire)};
    write_slot(p, part_end, match_index);
    write_slot(p, cursor, int_op(p, OP_ADD, match_index, sep_size));
    jump(p, emit_part);
    mark(p, no_match);
    write_slot(p, part_end, length);
    write_slot(p, cursor, int_op(p, OP_ADD, length, one));

    mark(p, emit_part);
    VValue i = read_slot(p, VT_USIZE, parts);
    VValue out = read_slot(p, VT_STRING, output);
    branch(p, OP_BRZ, out.wire, count_part);
    VValue size = int_op(p, OP_SUB, read_slot(p, VT_USIZE, part_end), start);
    VValue terminator = copy_string_part(p, out, part, size);
    emit(p, OP_MEM_ST, 0, MEM_U8, terminator.wire, WIRE_NONE, zero.wire, 0);
    VValue array = read_slot(p, type, result);
    store_field(p, element_address(p, array, i), &(VField){.type = VT_STRING}, out);
    out.wire = op(p, OP_ADD, terminator.wire, one.wire);
    write_slot(p, output, out);
    mark(p, count_part);
    write_slot(p, parts, int_op(p, OP_ADD, i, one));
    jump(p, head);

    /* Count first, then fill one exact-sized array and one string buffer. */
    mark(p, end_pass);
    branch(p, OP_BRNZ, read_slot(p, VT_STRING, output).wire, done);
    VValue count = read_slot(p, VT_USIZE, parts);
    branch(p, OP_BRZ, count.wire, done);
    VValue limit = constant(p, VT_USIZE, INT32_MAX);
    guard_or_panic(p, compare(p, CC_LE, count, limit).wire, "split has too many parts");
    array = allocate_array(p, type, count, count, p->array_scope);
    p->array_scope_used = true;
    write_slot(p, result, array);
    branch(p, OP_BRNZ, compare(p, CC_EQ, count, one).wire, single);
    /* A nonempty delimiter leaves room for each new terminator. */
    VValue nonempty = compare(p, CC_NE, sep_size, zero);
    VValue extra = {.type = VT_USIZE, .wire = emit(p, OP_MUX, FLAG_PURE, 0, one.wire, count.wire, nonempty.wire, 0)};
    VValue buffer = allocate_string(p, int_op(p, OP_ADD, length, extra), at);
    write_slot(p, output, buffer);
    jump(p, pass);
    mark(p, single);
    store_field(p, element_address(p, array, zero), &(VField){.type = VT_STRING}, text);
    mark(p, done);
    return read_slot(p, type, result);
}

static VValue join_strings(VParser *p, VValue array, int at) {
    VValue sep = coerce(p, VT_STRING, typed_expression(p, 1, VT_STRING), at, false);
    expect(p, ')', "')' after join argument");
    VValue count = array_length(p, array);
    VValue zero = constant(p, VT_USIZE, 0), one = constant(p, VT_USIZE, 1);
    uint16_t result = typed_slot(p, VT_STRING);
    uint32_t single = label(p), done = label(p);
    write_slot(p, result, string_constant(p, ""));
    branch(p, OP_BRZ, count.wire, done);
    branch(p, OP_BRNZ, compare(p, CC_EQ, count, one).wire, single);

    VValue sep_size = native_call(p, "strlen", VT_USIZE, &sep, 1, 1);
    VValue limit = constant(p, VT_USIZE, INT32_MAX);
    guard_or_panic(p, compare(p, CC_LE, sep_size, limit).wire, "joined string is too long");
    count.type = VT_USIZE;
    VValue separators = int_op(p, OP_SUB, count, one);
    VValue total = int_op(p, OP_MUL, separators, sep_size);
    guard_or_panic(p, compare(p, CC_LE, total, limit).wire, "joined string is too long");
    uint16_t index = typed_slot(p, VT_USIZE), length = typed_slot(p, VT_USIZE);
    uint32_t measure = label(p), allocate = label(p);
    write_slot(p, index, zero);
    write_slot(p, length, total);
    mark(p, measure);
    VValue i = read_slot(p, VT_USIZE, index);
    branch(p, OP_BRNZ, compare(p, CC_GE, i, count).wire, allocate);
    VValue text = load_element(p, array, i);
    VValue size = native_call(p, "strlen", VT_USIZE, &text, 1, 1);
    total = read_slot(p, VT_USIZE, length);
    VValue remaining = int_op(p, OP_SUB, limit, total);
    guard_or_panic(p, compare(p, CC_LE, size, remaining).wire, "joined string is too long");
    write_slot(p, length, int_op(p, OP_ADD, total, size));
    write_slot(p, index, int_op(p, OP_ADD, i, one));
    jump(p, measure);

    mark(p, allocate);
    total = read_slot(p, VT_USIZE, length);
    branch(p, OP_BRZ, total.wire, done);
    VValue buffer = allocate_string(p, int_op(p, OP_ADD, total, one), at);
    write_slot(p, result, buffer);
    uint16_t output = typed_slot(p, VT_STRING);
    uint32_t copy = label(p), terminate = label(p);
    write_slot(p, output, buffer);
    write_slot(p, index, zero);
    mark(p, copy);
    i = read_slot(p, VT_USIZE, index);
    text = load_element(p, array, i);
    size = native_call(p, "strlen", VT_USIZE, &text, 1, 1);
    VValue end = copy_string_part(p, read_slot(p, VT_STRING, output), text, size);
    write_slot(p, output, end);
    VValue next = int_op(p, OP_ADD, i, one);
    branch(p, OP_BRNZ, compare(p, CC_GE, next, count).wire, terminate);
    write_slot(p, output, copy_string_part(p, end, sep, sep_size));
    write_slot(p, index, next);
    jump(p, copy);
    mark(p, terminate);
    emit(p, OP_MEM_ST, 0, MEM_U8, end.wire, WIRE_NONE, zero.wire, 0);
    jump(p, done);
    mark(p, single);
    write_slot(p, result, load_element(p, array, zero));
    mark(p, done);
    return read_slot(p, VT_STRING, result);
}

static VValue variable_address(VParser *p, int at) {
    VToken name = expect(p, V_NAME, "a variable name");
    int local = find_local(p, name.text);
    if (local >= 0) {
        if (underlying(p->locals[local].type) == VT_STRING) return address_string_local(p, (uint16_t)local, at);
        VValue value = local_value(p, local);
        bool existing_reference = value.borrowed_array && kind(p) != '[' && kind(p) != '.';
        if ((!p->unsafe && !existing_reference) || (!record_type(value.type) && !array_type(value.type)))
            cf_die(at, "V: taking a local struct or array address requires unsafe");
        if (take(p, '[')) {
            if (!array_type(value.type) || underlying(array_of(value.type).element) != VT_BYTE)
                cf_die(at, "V: taking a local array element address requires byte elements");
            VValue index = coerce(p, VT_INT, expression(p, 1), at, false);
            expect(p, ']', "']' after byte index");
            check_index_bounds(p, value, index, at);
            VValue address = element_address(p, value, index);
            address.type = typed_pointer_tag(VT_BYTE, 1, at);
            address.buffer_capacity = int_op(p, OP_SUB, array_capacity(p, value), index).wire + 1;
            return address;
        }
        while (take(p, '.')) {
            VToken member = expect(p, V_NAME, "a field name after '.'");
            if (!record_type(value.type)) cf_die(member.line, "V: address-taking requires an inline struct field");
            VField field;
            const VRecord *owner = select_field(record_of(value.type), member, &field);
            if (!owner) cf_die(member.line, "V: unknown field '%.*s'", CF_STR_FMT(member.text));
            check_field_access(p, owner, &field, member.line);
            if (!record_type(field.type)) cf_die(member.line, "V: address-taking requires an inline struct field");
            value = record_at(p, value, field.type, field.offset);
        }
        if (array_type(value.type) && value.array_binding) value.wire = value.array_binding - 1;
        value.type = typed_pointer_tag(value.type, 1, at);
        value.writable = false;
        return value;
    }
    const VGlobal *global = find_global(current_module(p), name.text);
    if (global && global->c_initializer.kind) return global_address(p, global);
    if (global && underlying(global->type) == VT_STRING) {
        VValue address = global_address(p, global);
        address.type = typed_pointer_tag(global->type, 1, at);
        return address;
    }
    if (!p->unsafe) cf_die(at, "V: address of a global array element requires unsafe");
    if (!global || !array_type(global->type)) cf_die(at, "V: address-taking currently requires a global array");
    expect(p, '[', "'[' after global array");
    VValue index = coerce(p, VT_INT, expression(p, 1), at, false);
    expect(p, ']', "']' after global array index");
    VValue array = global_value(p, global);
    VValue length = array_length(p, array);
    uint16_t lower = compare(p, CC_GE, index, constant(p, VT_INT, 0)).wire;
    uint16_t upper = compare(p, CC_LT, index, length).wire;
    guard_or_panic(p, op(p, OP_AND, lower, upper), "global array index out of range");
    VArrayType type = array_of(global->type);
    const char *target = type.element == VT_USIZE ? "u64" : type_name(type.element);
    VType pointer = type.element == VT_BYTE ? typed_pointer_tag(VT_BYTE, 1, at)
        : pointer_tag((VToken){cf_str_cstr(target), V_NAME, at}, 1, false, VT_VOID);
    return (VValue){.type = pointer, .wire = offset_elements(p, array_data(p, array), index, type.element)};
}

static void return_result(VParser *p, VValue value, int at);
static void emit_return(VParser *p, VValue value);

static void bind_error(VParser *p, VValue error) {
    uint16_t slot = typed_slot(p, VT_ERROR);
    p->locals[slot] = (VLocal){.name = CF_STR_INIT("err"), .previous = p->local, .type = VT_ERROR};
    p->local = slot;
    write_slot(p, slot, error);
}

static VValue checked_option(VParser *p, VValue value, int at, bool fallback) {
    const VField *payload = &record_of(value.type)->fields[0];
    VValue tag = load_field(p, value, &sum_tag_field);
    uint32_t done = label(p);
    if (!fallback) {
        if (p->in_defer || p->noreturn || !option_type(p->result_type))
            cf_die(at, "V: ? propagation requires a return from an option function");
        branch(p, OP_BRNZ, tag.wire, done);
        VValue none = pack_option(p, p->result_type, (VValue){.type = VT_NONE}, at);
        copy_record(p, read_slot(p, p->result_type, 0), none);
        emit_return(p, (VValue){.type = VT_VOID, .wire = WIRE_NONE});
        mark(p, done);
        return load_field(p, value, payload);
    }

    uint32_t missing = label(p);
    branch(p, OP_BRZ, tag.wire, missing);
    VJoin join = {.slot = WIRE_NONE};
    store_join_value(p, &join, load_field(p, value, payload), at);
    jump(p, done);
    mark(p, missing);
    block(p, &join);
    mark(p, done);
    return join_value(p, join);
}

static VValue checked_result(VParser *p, VValue result, int at, bool fallback) {
    if (!result_type(result.type)) cf_die(at, "V: %s requires a result value", fallback ? "or" : "!");
    VType payload = result_payload_type(result.type);
    VValue error = load_field(p, result, &result_error_field);
    uint32_t done = label(p);
    if (!fallback) {
        branch(p, OP_BRZ, error.wire, done);
        if (result_type(p->result_type)) {
            return_result(p, error, at);
        } else if (g_cf.main_core_id >= 0 && p->core == &g_cf.cores[g_cf.main_core_id]) {
            error.type = VT_STRING;
            failure_exit(p, "V panic: ", error);
            emit(p, OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        } else {
            cf_die(at, "V: ! propagation requires a result-returning function");
        }
        mark(p, done);
        return load_result_payload(p, result);
    }

    uint32_t failed = label(p);
    branch(p, OP_BRNZ, error.wire, failed);
    VJoin join = {.slot = WIRE_NONE};
    if (payload != VT_VOID) store_join_value(p, &join, load_result_payload(p, result), at);
    jump(p, done);
    mark(p, failed);
    int locals = p->local;
    bind_error(p, error);
    block(p, payload == VT_VOID ? NULL : &join);
    p->local = locals;
    mark(p, done);
    if (payload == VT_VOID) return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
    return join_value(p, join);
}

static VValue channel_member(VParser *p, VValue channel, VToken member) {
    if (cf_str_eq(member.text, CF_STR_LIT("cap"))) return load_field(p, channel, &channel_cap);
    if (cf_str_eq(member.text, CF_STR_LIT("close"))) {
        expect(p, '(', "'(' after channel close");
        expect(p, ')', "')' after channel close");
        lock_word(p, channel);
        store_field(p, channel, &channel_closed, constant(p, VT_BOOL, 1));
        unlock_word(p, channel);
        return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
    }
    const VField *field = cf_str_eq(member.text, CF_STR_LIT("len")) ? &channel_len :
                          cf_str_eq(member.text, CF_STR_LIT("closed")) ? &channel_closed : NULL;
    if (!field) cf_die(member.line, "V: unknown channel member '%.*s'", CF_STR_FMT(member.text));
    lock_word(p, channel);
    VValue value = load_field(p, channel, field);
    unlock_word(p, channel);
    if (field == &channel_len) {
        VValue zero = constant(p, VT_INT, 0);
        VValue buffered = compare(p, CC_GT, load_field(p, channel, &channel_cap), zero);
        value.wire = emit(p, OP_MUX, FLAG_PURE, 0, value.wire, zero.wire, buffered.wire, 0);
    }
    return value;
}

static VValue sort_array(VParser *p, VValue array, int at);
static VValue push_array_items(VParser *p, VValue array, int at);
static VValue trim_array(VParser *p, VValue array, int at);
static VValue ensure_array_capacity(VParser *p, VValue array, int at);

static VValue array_method_binding(VParser *p, VValue array, const char *method, int at) {
    VType target = array_pointer_target(array.type);
    if (target) {
        array.type = target;
        guard_or_panic(p, array.wire, "nil array reference");
    }
    if (array_of(array.type).length || (!target && (!array.writable || !array.array_binding)))
        cf_die(at, "V: %s requires a mutable dynamic array or a reference to one", method);
    if (!target) array.wire = array.array_binding - 1;
    return array;
}

static void branch_if_array_unshared(VParser *p, VValue array, VValue flags, uint32_t unshared) {
    uint32_t shared = label(p);
    uint16_t is_slice = op(p, OP_AND, flags.wire, constant(p, array_flags_type, V_ARRAY_IS_SLICE).wire);
    branch(p, OP_BRNZ, is_slice, shared);
    VValue marker = load_field(p, array, &array_slice_marker);
    branch(p, OP_BRZ, marker.wire, unshared);
    branch(p, OP_BRZ, load_field(p, marker, &array_has_slices).wire, unshared);
    mark(p, shared);
}

static void detach_empty_array(VParser *p, VValue array, VValue flags) {
    VValue nil = constant(p, VT_POINTER, 0);
    VValue zero = constant(p, VT_INT, 0);
    uint32_t keep = (uint32_t)~(V_ARRAY_MANAGED | V_ARRAY_NOSCAN_DATA | V_ARRAY_IS_SLICE);
    flags.wire = op(p, OP_AND, flags.wire, constant(p, array_flags_type, keep).wire);
    init_array_capacity(p, array, nil.wire, zero, zero, constant(p, VT_USIZE, 0), flags);
    store_field(p, array, &array_field_writer, nil);
    store_field(p, array, &array_slice_marker, nil);
}

static VValue clear_array(VParser *p, VValue array, int at) {
    if (!array.writable || !array.array_binding || array_of(array.type).length)
        cf_die(at, "V: clear requires a mutable dynamic array");
    expect(p, ')', "')' after clear");
    array.wire = array.array_binding - 1;
    VValue flags = array_flags(p, array);
    uint32_t finish = label(p);
    branch_if_array_unshared(p, array, flags, finish);
    detach_empty_array(p, array, flags);
    mark(p, finish);
    store_field(p, array, &(VField){.type = VT_INT, .offset = V_ARRAY_LENGTH}, constant(p, VT_INT, 0));
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static VValue free_array(VParser *p, VValue array, int at) {
    if (!p->unsafe) cf_die(at, "V: array.free requires unsafe");
    expect(p, ')', "')' after free");
    array = array_method_binding(p, array, "free", at);
    VValue flags = array_flags(p, array);
    VValue retained = constant(p, array_flags_type, V_ARRAY_IS_SLICE | V_ARRAY_NOFREE);
    uint32_t done = label(p);
    branch(p, OP_BRNZ, op(p, OP_AND, flags.wire, retained.wire), done);
    branch(p, OP_BRZ, array_data(p, array), done);
    /* A header may have aliases. The allocation owner still releases its backing. */
    detach_empty_array(p, array, flags);
    mark(p, done);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static VValue array_flags_member(VParser *p, VValue array) {
    if (kind(p) != '.') return array_flags(p, array);
    VLexer after = p->lex;
    v_advance(&after);
    VToken method = after.token;
    bool has = cf_str_eq(method.text, CF_STR_LIT("has"));
    bool set = cf_str_eq(method.text, CF_STR_LIT("set"));
    bool clear = cf_str_eq(method.text, CF_STR_LIT("clear"));
    if (!has && !set && !clear) return array_flags(p, array);
    p->lex = after;
    v_advance(&p->lex);
    expect(p, '(', "'(' after array flag method");
    VValue bits = coerce(p, array_flags_type, typed_expression(p, 1, array_flags_type), method.line, false);
    expect(p, ')', "')' after array flag");
    if (has) {
        VValue flags = array_flags(p, array);
        flags.wire = op(p, OP_AND, flags.wire, bits.wire);
        return compare(p, CC_EQ, flags, bits);
    }
    if (!array.writable || !array.array_binding)
        cf_die(method.line, "V: changing array flags requires a mutable array");
    array.wire = array.array_binding - 1;
    VValue flags = array_flags(p, array);
    if (clear) bits.wire = op(p, OP_BITNOT, bits.wire, WIRE_NONE);
    flags.wire = op(p, set ? OP_OR : OP_AND, flags.wire, bits.wire);
    store_array_flags(p, array, flags);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static VValue postfix(VParser *p, VValue value, uint32_t first_operand, bool receiving) {
    while (kind(p) == '.' || kind(p) == '[' || (kind(p) == '#' && peek(p) == '[') ||
           kind(p) == '(' || kind(p) == V_AS ||
           (!receiving && kind(p) == V_OR_BLOCK) || (kind(p) == '?' && option_type(value.type)) ||
           (kind(p) == '!' && result_type(value.type))) {
        int at = line(p);
        bool fallback = take(p, V_OR_BLOCK);
        if (fallback || take(p, '!') || take(p, '?')) {
            value = option_type(value.type) ? checked_option(p, value, at, fallback)
                                            : checked_result(p, value, at, fallback);
            continue;
        }
        if (take(p, '(')) {
            value = parse_callback_args(p, value, at);
            continue;
        }
        bool gated = take(p, '#');
        if (take(p, '[')) {
            value = indexed_value(p, value, gated, at);
            continue;
        }
        if (kind(p) == V_AS) {
            VToken cast = expect(p, V_AS, "'as'");
            value = interface_cast(p, value, cast);
            continue;
        }
        v_advance(&p->lex);
        VToken member = expect_member_name(p, "a member name");
        VType target = single_pointer_target(value.type);
        if (underlying(target) == VT_STRING) {
            value = load_field(p, value, &(VField){.type = target});
        } else if (record_type(target)) {
            value.type = target;
            value.writable = false;
        }
        if (underlying(value.type) == VT_STRING && cf_str_eq(member.text, CF_STR_LIT("str"))) {
            value.type = typed_pointer_tag(VT_BYTE, 1, member.line);
            value.string_binding = 0;
            value.string_size = 0;
            value.string_address = 0;
            value.writable = false;
            continue;
        }
        if (channel_type(value.type)) {
            value = channel_member(p, value, member);
            continue;
        }
        int method = -1;
        if (type_application_followed_by(p->lex, '(')) {
            int module = method_module(value.type);
            if (module >= 0) method = specialize_function(p, (uint16_t)module, member, value.type, true);
        }
        if (take(p, '(')) {
            if (interface_type(value.type)) {
                value = parse_interface_method(p, value, member);
                continue;
            }
            if (method < 0 && (byte_pointer(value.type) || underlying(value.type) == VT_C_STRING) &&
                cf_str_eq(member.text, CF_STR_LIT("vstring_with_len"))) {
                value = vstring_with_len(p, value, member.line);
                continue;
            }
            if (method < 0 && underlying(value.type) == VT_BYTE && cf_str_eq(member.text, CF_STR_LIT("is_capital"))) {
                expect(p, ')', "')' after is_capital");
                VValue first = compare(p, CC_GE, value, constant(p, VT_BYTE, 'A'));
                VValue last = compare(p, CC_LE, value, constant(p, VT_BYTE, 'Z'));
                value = (VValue){.type = VT_BOOL, .wire = op(p, OP_AND, first.wire, last.wire)};
                continue;
            }
            if (method < 0 && underlying(value.type) == VT_STRING) {
                if (cf_str_eq(member.text, CF_STR_LIT("free"))) {
                    method = find_method(p, value, member, false);
                    if (method < 0) {
                        value = free_string(p, value, member.line);
                        continue;
                    }
                }
                if (cf_str_eq(member.text, CF_STR_LIT("clone"))) {
                    method = find_method(p, value, member, false);
                    if (method < 0) {
                        value = clone_string(p, value, member.line);
                        continue;
                    }
                }
                VStringSearch search = string_search_method(member.text);
                if (search != V_STRING_NO_SEARCH) {
                    value = search_string(p, value, search, member.line);
                    continue;
                }
                if (cf_str_eq(member.text, CF_STR_LIT("split"))) {
                    value = split_string(p, value, member.line);
                    continue;
                }
                if (cf_str_eq(member.text, CF_STR_LIT("runes"))) {
                    value = string_runes(p, value, member.line);
                    continue;
                }
            }
            if (method < 0 && array_type(value.type) && cf_str_eq(member.text, CF_STR_LIT("sort"))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = sort_array(p, value, member.line);
                    continue;
                }
            }
            if (method < 0 && array_type(value.type) && cf_str_eq(member.text, CF_STR_LIT("push_many"))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = push_array_items(p, value, member.line);
                    continue;
                }
            }
            bool ensure = cf_str_eq(member.text, CF_STR_LIT("ensure_cap"));
            if (method < 0 && (array_type(value.type) || array_pointer_target(value.type)) &&
                (ensure || cf_str_eq(member.text, CF_STR_LIT("free")))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = ensure ? ensure_array_capacity(p, value, member.line) : free_array(p, value, member.line);
                    continue;
                }
            }
            bool clear = cf_str_eq(member.text, CF_STR_LIT("clear"));
            if (method < 0 && array_type(value.type) && (clear || cf_str_eq(member.text, CF_STR_LIT("trim")))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = clear ? clear_array(p, value, member.line) : trim_array(p, value, member.line);
                    continue;
                }
            }
            if (method < 0 && array_type(value.type) && array_of(value.type).element == VT_STRING &&
                cf_str_eq(member.text, CF_STR_LIT("join"))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = join_strings(p, value, member.line);
                    continue;
                }
            }
            if (method < 0 && array_type(value.type) && array_of(value.type).element == VT_RUNE &&
                cf_str_eq(member.text, CF_STR_LIT("string"))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    value = runes_string(p, value, member.line);
                    continue;
                }
            }
            if (method < 0 && (array_type(value.type) || map_type(value.type)) &&
                cf_str_eq(member.text, CF_STR_LIT("clone"))) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    expect(p, ')', "')' after clone");
                    value = transfer_array_value(p, value, p->array_scope);
                    p->array_scope_used = true;
                    continue;
                }
            }
            if (array_type(value.type) && underlying(array_of(value.type).element) == VT_BYTE &&
                cf_str_eq(member.text, CF_STR_LIT("bytestr"))) {
                value = bytestr(p, value, member.line);
                continue;
            }
            bool message = cf_str_eq(member.text, CF_STR_LIT("msg"));
            bool error_code = cf_str_eq(member.text, CF_STR_LIT("code"));
            if (underlying(value.type) == VT_ERROR && (message || error_code)) {
                expect(p, ')', "')' after error method");
                if (message) {
                    VValue absent = constant(p, VT_ERROR, 0);
                    VValue present = compare(p, CC_NE, value, absent);
                    VValue empty = string_constant(p, "");
                    value = (VValue){.type = VT_STRING, .wire = emit(p, OP_MUX, FLAG_PURE, 0,
                        value.wire, empty.wire, present.wire, 0)};
                } else {
                    value = constant(p, VT_INT, 0);
                }
                continue;
            }
            if (method < 0 && (message || error_code) &&
                embeds_error(value.type) &&
                find_function(p, record_of(value.type)->module, member.text, value.type) < 0) {
                expect(p, ')', "')' after Error method");
                value = message ? string_constant(p, "") : constant(p, VT_INT, 0);
                continue;
            }
            if (method < 0 && record_type(value.type)) {
                method = find_method(p, value, member, false);
                if (method < 0) {
                    VField field;
                    const VRecord *owner = select_field(record_of(value.type), member, &field);
                    if (owner && callback_type(field.type)) {
                        check_field_access(p, owner, &field, member.line);
                        value = parse_callback_args(p, load_field(p, value, &field), member.line);
                        continue;
                    }
                }
            }
            if (method < 0) method = find_method(p, value, member, true);
            value = parse_function_args(p, method, &value);
            if (functions[method].inactive) g_cf.node_count = first_operand;
        } else if (array_type(value.type) && cf_str_eq(member.text, CF_STR_LIT("flags"))) {
            value = array_flags_member(p, value);
        } else if (array_type(value.type) && cf_str_eq(member.text, CF_STR_LIT("cap"))) {
            value = array_capacity(p, value);
        } else if (array_type(value.type) && cf_str_eq(member.text, CF_STR_LIT("data"))) {
            VValue data = {.type = VT_POINTER, .wire = array_data(p, value)};
            if (underlying(array_of(value.type).element) == VT_BYTE)
                data.buffer_capacity = array_capacity(p, value).wire + 1;
            value = data;
        } else if ((array_type(value.type) || underlying(value.type) == VT_ARRAY_VIEW) &&
                   cf_str_eq(member.text, CF_STR_LIT("offset"))) {
            value = load_field(p, value, &array_offset_field);
            guard_or_panic(p, compare(p, CC_LE, value, constant(p, VT_USIZE, INT32_MAX)).wire,
                           "array offset does not fit int");
            value.type = VT_INT;
        } else if (map_type(value.type) && cf_str_eq(member.text, CF_STR_LIT("len"))) {
            value = collection_length(p, value, member.line);
        } else if (record_type(value.type)) {
            const VRecord *record = record_of(value.type);
            VField field;
            const VRecord *owner = select_field(record, member, &field);
            if (!owner) cf_die(member.line, "V: unknown field '%.*s' of '%s'", CF_STR_FMT(member.text), record->name);
            check_field_access(p, owner, &field, member.line);
            if (owner->is_union && !p->unsafe) {
                warning_prefix(p, member.line);
                fputs("reading a union field requires unsafe\n", stderr);
            }
            value = load_field(p, value, &field);
            if (underlying(value.type) == VT_STRING) value.string_binding = V_STRING_MEMBER;
        } else {
            if (!cf_str_eq(member.text, CF_STR_LIT("len"))) cf_die(member.line, "V: unsupported member");
            value = collection_length(p, value, member.line);
        }
    }
    return value;
}

static VValue prefix(VParser *p) {
    VToken tok = token(p);
    uint32_t start = g_cf.node_count;
    if (tok.kind == '&' && peek(p) == '[') {
        VType pointer = parse_type(p);
        VType target = array_pointer_target(pointer);
        expect(p, '(', "'(' after array pointer type");
        VValue value = expression(p, 1);
        expect(p, ')', "')' after array pointer operand");
        VType array = array_type(value.type) ? value.type : array_pointer_target(value.type);
        if (!array || underlying(array) != underlying(target))
            cf_die(tok.line, "V: array pointer conversion requires an array with the same type");
        if (array_type(value.type) && value.array_binding) value.wire = value.array_binding - 1;
        value.type = pointer;
        value.writable = false;
        return postfix(p, value, start, false);
    }
    if (take(p, '&')) {
        if (kind(p) == V_NAME && builtin_type(token(p)) == VT_BYTE && peek(p) == '(') {
            v_advance(&p->lex);
            expect(p, '(', "'(' after byte pointer type");
            VValue pointer = expression(p, 1);
            expect(p, ')', "')' after byte pointer operand");
            if (!c_pointer(pointer.type)) cf_die(tok.line, "V: byte pointer conversion requires a pointer");
            pointer.type = typed_pointer_tag(VT_BYTE, 1, tok.line);
            pointer.writable = false;
            return postfix(p, pointer, start, false);
        }
        return variable_address(p, tok.line);
    }
    if (take(p, '*')) {
        VValue address = prefix(p);
        VType target = single_pointer_target(address.type);
        if (option_type(target)) return record_at(p, address, target, 0);
        if (underlying(target) == VT_STRING) return load_field(p, address, &(VField){.type = target});
        if (array_type(target)) {
            uint16_t valid = compare(p, CC_NE, address, constant(p, VT_POINTER, 0)).wire;
            guard_or_panic(p, valid, "cannot dereference a nil array reference");
            return snapshot_array(p, record_at(p, address, underlying(target), 0));
        }
        if (address.borrowed_array && array_type(address.type))
            return record_at(p, address, underlying(address.type), 0);
        cf_die(tok.line, "V: dereferencing requires an array, string, or option reference");
    }
    if (take(p, '!') || take(p, '-') || take(p, '~')) {
        if (tok.kind == '-' && kind(p) == V_INTEGER) {
            VToken number = expect(p, V_INTEGER, "an integer");
            return constant(p, VT_INT, integer_literal(number, true));
        }
        if (tok.kind == '-' && kind(p) == V_FLOAT) {
            VToken number = expect(p, V_FLOAT, "a float");
            return float_constant(p, VT_F64, -float_literal(number));
        }
        VValue arg = expression(p, 6);
        if (tok.kind == '!') {
            require_type(tok.line, VT_BOOL, arg);
            return (VValue){.type = VT_BOOL, .wire = emit(p, OP_LNOT, FLAG_PURE | FLAG_BOOL, 0,
                                                         arg.wire, WIRE_NONE, WIRE_NONE, 0)};
        }
        if (tok.kind == '-' && floating(arg.type)) return float_op(p, OP_FNEG, arg, WIRE_NONE);
        if (arg.type != VT_I64) require_type(tok.line, VT_INT, arg);
        uint16_t wire = op(p, tok.kind == '-' ? OP_NEG : OP_BITNOT, arg.wire, WIRE_NONE);
        return normalize_register(p, (VValue){.type = arg.type, .wire = wire});
    }
    if (take(p, V_ARROW)) {
        VValue channel = postfix(p, operand(p), start, true);
        bool optional = kind(p) == V_OR_BLOCK || kind(p) == '?';
        return postfix(p, receive_channel(p, channel, optional, tok.line), start, false);
    }
    return postfix(p, operand(p), start, false);
}

static VValue array_equality(VParser *p, VValue lhs, VValue rhs, int at) {
    require_type(at, lhs.type, rhs);
    enter(p);
    VType element = array_of(lhs.type).element;
    VValue length = array_length(p, lhs), other_length = array_length(p, rhs);
    uint16_t result = typed_slot(p, VT_BOOL);
    uint32_t done = label(p);
    VValue no = constant(p, VT_BOOL, 0), yes = constant(p, VT_BOOL, 1);
    write_slot(p, result, no);
    branch(p, OP_BRNZ, compare(p, CC_NE, length, other_length).wire, done);
    write_slot(p, result, yes);
    branch(p, OP_BRZ, length.wire, done);
    if (integer_width(underlying(element)) || underlying(element) == VT_BOOL) {
        /* Integer elements have one stored representation for each value. */
        VValue stride = constant(p, VT_USIZE, element_stride(element));
        VValue args[] = {
            {.type = VT_POINTER, .wire = array_data(p, lhs)},
            {.type = VT_POINTER, .wire = array_data(p, rhs)},
            {.type = VT_USIZE, .wire = op(p, OP_MUL, length.wire, stride.wire)},
        };
        VValue order = native_call(p, "memcmp", VT_INT, args, 3, 3);
        write_slot(p, result, compare(p, CC_EQ, order, constant(p, VT_INT, 0)));
    } else {
        uint16_t cursor = typed_slot(p, VT_INT);
        uint32_t compare_next = label(p), different = label(p);
        write_slot(p, cursor, constant(p, VT_INT, 0));
        mark(p, compare_next);
        VValue index = read_slot(p, VT_INT, cursor);
        branch(p, OP_BRNZ, compare(p, CC_GE, index, length).wire, done);
        VValue a = load_element(p, lhs, index), b = load_element(p, rhs, index), equal;
        if (array_type(element)) {
            equal = array_equality(p, a, b, at);
        } else {
            VToken op = {CF_STR_LIT("=="), V_EQ, at};
            int method = find_comparison_method(p, a, op);
            if (method >= 0) equal = invoke_comparison_method(p, method, op, a, b);
            else if (record_type(element))
                cf_die(at, "V: comparing arrays of %s requires an equality method", type_name(element));
            else equal = compare(p, CC_EQ, a, b);
        }
        branch(p, OP_BRZ, equal.wire, different);
        write_slot(p, cursor, int_op(p, OP_ADD, index, constant(p, VT_INT, 1)));
        jump(p, compare_next);
        mark(p, different);
        write_slot(p, result, no);
    }
    mark(p, done);
    p->depth--;
    return read_slot(p, VT_BOOL, result);
}

static VValue expression(VParser *p, int min_prec) {
    enter(p);
    VValue lhs = prefix(p);
    for (int prec; (prec = precedence(kind(p))) >= min_prec;) {
        VToken tok = token(p);
        v_advance(&p->lex);
        if (tok.kind == V_ARROW) {
            if (!channel_type(lhs.type)) cf_die(tok.line, "V: send requires a channel");
            VType element = channel_of(lhs.type)->element;
            if (borrows_array(element)) cf_die(tok.line, "V: channels cannot retain borrowed array values");
            VValue item = coerce(p, element, typed_expression(p, 1, element), tok.line, false);
            send_channel(p, lhs, item);
            lhs = (VValue){.type = VT_VOID, .wire = WIRE_NONE};
            continue;
        }
        if (tok.kind == V_IS || tok.kind == V_NOT_IS) {
            VType target = parse_type(p);
            lhs = interface_test(p, lhs, target, tok);
            continue;
        }
        if (tok.kind == V_AND || tok.kind == V_OR) {
            require_type(tok.line, VT_BOOL, lhs);
            uint16_t result = slot(p);
            uint32_t end = label(p);
            write_slot(p, result, lhs);
            branch(p, tok.kind == V_AND ? OP_BRZ : OP_BRNZ, lhs.wire, end);
            VValue rhs = expression(p, prec + 1);
            require_type(tok.line, VT_BOOL, rhs);
            write_slot(p, result, rhs);
            mark(p, end);
            lhs = read_slot(p, VT_BOOL, result);
            continue;
        }
        bool reference_comparison = prec == 3 && record_type(single_pointer_target(lhs.type));
        int comparison_method = prec == 3 && !reference_comparison ? find_comparison_method(p, lhs, tok) : -1;
        if (comparison_method >= 0 && !functions[comparison_method].borrow_receiver &&
            record_type(lhs.type) && lhs.writable)
            lhs = snapshot_record(p, lhs);
        VValue rhs = enum_type(lhs.type) ? typed_expression(p, prec + 1, lhs.type) : expression(p, prec + 1);
        if (reference_comparison &&
            underlying(comparison_operand_type(lhs.type)) == underlying(comparison_operand_type(rhs.type)))
            comparison_method = find_comparison_method(p, lhs, tok);
        if (comparison_method >= 0) {
            lhs = invoke_comparison_method(p, comparison_method, tok, lhs, rhs);
        } else if (array_type(lhs.type) && (tok.kind == V_EQ || tok.kind == V_NE)) {
            lhs = array_equality(p, lhs, rhs, tok.line);
            if (tok.kind == V_NE) lhs.wire = op(p, OP_LNOT, lhs.wire, WIRE_NONE);
        } else if (tok.kind == V_IN || tok.kind == V_NOT_IN) {
            if (map_type(rhs.type)) rhs = load_field(p, rhs, &record_of(rhs.type)->fields[0]);
            if (!array_type(rhs.type) || array_type(array_of(rhs.type).element) ||
                record_type(array_of(rhs.type).element))
                cf_die(tok.line, "V: membership requires an array with scalar elements");
            lhs = coerce(p, array_of(rhs.type).element, lhs, tok.line, false);
            VValue index = array_index_of(p, lhs, rhs);
            lhs = compare(p, tok.kind == V_NOT_IN ? CC_LT : CC_GE, index, constant(p, VT_INT, 0));
        } else if (tok.kind == '+' && underlying(lhs.type) == VT_STRING && underlying(rhs.type) == VT_STRING) {
            lhs = concatenate_strings(p, lhs, rhs, tok.line);
        } else if ((tok.kind == '+' || tok.kind == '-') && byte_pointer(lhs.type)) {
            lhs = offset_byte_pointer(p, lhs, rhs, arith_op(tok.kind), tok.line);
        } else if (prec == 3) {
            if (lhs.type == VT_NONE || rhs.type == VT_NONE) {
                VValue option = lhs.type == VT_NONE ? rhs : lhs;
                if (tok.kind != V_EQ && tok.kind != V_NE)
                    cf_die(tok.line, "V: none can only be used in an equality comparison");
                if (option_type(option.type)) {
                    VValue tag = load_field(p, option, &sum_tag_field);
                    lhs = compare(p, comparison(tok.kind), tag, constant(p, VT_INT, 0));
                } else if (underlying(option.type) == VT_ERROR) {
                    lhs = compare(p, comparison(tok.kind), option, constant(p, VT_ERROR, 0));
                } else {
                    cf_die(tok.line, "V: none requires an option or IError for comparison");
                }
                continue;
            }
            if (tok.kind == V_EQ || tok.kind == V_NE) {
                if (c_pointer(lhs.type) && is_int_zero(rhs)) rhs.type = VT_NIL;
                if (c_pointer(rhs.type) && is_int_zero(lhs)) lhs.type = VT_NIL;
            }
            if (lhs.type == VT_USIZE || rhs.type == VT_USIZE) {
                lhs = coerce(p, VT_USIZE, lhs, tok.line, false);
                rhs = coerce(p, VT_USIZE, rhs, tok.line, false);
            } else if ((lhs.type == VT_I64 || rhs.type == VT_I64) &&
                       !floating(lhs.type) && !floating(rhs.type)) {
                lhs = coerce(p, VT_I64, lhs, tok.line, false);
                rhs = coerce(p, VT_I64, rhs, tok.line, false);
            } else if (c_pointer(lhs.type) && c_pointer(rhs.type) && lhs.type != rhs.type) {
                lhs = coerce(p, VT_POINTER, lhs, tok.line, false);
                rhs = coerce(p, VT_POINTER, rhs, tok.line, false);
            }
            if (floating(lhs.type) || floating(rhs.type)) {
                VType type = numeric_width(lhs, rhs);
                lhs = coerce(p, type, lhs, tok.line, false);
                rhs = coerce(p, type, rhs, tok.line, false);
            }
            if (narrow_integer(lhs.type) && rhs.type == VT_INT)
                lhs = coerce(p, VT_INT, lhs, tok.line, false);
            if (lhs.type == VT_INT && narrow_integer(rhs.type))
                rhs = coerce(p, VT_INT, rhs, tok.line, false);
            if (lhs.type == VT_RUNE && (rhs.type == VT_INT || rhs.type == VT_BYTE || rhs.type == VT_U16))
                rhs = coerce(p, VT_RUNE, rhs, tok.line, false);
            if ((lhs.type == VT_INT || lhs.type == VT_BYTE || lhs.type == VT_U16) && rhs.type == VT_RUNE)
                lhs = coerce(p, VT_RUNE, lhs, tok.line, false);
            require_type(tok.line, lhs.type, rhs);
            if (lhs.type == VT_VOID || array_type(lhs.type) || record_type(lhs.type) ||
                ((lhs.type == VT_BOOL || c_pointer(lhs.type)) && tok.kind != V_EQ && tok.kind != V_NE))
                cf_die(tok.line, "V: unsupported comparison of %s", type_name(lhs.type));
            lhs = compare(p, comparison(tok.kind), lhs, rhs);
        } else if (record_type(lhs.type) && (tok.kind == '+' || tok.kind == '-')) {
            int method = find_method(p, lhs, tok, true);
            VValue args[] = {lhs, coerce(p, functions[method].params[1], rhs, tok.line, false)};
            lhs = invoke_function(p, method, args, tok.line);
        } else {
            bool shift = tok.kind == V_SHL || tok.kind == V_SHR || tok.kind == V_USHR;
            VType type = shift && integer_width(lhs.type) ? lhs.type : numeric_width(lhs, rhs);
            lhs = coerce(p, type, lhs, tok.line, false);
            if (!shift || !integer_width(rhs.type))
                rhs = coerce(p, type, rhs, tok.line, false);
            lhs = numeric_op(p, arith_op(tok.kind), lhs, rhs, tok.line);
        }
    }
    p->depth--;
    return lhs;
}

static bool skip_group(VLexer *lex, int open, int close) {
    unsigned depth = 1;
    v_advance(lex);
    while (depth) {
        if (!lex->token.kind) return false;
        if (lex->token.kind == open) depth++;
        if (lex->token.kind == close) depth--;
        v_advance(lex);
    }
    return true;
}

static void check_sort_order(VLexer lex, int at) {
    while (lex.token.kind == '(') {
        VLexer after = lex;
        if (!skip_group(&after, '(', ')') || after.token.kind != ')') break;
        v_advance(&lex);
    }
    bool comparison = false;
    int depth = 0, previous = 0;
    unsigned operands[2] = {0};
    for (int kind; (kind = lex.token.kind) && (depth || kind != ')');) {
        if (kind == '(' || kind == '[' || kind == '{') {
            depth++;
        } else if (kind == ')' || kind == ']' || kind == '}') {
            if (!depth) break;
            depth--;
        } else if (kind == V_NAME && previous != '.') {
            if (cf_str_eq(lex.token.text, CF_STR_LIT("a"))) operands[comparison] |= 1;
            if (cf_str_eq(lex.token.text, CF_STR_LIT("b"))) operands[comparison] |= 2;
        } else if (!depth) {
            int prec = precedence(kind);
            if (prec && prec <= 3) {
                if (comparison || (kind != '<' && kind != '>'))
                    cf_die(at, "V: sort requires a '<' or '>' comparison");
                comparison = true;
            }
        }
        previous = kind;
        v_advance(&lex);
    }
    if (!comparison) cf_die(at, "V: sort requires a '<' or '>' comparison");
    if (!operands[0] || !operands[1] || (operands[0] & operands[1]))
        cf_die(at, "V: sort must compare 'a' and 'b'");
}

static VValue sort_before(VParser *p, VValue a, VValue b, int at) {
    if (!take(p, ')')) {
        check_sort_order(p->lex, at);
        int saved = p->local;
        p->local = -1;
        store_local(p, (VToken){CF_STR_LIT("a"), V_NAME, at}, false, a);
        store_local(p, (VToken){CF_STR_LIT("b"), V_NAME, at}, false, b);
        VValue ordered = expression(p, 1);
        expect(p, ')', "')' after sort comparison");
        require_type(at, VT_BOOL, ordered);
        p->local = saved;
        return ordered;
    }
    VToken less = {CF_STR_LIT("<"), '<', at};
    int method = find_comparison_method(p, a, less);
    if (method >= 0) return invoke_comparison_method(p, method, less, a, b);
    VType type = underlying(a.type);
    if (type != VT_STRING && !integer_width(type) && !floating(type))
        cf_die(at, "V: sorting '%s' requires a comparison", type_name(a.type));
    VValue ordered = compare(p, CC_LT, a, b);
    if (floating(type)) {
        VValue a_nan = compare(p, CC_NE, a, a), b_nan = compare(p, CC_NE, b, b);
        uint16_t finite_first = op(p, OP_AND, op(p, OP_LNOT, a_nan.wire, WIRE_NONE), b_nan.wire);
        ordered.wire = op(p, OP_OR, ordered.wire, finite_first);
    }
    return ordered;
}

static VValue sort_run_end(VParser *p, VValue start, VValue width, VValue count) {
    VValue end = int_op(p, OP_ADD, start, width);
    VValue in_range = compare(p, CC_LT, end, count);
    end.wire = emit(p, OP_MUX, FLAG_PURE, 0, end.wire, count.wire, in_range.wire, 0);
    return end;
}

static VValue sort_array(VParser *p, VValue array, int at) {
    if (!array.writable) cf_die(at, "V: sort requires a mutable array");
    VType element = array_of(array.type).element;
    VValue length = array_length(p, array), count = length;
    count.type = VT_I64;
    VValue one = constant(p, VT_I64, 1), zero = constant(p, VT_I64, 0);
    uint32_t pass = label(p), run = label(p), merge = label(p), copy = label(p), done = label(p);
    branch(p, OP_BRNZ, compare(p, CC_LE, count, one).wire, done);
    VValue scratch = allocate_array(p, array.type, length, length, p->array_scope);
    p->array_scope_used = true;
    uint16_t width_slot = typed_slot(p, VT_I64), out_slot = typed_slot(p, VT_I64);
    uint16_t left_slot = typed_slot(p, VT_I64), right_slot = typed_slot(p, VT_I64);
    uint16_t selected = typed_slot(p, VT_I64);
    write_slot(p, width_slot, one);
    mark(p, pass);
    VValue width = read_slot(p, VT_I64, width_slot);
    write_slot(p, out_slot, zero);
    mark(p, run);
    VValue start = read_slot(p, VT_I64, out_slot);
    branch(p, OP_BRNZ, compare(p, CC_GE, start, count).wire, copy);
    VValue middle = sort_run_end(p, start, width, count);
    VValue end = sort_run_end(p, middle, width, count);
    write_slot(p, left_slot, start);
    write_slot(p, right_slot, middle);

    /* Merge adjacent runs. Choose the left run when their elements tie. */
    mark(p, merge);
    VValue out = read_slot(p, VT_I64, out_slot);
    branch(p, OP_BRNZ, compare(p, CC_GE, out, end).wire, run);
    VValue left = read_slot(p, VT_I64, left_slot), right = read_slot(p, VT_I64, right_slot);
    uint32_t use_left = label(p), use_right = label(p), store = label(p);
    branch(p, OP_BRNZ, compare(p, CC_EQ, left, middle).wire, use_right);
    branch(p, OP_BRNZ, compare(p, CC_EQ, right, end).wire, use_left);
    VValue a = load_element(p, array, right), b = load_element(p, array, left);
    VValue before = sort_before(p, a, b, at);
    branch(p, OP_BRNZ, before.wire, use_right);
    mark(p, use_left);
    write_slot(p, selected, left);
    write_slot(p, left_slot, int_op(p, OP_ADD, left, one));
    jump(p, store);
    mark(p, use_right);
    write_slot(p, selected, right);
    write_slot(p, right_slot, int_op(p, OP_ADD, right, one));
    mark(p, store);
    VValue item = load_element(p, array, read_slot(p, VT_I64, selected));
    store_field(p, element_address(p, scratch, out), &(VField){.type = element}, item);
    write_slot(p, out_slot, int_op(p, OP_ADD, out, one));
    jump(p, merge);

    mark(p, copy);
    VValue stride = constant(p, VT_USIZE, element_stride(element));
    VValue args[] = {
        {.type = VT_POINTER, .wire = array_data(p, array)},
        {.type = VT_POINTER, .wire = array_data(p, scratch)},
        {.type = VT_USIZE, .wire = op(p, OP_MUL, count.wire, stride.wire)},
    };
    native_call(p, "memcpy", VT_POINTER, args, 3, 3);
    VValue next = int_op(p, OP_ADD, width, width);
    write_slot(p, width_slot, next);
    branch(p, OP_BRNZ, compare(p, CC_LT, next, count).wire, pass);
    mark(p, done);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static bool assignment_path(VLexer *lex) {
    while (lex->token.kind == '.' || lex->token.kind == '[') {
        if (lex->token.kind == '.') {
            v_advance(lex);
            if (lex->token.kind != V_NAME) return false;
            v_advance(lex);
        } else if (!skip_group(lex, '[', ']')) return false;
    }
    return true;
}

static VType assignment_target_type(const VParser *p, VToken name, VLexer path) {
    int local = find_local(p, name.text);
    const VGlobal *global = local < 0 ? find_global(current_module(p), name.text) : NULL;
    VType type = local >= 0 ? p->locals[local].type : global ? global->type : VT_VOID;
    /* Resolve the type without evaluating any index expressions. */
    while (path.token.kind == '.' || path.token.kind == '[') {
        if (path.token.kind == '[') {
            if (!array_type(type) || !skip_group(&path, '[', ']')) return VT_VOID;
            type = array_of(type).element;
        } else {
            VField field;
            v_advance(&path);
            if (!record_type(type) || !select_field(record_of(type), path.token, &field)) return VT_VOID;
            type = field.type;
            v_advance(&path);
        }
    }
    return type;
}

static bool array_append_start(const VParser *p) {
    if (kind(p) != V_NAME) return false;
    VLexer after = p->lex;
    v_advance(&after);
    if (after.token.kind != '.' && after.token.kind != V_SHL) return false;
    int local = find_local(p, token(p).text);
    const VGlobal *global = local < 0 && after.token.kind == V_SHL ? find_global(current_module(p), token(p).text) : NULL;
    VType type = local >= 0 ? p->locals[local].type : global ? global->type : VT_VOID;
    while (after.token.kind == '.' && record_type(type)) {
        v_advance(&after);
        VField field;
        if (after.token.kind != V_NAME || !select_field(record_of(type), after.token, &field)) return false;
        type = field.type;
        v_advance(&after);
    }
    return after.token.kind == V_SHL && array_type(type);
}

static bool assignment_start(const VParser *p) {
    if (kind(p) == V_MUT || array_append_start(p)) return true;
    VLexer after = p->lex;
    if (kind(p) == '*') {
        v_advance(&after);
        if (after.token.kind == V_NAME) v_advance(&after);
        else if (after.token.kind != '(') return false;
        while (assignment_path(&after)) {
            if (after.token.kind != '(') return after.token.kind == '=';
            if (!skip_group(&after, '(', ')')) break;
        }
        return false;
    }
    if (kind(p) != V_NAME) return false;
    v_advance(&after);
    if (!assignment_path(&after)) return false;
    int next = after.token.kind;
    return next == ',' || next == V_DECLARE || next == '=' || next == V_INC || next == V_DEC ||
           (next >= V_ADD_ASSIGN && next <= V_USHR_ASSIGN);
}

static VValue grown_array_capacity(VParser *p, VValue capacity) {
    VValue growth = int_op(p, OP_ADD, int_op(p, OP_ADD, capacity, capacity), constant(p, VT_INT, 4));
    VValue saturate = compare(p, CC_GT, capacity, constant(p, VT_INT, (INT32_MAX - 4) / 2));
    VValue limit = constant(p, VT_INT, INT32_MAX);
    growth.wire = emit(p, OP_MUX, FLAG_PURE, 0, limit.wire, growth.wire, saturate.wire, 0);
    return growth;
}

static VValue copy_array_storage(VParser *p, VValue source, VValue length, VValue capacity, VValue owner) {
    VValue replacement = allocate_array(p, source.type, length, capacity, owner);
    uint32_t done = label(p);
    branch(p, OP_BRZ, length.wire, done);
    VValue stride = constant(p, VT_USIZE, element_stride(array_of(source.type).element));
    VValue args[] = {
        {.type = VT_POINTER, .wire = array_data(p, replacement)},
        {.type = VT_POINTER, .wire = array_data(p, source)},
        {.type = VT_USIZE, .wire = op(p, OP_MUL, length.wire, stride.wire)},
    };
    native_call(p, "memcpy", VT_POINTER, args, 3, 3);
    mark(p, done);
    return replacement;
}

static void replace_array_storage(VParser *p, VValue array, VValue length, VValue capacity, VValue owner, VValue flags) {
    /* Earlier views keep the old backing until its allocation owner exits. */
    VValue replacement = copy_array_storage(p, array, length, capacity, owner);
    init_array_capacity(p, array, array_data(p, replacement), length, capacity, constant(p, VT_USIZE, 0), flags);
    share_array_slice_marker(p, array, replacement);
}

static void reserve_array_append(VParser *p, VValue array, VValue length, VValue next, VValue owner, uint16_t owns_data) {
    VValue capacity = array_capacity(p, array);
    uint32_t insert = label(p);
    VValue space = compare(p, CC_LE, next, capacity);
    /* A binding can reuse spare capacity only after it has its own backing. */
    uint16_t reuse = owns_data == WIRE_NONE ? space.wire : op(p, OP_AND, space.wire, owns_data);
    branch(p, OP_BRNZ, reuse, insert);
    VValue flags = owned_array_flags(p, array);
    uint16_t nogrow = op(p, OP_AND, flags.wire, constant(p, array_flags_type, V_ARRAY_NOGROW).wire);
    uint16_t can_grow = compare(p, CC_EQ, (VValue){.type = array_flags_type, .wire = nogrow},
                                 constant(p, array_flags_type, 0)).wire;
    guard_or_panic(p, op(p, OP_OR, space.wire, can_grow), "array cannot grow");
    VValue growth = grown_array_capacity(p, capacity);
    VValue sufficient = compare(p, CC_GE, growth, next);
    growth.wire = emit(p, OP_MUX, FLAG_PURE, 0, growth.wire, next.wire, sufficient.wire, 0);
    growth.wire = emit(p, OP_MUX, FLAG_PURE, 0, capacity.wire, growth.wire, space.wire, 0);
    replace_array_storage(p, array, length, growth, owner, flags);
    mark(p, insert);
    if (owns_data != WIRE_NONE) store_field(p, array, &array_field_writer, array);
}

static void append_array_range(VParser *p, VValue array, VValue source, VValue count, VValue owner, uint16_t owns_data) {
    uint32_t done = label(p);
    branch(p, OP_BRZ, count.wire, done);
    VType element = array_of(array.type).element;
    VValue length = array_length(p, array);
    VValue room = int_op(p, OP_SUB, constant(p, VT_INT, INT32_MAX), length);
    guard_or_panic(p, compare(p, CC_LE, count, room).wire, "array is too large");
    VValue next = int_op(p, OP_ADD, length, count);
    reserve_array_append(p, array, length, next, owner, owns_data);
    VValue stride = constant(p, VT_USIZE, element_stride(element));
    VValue args[] = {
        element_address(p, array, length),
        source,
        {.type = VT_USIZE, .wire = op(p, OP_MUL, count.wire, stride.wire)},
    };
    native_call(p, "memmove", VT_POINTER, args, 3, 3);
    if (borrows_array(element)) {
        /* Copy the range first so an overlapping source survives element transfers. */
        uint16_t counter = typed_slot(p, VT_INT);
        uint32_t loop = label(p), finish = label(p);
        write_slot(p, counter, length);
        mark(p, loop);
        VValue index = read_slot(p, VT_INT, counter);
        branch(p, OP_BRNZ, compare(p, CC_GE, index, next).wire, finish);
        VValue address = element_address(p, array, index);
        VField field = {.type = element};
        VValue item = transfer_array_value(p, load_field(p, address, &field), owner);
        store_field(p, address, &field, item);
        write_slot(p, counter, int_op(p, OP_ADD, index, constant(p, VT_INT, 1)));
        jump(p, loop);
        mark(p, finish);
    }
    store_field(p, array, &(VField){.type = VT_INT, .offset = V_ARRAY_LENGTH}, next);
    mark(p, done);
}

static void append_array(VParser *p, VValue array, VValue item, VValue owner, uint16_t owns_data, int at) {
    VType element = array_of(array.type).element;
    if (array_type(item.type) && !array_of(item.type).length &&
        underlying(array_of(item.type).element) == underlying(element)) {
        VValue data = {.type = VT_POINTER, .wire = array_data(p, item)};
        append_array_range(p, array, data, array_length(p, item), owner, owns_data);
        return;
    }
    item = coerce(p, element, item, at, false);
    if (borrows_array(element)) item = transfer_array_value(p, item, owner);
    VValue length = array_length(p, array);
    VValue limit = constant(p, VT_INT, INT32_MAX);
    guard_or_panic(p, compare(p, CC_LT, length, limit).wire, "array is too large");
    VValue next = int_op(p, OP_ADD, length, constant(p, VT_INT, 1));
    reserve_array_append(p, array, length, next, owner, owns_data);
    store_field(p, element_address(p, array, length), &(VField){.type = element}, item);
    store_field(p, array, &(VField){.type = VT_INT, .offset = V_ARRAY_LENGTH}, next);
}

static VValue map_allocation_owner(VParser *p, VValue map) {
    VValue owner = load_field(p, map, &map_owner_field);
    /* Maps can borrow storage owned by a caller or the whole application. */
    owner.shared_owner = true;
    return owner;
}

static VValue array_binding_owner(VParser *p, VValue binding) {
    VValue owner = load_field(p, binding, &array_field_owner);
    guard_or_panic(p, owner.wire, "array mutation requires an allocation owner");
    owner.shared_owner = true;
    return owner;
}

static VValue ensure_array_capacity(VParser *p, VValue array, int at) {
    VValue required = coerce(p, VT_INT, typed_expression(p, 1, VT_INT), at, false);
    expect(p, ')', "')' after ensure_cap");

    array = array_method_binding(p, array, "ensure_cap", at);
    VValue capacity = array_capacity(p, array);
    uint32_t done = label(p);
    branch(p, OP_BRNZ, compare(p, CC_LE, required, capacity).wire, done);
    VValue flags = owned_array_flags(p, array);
    uint16_t nogrow = op(p, OP_AND, flags.wire, constant(p, array_flags_type, V_ARRAY_NOGROW).wire);
    guard_or_panic(p, op(p, OP_LNOT, nogrow, WIRE_NONE), "array cannot grow");

    uint32_t double_capacity = label(p), grow = label(p);
    uint16_t capacity_slot = typed_slot(p, VT_I64);
    VValue two = constant(p, VT_I64, 2);
    capacity.type = VT_I64;
    capacity.wire = emit(p, OP_MUX, FLAG_PURE, 0, capacity.wire, two.wire, capacity.wire, 0);
    write_slot(p, capacity_slot, capacity);
    mark(p, double_capacity);
    capacity = read_slot(p, VT_I64, capacity_slot);
    branch(p, OP_BRNZ, compare(p, CC_GE, capacity, required).wire, grow);
    write_slot(p, capacity_slot, int_op(p, OP_ADD, capacity, capacity));
    jump(p, double_capacity);
    mark(p, grow);
    VValue maximum = constant(p, VT_I64, INT32_MAX);
    uint16_t too_large = compare(p, CC_GT, capacity, maximum).wire;
    capacity.wire = emit(p, OP_MUX, FLAG_PURE, 0, maximum.wire, capacity.wire, too_large, 0);
    capacity.type = VT_INT;
    replace_array_storage(p, array, array_length(p, array), capacity, array_binding_owner(p, array), flags);
    store_field(p, array, &array_field_writer, array);
    mark(p, done);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static VValue trim_array(VParser *p, VValue array, int at) {
    if (!array.writable || !array.array_binding || array_of(array.type).length)
        cf_die(at, "V: trim requires a mutable dynamic array");
    VValue size = coerce(p, VT_INT, typed_expression(p, 1, VT_INT), at, false);
    expect(p, ')', "')' after trim");
    VValue zero = constant(p, VT_INT, 0);
    guard_or_panic(p, compare(p, CC_GE, size, zero).wire, "negative array trim length");
    array.wire = array.array_binding - 1;
    uint32_t done = label(p), empty = label(p), unshared = label(p);
    branch(p, OP_BRNZ, compare(p, CC_GE, size, array_length(p, array)).wire, done);
    VValue flags = array_flags(p, array);
    branch_if_array_unshared(p, array, flags, unshared);
    branch(p, OP_BRZ, size.wire, empty);
    VValue owner = array_binding_owner(p, array);
    replace_array_storage(p, array, size, size, owner, owned_array_flags(p, array));
    store_field(p, array, &array_field_writer, array);
    jump(p, done);
    mark(p, empty);
    detach_empty_array(p, array, flags);
    jump(p, done);
    mark(p, unshared);
    store_field(p, array, &(VField){.type = VT_INT, .offset = V_ARRAY_LENGTH}, size);
    mark(p, done);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static void replace_array_binding(VParser *p, VValue binding, VValue value) {
    VValue owner = array_binding_owner(p, binding);
    store_array_binding(p, binding, transfer_array_value(p, value, owner), owner);
}

static void copy_array_descriptor(VParser *p, VValue to, VType to_type, VValue from, VType from_type, VValue size, int at) {
    VValue descriptor_size = constant(p, VT_INT, V_ARRAY_DESCRIPTOR_SIZE);
    guard_or_panic(p, compare(p, CC_EQ, size, descriptor_size).wire, "array header copy requires the full descriptor");
    VValue from_owner = load_field(p, from, &array_field_owner);
    if (to_type == VT_ARRAY_VIEW) {
        copy_bytes(p, to, from, V_ARRAY_DESCRIPTOR_SIZE);
        init_array_owner(p, to, from_owner);
        share_array_slice_marker(p, to, from);
        return;
    }
    VType element = array_of(to_type).element;
    if (from_type != VT_ARRAY_VIEW && underlying(array_of(from_type).element) != underlying(element))
        cf_die(at, "V: array header copy requires matching element types");
    uint32_t done = label(p), bind = label(p);
    branch(p, OP_BRNZ, compare(p, CC_EQ, to, from).wire, done);
    to.type = from.type = to_type;
    if (from_type == VT_ARRAY_VIEW) {
        VValue stride = load_field(p, from, &array_element_size);
        VValue expected = constant(p, VT_INT, element_stride(element));
        guard_or_panic(p, compare(p, CC_EQ, stride, expected).wire, "array header element size does not match");
        VValue length = array_length(p, from), capacity = array_capacity(p, from);
        VValue nonnegative = compare(p, CC_GE, length, constant(p, VT_INT, 0));
        VValue fits = compare(p, CC_LE, length, capacity);
        guard_or_panic(p, op(p, OP_AND, nonnegative.wire, fits.wire), "invalid array header bounds");
        VValue empty = compare(p, CC_EQ, capacity, constant(p, VT_INT, 0));
        guard_or_panic(p, op(p, OP_OR, empty.wire, array_data(p, from)), "array header has no backing storage");
    }
    VValue owner = array_binding_owner(p, to);
    uint16_t source = typed_slot(p, to_type);
    write_slot(p, source, from);
    /* A copied header can keep its data pointer only within the same lifetime. */
    branch(p, OP_BRNZ, compare(p, CC_EQ, owner, from_owner).wire, bind);
    write_slot(p, source, transfer_array_value(p, from, owner));
    mark(p, bind);
    store_array_binding(p, to, read_slot(p, to_type, source), owner);
    mark(p, done);
}

static VValue push_array_items(VParser *p, VValue array, int at) {
    if (!p->unsafe) cf_die(at, "V: push_many requires unsafe");
    if (!array.writable || !array.array_binding || array_of(array.type).length)
        cf_die(at, "V: push_many requires a mutable dynamic array");
    VType element = underlying(array_of(array.type).element);
    if (!integer_width(element) && !floating(element) && element != VT_BOOL)
        cf_die(at, "V: push_many requires numeric or bool elements");
    const VType params[] = {VT_POINTER, VT_INT};
    VValue args[MAX_CALL_ARGS];
    parse_args(p, params, 0, 2, (VParameterMask){0}, false, args);

    uint32_t done = label(p);
    branch(p, OP_BRNZ, compare(p, CC_LE, args[1], constant(p, VT_INT, 0)).wire, done);
    branch(p, OP_BRZ, args[0].wire, done);

    array.wire = array.array_binding - 1;
    VValue writer = load_field(p, array, &array_field_writer);
    VValue owns_data = compare(p, CC_EQ, writer, array);
    append_array_range(p, array, args[0], args[1], array_binding_owner(p, array), owns_data.wire);
    mark(p, done);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static void insert_map_entry(VParser *p, VValue map, VValue keys, VValue values, VValue owner,
                             VValue key, VValue value) {
    VValue length = array_length(p, keys), capacity = array_capacity(p, keys);
    VValue limit = constant(p, VT_INT, INT32_MAX);
    guard_or_panic(p, compare(p, CC_LT, length, limit).wire, "map is too large");
    uint16_t key_array = typed_slot(p, keys.type), value_array = typed_slot(p, values.type);
    write_slot(p, key_array, keys);
    write_slot(p, value_array, values);
    uint32_t insert = label(p);
    branch(p, OP_BRNZ, compare(p, CC_LT, length, capacity).wire, insert);
    VValue growth = grown_array_capacity(p, capacity);
    write_slot(p, key_array, copy_array_storage(p, keys, length, growth, owner));
    write_slot(p, value_array, copy_array_storage(p, values, length, growth, owner));
    mark(p, insert);
    keys = read_slot(p, keys.type, key_array);
    values = read_slot(p, values.type, value_array);
    store_field(p, element_address(p, keys, length), &(VField){.type = key.type}, key);
    store_field(p, element_address(p, values, length), &(VField){.type = value.type}, value);
    VValue next = int_op(p, OP_ADD, length, constant(p, VT_INT, 1));
    const VField array_len = {.type = VT_INT, .offset = V_ARRAY_LENGTH};
    store_field(p, keys, &array_len, next);
    store_field(p, values, &array_len, next);
    const VRecord *record = record_of(map.type);
    store_field(p, map, &record->fields[0], keys);
    store_field(p, map, &record->fields[1], values);
}

static VValue updated_value(VParser *p, VValue before, VValue value, uint8_t arithmetic, int at) {
    if (byte_pointer(before.type)) return offset_byte_pointer(p, before, value, arithmetic, at);
    value = coerce(p, before.type, value, at, false);
    if (!floating(value.type) && !narrow_integer(value.type) && value.type != VT_I64 && value.type != VT_USIZE)
        require_type(at, VT_INT, value);
    return numeric_op(p, arithmetic, before, value, at);
}

static bool assign_map_index(VParser *p, VToken name, VLexer path, VToken oper, uint8_t arithmetic) {
    if (path.token.kind != '[' || oper.kind == V_DECLARE) return false;
    int local = find_local(p, name.text);
    if (local < 0 || !map_type(p->locals[local].type)) return false;
    if (!p->locals[local].mutable)
        cf_die(name.line, "V: cannot assign to immutable '%.*s'", CF_STR_FMT(name.text));
    VValue map = local_value(p, local);
    const VRecord *record = record_of(map.type);
    VType key_type = array_of(record->fields[0].type).element;
    VType value_type = array_of(record->fields[1].type).element;
    VLexer rhs = p->lex;
    p->lex = path;
    v_advance(&p->lex);
    VValue key = coerce(p, key_type, typed_expression(p, 1, key_type), name.line, false);
    expect(p, ']', "']' after map key");
    if (token(p).text.ptr != oper.text.ptr)
        cf_die(line(p), "V: assignment to a map entry requires a single index");
    p->lex = rhs;
    VValue before = arithmetic ? map_entry_value(p, map, key, false, oper.line) : (VValue){0};
    VValue value = oper.kind == V_INC || oper.kind == V_DEC ? constant(p, VT_INT, 1)
        : typed_expression(p, 1, value_type);
    value = arithmetic ? updated_value(p, before, value, arithmetic, oper.line) :
                         coerce(p, value_type, value, oper.line, false);
    VValue owner = map_allocation_owner(p, map);
    if (borrows_array(value_type)) value = transfer_array_value(p, value, owner);
    VValue keys = load_field(p, map, &record->fields[0]);
    VValue values = load_field(p, map, &record->fields[1]);
    VValue index = array_index_of(p, key, keys);
    uint32_t replace = label(p), done = label(p);
    branch(p, OP_BRNZ, compare(p, CC_GE, index, constant(p, VT_INT, 0)).wire, replace);
    insert_map_entry(p, map, keys, values, owner, key, value);
    jump(p, done);
    mark(p, replace);
    VValue address = element_address(p, values, index);
    VField field = {.type = value_type};
    store_field(p, address, &field, value);
    mark(p, done);
    return true;
}

static VField mutable_field(VParser *p, VValue base, VToken member) {
    if (!record_type(base.type)) cf_die(member.line, "V: field assignment requires a struct");
    const VRecord *record = record_of(base.type);
    VField field;
    const VRecord *owner = select_field(record, member, &field);
    if (!owner) cf_die(member.line, "V: unknown field '%.*s' of '%s'", CF_STR_FMT(member.text), record->name);
    check_field_access(p, owner, &field, member.line);
    if (!field.mutable) cf_die(member.line, "V: field '%.*s' is immutable", CF_STR_FMT(member.text));
    return field;
}

static void append_array_binding(VParser *p, VValue binding, VValue item, VValue owner, int at) {
    VValue writer = load_field(p, binding, &array_field_writer);
    VValue owned = compare(p, CC_EQ, writer, binding);
    append_array(p, binding, item, owner, owned.wire, at);
}

static void append_array_field(VParser *p, VValue base, int at) {
    VField field;
    do {
        expect(p, '.', "'.' before array field");
        field = mutable_field(p, base, expect(p, V_NAME, "an array field name"));
        if (kind(p) == '.') base = load_field(p, base, &field);
    } while (kind(p) == '.');
    expect(p, V_SHL, "'<<' after array field");
    if (array_of(field.type).length) cf_die(at, "V: cannot append to a fixed array");
    if (!field.array_binding) cf_die(at, "V: cannot append to borrowed array storage");
    VType element = array_of(field.type).element;
    VValue item = typed_expression(p, 1, element);
    VValue binding = record_at(p, base, field.type, field.offset);
    append_array_binding(p, binding, item, array_binding_owner(p, binding), at);
}

static void append_array_statement(VParser *p) {
    VToken name = expect(p, V_NAME, "an array name");
    int index = find_local(p, name.text);
    VLocal *local = index < 0 ? NULL : &p->locals[index];
    if (local && !local->mutable) cf_die(name.line, "V: cannot append to immutable '%.*s'", CF_STR_FMT(name.text));
    if (local && kind(p) == '.') {
        append_array_field(p, local_value(p, index), name.line);
        return;
    }
    expect(p, V_SHL, "'<<' after array name");
    const VGlobal *global = local ? NULL : find_global(current_module(p), name.text);
    VType type = local ? local->type : global->type;
    if (array_of(type).length) cf_die(name.line, "V: cannot append to a fixed array");
    if (local && local->element_ref)
        cf_die(name.line, "V: cannot append to borrowed array storage");
    VType element = array_of(type).element;
    VValue item = typed_expression(p, 1, element);
    if (local) {
        VValue array = read_slot(p, type, index);
        VValue owner = local->borrowed_array ? array_binding_owner(p, array) : p->array_scope;
        append_array_binding(p, array, item, owner, name.line);
    } else {
        if (g_cf.main_core_id < 0)
            cf_die(name.line, "V: appending to a global array requires an application or test entry point");
        VValue array = global_address(p, global);
        array.type = type;
        append_array(p, array, item, application_allocations(p, name.line), WIRE_NONE, name.line);
    }
}

static void assign_option_pointer(VParser *p, int at) {
    if (!p->unsafe) cf_die(at, "V: assignment through a pointer requires unsafe");
    VValue address = prefix(p);
    VType type = single_pointer_target(address.type);
    if (!option_type(type)) cf_die(at, "V: assignment through a pointer currently requires an option reference");
    expect(p, '=', "'=' after dereferenced option");
    VValue value = typed_expression(p, 1, record_of(type)->fields[0].type);
    if (value.type == VT_NONE) {
        store_field(p, address, &sum_tag_field, constant(p, VT_INT, 0));
    } else {
        if (borrows_array(type)) cf_die(at, "V: cannot replace borrowed array storage");
        copy_record(p, record_at(p, address, type, 0), coerce(p, type, value, at, false));
    }
}

static void assignment(VParser *p, VAssignment context) {
    int at = line(p);
    if (array_append_start(p)) {
        append_array_statement(p);
        return;
    }
    if (take(p, '*')) {
        assign_option_pointer(p, at);
        return;
    }
    VToken names[V_MAX_TUPLE_ITEMS];
    VLexer paths[V_MAX_TUPLE_ITEMS] = {0};
    bool mutable[V_MAX_TUPLE_ITEMS];
    unsigned count = 0;
    do {
        if (count == V_MAX_TUPLE_ITEMS) cf_die(line(p), "V: too many assignment targets");
        mutable[count] = take(p, V_MUT);
        names[count] = expect(p, V_NAME, "a variable name");
        paths[count] = p->lex;
        if (!assignment_path(&p->lex)) cf_die(names[count].line, "V: invalid assignment target");
        count++;
    } while (take(p, ','));
    VToken oper = token(p);
    if (oper.kind == V_DECLARE && context == V_FOR_POST)
        cf_die(oper.line, "V: declarations are illegal in a for post clause");
    uint8_t arithmetic = arith_op(oper.kind);
    if (oper.kind != '=' && oper.kind != V_DECLARE &&
        !(count == 1 && (oper.kind == V_INC || oper.kind == V_DEC ||
                        (oper.kind >= V_ADD_ASSIGN && oper.kind <= V_USHR_ASSIGN))))
        cf_die(oper.line, "V: expected an assignment or update");
    v_advance(&p->lex);
    if (count == 1 && !mutable[0] && assign_map_index(p, names[0], paths[0], oper, arithmetic)) return;
    VType expected[V_MAX_TUPLE_ITEMS] = {0};
    if (oper.kind == '=')
        for (unsigned i = 0; i < count; i++) expected[i] = assignment_target_type(p, names[i], paths[i]);
    VValue values[V_MAX_TUPLE_ITEMS];
    VValue first = oper.kind == V_INC || oper.kind == V_DEC ? constant(p, VT_INT, 1) :
                   typed_expression(p, 1, expected[0]);
    const VRecord *tuple = tuple_type(first.type) && kind(p) != ',' ? record_of(first.type) : NULL;
    if (tuple && count != tuple->field_count) cf_die(oper.line, "V: assignment needs %u targets", tuple->field_count);
    for (unsigned i = 0; i < count; i++) {
        if (tuple) values[i] = load_field(p, first, &tuple->fields[i]);
        else if (!i) values[i] = first;
        else {
            expect(p, ',', "',' between assignment values");
            values[i] = typed_expression(p, 1, expected[i]);
        }
        if (count > 1 && record_type(values[i].type)) values[i] = snapshot_record(p, values[i]);
    }
    for (unsigned i = 0; i < count; i++) {
        VToken name = names[i];
        VValue value = values[i];
        bool has_path = paths[i].token.kind == '.' || paths[i].token.kind == '[';
        if (oper.kind == V_DECLARE) {
            if (has_path) cf_die(name.line, "V: a declaration cannot target a field or array element");
            store_local(p, name, mutable[i] || context == V_FOR_INIT, value);
            continue;
        }
        if (mutable[i]) cf_die(name.line, "V: expected ':=' after mutable variable name");
        if (oper.kind == '=' && !has_path && cf_str_eq(name.text, CF_STR_LIT("_"))) continue;
        int index = find_local(p, name.text);
        const VLocal *local = index < 0 ? NULL : &p->locals[index];
        const VGlobal *global = local ? NULL : find_global(current_module(p), name.text);
        if (!local && !global) cf_die(name.line, "V: unknown variable '%.*s'", CF_STR_FMT(name.text));
        bool byte_write = local && paths[i].token.kind == '[' && byte_pointer(local->type);
        if (local && !local->mutable && !byte_write)
            cf_die(name.line, "V: cannot assign to immutable '%.*s'", CF_STR_FMT(name.text));
        VField storage = {0};
        const VField *field = NULL;
        VValue base = {0};
        bool array_length_target = false;
        if (global) {
            if (global->c_initializer.kind) cf_die(name.line, "V: use a C-initialized global by address");
            if (array_type(global->type) || has_path)
                cf_die(name.line, "V: global assignment requires a whole non-array value");
            storage.type = global->type;
            field = &storage;
            base = global_address(p, global);
        } else if (has_path) {
            base = local_value(p, index);
            VLexer after = p->lex;
            p->lex = paths[i];
            while (kind(p) == '.' || kind(p) == '[') {
                if (field) base = load_field(p, base, field);
                field = &storage;
                if (take(p, '[')) {
                    if (byte_pointer(base.type)) {
                        base = byte_pointer_index(p, base, name.line);
                        storage = (VField){.type = VT_BYTE, .mutable = true};
                        continue;
                    }
                    if (!array_type(base.type) || !base.writable)
                        cf_die(name.line, "V: indexed assignment requires a mutable array");
                    VValue subscript = coerce(p, VT_INT, expression(p, 1), name.line, false);
                    expect(p, ']', "']' after array index");
                    check_index_bounds(p, base, subscript, name.line);
                    VType element = array_of(base.type).element;
                    base = element_address(p, base, subscript);
                    storage = (VField){.type = element, .mutable = true};
                    continue;
                }
                expect(p, '.', "'.' before assigned field");
                VToken member = expect(p, V_NAME, "an assigned field name");
                if (array_type(base.type) && cf_str_eq(member.text, CF_STR_LIT("len"))) {
                    if (!p->unsafe) cf_die(member.line, "V: assigning an array length requires unsafe");
                    if (array_of(base.type).length) cf_die(member.line, "V: cannot change a fixed array length");
                    if (!base.writable || !base.array_binding)
                        cf_die(member.line, "V: assigning an array length requires a mutable array header");
                    base.wire = base.array_binding - 1;
                    storage = (VField){.type = VT_INT, .offset = V_ARRAY_LENGTH};
                    array_length_target = true;
                } else {
                    storage = mutable_field(p, base, member);
                }
            }
            p->lex = after;
        } else if (local->element_ref || underlying(local->type) == VT_STRING) {
            storage.type = local->type;
            field = &storage;
            base = read_slot(p, VT_POINTER, index);
        }
        VType target = field ? field->type : local->type;
        if (field && field->array_binding && oper.kind == '=') {
            VValue binding = record_at(p, base, field->type, field->offset);
            replace_array_binding(p, binding, coerce(p, target, value, oper.line, false));
            continue;
        }
        if (!field && oper.kind == '=' &&
            (local->array_binding || (local->borrowed_array && !array_of(target).length))) {
            VValue binding = read_slot(p, target, index);
            value = coerce(p, target, value, oper.line, false);
            if (local->borrowed_array) replace_array_binding(p, binding, value);
            else store_array_binding(p, binding, value, p->array_scope);
            continue;
        }
        VType stored = field && field->inline_array ? array_of(target).element : target;
        bool map = map_type(target);
        bool local_array = array_type(target) && !field && !local->borrowed_array;
        if (!map && !local_array && borrows_array(stored))
            cf_die(oper.line, "V: cannot replace borrowed array storage");
        if (arithmetic) {
            if (map) cf_die(oper.line, "V: a map assignment requires '='");
            VValue before = field ? load_field(p, base, field) : local_value(p, index);
            value = updated_value(p, before, value, arithmetic, oper.line);
        } else {
            value = coerce(p, target, value, oper.line, false);
            if (map) {
                VValue current = field ? load_field(p, base, field) : local_value(p, index);
                value = transfer_array_value(p, value, map_allocation_owner(p, current));
            }
        }
        if (array_length_target) {
            uint16_t nonnegative = compare(p, CC_GE, value, constant(p, VT_INT, 0)).wire;
            uint16_t fits = compare(p, CC_LE, value, array_capacity(p, base)).wire;
            guard_or_panic(p, op(p, OP_AND, nonnegative, fits), "array length out of capacity");
        }
        if (field) {
            store_field(p, base, field, value);
            if (local && !has_path && underlying(target) == VT_STRING && local->string_size)
                write_string_size(p, local->string_size, value);
        }
        else if (record_type(value.type)) copy_record(p, local_value(p, index), value);
        else {
            if (local->buffer_slot) write_buffer_storage(p, local->buffer_slot, value);
            write_slot(p, index, value);
        }
    }
}

static void replay_defer(VParser *p, VDefer defer) {
    VLexer after = p->lex;
    VLoop *loop = p->loop;
    int locals = p->local;
    bool unsafe = p->unsafe, in_defer = p->in_defer;
    p->lex = defer.body;
    p->local = defer.locals;
    p->unsafe = defer.unsafe;
    p->in_defer = true;
    p->loop = NULL;
    block(p, NULL);
    p->lex = after;
    p->local = locals;
    p->unsafe = unsafe;
    p->in_defer = in_defer;
    p->loop = loop;
}

static void emit_defers(VParser *p, unsigned first) {
    for (unsigned i = p->defer_count; i > first; i--) replay_defer(p, p->defers[i - 1]);
}

static void record_defer(VParser *p) {
    if (p->in_defer) cf_die(line(p), "V: defer blocks cannot be nested");
    bool function_scope = take(p, '(');
    if (function_scope) {
        expect(p, V_FN, "'fn' in defer(fn)");
        expect(p, ')', "')' in defer(fn)");
    }
    if (kind(p) != '{') cf_die(line(p), "V: expected a defer block");
    VDefer defer = {p->lex, p->local, p->unsafe};
    skip_block(&p->lex);
    if (!function_scope) {
        if (p->block_depth == 1 && !p->in_defer) {
            if (p->root_defer_count == V_MAX_DEPTH) cf_die(line(p), "V: too many function-body defer blocks");
            p->root_defers[p->root_defer_count++] = defer;
            return;
        }
        if (p->defer_count == V_MAX_DEPTH) cf_die(line(p), "V: too many pending defer blocks");
        p->defers[p->defer_count++] = defer;
        return;
    }
    if (p->function_defer_count == V_MAX_DEPTH) cf_die(line(p), "V: too many defer(fn) blocks");
    unsigned id = p->function_defer_count++;
    p->function_defers[id] = defer;
    uint16_t counter = p->function_defer_base + (uint16_t)id;
    VValue count = read_slot(p, VT_INT, counter);
    write_slot(p, counter, int_op(p, OP_ADD, count, constant(p, VT_INT, 1)));
}

static void emit_return(VParser *p, VValue value) {
    uint16_t saved = p->return_slot;
    if (value.type != VT_VOID && (p->defer_count || p->root_defer_count || saved != WIRE_NONE)) {
        if (saved == WIRE_NONE) saved = typed_slot(p, value.type);
        write_slot(p, saved, value);
    }
    if (p->function_defer_base != WIRE_NONE) {
        if (p->return_count == V_MAX_DEPTH) cf_die(line(p), "V: too many return paths with defer(fn)");
        uint32_t resume = label(p);
        unsigned id = p->return_count++;
        p->return_targets[id] = resume;
        write_slot(p, p->resume_slot, constant(p, VT_INT, id));
        jump(p, p->return_label);
        mark(p, resume);
    }
    emit_defers(p, 0);
    for (unsigned i = p->root_defer_count; i; i--) replay_defer(p, p->root_defers[i - 1]);
    if (saved != WIRE_NONE) value = read_slot(p, value.type, saved);
    if (p->exit_label == UINT32_MAX) p->exit_label = label(p);
    if (value.type != VT_VOID) {
        if (p->exit_slot == WIRE_NONE) p->exit_slot = typed_slot(p, value.type);
        write_slot(p, p->exit_slot, value);
    }
    p->exit_type = value.type;
    jump(p, p->exit_label);
}

static VValue transfer_returned_array(VParser *p, VValue value) {
    if (!borrows_array(value.type)) return value;
    return transfer_array_value(p, value, read_slot(p, VT_POINTER, p->array_owner_slot));
}

static void return_result(VParser *p, VValue value, int at) {
    if (p->in_defer) cf_die(at, "V: return is illegal inside defer");
    if (p->noreturn) cf_die(at, "V: @[noreturn] functions cannot return");
    VType type = p->result_type;
    VValue destination = read_slot(p, type, 0);
    if (value.type == VT_ERROR) {
        store_field(p, destination, &result_error_field, value);
    } else if (value.type == type) {
        VValue error = load_field(p, value, &result_error_field);
        store_field(p, destination, &result_error_field, error);
        if (result_payload_type(type) != VT_VOID) {
            uint32_t done = label(p);
            branch(p, OP_BRNZ, error.wire, done);
            VValue payload = transfer_returned_array(p, load_result_payload(p, value));
            store_result_payload(p, destination, payload);
            mark(p, done);
        }
    } else {
        VValue payload = transfer_returned_array(p, coerce(p, result_payload_type(type), value, at, false));
        store_field(p, destination, &result_error_field, constant(p, VT_ERROR, 0));
        store_result_payload(p, destination, payload);
    }
    emit_return(p, (VValue){.type = VT_VOID, .wire = WIRE_NONE});
}

static VValue return_expression(VParser *p, VType type, int at) {
    VType payload = option_type(type) ? record_of(type)->fields[0].type : type;
    if (!tuple_type(payload)) return typed_expression(p, 1, type);
    const VRecord *tuple = record_of(payload);
    VValue first = typed_expression(p, 1, tuple->fields[0].type);
    if (kind(p) != ',') return first;
    VValue value = new_record(p, payload);
    store_field(p, value, &tuple->fields[0], coerce(p, tuple->fields[0].type, first, at, false));
    for (uint8_t i = 1; i < tuple->field_count; i++) {
        expect(p, ',', "',' between return values");
        const VField *field = &tuple->fields[i];
        VValue item = typed_expression(p, 1, field->type);
        store_field(p, value, field, coerce(p, field->type, item, at, false));
    }
    if (kind(p) == ',') cf_die(line(p), "V: too many return values");
    return value;
}

static void return_statement(VParser *p, int at) {
    if (p->in_defer) cf_die(at, "V: return is illegal inside defer");
    if (p->in_constant) cf_die(at, "V: return is illegal in a constant initializer");
    if (p->noreturn) cf_die(at, "V: @[noreturn] functions cannot return");
    bool entry = g_cf.main_core_id >= 0 && p->core == &g_cf.cores[g_cf.main_core_id];
    VValue value = {.type = VT_VOID, .wire = WIRE_NONE};
    if (entry) {
        value = constant(p, VT_INT, 0);
    } else if (result_type(p->result_type)) {
        VType payload = result_payload_type(p->result_type);
        if (payload != VT_VOID || (kind(p) != '}' && kind(p) != ';' && line(p) == at))
            value = return_expression(p, payload, at);
        return_result(p, value, at);
        return;
    } else if (p->result_type != VT_VOID) {
        value = coerce(p, p->result_type, return_expression(p, p->result_type, at), at, false);
        value = transfer_returned_array(p, value);
        if (record_type(value.type)) {
            copy_record(p, read_slot(p, value.type, 0), value);
            value = (VValue){.type = VT_VOID, .wire = WIRE_NONE};
        }
    }
    emit_return(p, value);
}

/* Find the end of a control expression when deciding whether it is the tail
 * value of an enclosing block. Inside parenthesized tests, braces belong to
 * the nested expression and cannot start this construct's body. */
static bool control_is_tail(VLexer lex) {
    int control = lex.token.kind;
    int alternative = control == V_CT_IF ? V_CT_ELSE : control == V_IF ? V_ELSE : 0;
    do {
        v_advance(&lex);
        unsigned parens = 0;
        while (lex.token.kind && (lex.token.kind != '{' || parens)) {
            if (lex.token.kind == '(') parens++;
            if (lex.token.kind == ')' && parens) parens--;
            v_advance(&lex);
        }
        if (!lex.token.kind) return false;
        skip_block(&lex);
        if (!alternative || lex.token.kind != alternative) break;
        v_advance(&lex);
        if (lex.token.kind != '{') continue;
        skip_block(&lex);
        break;
    } while (lex.token.kind == control);
    if (lex.token.kind == ';') v_advance(&lex);
    return lex.token.kind == '}';
}

static bool is_exit_call(const VParser *p) {
    CfStr name = token(p).text;
    return kind(p) == V_NAME && (cf_str_eq(name, CF_STR_LIT("panic")) || cf_str_eq(name, CF_STR_LIT("exit"))) &&
           peek(p) == '(';
}

static bool takes_value(VParser *p) {
    switch (kind(p)) {
    case V_IF: case V_MATCH: case V_CT_IF: case V_UNSAFE: return control_is_tail(p->lex);
    case V_FOR: case V_BREAK: case V_CONTINUE: case V_RETURN: case V_DEFER:
    case V_GOTO: case V_ASSERT: case V_MUT: case '{': case ';': return false;
    case '*': return !assignment_start(p);
    case V_NAME: return peek(p) != ':' && !assignment_start(p) && !is_exit_call(p);
    default: return true;
    }
}

static bool block(VParser *p, VJoin *join) {
    enter(p);
    p->block_depth++;
    expect(p, '{', "'{'");
    int locals = p->local;
    unsigned defer_base = p->defer_count;
    bool terminates = false, yielded = false;
    while (kind(p) && kind(p) != '}') {
        if (kind(p) == V_NAME && peek(p) == ':') terminates = false;
        if (join && takes_value(p)) {
            int at = line(p);
            bool call_statement = kind(p) == V_NAME && peek(p) == '(';
            VValue value = expression(p, 1);
            take(p, ';');
            if (value.terminates) {
                terminates = true;
                continue;
            }
            if (kind(p) != '}' && value.type != VT_VOID && !call_statement)
                cf_die(at, "V: branch value must be the final expression");
            if (kind(p) == '}' && value.type != VT_VOID) {
                store_join_value(p, join, value, at);
                yielded = true;
            }
        } else {
            terminates |= statement(p);
            take(p, ';');
        }
    }
    expect(p, '}', "'}'");
    if (!terminates) {
        if (join && !yielded) cf_die(line(p), "V: branch needs a value");
        emit_defers(p, defer_base);
    }
    p->defer_count = defer_base;
    p->local = locals;
    p->block_depth--;
    p->depth--;
    return terminates;
}

static VValue condition(VParser *p) {
    int at = line(p);
    VValue value = expression(p, 1);
    require_type(at, VT_BOOL, value);
    return value;
}

static VValue branch_if_false(VParser *p, uint32_t otherwise) {
    if (kind(p) != V_MUT && (kind(p) != V_NAME || peek(p) != V_DECLARE)) {
        branch(p, OP_BRZ, condition(p).wire, otherwise);
        return (VValue){0};
    }

    bool mutable = take(p, V_MUT);
    VToken name = expect(p, V_NAME, "a guard binding name");
    expect(p, V_DECLARE, "':=' after guard binding");
    VValue value = expression(p, 1);
    if (option_type(value.type)) {
        VValue tag = load_field(p, value, &sum_tag_field);
        branch(p, OP_BRZ, tag.wire, otherwise);
        store_local(p, name, mutable, load_field(p, value, &record_of(value.type)->fields[0]));
        return (VValue){0};
    }
    if (!result_type(value.type)) cf_die(name.line, "V: an if guard requires an option or result");
    VValue error = load_field(p, value, &result_error_field);
    branch(p, OP_BRNZ, error.wire, otherwise);
    VValue payload = load_result_payload(p, value);
    if (payload.type != VT_VOID || !cf_str_eq(name.text, CF_STR_LIT("_")))
        store_local(p, name, mutable, payload);
    return error;
}

static bool if_control(VParser *p, VJoin *join) {
    uint32_t end = label(p);
    bool terminates = true;
    int locals = p->local;
    VValue error;
    do {
        uint32_t otherwise = label(p);
        error = branch_if_false(p, otherwise);
        bool arm_terminates = block(p, join);
        p->local = locals;
        terminates &= arm_terminates;
        if (!arm_terminates) jump(p, end);
        mark(p, otherwise);
        if (!take(p, V_ELSE)) {
            if (join) cf_die(line(p), "V: an if expression requires else");
            terminates = false;
            mark(p, end);
            return terminates;
        }
    } while (take(p, V_IF));
    if (error.type) bind_error(p, error);
    terminates &= block(p, join);
    p->local = locals;
    mark(p, end);
    return terminates;
}

static bool match_sum(VParser *p, VJoin *join, VValue subject, VToken local) {
    const VRecord *sum = record_of(subject.type);
    VValue tag = load_field(p, subject, &sum_tag_field);
    uint32_t end = label(p);
    uint64_t covered = 0;
    bool terminates = true;
    expect(p, '{', "'{' in match");
    while (kind(p) && kind(p) != '}' && kind(p) != V_ELSE) {
        uint32_t body = label(p), next = label(p);
        unsigned count = 0;
        int variant;
        do {
            int at = line(p);
            VType type = parse_type(p);
            variant = sum_variant_index(sum, type, at);
            if (variant < 0) cf_die(at, "V: '%s' is not a variant of '%s'", type_name(type), sum->name);
            uint64_t bit = UINT64_C(1) << variant;
            if (covered & bit) cf_die(at, "V: duplicate match case for '%s'", type_name(type));
            covered |= bit;
            VValue matches = compare(p, CC_EQ, tag, constant(p, VT_INT, variant));
            branch(p, OP_BRNZ, matches.wire, body);
            count++;
        } while (take(p, ',') && kind(p) != '{');
        jump(p, next);
        mark(p, body);
        int locals = p->local;
        if (local.kind && count == 1) {
            VValue value = load_field(p, subject, &sum->fields[variant]);
            uint16_t slot = typed_slot(p, value.type);
            p->locals[slot] = (VLocal){.name = local.text, .previous = locals, .type = value.type};
            p->local = slot;
            if (underlying(value.type) == VT_STRING) init_string_local(p, slot, value);
            else write_slot(p, slot, value);
        }
        bool arm_terminates = block(p, join);
        p->local = locals;
        terminates &= arm_terminates;
        if (!arm_terminates) jump(p, end);
        mark(p, next);
    }
    if (take(p, V_ELSE)) {
        terminates &= block(p, join);
    } else {
        if (covered != (UINT64_C(1) << sum->field_count) - 1)
            cf_die(line(p), "V: match must cover every variant of '%s' or use else", sum->name);
        guard_or_panic(p, constant(p, VT_BOOL, 0).wire, "invalid sum type tag");
    }
    expect(p, '}', "'}' after match cases");
    mark(p, end);
    return terminates;
}

static bool match_control(VParser *p, VJoin *join) {
    int at = line(p);
    VToken local = {0};
    if (kind(p) == V_NAME && peek(p) == '{' && find_local(p, token(p).text) >= 0)
        local = token(p);
    VValue subject = expression(p, 1);
    if (sum_type(subject.type)) return match_sum(p, join, subject, local);
    if (subject.type == VT_VOID || array_type(subject.type) || record_type(subject.type))
        cf_die(at, "V: match requires a scalar subject");
    expect(p, '{', "'{' in match");
    uint32_t end = label(p);
    unsigned bool_cases = 0;
    const VNamedType *enumeration = enum_type(subject.type) ? alias_of(subject.type) : NULL;
    size_t base = enum_cases.count, covered = 0;
    if (enumeration) {
        size_t words = (enumeration->enum_count + 63) / 64;
        uint64_t *cases = cf_vec_reserve(enum_cases.data, &enum_cases.capacity, base + words, sizeof(*cases));
        if (!cases) cf_die(at, "V: cannot allocate enum match cases");
        enum_cases.data = cases;
        enum_cases.count = base + words;
        memset(cases + base, 0, words * sizeof(*cases));
    }
    bool terminates = true;
    while (kind(p) && kind(p) != '}' && kind(p) != V_ELSE) {
        uint32_t body = label(p), next = label(p);
        do {
            VToken start = token(p);
            VValue item = typed_expression(p, 1, subject.type);
            require_type(start.line, subject.type, item);
            if (take(p, V_INCLUSIVE)) {
                require_type(start.line, VT_INT, subject);
                VValue low = compare(p, CC_GE, subject, item);
                VValue upper = expression(p, 1);
                require_type(start.line, VT_INT, upper);
                VValue high = compare(p, CC_LE, subject, upper);
                uint16_t both = op(p, OP_AND, low.wire, high.wire);
                branch(p, OP_BRNZ, both, body);
            } else {
                if (item.type == VT_BOOL && g_cf.nodes[item.wire].op == OP_CONST) {
                    /* Literal booleans alone make an exhaustive match. */
                    bool_cases |= g_cf.consts[g_cf.nodes[item.wire].imm] ? 1u : 2u;
                }
                if (enumeration && g_cf.nodes[item.wire].op == OP_CONST) {
                    int64_t value = g_cf.consts[g_cf.nodes[item.wire].imm];
                    for (size_t i = 0; i < enumeration->enum_count; i++) {
                        if (enum_members.data[enumeration->enum_first + i].value != value) continue;
                        uint64_t bit = UINT64_C(1) << (i % 64);
                        uint64_t *word = &enum_cases.data[base + i / 64];
                        covered += (*word & bit) == 0;
                        *word |= bit;
                        break;
                    }
                }
                VValue matches = compare(p, CC_EQ, subject, item);
                branch(p, OP_BRNZ, matches.wire, body);
            }
        } while (take(p, ',') && kind(p) != '{');
        jump(p, next);
        mark(p, body);
        bool arm_terminates = block(p, join);
        terminates &= arm_terminates;
        if (!arm_terminates) jump(p, end);
        mark(p, next);
    }
    if (take(p, V_ELSE)) {
        terminates &= block(p, join);
    } else if (enumeration && covered == enumeration->enum_count) {
        failure_exit(p, "V panic: ", string_constant(p, "invalid enum value in match"));
        emit(p, OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    } else if (bool_cases != 3) {
        cf_die(line(p), "V: match requires an exhaustive set of cases or else");
    }
    enum_cases.count = base;
    expect(p, '}', "'}' after match cases");
    mark(p, end);
    return terminates;
}

static bool comptime_flag(VParser *p, VToken name) {
    const char *platform = v_target_platform();
    CfStr flag = name.text;
    if (cf_str_eq(flag, CF_STR_LIT("test"))) return p->tests;
    if (cf_str_eq(flag, CF_STR_LIT("prod"))) return v_has_define(flag);
    if (cf_str_eq(flag, CF_STR_LIT("native"))) return true;
    if (cf_str_eq(flag, CF_STR_LIT("cross")))
        return g_cf.target_os != HOST_OS || g_cf.target_arch != HOST_ARCH;
    if (cf_str_eq(flag, CF_STR_LIT("freestanding")) || cf_str_eq(flag, CF_STR_LIT("syscalls")) ||
        cf_str_eq(flag, CF_STR_LIT("tinyc")) || cf_str_eq(flag, CF_STR_LIT("msvc")) ||
        cf_str_eq(flag, CF_STR_LIT("i386"))) return false;
    if (cf_str_eq(flag, CF_STR_LIT("x64")) || cf_str_eq(flag, CF_STR_LIT("little_endian"))) return true;
    if (cf_str_eq(flag, CF_STR_LIT("x32")) || cf_str_eq(flag, CF_STR_LIT("big_endian"))) return false;
    if (cf_str_eq(flag, CF_STR_LIT("amd64"))) return g_cf.target_arch == ARCH_X64;
    if (cf_str_eq(flag, CF_STR_LIT("arm64")) || cf_str_eq(flag, CF_STR_LIT("aarch64"))) return g_cf.target_arch == ARCH_ARM64;
    if (cf_str_eq(flag, CF_STR_LIT("darwin"))) return !strcmp(platform, "macos") || !strcmp(platform, "ios");
    if (cf_str_eq(flag, CF_STR_LIT("bsd"))) return !strcmp(platform, "macos") || strstr(platform, "bsd");
    if (cf_str_eq(flag, CF_STR_LIT("posix"))) return strcmp(platform, "windows") != 0;
    static const char *const os_names[] = {"windows", "linux", "macos", "ios", "freebsd", "openbsd", "netbsd", "android"};
    for (size_t i = 0; i < sizeof(os_names) / sizeof(*os_names); i++)
        if (cf_str_eq(flag, cf_str_cstr(os_names[i]))) return !strcmp(platform, os_names[i]);
    cf_die(name.line, "V: unsupported compile-time flag '%.*s'", CF_STR_FMT(flag));
}

static CfPkgConfig *source_packages(VParser *p) {
    if (!p->packages) p->packages = cf_pkg_config_new();
    return p->packages;
}

static bool comptime_condition(VParser *p, int min_prec) {
    enter(p);
    bool value;
    if (take(p, '!')) {
        value = !comptime_condition(p, 3);
    } else if (take(p, '(')) {
        value = comptime_condition(p, 1);
        expect(p, ')', "')' after compile-time condition");
    } else if (kind(p) == V_TRUE || kind(p) == V_FALSE) {
        value = take(p, V_TRUE);
        if (!value) take(p, V_FALSE);
    } else if (take(p, V_CT_PKGCONFIG)) {
        expect(p, '(', "'(' after $pkgconfig");
        VToken query = expect(p, V_STRING, "a pkg-config query string");
        expect(p, ')', "')' after the pkg-config query");
        char *package = strndup(query.text.ptr + 1, query.text.len - 2);
        if (!package) cf_die(query.line, "V: cannot allocate a pkg-config query");
        value = cf_pkg_config_query(source_packages(p), package, 0);
        free(package);
    } else {
        VToken flag = expect(p, V_NAME, "a compile-time flag");
        value = take(p, '?') ? v_has_define(flag.text) : comptime_flag(p, flag);
    }
    for (int prec; (prec = kind(p) == V_OR ? 1 : kind(p) == V_AND ? 2 : 0) >= min_prec;) {
        v_advance(&p->lex);
        bool rhs = comptime_condition(p, prec + 1);
        value = prec == 1 ? value || rhs : value && rhs;
    }
    p->depth--;
    return value;
}

static bool comptime_control(VParser *p, VJoin *join, bool file_scope) {
    enter(p);
    bool chosen = false, terminates = false, otherwise = false;
    for (;;) {
        bool enabled = otherwise || comptime_condition(p, 1);
        if (kind(p) != '{') cf_die(line(p), "V: expected a compile-time branch body");
        if (!chosen && enabled) {
            chosen = true;
            if (file_scope) {
                v_advance(&p->lex);
                register_declarations(p);
                expect(p, '}', "'}' after declarations");
            } else {
                terminates = block(p, join);
            }
        } else {
            skip_block(&p->lex);
        }
        if (otherwise || !take(p, V_CT_ELSE)) break;
        otherwise = !take(p, V_CT_IF);
    }
    if (join && !chosen) cf_die(line(p), "V: no selected branch in compile-time expression");
    p->depth--;
    return terminates;
}

static bool c_for_header(VLexer lex) {
    unsigned parens = 0, brackets = 0;
    while (lex.token.kind) {
        switch (lex.token.kind) {
        case '(': parens++; break;
        case ')': if (parens) parens--; break;
        case '[': brackets++; break;
        case ']': if (brackets) brackets--; break;
        case ';': if (!parens && !brackets) return true; break;
        case '{': if (!parens && !brackets) return false; break;
        }
        v_advance(&lex);
    }
    return false;
}

static bool iterable_header(VLexer lex) {
    if (lex.token.kind == V_MUT) v_advance(&lex);
    if (lex.token.kind != V_NAME) return false;
    v_advance(&lex);
    if (lex.token.kind == ',') {
        v_advance(&lex);
        if (lex.token.kind == V_MUT) v_advance(&lex);
        if (lex.token.kind != V_NAME) return false;
        v_advance(&lex);
    }
    return lex.token.kind == V_IN;
}

static void for_clause(VParser *p, VAssignment context) {
    if (assignment_start(p)) assignment(p, context);
    else if (kind(p) == V_NAME && peek(p) == '(') (void)expression(p, 1);
    else cf_die(line(p), "V: expected an assignment, update or call in the for clause");
}

static void emit_iteration(VParser *p, VLoop *loop) {
    bool mutable = take(p, V_MUT);
    VToken item = expect(p, V_NAME, "an iteration variable");
    VToken index = {0};
    if (take(p, ',')) {
        if (mutable) cf_die(item.line, "V: an iteration key cannot be mutable");
        index = item;
        mutable = take(p, V_MUT);
        item = expect(p, V_NAME, "an iteration value");
    }
    expect(p, V_IN, "'in'");
    int at = line(p);
    VValue source = expression(p, 1);
    VValue keys = {0};
    if (map_type(source.type)) {
        if (!index.kind) cf_die(at, "V: map iteration requires a key and a value");
        const VRecord *map = record_of(source.type);
        keys = load_field(p, source, &map->fields[0]);
        VValue values = load_field(p, source, &map->fields[1]);
        values.writable = source.writable;
        source = values;
    }
    VValue first, last;
    bool range = take(p, V_RANGE);
    if (mutable && (range || !array_type(source.type) || !source.writable))
        cf_die(at, "V: mutable iteration requires a mutable array or map");
    if (range) {
        if (index.kind) cf_die(index.line, "V: range loop cannot declare an index variable");
        first = source;
        last = expression(p, 1);
        require_type(at, VT_INT, first);
        require_type(at, VT_INT, last);
    } else {
        first = constant(p, VT_INT, 0);
        last = collection_length(p, source, at);
    }
    VToken counter_name = range ? item : keys.type ? (VToken){0} : index;
    uint16_t counter = counter_name.kind && !cf_str_eq(counter_name.text, CF_STR_LIT("_")) ?
                       add_local(p, counter_name, VT_INT, false) : slot(p);
    write_slot(p, counter, first);
    uint32_t head = label(p);
    mark(p, head);
    VValue current = read_slot(p, VT_INT, counter);
    VValue test = compare(p, CC_LT, current, last);
    branch(p, OP_BRZ, test.wire, loop->end);
    if (keys.type && !cf_str_eq(index.text, CF_STR_LIT("_")))
        store_local(p, index, false, load_element(p, keys, current));
    if (!range && !cf_str_eq(item.text, CF_STR_LIT("_"))) {
        if (mutable) {
            uint16_t element = add_local(p, item, VT_POINTER, true);
            p->locals[element].type = array_of(source.type).element;
            p->locals[element].element_ref = true;
            write_slot(p, element, element_address(p, source, current));
        } else {
            store_local(p, item, false, load_element(p, source, current));
        }
    }
    block(p, NULL);
    mark(p, loop->step);
    current = read_slot(p, VT_INT, counter);
    write_slot(p, counter, int_op(p, OP_ADD, current, constant(p, VT_INT, 1)));
    jump(p, head);
}

static bool emit_for(VParser *p, CfStr name) {
    int locals = p->local;
    VLoop loop = {.outer = p->loop, .name = name, .step = label(p), .end = label(p),
                  .defer_base = p->defer_count};
    for (VLoop *outer = loop.outer; name.len && outer; outer = outer->outer)
        if (cf_str_eq(name, outer->name)) cf_die(line(p), "V: duplicate loop label");
    p->loop = &loop;
    bool infinite = false;
    if (c_for_header(p->lex)) {
        if (kind(p) != ';') for_clause(p, V_FOR_INIT);
        expect(p, ';', "';' after for initializer");
        uint32_t head = label(p), body = label(p);
        mark(p, head);
        infinite = kind(p) == ';';
        if (!infinite) {
            VValue test = condition(p);
            branch(p, OP_BRZ, test.wire, loop.end);
        }
        expect(p, ';', "';' after for condition");
        jump(p, body);
        mark(p, loop.step);
        if (kind(p) != '{') do {
            for_clause(p, V_FOR_POST);
        } while (take(p, ','));
        jump(p, head);
        mark(p, body);
        if (!block(p, NULL)) jump(p, loop.step);
    } else if (iterable_header(p->lex)) {
        emit_iteration(p, &loop);
    } else {
        mark(p, loop.step);
        infinite = kind(p) == '{';
        if (!infinite) {
            VValue test = condition(p);
            branch(p, OP_BRZ, test.wire, loop.end);
        }
        if (!block(p, NULL)) jump(p, loop.step);
    }
    mark(p, loop.end);
    p->loop = loop.outer;
    p->local = locals;
    return infinite && !loop.has_break;
}

static void loop_jump(VParser *p, VToken keyword) {
    VLoop *loop = p->loop;
    if (kind(p) == V_NAME && line(p) == keyword.line) {
        VToken name = expect(p, V_NAME, "a loop label");
        while (loop && !cf_str_eq(loop->name, name.text)) loop = loop->outer;
        if (!loop) cf_die(name.line, "V: unknown loop label '%.*s'", CF_STR_FMT(name.text));
    }
    if (!loop) cf_die(keyword.line, "V: break and continue require an enclosing for loop");
    bool is_break = keyword.kind == V_BREAK;
    if (is_break) loop->has_break = true;
    emit_defers(p, loop->defer_base);
    jump(p, is_break ? loop->end : loop->step);
}

static VLabel *goto_label(VParser *p, VToken name) {
    for (unsigned i = 0; i < p->label_count; i++)
        if (cf_str_eq(p->labels[i].name.text, name.text)) return &p->labels[i];
    if (p->label_count == MAX_LOCALS) cf_die(name.line, "V: too many named labels");
    VLabel *entry = &p->labels[p->label_count++];
    *entry = (VLabel){.name = name, .label = label(p)};
    return entry;
}

static void write_stderr(VParser *p, VValue text) {
    bool windows = cf_target_windows();
    VValue size = native_call(p, "strlen", TY_U64, &text, 1, 1);
    if (windows) size.type = TY_U32;
    VValue args[] = {constant(p, VT_INT, 2), text, size};
    native_call(p, windows ? "_write" : "write", windows ? VT_INT : VT_I64, args, 3, 3);
}

static void failure_exit(VParser *p, const char *prefix, VValue detail) {
    if (*prefix) write_stderr(p, string_constant(p, prefix));
    write_stderr(p, detail);
    write_stderr(p, string_constant(p, "\n"));
    VValue failed = constant(p, VT_INT, 1);
    native_call(p, "exit", VT_VOID, &failed, 1, 1);
}

static void exit_statement(VParser *p) {
    VToken callee = expect(p, V_NAME, "a terminating call");
    bool panic = cf_str_eq(callee.text, CF_STR_LIT("panic"));
    expect(p, '(', "'('");
    VValue value = expression(p, 1);
    require_type(callee.line, panic ? VT_STRING : VT_INT, value);
    expect(p, ')', "')'");
    if (panic) failure_exit(p, "V panic: ", value);
    else native_call(p, "exit", VT_VOID, &value, 1, 1);
    emit(p, OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
}

static void assert_statement(VParser *p, int at) {
    VValue test = condition(p);
    VToken message = {0};
    if (take(p, ',')) message = expect(p, V_STRING, "a literal assertion message");
    uint32_t ok = label(p);
    branch(p, OP_BRNZ, test.wire, ok);
    char text[64];
    snprintf(text, sizeof(text), "V: assertion failed at line %d", at);
    VValue detail = message.kind ? literal(p, v_store_string(message)) : string_constant(p, text);
    failure_exit(p, "", detail);
    mark(p, ok);
}

static bool statement(VParser *p) {
    VToken tok = token(p);
    if (take(p, ';')) return false;
    if (tok.kind == '{') return block(p, NULL);
    if (take(p, V_IF)) return if_control(p, NULL);
    if (take(p, V_MATCH)) return match_control(p, NULL);
    if (take(p, V_CT_IF)) return comptime_control(p, NULL, false);
    if (take(p, V_FOR)) return emit_for(p, (CfStr){0});
    if (take(p, V_BREAK) || take(p, V_CONTINUE)) {
        loop_jump(p, tok);
        return true;
    }
    if (take(p, V_RETURN)) {
        return_statement(p, tok.line);
        return true;
    }
    if (take(p, V_DEFER)) {
        record_defer(p);
        return false;
    }
    if (take(p, V_UNSAFE)) {
        bool previous = p->unsafe;
        p->unsafe = true;
        bool terminates = block(p, NULL);
        p->unsafe = previous;
        return terminates;
    }
    if (take(p, V_GOTO)) {
        if (!p->unsafe || p->in_defer) cf_die(tok.line, "V: goto requires unsafe outside defer");
        VLabel *target = goto_label(p, expect(p, V_NAME, "a goto label"));
        jump(p, target->label);
        return true;
    }
    if (take(p, V_ASSERT)) {
        assert_statement(p, tok.line);
        return false;
    }
    if (is_exit_call(p)) {
        exit_statement(p);
        return true;
    }
    if (tok.kind == V_NAME && peek(p) == ':') {
        if (p->in_defer) cf_die(tok.line, "V: labels in defer are unsupported");
        v_advance(&p->lex);
        v_advance(&p->lex);
        VLabel *entry = goto_label(p, tok);
        if (entry->defined) cf_die(tok.line, "V: duplicate label '%.*s'", CF_STR_FMT(tok.text));
        entry->defined = true;
        mark(p, entry->label);
        if (take(p, V_FOR)) return emit_for(p, tok.text);
        return false;
    }
    VLexer after_name = p->lex;
    if (tok.kind == V_NAME) v_advance(&after_name);
    if (assignment_start(p)) assignment(p, V_ASSIGN_STATEMENT);
    else if (tok.kind == V_ARROW || (tok.kind == V_NAME && (peek(p) == '(' || peek(p) == '.' || peek(p) == V_ARROW ||
                                  type_application_followed_by(after_name, '(')))) return expression(p, 1).terminates;
    else cf_die(tok.line, "V: unsupported statement near '%.*s'", CF_STR_FMT(tok.text));
    return false;
}

static VType builtin_type(VToken name) {
    static const struct { CfStr name; VType type; } types[] = {
        {CF_STR_INIT("int"), VT_INT}, {CF_STR_INIT("i32"), VT_INT},
        {CF_STR_INIT("bool"), VT_BOOL}, {CF_STR_INIT("string"), VT_STRING}, {CF_STR_INIT("IError"), VT_ERROR},
        {CF_STR_INIT("array"), VT_ARRAY_VIEW},
        {CF_STR_INIT("u8"), VT_BYTE}, {CF_STR_INIT("i8"), VT_I8},
        {CF_STR_INIT("char"), CHAR_MIN < 0 ? VT_I8 : VT_BYTE},
        {CF_STR_INIT("i16"), VT_I16}, {CF_STR_INIT("u16"), VT_U16},
        {CF_STR_INIT("i64"), VT_I64}, {CF_STR_INIT("isize"), VT_I64},
        {CF_STR_INIT("rune"), VT_RUNE}, {CF_STR_INIT("u32"), VT_RUNE},
        {CF_STR_INIT("f32"), VT_F32},
        {CF_STR_INIT("f64"), VT_F64}, {CF_STR_INIT("uint"), VT_USIZE},
        {CF_STR_INIT("usize"), VT_USIZE}, {CF_STR_INIT("u64"), VT_USIZE}, {CF_STR_INIT("voidptr"), VT_POINTER},
    };
    for (size_t i = 0; i < sizeof(types) / sizeof(*types); i++)
        if (cf_str_eq(name.text, types[i].name)) return types[i].type;
    return VT_VOID;
}

static bool type_starts(int k) {
    return k == V_NAME || k == '[' || k == '(' || k == '&' || k == V_AND || k == V_FN || k == V_CHAN || k == '?';
}

static VType parse_return_type(VParser *p) {
    int at = line(p);
    if (take(p, '!')) {
        VType payload = line(p) == at && type_starts(kind(p)) ? parse_type(p) : VT_VOID;
        return result_tag(payload, at);
    }
    return kind(p) == '{' ? VT_VOID : parse_type(p);
}

static VType parse_parameter_type(VParser *p, bool mutable, bool *variadic) {
    int at = line(p);
    *variadic = take(p, V_INCLUSIVE);
    VType type = parse_type(p);
    if (*variadic) {
        if (mutable) cf_die(at, "V: variadic parameters cannot be mutable");
        if (kind(p) != ')' && (kind(p) != ',' || peek(p) != ')'))
            cf_die(at, "V: the variadic parameter must be last");
        return array_tag(type, 0, at);
    }
    if (mutable) check_mutable_parameter(type, at);
    return type;
}

static VCallback parse_callback_signature(VParser *p, CfStr *names, bool interface_method) {
    VCallback signature = {0};
    if (interface_method) signature.params[signature.count++] = VT_POINTER;
    expect(p, '(', "'(' in callback signature");
    if (kind(p) != ')') {
        do {
            if (signature.count == MAX_CALL_ARGS) cf_die(line(p), "V: too many callback parameters");
            bool mutable = take(p, V_MUT);
            if (names) {
                names[signature.count] = expect(p, V_NAME, "a callback parameter name").text;
            } else if (kind(p) == V_NAME && (type_starts(peek(p)) || peek(p) == V_INCLUSIVE)) {
                v_advance(&p->lex);
            }
            VType type = parse_parameter_type(p, mutable, &signature.variadic);
            if (mutable) set_parameter_mutable(&signature.mutable_params, signature.count);
            signature.params[signature.count++] = type;
        } while (take(p, ',') && kind(p) != ')');
    }
    VToken close = expect(p, ')', "')' after callback parameters");
    if (line(p) == close.line && (type_starts(kind(p)) || kind(p) == '!'))
        signature.result = parse_return_type(p);
    native_parameter_count(signature.result, signature.count, close.line);
    return signature;
}

static VType parse_pointer_type(VParser *p) {
    unsigned depth = take(p, V_AND) ? 2 : 1;
    if (depth == 1) expect(p, '&', "'&' in pointer type");
    if (kind(p) == '[' || kind(p) == '?') {
        int at = line(p);
        return typed_pointer_tag(parse_type(p), depth, at);
    }
    VToken target = expect(p, V_NAME, "a pointer target type");
    int module = -1;
    if (take(p, '.')) {
        if (cf_str_eq(target.text, CF_STR_LIT("C")))
            return pointer_tag(expect(p, V_NAME, "a C struct name"), depth, true, VT_VOID);
        module = v_find_import(&p->program->files[p->file], target.text, false);
        if (module < 0) cf_die(target.line, "V: unknown module '%.*s'", CF_STR_FMT(target.text));
        target = expect(p, V_NAME, "a qualified pointer target type");
    } else {
        if (cf_str_eq(target.text, CF_STR_LIT("char")))
            return depth == 1 ? VT_C_STRING : pointer_tag(target, depth, false, VT_VOID);
        VType builtin = builtin_type(target);
        if (builtin == VT_STRING || builtin == VT_BYTE) return typed_pointer_tag(builtin, depth, target.line);
        if (builtin) return pointer_tag(target, depth, false, VT_VOID);
        VType bound = bound_type(p, target.text);
        if (record_type(bound) || array_type(bound) || underlying(bound) == VT_STRING)
            return typed_pointer_tag(bound, depth, target.line);
    }
    int generic = module < 0 ? unqualified_generic_record(p, target.text)
                             : find_generic_record((uint16_t)module, target.text);
    if (generic >= 0)
        return typed_pointer_tag(record_tag(specialize_record(p, generic, target, false)), depth, target.line);
    VType alias = module < 0 ? unqualified_alias(p, target) : accessible_alias(p, (uint16_t)module, target);
    if (array_type(alias) || underlying(alias) == VT_STRING) return typed_pointer_tag(alias, depth, target.line);
    VType record = record_name_type(p, module < 0 ? current_module(p) : (uint16_t)module, target);
    if (record) return typed_pointer_tag(record, depth, target.line);
    cf_die(target.line, "V: unsupported pointer target '%.*s'", CF_STR_FMT(target.text));
}

static uint32_t fixed_array_length(VParser *p) {
    int at = line(p);
    VStaticValue length = parse_static_value(p, CF_STR_LIT("array length"));
    if (!integer_width(length.type) || length.value.integer <= 0 || length.value.integer > INT32_MAX)
        cf_die(at, "V: fixed array length must be a positive int");
    return (uint32_t)length.value.integer;
}

static VType parse_tuple_type(VParser *p, int at) {
    VType items[V_MAX_TUPLE_ITEMS];
    uint8_t count = 0;
    enter(p);
    do {
        if (count == V_MAX_TUPLE_ITEMS) cf_die(at, "V: too many types in return tuple");
        items[count++] = parse_type(p);
    } while (take(p, ',') && kind(p) != ')');
    expect(p, ')', "')' after tuple types");
    p->depth--;
    if (count < 2) cf_die(at, "V: a return tuple needs at least two types");
    for (VType type = VT_RECORD_BASE; type < VT_RECORD_BASE + record_count; type++) {
        const VRecord *record = record_of(type);
        if (!record->is_tuple || record->field_count != count) continue;
        uint8_t i = 0;
        while (i < count && record->fields[i].type == items[i]) i++;
        if (i == count) return type;
    }
    VRecord *record = add_record(at);
    *record = (VRecord){.type = record->type, .alignment = 1, .module = V_MAX_MODULES,
                        .public = true, .laid_out = true, .is_tuple = true};
    size_t name_len = 0;
    for (uint8_t i = 0; i < count; i++) {
        VType item = items[i];
        VRecord *nested = record_type(item) ? record_of(item) : NULL;
        if (nested) layout_record(p, nested);
        uint32_t size = nested ? nested->size : cf_type_size(abi_type(item));
        uint32_t align = nested ? nested->alignment : cf_type_align(abi_type(item));
        if (align > record->alignment) record->alignment = align;
        uint64_t offset = ((uint64_t)record->size + align - 1) & ~(uint64_t)(align - 1);
        if (offset + size + record->alignment - 1 > INT32_MAX) cf_die(at, "V: return tuple layout is too large");
        add_field(record, (VField){.type = item, .offset = (uint32_t)offset}, at);
        record->size = (uint32_t)offset + size;
        record->has_array |= borrows_array(item);
        int n = snprintf(record->name + name_len, sizeof(record->name) - name_len,
                         "%c%s", i ? ',' : '(', type_name(item));
        if (n < 0 || (size_t)n >= sizeof(record->name) - name_len - 1)
            cf_die(at, "V: return tuple type name is too long");
        name_len += (size_t)n;
    }
    memcpy(record->name + name_len, ")", 2);
    record->size = (record->size + record->alignment - 1) & ~(record->alignment - 1);
    return record->type;
}

static VType parse_type(VParser *p) {
    int at = line(p);
    if (take(p, V_CHAN)) {
        enter(p);
        VType element = parse_type(p);
        p->depth--;
        return channel_tag(element, at);
    }
    if (take(p, '?')) {
        enter(p);
        VType payload = parse_type(p);
        p->depth--;
        return option_tag(p, payload, at);
    }
    if (take(p, V_FN)) {
        enter(p);
        VCallback signature = parse_callback_signature(p, NULL, false);
        p->depth--;
        return callback_tag(signature.result, signature.params, signature.count, signature.mutable_params,
                            signature.variadic, line(p));
    }
    if (take(p, '(')) return parse_tuple_type(p, at);
    if (take(p, '[')) {
        int at = line(p);
        uint32_t length = kind(p) == ']' ? 0 : fixed_array_length(p);
        expect(p, ']', "']' in array type");
        enter(p);
        VType element = parse_type(p);
        p->depth--;
        return array_tag(element, length, at);
    }
    if (kind(p) == '&' || kind(p) == V_AND) return parse_pointer_type(p);
    VToken name = expect(p, V_NAME, "a type");
    if (cf_str_eq(name.text, CF_STR_LIT("map")) && take(p, '[')) {
        enter(p);
        VType key = parse_type(p);
        expect(p, ']', "']' in map type");
        VType value = parse_type(p);
        p->depth--;
        return map_tag(key, value, at);
    }
    VType bound = bound_type(p, name.text);
    if (bound) return bound;
    VType builtin = builtin_type(name);
    if (builtin != VT_VOID) return builtin;
    const VRecord *record;
    if (take(p, '.')) {
        if (cf_str_eq(name.text, CF_STR_LIT("C"))) {
            VToken type = expect(p, V_NAME, "a C type name");
            VType alias = c_alias_type(p, type);
            if (alias) return alias;
            VType record = host_c_record_type(type);
            if (record) return record;
            cf_die(type.line, "V: unsupported C type 'C.%.*s'", CF_STR_FMT(type.text));
        }
        int imported = v_find_import(&p->program->files[p->file], name.text, false);
        if (imported < 0) cf_die(name.line, "V: unknown module '%.*s'", CF_STR_FMT(name.text));
        name = expect(p, V_NAME, "a type name after module qualifier");
        VType alias = accessible_alias(p, (uint16_t)imported, name);
        if (alias) return alias;
        int generic = find_generic_record((uint16_t)imported, name.text);
        if (generic >= 0) return record_tag(specialize_record(p, generic, name, true));
        record = accessible_record(p, (uint16_t)imported, name);
    } else {
        VType alias = unqualified_alias(p, name);
        if (alias) return alias;
        int generic = unqualified_generic_record(p, name.text);
        if (generic >= 0) return record_tag(specialize_record(p, generic, name, true));
        record = unqualified_record(p, name);
    }
    if (!record) cf_die(name.line, "V: unsupported type '%.*s'", CF_STR_FMT(name.text));
    return record_tag(record);
}

static bool c_abi_scalar(VType type) {
    return type == VT_VOID || type == VT_INT || type == VT_I64 || type == VT_BOOL ||
           type == VT_USIZE || narrow_integer(type) || type == VT_RUNE || floating(type);
}

static bool c_callback_component(VType type) {
    type = underlying(type);
    return c_abi_scalar(type) || type == VT_POINTER || type == VT_C_STRING;
}

static bool c_abi_type(VType type) {
    if (callback_type(type)) {
        const VCallback *signature = callback_of(type);
        if (has_mutable_parameters(signature->mutable_params)) return false;
        if (!c_callback_component(signature->result)) return false;
        for (uint8_t i = 0; i < signature->count; i++)
            if (!c_callback_component(signature->params[i])) return false;
        return true;
    }
    if (pointer_type(type) &&
        underlying(pointer_types.data[underlying(type) - VT_POINTER_BASE].target) == VT_STRING) return false;
    type = underlying(type);
    return c_abi_scalar(type) || (type != VT_NIL && c_pointer(type));
}

static bool c_symbol(CfStr name) {
    if (!name.len || name.len >= CF_IDENT_SIZE) return false;
    if (!isalpha((unsigned char)name.ptr[0]) && name.ptr[0] != '_') return false;
    for (size_t i = 1; i < name.len; i++)
        if (!isalnum((unsigned char)name.ptr[i]) && name.ptr[i] != '_') return false;
    return true;
}

static bool foreign_declaration(VLexer lex) {
    if (lex.token.kind != V_FN) return false;
    v_advance(&lex);
    if (lex.token.kind != V_NAME || !cf_str_eq(lex.token.text, CF_STR_LIT("C"))) return false;
    v_advance(&lex);
    return lex.token.kind == '.';
}

static void skip_alias_target(VParser *p);

static VType foreign_type(VParser *p) {
    int at = line(p);
    if (p->declaring_records) {
        skip_alias_target(p);
        return VT_VOID;
    }
    VType type = parse_type(p);
    if (type == VT_VOID || !c_abi_type(type))
        cf_die(at, "V: unsupported C ABI type");
    return type;
}

static void save_foreign(VParser *p, VForeign signature, const VType *params) {
    VToken symbol = {signature.name, V_NAME, signature.line};
    VForeign *previous = find_foreign(signature.name);
    if (previous) {
        if (previous->constant != signature.constant)
            cf_die(symbol.line, "V: '%.*s' declared as both a C constant and a function", CF_STR_FMT(symbol.text));
        const VType *previous_params = signature.count && previous->count
            ? foreign_params.data + previous->param_offset : NULL;
        bool matches = previous->count == signature.count && previous->variadic == signature.variadic &&
                       same_abi_type(foreign_abi_type(previous->result, symbol.line),
                                     foreign_abi_type(signature.result, symbol.line));
        for (uint8_t i = 0; matches && i < signature.count; i++)
            matches = same_abi_type(foreign_abi_type(previous_params[i], symbol.line),
                                    foreign_abi_type(params[i], symbol.line));
        if (!matches) cf_die(symbol.line, "V: conflicting C ABI signatures for '%.*s'", CF_STR_FMT(symbol.text));
        if (previous->result != signature.result ||
            (signature.count && memcmp(previous_params, params, signature.count * sizeof(*params))))
            cf_die(symbol.line, "V: conflicting C declaration for '%.*s'", CF_STR_FMT(symbol.text));
        previous->noreturn |= signature.noreturn;
        signature.noreturn = previous->noreturn;
        if (previous->c_extern) return;
        signature.param_offset = previous->param_offset;
    }
    if ((p->bridge_context || signature.constant) && !signature.variadic && !signature.c_extern) {
        if (previous && previous->header_file) return;
        const VFile *file = &p->program->files[p->file];
        char canonical[PATH_MAX];
        const char *path = file->path ? file->path : p->program->root;
        if (realpath(path, canonical)) path = canonical;
        char bridge[CF_IDENT_SIZE];
        snprintf(bridge, sizeof(bridge), "__cf_v_h_%08x_%08x",
                 cf_str_hash(cf_str_cstr(path)), cf_str_hash(signature.name));
        signature.id = declare_external(p, cf_str_cstr(bridge), signature.result, params,
                                        signature.count, false);
        signature.header_file = p->file + 1;
    } else {
        if (previous && !signature.c_extern) return;
        signature.id = declare_external(p, signature.name, signature.result, params,
                                        signature.count, signature.variadic);
    }
    if (previous) *previous = signature;
    else {
        if (foreign_count == MAX_EXTERNS) cf_die(symbol.line, "V: too many C declarations");
        signature.param_offset = (uint32_t)foreign_params.count;
        if (signature.count) {
            size_t end = foreign_params.count + signature.count;
            VType *data = cf_vec_reserve(foreign_params.data, &foreign_params.capacity, end, sizeof(*data));
            if (!data) cf_die(symbol.line, "V: cannot allocate C function parameters");
            foreign_params.data = data;
            memcpy(data + foreign_params.count, params, signature.count * sizeof(*params));
            foreign_params.count = end;
        }
        foreign_functions[foreign_count++] = signature;
    }
}

static void register_foreign(VParser *p, bool c_extern, bool noreturn) {
    expect(p, V_FN, "'fn'");
    expect(p, V_NAME, "'C'");
    expect(p, '.', "'.' in C declaration");
    VToken symbol = expect(p, V_NAME, "a C function name");
    if (!c_symbol(symbol.text)) cf_die(symbol.line, "V: invalid C function name");
    VForeign signature = {.name = symbol.text, .line = symbol.line, .c_extern = c_extern, .noreturn = noreturn};
    VType params[MAX_CALL_ARGS];
    expect(p, '(', "'(' in C declaration");
    if (kind(p) != ')') {
        do {
            if (kind(p) == V_NAME && peek(p) == V_INCLUSIVE) v_advance(&p->lex);
            if (take(p, V_INCLUSIVE)) {
                signature.variadic = true;
                if (kind(p) != ')') foreign_type(p);
                break;
            }
            if (signature.count == MAX_CALL_ARGS) cf_die(line(p), "V: too many C parameters");
            if (kind(p) == V_NAME && type_starts(peek(p)))
                v_advance(&p->lex);
            params[signature.count++] = foreign_type(p);
        } while (take(p, ',') && kind(p) != ')');
    }
    VToken close = expect(p, ')', "')' after C parameters");
    if (line(p) == close.line && type_starts(kind(p)))
        signature.result = foreign_type(p);
    if (!p->declaring_records) save_foreign(p, signature, params);
}

static void register_foreign_constant(VParser *p) {
    VToken symbol = expect(p, V_NAME, "a C constant name");
    if (!c_symbol(symbol.text)) cf_die(symbol.line, "V: invalid C constant name");
    VType type = foreign_type(p);
    take(p, ';');
    if (p->declaring_records) return;
    if (callback_type(type)) cf_die(symbol.line, "V: C constants cannot have a callback type");
    save_foreign(p, (VForeign){.name = symbol.text, .line = symbol.line, .result = type, .constant = true}, NULL);
}

static void check_header_bridge(const VProgram *program, uint16_t file, int at) {
    if ((!cli_input && !(g_cf.cli_flags & CLI_HOSTED)) || g_cf.target_arch != HOST_ARCH ||
        strcmp(v_target_platform(), v_host_platform()) != 0) {
        g_cf.diagnostic_file = program->files[file].path;
        cf_die(at, "V: C header bridges require hosted output for this host");
    }
}

static void collect_c_header_bridges(const VProgram *program) {
    bool referenced[MAX_EXTERNS] = {0};
    for (uint32_t i = 0; i < g_cf.node_count; i++) {
        const Node *node = &g_cf.nodes[i];
        if (node->op == OP_EXTERN_CALL) referenced[node->imm] = true;
    }
    for (unsigned i = 0; i < foreign_count; i++) {
        const VForeign *function = &foreign_functions[i];
        if (!function->header_file || !referenced[function->id]) continue;
        uint16_t file = function->header_file - 1;
        check_header_bridge(program, file, function->line);
        v_use_header_bridge(file, function->id, function->name, function->constant, function->line);
    }
    for (size_t i = 0; i < globals.count; i++) {
        const VGlobal *global = &globals.data[i];
        if (!global->c_initializer.kind || !referenced[global->c_address]) continue;
        check_header_bridge(program, global->file, global->line);
        bool c_typedef = pointer_types.data[global->type - VT_POINTER_BASE].c_typedef ||
            find_alias(V_C_NAMESPACE, global->c_type.text);
        v_use_c_global(global->file, global->c_address, global->c_type.text, global->c_initializer.text,
                       c_typedef, global->line);
    }
}

static void save_field_default(VField *field, VLexer expression) {
    if (field_defaults.count == UINT32_MAX) cf_die(expression.token.line, "V: too many field initializers");
    VFieldDefault *data = cf_vec_reserve(field_defaults.data, &field_defaults.capacity,
                                       field_defaults.count + 1, sizeof(*data));
    if (!data) cf_die(expression.token.line, "V: out of memory for struct field defaults");
    field_defaults.data = data;
    data[field_defaults.count++] = (VFieldDefault){.expression = expression, .function = WIRE_NONE};
    field->default_expression = (uint32_t)field_defaults.count;
}

static bool c_constant_reference(VLexer lex);
static VType constant_cast_type(VToken token);
static void skip_constant_args(VParser *p);
static void skip_constant_fallback(VParser *p);

static bool defer_named_field_default(VParser *p, VField *field, bool allow_reference) {
    VLexer start = p->lex, after = start;
    if (after.token.kind != V_NAME) return false;
    v_advance(&after);
    bool qualified = after.token.kind == '.';
    if (qualified) {
        v_advance(&after);
        if (after.token.kind != V_NAME) return false;
        v_advance(&after);
    }
    if (after.token.kind == '(') {
        if (!qualified && (constant_cast_type(start.token) || cf_str_eq(start.token.text, CF_STR_LIT("sizeof"))))
            return false;
        p->lex = after;
        v_advance(&p->lex);
        skip_constant_args(p);
        if (take(p, V_OR_BLOCK)) skip_constant_fallback(p);
    } else {
        if (!allow_reference || after.token.kind == '{' || after.token.kind == '[') return false;
        if (after.token.line == start.token.line && after.token.kind != '}' &&
            after.token.kind != ';' && after.token.kind != '@') return false;
        p->lex = after;
    }
    save_field_default(field, start);
    return true;
}

static void register_field_default(VParser *p, VField *field) {
    if (callback_type(field->type) && kind(p) == V_FN) {
        save_field_default(field, p->lex);
        skip_alias_target(p);
        if (kind(p) != '{') cf_die(line(p), "V: expected a callback body");
        skip_block(&p->lex);
        return;
    }
    if (underlying(field->type) == VT_ERROR && kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("none"))) {
        v_advance(&p->lex);
        field->has_default = true;
        return;
    }
    if (c_constant_reference(p->lex)) {
        VLexer after = p->lex;
        for (int i = 0; i < 3; i++) v_advance(&after);
        if (!arith_op(after.token.kind)) {
            /* The declaration and its C header bridge are registered after layout. */
            save_field_default(field, p->lex);
            p->lex = after;
            return;
        }
    }
    if (enum_type(field->type)) {
        if (!take(p, '.')) {
            VToken name = expect(p, V_NAME, "an enum type name");
            if (unqualified_alias(p, name) != field->type)
                cf_die(name.line, "V: expected a member of '%s'", type_name(field->type));
            expect(p, '.', "'.' before enum member");
        }
        field->initial.integer = find_enum_member(field->type, expect(p, V_NAME, "an enum member"));
        field->has_default = true;
        return;
    }
    VLexer start = p->lex;
    bool negative = take(p, '-');
    bool positive = !negative && take(p, '+');
    VToken value = token(p);
    VType type = underlying(field->type);
    bool literal = true;
    if (!negative && !positive && (c_pointer(type) || callback_type(type)) && take(p, V_UNSAFE)) {
        expect(p, '{', "'{' before nil");
        VToken nil = expect(p, V_NAME, "nil");
        if (!cf_str_eq(nil.text, CF_STR_LIT("nil"))) cf_die(nil.line, "V: expected nil as a pointer default");
        expect(p, '}', "'}' after nil");
        field->initial.integer = 0;
    } else if (type == VT_RUNE && !negative && !positive && take(p, V_RUNE)) {
        field->initial.integer = v_rune_value(value);
    } else if ((type == VT_INT || type == VT_I64 || type == VT_USIZE ||
               narrow_integer(type) || type == VT_RUNE || floating(type)) &&
               take(p, V_INTEGER)) {
        int64_t integer = signed_integer_literal(value, negative, type);
        if (type == VT_USIZE && integer < 0) cf_die(value.line, "V: negative usize default");
        if (type == VT_RUNE && integer < 0) cf_die(value.line, "V: negative rune default");
        if (narrow_integer(type) && !fits_narrow_integer(type, integer, false))
            cf_die(value.line, "V: integer default overflows %s", type_name(type));
        if (floating(type)) field->initial.real = (double)integer;
        else field->initial.integer = integer;
    } else if (floating(type) && take(p, V_FLOAT)) {
        double real = float_literal(value);
        field->initial.real = negative ? -real : real;
    } else if (!negative && !positive && type == VT_BOOL &&
               (take(p, V_TRUE) || take(p, V_FALSE))) {
        field->initial.integer = value.kind == V_TRUE;
    } else if (!negative && !positive && type == VT_STRING && take(p, V_STRING)) {
        field->initial.string = v_store_string(value);
    } else {
        literal = false;
    }
    if (!literal || arith_op(kind(p))) {
        p->lex = start;
        VStaticValue initial = parse_static_value(p, field->name);
        if (initial.type != type && initial.type != field->type) {
            bool integer = initial.type == VT_INT || initial.type == VT_RUNE;
            bool fits = integer && (type == VT_I64 || (type == VT_INT && initial.value.integer <= INT32_MAX) ||
                (narrow_integer(type) &&
                fits_narrow_integer(type, initial.value.integer, false)) ||
                ((type == VT_RUNE || type == VT_USIZE) && initial.value.integer >= 0));
            if (!fits && !(floating(type) && (initial.type == VT_INT || floating(initial.type))))
                cf_die(value.line, "V: expected a %s constant as a struct field default", type_name(field->type));
            initial = cast_static_value(initial, type, value.line);
        }
        field->initial = initial.value;
    }
    field->has_default = true;
}

static VStaticValue integer_bits(VType type, uint64_t bits) {
    unsigned width = integer_width(type);
    uint64_t mask = UINT64_MAX >> (64 - width);
    bits &= mask;
    if (!unsigned_integer(type) && (bits & (UINT64_C(1) << (width - 1)))) bits |= ~mask;
    VStaticValue value = {.type = type};
    memcpy(&value.value.integer, &bits, sizeof(bits));
    return value;
}

static VType static_integer_type(VStaticValue left, VStaticValue right, VToken op) {
    if (!integer_width(left.type) || !integer_width(right.type))
        cf_die(op.line, "V: constant operator requires integer operands");
    if (left.type == right.type || op.kind == V_SHL || op.kind == V_SHR || op.kind == V_USHR)
        return left.type;
    if (left.type == VT_USIZE || right.type == VT_USIZE) {
        VStaticValue other = left.type == VT_USIZE ? right : left;
        if (other.value.integer < 0 || other.type == VT_I64)
            cf_die(op.line, "V: incompatible integer types in constant expression");
        return VT_USIZE;
    }
    if (left.type == VT_INT) {
        VStaticValue swap = left;
        left = right;
        right = swap;
    }
    if (left.type == VT_I64 || right.type == VT_I64) return VT_I64;
    if (right.type == VT_INT && narrow_integer(left.type) &&
        fits_narrow_integer(left.type, right.value.integer, false)) return left.type;
    return VT_INT;
}

static VStaticValue fold_integer(VStaticValue left, VStaticValue right, VToken op) {
    VType type = static_integer_type(left, right, op);
    unsigned width = integer_width(type);
    uint64_t mask = UINT64_MAX >> (64 - width);
    uint64_t a = (uint64_t)left.value.integer, b = (uint64_t)right.value.integer;
    uint64_t bits;
    switch (op.kind) {
    case '+': bits = a + b; break;
    case '-': bits = a - b; break;
    case '*': bits = a * b; break;
    case '/': case '%': {
        if (!b) cf_die(op.line, "V: division by zero in constant expression");
        if (unsigned_integer(type)) {
            bits = op.kind == '/' ? a / b : a % b;
        } else {
            int64_t dividend = left.value.integer, divisor = right.value.integer;
            if (dividend == INT64_MIN && divisor == -1)
                cf_die(op.line, "V: signed division overflows in constant expression");
            bits = op.kind == '/' ? dividend / divisor : dividend % divisor;
        }
        break;
    }
    case '&': bits = a & b; break;
    case '|': bits = a | b; break;
    case '^': bits = a ^ b; break;
    case V_SHL: case V_SHR: case V_USHR:
        if (b >= width) cf_die(op.line, "V: shift count out of range in constant expression");
        if (op.kind == V_SHL) {
            bits = a << b;
        } else {
            bits = (a & mask) >> b;
            if (op.kind == V_SHR && !unsigned_integer(type) && left.value.integer < 0)
                bits |= mask ^ (mask >> b);
        }
        break;
    default: cf_die(op.line, "V: unsupported constant operator");
    }
    return integer_bits(type, bits);
}

static VType constant_cast_type(VToken token) {
    VType type = builtin_type(token);
    return type == VT_INT || type == VT_I64 || narrow_integer(type) || type == VT_RUNE || type == VT_USIZE ||
        floating(type) ? type : VT_VOID;
}

static VType constant_alias_cast(VParser *p, VLexer *lex) {
    VLexer after = *lex;
    VToken name = after.token;
    if (name.kind != V_NAME) return VT_VOID;
    v_advance(&after);
    int module = -1;
    if (after.token.kind == '.') {
        module = v_find_import(&p->program->files[p->file], name.text, false);
        if (module < 0) return VT_VOID;
        v_advance(&after);
        name = after.token;
        if (name.kind != V_NAME) return VT_VOID;
        v_advance(&after);
    }
    if (after.token.kind != '(') return VT_VOID;
    *lex = after;
    if (p->scanning_static) return VT_VOID;
    VType alias = module < 0 ? unqualified_alias(p, name) : accessible_alias(p, (uint16_t)module, name);
    VType base = underlying(alias);
    if (!alias || enum_type(alias) || (!integer_width(base) && !floating(base))) return VT_VOID;
    return alias;
}

static void resolve_constant(VParser *p, VConstant *value);

static VStaticValue parse_static_condition(VParser *p, CfStr name) {
    VStaticValue value = {0};
    bool otherwise = false, chosen = false;
    enter(p);
    do {
        bool enabled = otherwise || comptime_condition(p, 1);
        if (kind(p) != '{') cf_die(line(p), "V: expected a compile-time constant branch");
        if (enabled && !chosen) {
            chosen = true;
            v_advance(&p->lex);
            value = parse_static_value(p, name);
            expect(p, '}', "'}' after compile-time constant");
        } else {
            skip_block(&p->lex);
        }
        if (otherwise || !take(p, V_CT_ELSE)) break;
        otherwise = !take(p, V_CT_IF);
    } while (true);
    p->depth--;
    if (!chosen) cf_die(line(p), "V: no selected branch for constant '%.*s'", CF_STR_FMT(name));
    return value;
}

static VStaticValue coerce_static_element(VStaticValue value, VType type, int at) {
    if (!type || !value.type || value.type == type) return value;
    if (record_type(type) && underlying(type) == underlying(value.type)) {
        value.type = type;
        return value;
    }
    if (value.type == VT_INT || value.type == VT_RUNE) {
        int64_t number = value.value.integer;
        if (narrow_integer(type)) {
            if (!fits_narrow_integer(type, number, false))
                cf_die(at, "V: constant array element overflows %s", type_name(type));
            return cast_static_value(value, type, at);
        }
        if (type == VT_INT || type == VT_I64 || ((type == VT_RUNE || type == VT_USIZE) && number >= 0) || floating(type))
            return cast_static_value(value, type, at);
    }
    if (type == VT_F32 && value.type == VT_F64) return cast_static_value(value, type, at);
    cf_die(at, "V: constant array elements must have one type");
}

static size_t reserve_static_items(size_t count, int at) {
    size_t base = static_array_items.count;
    if (!count) return base;
    VStaticValue *data = cf_vec_reserve(static_array_items.data, &static_array_items.capacity,
                                       base + count, sizeof(*data));
    if (!data) cf_die(at, "V: cannot collect constant collection elements");
    static_array_items.data = data;
    static_array_items.count += count;
    return base;
}

static void collect_static_items(const VStaticValue *items, size_t count, int at) {
    size_t base = reserve_static_items(count, at);
    if (count) memcpy(static_array_items.data + base, items, count * sizeof(*items));
}

static uint32_t finish_static_items(size_t base, bool save, int at) {
    size_t count = static_array_items.count - base;
    static_array_items.count = base;
    size_t first = array_constants.count;
    if (save && count) {
        if (count > UINT32_MAX - first) cf_die(at, "V: too many constant collection elements");
        VStaticValue *data = cf_vec_reserve(array_constants.data, &array_constants.capacity,
                                            first + count, sizeof(*data));
        if (!data) cf_die(at, "V: cannot allocate constant collection literal");
        array_constants.data = data;
        memcpy(data + first, static_array_items.data + base, count * sizeof(*data));
        array_constants.count += count;
    }
    return (uint32_t)first;
}

static bool fixed_array_initializer(VLexer lex) {
    do {
        unsigned brackets = 0;
        int at;
        do {
            if (!lex.token.kind) return false;
            at = lex.token.line;
            if (lex.token.kind == '[') brackets++;
            if (lex.token.kind == ']') brackets--;
            v_advance(&lex);
        } while (brackets);
        if (lex.token.line != at) return false;
    } while (lex.token.kind == '[');
    while (lex.token.kind == '&' || lex.token.kind == V_AND || lex.token.kind == '?') v_advance(&lex);
    if (lex.token.kind != V_NAME) return false;
    v_advance(&lex);
    if (lex.token.kind == '.') {
        v_advance(&lex);
        if (lex.token.kind != V_NAME) return false;
        v_advance(&lex);
    }
    return lex.token.kind == '{' || type_application_followed_by(lex, '{');
}

static VStaticValue parse_fixed_array_constant(VParser *p, CfStr name, int at) {
    if (p->scanning_static) {
        skip_alias_target(p);
        if (kind(p) != '{') cf_die(line(p), "V: expected '{' after fixed array type");
        skip_block(&p->lex);
        return (VStaticValue){0};
    }
    VType type = parse_type(p);
    VArrayType array = array_of(type);
    expect(p, '{', "'{' after fixed array type");
    VStaticValue initial = {0};
    if (!take(p, '}')) {
        enter(p);
        VToken field = expect(p, V_NAME, "init in fixed array literal");
        if (!cf_str_eq(field.text, CF_STR_LIT("init"))) cf_die(field.line, "V: expected init in fixed array literal");
        expect(p, ':', "':' after init");
        initial = coerce_static_element(parse_static_value(p, name), array.element, at);
        take(p, ',');
        expect(p, '}', "'}' after fixed array initializer");
        p->depth--;
    }
    size_t base = static_array_items.count;
    collect_static_items(&initial, 1, at);
    uint32_t first = finish_static_items(base, true, at);
    return (VStaticValue){.type = type, .first = first, .count = array.length, .repeated = true};
}

static VStaticValue parse_static_array(VParser *p, CfStr name) {
    int at = line(p);
    if (peek(p) == ']') {
        VType type = parse_type(p);
        expect(p, '{', "'{' after constant array type");
        expect(p, '}', "'}' for an empty constant array");
        return (VStaticValue){.type = type};
    }
    if (fixed_array_initializer(p->lex)) return parse_fixed_array_constant(p, name, at);
    expect(p, '[', "'[' in constant array");
    size_t base = static_array_items.count;
    bool save = p->declaring_records || p->saving_static;
    enter(p);
    VType element = VT_VOID;
    uint32_t count = 0;
    bool pending = false;
    do {
        if (!kind(p)) cf_die(at, "V: unterminated constant array literal");
        int element_line = line(p);
        VType expected = p->expected_enum;
        p->expected_enum = enum_type(element) ? element : VT_VOID;
        VStaticValue value = parse_static_value(p, name);
        p->expected_enum = expected;
        if (!count) element = value.type;
        if (count == UINT32_MAX) cf_die(at, "V: too many constant array elements");
        value = coerce_static_element(value, element, element_line);
        pending |= !value.type;
        if (save && !pending) collect_static_items(&value, 1, at);
        count++;
        take(p, ',');
    } while (kind(p) != ']');
    expect(p, ']', "']' after constant array");
    p->depth--;
    bool fixed = take(p, '!');
    uint32_t first = finish_static_items(base, save && !pending, at);
    if (pending) return (VStaticValue){0};
    VType type = array_tag(element, fixed ? count : 0, at);
    return (VStaticValue){.type = type, .first = first, .count = count};
}

static VStaticValue parse_static_map(VParser *p, CfStr name) {
    int at = expect(p, '{', "'{' in constant map").line;
    size_t base = static_array_items.count;
    bool save = p->declaring_records || p->saving_static, pending = false;
    VType key = VT_VOID, value = VT_VOID;
    uint32_t count = 0;
    enter(p);
    do {
        int entry_line = line(p);
        VStaticValue items[2];
        items[0] = parse_static_value(p, name);
        expect(p, ':', "':' after map key");
        items[1] = parse_static_value(p, name);
        if (!count) {
            key = items[0].type;
            value = items[1].type;
        }
        if ((key && items[0].type && key != items[0].type) ||
            (value && items[1].type && value != items[1].type))
            cf_die(entry_line, "V: constant map keys and values must have consistent types");
        pending |= !items[0].type || !items[1].type;
        if (save && !pending) {
            VType base_key = underlying(key);
            if (!integer_width(base_key) && base_key != VT_STRING)
                cf_die(entry_line, "V: unsupported map key type '%s'", type_name(key));
            for (size_t i = base; i < static_array_items.count; i += 2) {
                const VStaticValue *existing = &static_array_items.data[i];
                bool equal = base_key == VT_STRING
                    ? !strcmp(g_cf.str_pool + existing->value.string, g_cf.str_pool + items[0].value.string)
                    : existing->value.integer == items[0].value.integer;
                if (equal) cf_die(entry_line, "V: duplicate key in constant map literal");
            }
            collect_static_items(items, 2, at);
        }
        if (count == UINT32_MAX / 2) cf_die(at, "V: too many constant map entries");
        count++;
        take(p, ',');
    } while (!take(p, '}'));
    p->depth--;
    uint32_t first = finish_static_items(base, save && !pending, at);
    if (pending) return (VStaticValue){0};
    return (VStaticValue){.type = map_tag(key, value, at), .first = first, .count = count};
}

static bool static_record_literal(VLexer lex, VLexer *body) {
    if (lex.token.kind != V_NAME) return false;
    v_advance(&lex);
    if (lex.token.kind == '.') {
        v_advance(&lex);
        if (lex.token.kind != V_NAME) return false;
        v_advance(&lex);
    }
    if (lex.token.kind != '{') return false;
    *body = lex;
    return true;
}

static VStaticValue parse_static_record(VParser *p, CfStr constant_name, VLexer body) {
    if (p->scanning_static) {
        p->lex = body;
        skip_block(&p->lex);
        return (VStaticValue){0};
    }
    int at = line(p);
    VType type = parse_type(p);
    if (!record_type(type) || record_of(type)->is_sum || record_of(type)->is_union ||
        record_of(type)->is_interface || record_of(type)->is_map)
        cf_die(at, "V: expected a struct type in constant literal");
    VRecord *record = record_of(type);
    layout_record(p, record);
    if (record->noinit && record->module != current_module(p))
        cf_die(at, "V: @[noinit] struct '%s' can only be initialized in its own module", record->name);
    expect(p, '{', "'{' in constant struct literal");
    size_t base = reserve_static_items(record->field_count, at);
    if (record->field_count)
        memset(static_array_items.data + base, 0, record->field_count * sizeof(*static_array_items.data));
    size_t initialized = begin_field_set(record, at);
    bool named = kind(p) == V_NAME && peek(p) == ':';
    uint32_t position = 0;
    enter(p);
    while (!take(p, '}')) {
        int field_at = line(p), index;
        if (named) {
            VToken name = expect(p, V_NAME, "a field name");
            expect(p, ':', "':' after field name");
            index = field_index(record, name.text);
            if (index < 0) cf_die(name.line, "V: unknown field '%.*s' of '%s'", CF_STR_FMT(name.text), record->name);
        } else {
            if (position == record->field_count) cf_die(field_at, "V: too many fields in '%s' literal", record->name);
            index = (int)position++;
        }
        const VField *field = &record->fields[index];
        check_field_access(p, record, field, field_at);
        mark_field_initialized(record, initialized + (size_t)index, field_at);
        VType expected = p->expected_enum;
        p->expected_enum = enum_type(field->type) ? field->type : VT_VOID;
        VStaticValue value = coerce_static_element(parse_static_value(p, constant_name), field->type, field_at);
        static_array_items.data[base + (size_t)index] = value;
        p->expected_enum = expected;
        if (!take(p, ',') && kind(p) != '}' && (!named || line(p) == field_at))
            cf_die(line(p), "V: expected ',' or '}' after field value");
    }
    p->depth--;
    if (position && position != record->field_count)
        cf_die(at, "V: positional '%s' literal requires all fields", record->name);
    check_required_fields(p, type, initialized, at);
    initialized_fields.count = initialized;
    uint32_t first = finish_static_items(base, true, at);
    return (VStaticValue){.type = type, .first = first, .count = record->field_count};
}

static VStaticValue cast_static_value(VStaticValue value, VType type, int at) {
    value.type = underlying(value.type);
    bool integer = integer_width(value.type) != 0;
    if (!integer && !floating(value.type)) cf_die(at, "V: constant cast requires a number");
    if (floating(type)) {
        double real = floating(value.type) ? value.value.real : value.type == VT_USIZE
            ? (double)(uint64_t)value.value.integer : (double)value.value.integer;
        if (type == VT_F32) real = (float)real;
        return (VStaticValue){.type = type, .value.real = real};
    }
    if (!integer) {
        bool uns = unsigned_integer(type);
        double result = trunc(value.value.real);
        double limit = ldexp(1.0, (int)integer_width(type) - !uns);
        if (!(result >= (uns ? 0.0 : -limit) && result < limit))
            cf_die(at, "V: constant cast overflows %s", type_name(type));
        uint64_t bits = uns ? (uint64_t)result : (uint64_t)(int64_t)result;
        return integer_bits(type, bits);
    }
    int64_t n = value.value.integer;
    if (narrow_integer(type)) {
        if (!fits_narrow_integer(type, n, true)) cf_die(at, "V: constant cast overflows %s", type_name(type));
        n = narrow_integer_value(type, n);
    }
    switch (type) {
    case VT_RUNE: n = (uint32_t)n; break;
    case VT_INT: n = (int32_t)n; break;
    }
    return (VStaticValue){.type = type, .value.integer = n};
}

static VStaticValue signed_static_value(VStaticValue value, VToken token, bool negative) {
    if (integer_width(value.type)) {
        uint64_t bits = (uint64_t)value.value.integer;
        return integer_bits(value.type, negative ? 0 - bits : bits);
    }
    if (floating(value.type)) {
        if (negative) value.value.real = -value.value.real;
    } else if (value.type) {
        cf_die(token.line, "V: unary sign requires a numeric constant");
    }
    return value;
}

static VStaticValue parse_define_value(VParser *p, int at) {
    expect(p, '(', "'(' after $d");
    VToken token = expect(p, V_STRING, "a define name in $d");
    CfStr name = cf_str(token.text.ptr + 1, token.text.len - 2);
    expect(p, ',', "',' before the $d default value");
    enter(p);
    VStaticValue value = parse_static_value(p, name);
    p->depth--;
    expect(p, ')', "')' after the $d default value");
    if (!value.type) return value;
    if (value.type != VT_BOOL && value.type != VT_STRING && !integer_width(value.type) && !floating(value.type))
        cf_die(at, "V: $d requires a scalar default value");

    const char *input = NULL;
    for (uint32_t i = g_cf.cli_def_count; i; i--) {
        if (!cf_str_eq(name, cf_str_cstr(g_cf.cli_defs_name[i - 1]))) continue;
        input = g_cf.cli_defs_val[i - 1];
        break;
    }
    if (!input) return value;
    if (value.type == VT_STRING) {
        if (p->declaring_records || p->saving_static) value.value.string = cf_store_literal(input, strlen(input) + 1);
        return value;
    }
    if (value.type == VT_BOOL) {
        if (!strcmp(input, "true") || !strcmp(input, "1")) value.value.integer = true;
        else if (!strcmp(input, "false") || !strcmp(input, "0")) value.value.integer = false;
        else cf_die(at, "V: expected a bool value for -D%.*s", CF_STR_FMT(name));
        return value;
    }
    VLexer lex = {.next = input, .token.line = at};
    v_advance(&lex);
    bool negative = lex.token.kind == '-';
    if (negative || lex.token.kind == '+') v_advance(&lex);
    VToken number = lex.token;
    v_advance(&lex);
    if (lex.token.kind || (number.kind != V_INTEGER && !(number.kind == V_FLOAT && floating(value.type))))
        cf_die(at, "V: expected a numeric literal for -D%.*s", CF_STR_FMT(name));
    if (floating(value.type)) {
        double result = number.kind == V_FLOAT ? float_literal(number)
                                               : (double)signed_integer_literal(number, false, VT_I64);
        result = negative ? -result : result;
        value.value.real = value.type == VT_F32 ? (float)result : result;
    } else {
        VType wide = value.type == VT_USIZE || value.type == VT_RUNE ? value.type : VT_I64;
        int64_t result = signed_integer_literal(number, negative, wide);
        if ((negative && unsigned_integer(value.type)) ||
            (narrow_integer(value.type) && !fits_narrow_integer(value.type, result, false)) ||
            (value.type == VT_INT && (result < INT32_MIN || result > INT32_MAX)))
            cf_die(at, "V: -D%.*s overflows %s", CF_STR_FMT(name), type_name(value.type));
        value.value.integer = result;
    }
    return value;
}

static VStaticValue fold_float(VStaticValue left, VStaticValue right, VToken op) {
    bool f32 = left.type == VT_F32 || right.type == VT_F32;
    bool f64 = (left.type == VT_F64 && !left.untyped_float) || (right.type == VT_F64 && !right.untyped_float);
    VType type = f32 && !f64 ? VT_F32 : VT_F64;
    double a = cast_static_value(left, type, op.line).value.real;
    double b = cast_static_value(right, type, op.line).value.real;
    double result;
    switch (op.kind) {
    case '+': result = a + b; break;
    case '-': result = a - b; break;
    case '*': result = a * b; break;
    case '/':
        if (b == 0) cf_die(op.line, "V: division by zero in constant expression");
        result = a / b;
        break;
    default: cf_die(op.line, "V: unsupported floating-point constant operator");
    }
    return (VStaticValue){.type = type, .untyped_float = !f32 && !f64,
                          .value.real = type == VT_F32 ? (float)result : result};
}

static VStaticValue static_constant_reference(VParser *p, VToken name) {
    CfStr qualifier = {0};
    if (take(p, '.')) {
        qualifier = name.text;
        name = expect(p, V_NAME, "a qualified constant name");
        if (take(p, '.')) {
            VToken member = expect(p, V_NAME, "an enum member");
            if (p->scanning_static) return (VStaticValue){0};
            int module = v_find_import(&p->program->files[p->file], qualifier, false);
            VType type = module < 0 ? VT_VOID : accessible_alias(p, (uint16_t)module, name);
            if (!enum_type(type)) cf_die(name.line, "V: expected a qualified enum type");
            return (VStaticValue){.type = type, .value.integer = find_enum_member(type, member)};
        }
        if (!p->scanning_static) {
            VType type = unqualified_alias(p, (VToken){.text = qualifier, .line = name.line});
            if (enum_type(type))
                return (VStaticValue){.type = type, .value.integer = find_enum_member(type, name)};
        }
    }
    if (p->scanning_static) return (VStaticValue){0};
    VConstant *value = constant_reference(p, qualifier, name);
    resolve_constant(p, value);
    if (value->aliased_constant) value = &constants.data[value->aliased_constant - 1];
    if (!value->type || runtime_constant(value) || value->process_arguments)
        cf_die(name.line, "V: '%.*s' is not a compile-time constant", CF_STR_FMT(name.text));
    return (VStaticValue){.type = value->type, .untyped_float = value->untyped_float, .repeated = value->array_repeated,
                          .value = value->value,
                          .first = value->array_first, .count = value->array_count};
}

static VStaticValue parse_static_atom(VParser *p, CfStr name) {
    if (take(p, V_CT_IF)) return parse_static_condition(p, name);
    bool negative = take(p, '-');
    bool positive = !negative && take(p, '+');
    VToken literal_token = token(p);
    VLexer operand = p->lex;
    VType alias_cast = negative || positive ? VT_VOID : constant_alias_cast(p, &operand);
    VLexer body;
    VStaticValue entry = {0};
    if (take(p, V_CT_DEFINE)) {
        entry = parse_define_value(p, literal_token.line);
        if (negative || positive) entry = signed_static_value(entry, literal_token, negative);
    } else if (take(p, V_INTEGER)) {
        entry.type = VT_INT;
        entry.value.integer = integer_literal(literal_token, negative);
    } else if (take(p, '(')) {
        enter(p);
        entry = parse_static_value(p, name);
        expect(p, ')', "')' after constant expression");
        p->depth--;
        if (negative || positive) entry = signed_static_value(entry, literal_token, negative);
    } else if (take(p, V_FLOAT)) {
        entry.type = VT_F64;
        entry.untyped_float = true;
        double value = float_literal(literal_token);
        entry.value.real = negative ? -value : value;
    } else if (!negative && !positive && take(p, V_STRING)) {
        entry.type = VT_STRING;
        if (p->declaring_records || p->saving_static) entry.value.string = v_store_string(literal_token);
    } else if (!negative && !positive && take(p, V_CT_VMOD_FILE)) {
        entry.type = VT_STRING;
        if (p->declaring_records || p->saving_static)
            entry.value.string = v_manifest_literal(p->program, p->file, literal_token.line);
    } else if (!negative && !positive && take(p, V_CT_VEXEROOT)) {
        entry.type = VT_STRING;
        if (p->declaring_records || p->saving_static)
            entry.value.string = vexeroot_literal(p, literal_token.line);
    } else if (!negative && !positive && take(p, V_RUNE)) {
        entry.type = VT_RUNE;
        entry.value.integer = v_rune_value(literal_token);
    } else if (!negative && !positive && take(p, '.')) {
        VToken member = expect(p, V_NAME, "an enum member");
        if (p->scanning_static) return (VStaticValue){0};
        if (!p->expected_enum) cf_die(member.line, "V: shorthand enum member needs a known enum type");
        entry.type = p->expected_enum;
        entry.value.integer = find_enum_member(entry.type, member);
    } else if (!negative && !positive && (take(p, V_TRUE) || take(p, V_FALSE))) {
        entry.type = VT_BOOL;
        entry.value.integer = literal_token.kind == V_TRUE;
    } else if (!negative && !positive && kind(p) == '[') {
        return parse_static_array(p, name);
    } else if (!negative && !positive && kind(p) == '{') {
        return parse_static_map(p, name);
    } else if (!negative && !positive && static_record_literal(p->lex, &body)) {
        return parse_static_record(p, name, body);
    } else if (kind(p) == V_NAME &&
               cf_str_eq(literal_token.text, CF_STR_LIT("C")) && peek(p) == '.') {
        v_advance(&p->lex);
        expect(p, '.', "'.' before C symbol");
        entry = c_integer_constant(expect(p, V_NAME, "a C integer constant"));
        if (negative) entry = integer_bits(entry.type, 0 - (uint64_t)entry.value.integer);
    } else if (kind(p) == V_NAME && cf_str_eq(literal_token.text, CF_STR_LIT("sizeof"))) {
        v_advance(&p->lex);
        expect(p, '(', "'(' after sizeof");
        entry = parse_sizeof(p, literal_token.line);
        if (negative) entry = signed_static_value(entry, literal_token, true);
    } else if (literal_token.kind == V_NAME && operand.token.kind == '(') {
        VType type = alias_cast ? underlying(alias_cast) : constant_cast_type(literal_token);
        p->lex = operand;
        v_advance(&p->lex);
        if (!type && p->scanning_static) {
            skip_constant_args(p);
            return (VStaticValue){0};
        }
        if (!type) cf_die(literal_token.line, "V: unsupported initializer for constant '%.*s'", CF_STR_FMT(name));
        enter(p);
        int64_t literal;
        VStaticValue value = take_wide_integer_literal(p, type, &literal)
            ? (VStaticValue){.type = type, .value.integer = literal} : parse_static_value(p, name);
        p->depth--;
        expect(p, ')', "')' after constant cast operand");
        if (!value.type) return value;
        value = cast_static_value(value, type, literal_token.line);
        if (alias_cast) value.type = alias_cast;
        return value;
    } else if (take(p, V_NAME)) {
        entry = static_constant_reference(p, literal_token);
        if (negative || positive) entry = signed_static_value(entry, literal_token, negative);
    } else {
        cf_die(literal_token.line, "V: unsupported initializer for constant '%.*s'", CF_STR_FMT(name));
    }
    return entry;
}

static VStaticValue concat_static_strings(VParser *p, VStaticValue left, VStaticValue right) {
    VStaticValue value = {.type = VT_STRING};
    if (p->declaring_records || p->saving_static) {
        size_t left_size = strlen(g_cf.str_pool + left.value.string);
        size_t right_size = strlen(g_cf.str_pool + right.value.string) + 1;
        uint32_t offset = cf_reserve_literal(left_size + right_size);
        memcpy(g_cf.str_pool + offset, g_cf.str_pool + left.value.string, left_size);
        memcpy(g_cf.str_pool + offset + left_size, g_cf.str_pool + right.value.string, right_size);
        value.value.string = offset;
    }
    return value;
}

static VStaticValue parse_static_expression(VParser *p, CfStr name, int min_prec) {
    VStaticValue value = parse_static_atom(p, name);
    for (int prec; (prec = precedence(kind(p))) >= min_prec && arith_op(kind(p));) {
        VToken op = token(p);
        v_advance(&p->lex);
        enter(p);
        VStaticValue right = parse_static_expression(p, name, prec + 1);
        p->depth--;
        if (!enum_type(value.type)) value.type = underlying(value.type);
        if (!enum_type(right.type)) right.type = underlying(right.type);
        if (!value.type || !right.type) value = (VStaticValue){0};
        else if (op.kind == '+' && value.type == VT_STRING && right.type == VT_STRING)
            value = concat_static_strings(p, value, right);
        else if (floating(value.type) || floating(right.type)) value = fold_float(value, right, op);
        else value = fold_integer(value, right, op);
    }
    return value;
}

static VStaticValue parse_static_value(VParser *p, CfStr name) {
    return parse_static_expression(p, name, 1);
}

static void skip_constant_args(VParser *p) {
    unsigned depth = 1;
    while (depth) {
        if (!kind(p)) cf_die(line(p), "V: unterminated initializer call");
        if (kind(p) == '(') depth++;
        if (kind(p) == ')') depth--;
        v_advance(&p->lex);
    }
}

static void skip_constant_fallback(VParser *p) {
    if (kind(p) != '{') cf_die(line(p), "V: expected a block after or");
    skip_block(&p->lex);
}

static void set_static_constant(VConstant *entry, VStaticValue value) {
    entry->type = value.type;
    entry->untyped_float = value.untyped_float;
    entry->value = value.value;
    entry->array_first = value.first;
    entry->array_count = value.count;
    entry->array_repeated = value.repeated;
}

static bool c_constant_reference(VLexer lex) {
    if (lex.token.kind != V_NAME || !cf_str_eq(lex.token.text, CF_STR_LIT("C"))) return false;
    v_advance(&lex);
    if (lex.token.kind != '.') return false;
    v_advance(&lex);
    if (lex.token.kind != V_NAME) return false;
    v_advance(&lex);
    return lex.token.kind != '(';
}

static bool dotted_call(VLexer lex) {
    if (lex.token.kind != '.') return false;
    v_advance(&lex);
    if (!word_token(lex.token)) return false;
    v_advance(&lex);
    return lex.token.kind == '(';
}

static void register_constant(VParser *p, bool public, bool markused) {
    VToken name = expect(p, V_NAME, "a constant name");
    if (cf_str_eq(name.text, CF_STR_LIT("C")) && take(p, '.')) {
        register_foreign_constant(p);
        return;
    }
    expect(p, '=', "'=' in constant declaration");
    uint16_t module = current_module(p);
    VConstant entry = {.name = name.text, .module = module, .file = p->file, .public = public, .markused = markused};
    VLexer expression = p->lex;
    if (kind(p) == V_NAME && !c_constant_reference(p->lex) &&
        !cf_str_eq(token(p).text, CF_STR_LIT("sizeof")) &&
        !constant_cast_type(token(p))) {
        VToken target = expect(p, V_NAME, "a constant initializer");
        VToken member = {0};
        if (take(p, '.')) member = expect_member_name(p, "a constant initializer member");
        bool imported = member.kind && v_find_import(&p->program->files[p->file], target.text, false) >= 0;
        if (imported && dotted_call(p->lex)) {
            v_advance(&p->lex);
            member = expect_member_name(p, "a static method name");
        }
        if (take(p, '(')) {
            bool parameterless = kind(p) == ')';
            skip_constant_args(p);
            if (!member.kind && parameterless && kind(p) != V_OR_BLOCK && kind(p) != '.')
                entry.initializer = target;
            else
                entry.expression = expression;
            if (take(p, V_OR_BLOCK)) skip_constant_fallback(p);
        } else if (kind(p) == '{') {
            entry.expression = expression;
            skip_block(&p->lex);
        } else if (arith_op(kind(p)) && (!member.kind || imported)) {
            p->lex = expression;
        } else if (member.kind && (!imported || kind(p) == '.')) {
            entry.expression = expression;
        } else {
            entry.reference = member.kind ? member : target;
            if (member.kind) entry.qualifier = target.text;
        }
        if (entry.expression.token.kind) {
            while (take(p, '.')) expect(p, V_NAME, "a field name in the constant initializer");
            if (take(p, '+')) {
                p->scanning_static = true;
                parse_static_value(p, name.text);
                p->scanning_static = false;
            }
        }
    }
    if (!entry.initializer.kind && !entry.reference.kind && !entry.expression.token.kind) {
        size_t first_array = array_constants.count;
        p->scanning_static = true;
        VStaticValue value = parse_static_value(p, name.text);
        p->scanning_static = false;
        if (value.type) {
            set_static_constant(&entry, value);
        } else {
            array_constants.count = first_array;
            entry.static_initializer = expression;
        }
    }
    if (precedence(kind(p)) || kind(p) == '.' || kind(p) == '(' || kind(p) == '[')
        cf_die(line(p), "V: unsupported initializer for constant '%.*s'", CF_STR_FMT(name.text));
    take(p, ';');
    if (!p->declaring_records) return;
    if (find_constant(module, name.text))
        cf_die(name.line, "V: duplicate constant '%.*s'", CF_STR_FMT(name.text));
    save_constant(entry, name.line);
}

static void resolve_constant(VParser *p, VConstant *value) {
    if (value->expression.token.kind) {
        uint16_t file = p->file;
        const char *path = g_cf.diagnostic_file;
        p->file = value->file;
        g_cf.diagnostic_file = p->program->files[p->file].path;
        VLexer cast = value->expression;
        if (constant_alias_cast(p, &cast)) {
            value->static_initializer = value->expression;
            value->expression.token.kind = 0;
        }
        p->file = file;
        g_cf.diagnostic_file = path;
    }
    bool pending = value->static_initializer.token.kind != 0;
    if (!pending && (!value->reference.kind || value->aliased_constant)) return;
    if (value->resolving)
        cf_die(pending ? value->static_initializer.token.line : value->reference.line,
               "V: circular reference in constant '%.*s'", CF_STR_FMT(value->name));
    value->resolving = true;
    enter(p);
    uint16_t file = p->file;
    VLexer after = p->lex;
    const char *path = g_cf.diagnostic_file;
    p->file = value->file;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    if (pending) {
        bool saving = p->saving_static;
        p->saving_static = true;
        p->lex = value->static_initializer;
        set_static_constant(value, parse_static_value(p, value->name));
        value->static_initializer.token.kind = 0;
        p->saving_static = saving;
    } else {
        VConstant *target = constant_reference(p, value->qualifier, value->reference);
        resolve_constant(p, target);
        value->aliased_constant = target->aliased_constant ? target->aliased_constant
                                                          : (size_t)(target - constants.data) + 1;
        if (value->markused) constants.data[value->aliased_constant - 1].markused = true;
    }
    value->resolving = false;
    p->file = file;
    p->lex = after;
    g_cf.diagnostic_file = path;
    p->depth--;
}

static VNamedType *register_named_type(VParser *p, VToken name, bool public, uint16_t module) {
    if (name.text.len >= CF_IDENT_SIZE || named_types.count >= VT_CHANNEL_BASE - VT_ALIAS_BASE)
        cf_die(name.line, "V: type or name limit exceeded");
    if (find_alias(module, name.text) || (module != V_C_NAMESPACE &&
        (builtin_type(name) || find_record(module, name.text) || find_generic_record(module, name.text) >= 0)))
        cf_die(name.line, "V: duplicate type '%.*s'", CF_STR_FMT(name.text));
    VNamedType *data = cf_vec_reserve(named_types.data, &named_types.capacity, named_types.count + 1, sizeof(*data));
    if (!data) cf_die(name.line, "V: cannot allocate named types");
    named_types.data = data;
    VNamedType *type = &data[named_types.count++];
    *type = (VNamedType){.module = module, .file = p->file, .public = public};
    cf_str_terminate(type->name, name.text);
    return type;
}

static VRecord *register_concrete_record(VParser *p, VToken name, VLexer body, bool public) {
    if (name.text.len >= CF_IDENT_SIZE) cf_die(name.line, "V: record name is too long");
    VRecord *record = add_record(name.line);
    *record = (VRecord){.type = record->type, .module = current_module(p), .file = p->file, .public = public,
                        .alignment = 1, .body = body};
    cf_str_terminate(record->name, name.text);
    return record;
}

static void register_interface(VParser *p, bool public) {
    VToken name = expect(p, V_NAME, "an interface name");
    VLexer body = p->lex;
    if (kind(p) != '{') cf_die(line(p), "V: expected '{' after interface name");
    skip_block(&p->lex);
    if (!p->declaring_records) return;
    uint16_t module = current_module(p);
    if (builtin_type(name) || find_alias(module, name.text) || find_record(module, name.text) ||
        find_generic_record(module, name.text) >= 0)
        cf_die(name.line, "V: duplicate type '%.*s'", CF_STR_FMT(name.text));
    VRecord *record = register_concrete_record(p, name, body, public);
    record->is_interface = true;
}

static void skip_alias_target(VParser *p) {
    while (take(p, '[')) {
        unsigned depth = 1;
        do {
            int k = kind(p);
            if (!k) cf_die(line(p), "V: expected ']' in array type");
            if (k == '[') depth++;
            if (k == ']') depth--;
            v_advance(&p->lex);
        } while (depth);
    }
    if (take(p, '?') || take(p, V_CHAN)) {
        enter(p);
        skip_alias_target(p);
        p->depth--;
        return;
    }
    if (take(p, '(')) {
        enter(p);
        do { skip_alias_target(p); } while (take(p, ',') && kind(p) != ')');
        expect(p, ')', "')' after tuple types");
        p->depth--;
        return;
    }
    if ((take(p, '&') || take(p, V_AND)) && kind(p) == '[') {
        enter(p);
        skip_alias_target(p);
        p->depth--;
        return;
    }
    if (take(p, V_FN)) {
        enter(p);
        expect(p, '(', "'(' in callback type");
        unsigned depth = 1;
        while (kind(p) && depth) {
            int k = kind(p);
            int at = line(p);
            v_advance(&p->lex);
            if (k == '(') depth++;
            if (k == ')') {
                depth--;
                if (!depth && at == line(p)) {
                    take(p, '!');
                    if (at == line(p) && type_starts(kind(p))) skip_alias_target(p);
                }
            }
        }
        if (depth) cf_die(line(p), "V: unterminated callback type");
        p->depth--;
    } else {
        VToken name = expect(p, V_NAME, "an alias target type");
        if (cf_str_eq(name.text, CF_STR_LIT("map")) && take(p, '[')) {
            enter(p);
            skip_alias_target(p);
            expect(p, ']', "']' in map type");
            skip_alias_target(p);
            p->depth--;
            return;
        }
        if (take(p, '.')) expect(p, V_NAME, "a qualified target type");
        if (take(p, '[')) {
            enter(p);
            do { skip_alias_target(p); } while (take(p, ',') && kind(p) != ']');
            expect(p, ']', "']' after generic type arguments");
            p->depth--;
        }
    }
}

static uint32_t v_type_size(VParser *p, VType type, int at) {
    VType base = underlying(type);
    if (base == VT_ARRAY_VIEW || (array_type(base) && !array_of(base).length))
        return V_ARRAY_DESCRIPTOR_SIZE;
    if (record_type(base)) {
        VRecord *record = record_of(base);
        layout_record(p, record);
        return record->size;
    }
    if (array_type(base) && array_of(base).length) {
        VArrayType array = array_of(base);
        enter(p);
        uint64_t size = (uint64_t)array.length * v_type_size(p, array.element, at);
        p->depth--;
        if (size > UINT32_MAX) cf_die(at, "V: sizeof exceeds u32");
        return (uint32_t)size;
    }
    if (base != VT_VOID && (channel_type(base) || c_abi_scalar(base) || c_pointer(base)))
        return cf_type_size(abi_type(base));
    cf_die(at, "V: sizeof is unsupported for '%s'", type_name(type));
}

static VStaticValue parse_sizeof(VParser *p, int at) {
    if (p->scanning_static) {
        skip_alias_target(p);
        expect(p, ')', "')' after sizeof type");
        return (VStaticValue){0};
    }
    VType type = parse_type(p);
    expect(p, ')', "')' after sizeof type");
    return (VStaticValue){.type = VT_RUNE, .value.integer = v_type_size(p, type, at)};
}

static void register_alias(VParser *p, bool public) {
    VToken name = expect(p, V_NAME, "a type name");
    bool foreign = cf_str_eq(name.text, CF_STR_LIT("C")) && take(p, '.');
    if (foreign) name = expect(p, V_NAME, "a C type name");
    expect(p, '=', "'=' in type declaration");
    VLexer target = p->lex;
    skip_alias_target(p);
    if (foreign) {
        if (kind(p) == '|') cf_die(name.line, "V: C type aliases require a scalar or pointer");
        if (p->declaring_records) {
            if (!find_alias(V_C_NAMESPACE, name.text))
                register_named_type(p, name, public, V_C_NAMESPACE)->target = target;
        } else {
            VLexer after = p->lex;
            p->lex = target;
            VType type = underlying(parse_type(p));
            if (type != c_alias_type(p, name))
                cf_die(name.line, "V: conflicting declarations of C type '%.*s'", CF_STR_FMT(name.text));
            p->lex = after;
        }
        return;
    }
    if (take(p, '|')) {
        do {
            skip_alias_target(p);
        } while (take(p, '|'));
        if (p->declaring_records) {
            uint16_t module = current_module(p);
            if (builtin_type(name) || find_alias(module, name.text) || find_record(module, name.text) ||
                find_generic_record(module, name.text) >= 0)
                cf_die(name.line, "V: duplicate type '%.*s'", CF_STR_FMT(name.text));
            register_concrete_record(p, name, target, public)->is_sum = true;
        }
    } else if (p->declaring_records) {
        register_named_type(p, name, public, current_module(p))->target = target;
    }
}

static VStaticValue enum_initializer(VParser *p, CfStr name) {
    VLexer after = p->lex;
    bool negative = after.token.kind == '-';
    if (negative || after.token.kind == '+') v_advance(&after);
    if (after.token.kind == V_INTEGER) {
        VToken number = after.token;
        v_advance(&after);
        if (!arith_op(after.token.kind)) {
            VType literal_type = negative ? VT_I64 : VT_USIZE;
            p->lex = after;
            return (VStaticValue){.type = literal_type,
                                  .value.integer = signed_integer_literal(number, negative, literal_type)};
        }
    }
    return parse_static_value(p, name);
}

static void add_enum_member(VEnumMember member, int at) {
    VEnumMember *data = cf_vec_reserve(enum_members.data, &enum_members.capacity, enum_members.count + 1,
                                       sizeof(*data));
    if (!data) cf_die(at, "V: cannot allocate enum members");
    enum_members.data = data;
    data[enum_members.count++] = member;
}

static void register_builtin_enums(VParser *p) {
    static const VEnumMember states[] = {
        {CF_STR_INIT("success"), 0},
        {CF_STR_INIT("not_ready"), 1},
        {CF_STR_INIT("closed"), 2},
    };
    VToken name = {.text = CF_STR_LIT("ChanState"), .kind = V_NAME};
    VNamedType *type = register_named_type(p, name, true, V_BUILTIN_NAMESPACE);
    type->base = VT_INT;
    type->enum_first = enum_members.count;
    type->enum_count = sizeof(states) / sizeof(*states);
    for (size_t i = 0; i < type->enum_count; i++) add_enum_member(states[i], 0);

    static const VEnumMember flags[] = {
        {CF_STR_INIT("noslices"), V_ARRAY_NOSLICES},
        {CF_STR_INIT("noshrink"), 1u << 1},
        {CF_STR_INIT("nogrow"), V_ARRAY_NOGROW},
        {CF_STR_INIT("nofree"), V_ARRAY_NOFREE},
        {CF_STR_INIT("managed"), V_ARRAY_MANAGED},
        {CF_STR_INIT("noscan_data"), V_ARRAY_NOSCAN_DATA},
        {CF_STR_INIT("is_slice"), V_ARRAY_IS_SLICE},
    };
    name.text = CF_STR_LIT("ArrayFlags");
    type = register_named_type(p, name, true, V_BUILTIN_NAMESPACE);
    array_flags_type = VT_ALIAS_BASE + named_types.count - 1;
    type->base = VT_RUNE;
    type->enum_first = enum_members.count;
    type->enum_count = sizeof(flags) / sizeof(*flags);
    for (size_t i = 0; i < type->enum_count; i++) add_enum_member(flags[i], 0);
}

static void register_enum(VParser *p, bool public) {
    VToken name = expect(p, V_NAME, "an enum name");
    VType base = VT_INT;
    if (take(p, V_AS)) {
        VToken backing = expect(p, V_NAME, "an enum backing type");
        base = builtin_type(backing);
        if (!integer_width(base)) cf_die(backing.line, "V: an enum backing type must be an integer type");
    }
    if (kind(p) != '{') cf_die(line(p), "V: expected '{' after enum name");
    if (!p->declaring_records) {
        skip_block(&p->lex);
        return;
    }
    VNamedType *type = register_named_type(p, name, public, current_module(p));
    type->base = base;
    type->enum_first = enum_members.count;
    v_advance(&p->lex);
    unsigned width = integer_width(base);
    bool uns = unsigned_integer(base);
    uint64_t max = (uns ? UINT64_MAX : INT64_MAX) >> (64 - width);
    int64_t min = uns ? 0 : -(int64_t)max - 1;
    uint64_t next = 0;
    bool overflow = false;
    while (!take(p, '}')) {
        VToken member = expect(p, V_NAME, "an enum member");
        if (take(p, '=')) {
            VStaticValue initial = enum_initializer(p, member.text);
            if (!integer_width(initial.type)) cf_die(member.line, "V: an enum value must be an integer");
            next = (uint64_t)initial.value.integer;
            bool nonnegative = unsigned_integer(initial.type) || initial.value.integer >= 0;
            overflow = nonnegative ? next > max : initial.value.integer < min;
        }
        if (overflow) cf_die(member.line, "V: enum value overflows %s", type_name(base));
        int64_t value = integer_bits(base, next).value.integer;
        for (size_t i = type->enum_first; i < enum_members.count; i++) {
            if (cf_str_eq(member.text, enum_members.data[i].name))
                cf_die(member.line, "V: duplicate enum member '%.*s'", CF_STR_FMT(member.text));
            if (value == enum_members.data[i].value) cf_die(member.line, "V: duplicate enum value");
        }
        add_enum_member((VEnumMember){member.text, value}, member.line);
        overflow = next++ == max;
        take(p, ',');
    }
    type->enum_count = enum_members.count - type->enum_first;
    if (!type->enum_count) cf_die(name.line, "V: an enum needs at least one member");
}

static void resolve_alias_type(VParser *p, VType type) {
    VNamedType *alias = &named_types.data[type - VT_ALIAS_BASE];
    if (alias->base) return;
    if (alias->resolving) cf_die(line(p), "V: circular type alias '%s'", alias->name);
    alias->resolving = true;
    enter(p);
    VLexer after = p->lex;
    uint16_t file = p->file, bindings = p->bindings;
    const char *path = g_cf.diagnostic_file;
    p->lex = alias->target;
    p->file = alias->file;
    p->bindings = 0;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    VType base = underlying(parse_type(p));
    if (alias->module == V_C_NAMESPACE && !(c_abi_scalar(base) || c_pointer(base)))
        cf_die(alias->target.token.line, "V: C type aliases require a scalar or pointer");
    alias->base = base;
    alias->resolving = false;
    g_cf.diagnostic_file = path;
    p->lex = after;
    p->file = file;
    p->bindings = bindings;
    p->depth--;
}

static VTypeParams type_parameter_names(VParser *p) {
    VTypeParams params = {0};
    do {
        VToken name = expect(p, V_NAME, "a generic type parameter");
        if (params.count == V_MAX_TYPE_PARAMS) cf_die(name.line, "V: too many generic type parameters");
        for (uint8_t i = 0; i < params.count; i++)
            if (cf_str_eq(name.text, params.names[i]))
                cf_die(name.line, "V: duplicate generic type parameter '%.*s'", CF_STR_FMT(name.text));
        if (kind(p) == V_NAME) {
            params.constraints[params.count] = p->lex;
            skip_alias_target(p);
        }
        params.names[params.count++] = name.text;
    } while (take(p, ',') && kind(p) != ']');
    expect(p, ']', "']' after generic type parameters");
    return params;
}

static void register_record(VParser *p, bool public, bool params, bool noinit, uint8_t pack) {
    bool is_union = take(p, V_UNION);
    if (!is_union) expect(p, V_STRUCT, "'struct'");
    VToken name = expect(p, V_NAME, is_union ? "a union name" : "a struct name");
    if (name.text.len >= CF_IDENT_SIZE) cf_die(name.line, "V: record name is too long");
    uint16_t module = current_module(p);
    if (find_record(module, name.text) || find_alias(module, name.text) ||
        find_generic_record(module, name.text) >= 0)
        cf_die(name.line, "V: duplicate struct '%.*s'", CF_STR_FMT(name.text));
    if (take(p, '[')) {
        if (is_union) cf_die(name.line, "V: generic unions are unsupported");
        VTypeParams type_params = type_parameter_names(p);
        if (generic_records.count == UINT16_MAX) cf_die(name.line, "V: too many generic structs");
        VGenericRecord *data = cf_vec_reserve(generic_records.data, &generic_records.capacity,
                                               generic_records.count + 1, sizeof(*data));
        if (!data) cf_die(name.line, "V: cannot allocate generic structs");
        generic_records.data = data;
        data[generic_records.count++] = (VGenericRecord){.name = name.text, .type_params = type_params,
            .body = p->lex, .module = module, .file = p->file, .pack = pack,
            .public = public, .params = params, .noinit = noinit};
    } else {
        VRecord *record = register_concrete_record(p, name, p->lex, public);
        record->params = params;
        record->noinit = noinit;
        record->is_union = is_union;
        record->pack = pack;
    }
    if (kind(p) != '{') cf_die(line(p), "V: expected '{' after struct name");
    skip_block(&p->lex);
}

static bool foreign_record_declaration(VLexer lex) {
    if (lex.token.kind != V_STRUCT) return false;
    v_advance(&lex);
    if (lex.token.kind != V_NAME || !cf_str_eq(lex.token.text, CF_STR_LIT("C"))) return false;
    v_advance(&lex);
    return lex.token.kind == '.';
}

static void register_foreign_record(VParser *p, bool c_typedef) {
    expect(p, V_STRUCT, "'struct'");
    expect(p, V_NAME, "'C' before foreign type name");
    expect(p, '.', "'.' before foreign type name");
    VToken name = expect(p, V_NAME, "a foreign type name");
    if (!c_symbol(name.text)) cf_die(name.line, "V: invalid foreign type name");
    if (kind(p) != '{') cf_die(line(p), "V: expected '{' after foreign type name");
    if (p->declaring_records && c_typedef) {
        VType pointer = pointer_tag(name, 1, true, VT_VOID);
        pointer_types.data[pointer - VT_POINTER_BASE].c_typedef = true;
    }
    /* A declaration makes the C type visible behind a pointer. Native
     * storage for known C records uses the layout supplied by host headers. */
    skip_block(&p->lex);
}

/* The tag occupies the first word. Each variant starts at the next word. */
static void layout_sum(VParser *p, VRecord *sum) {
    sum->alignment = 8;
    do {
        VToken variant = token(p);
        VType type = parse_type(p);
        if (sum->field_count == V_MAX_SUM_VARIANTS) cf_die(variant.line, "V: too many variants in '%s'", sum->name);
        for (uint8_t i = 0; i < sum->field_count; i++) {
            const VField *other = &sum->fields[i];
            if (other->type != type) continue;
            /* Distinct V numeric names can share one native representation. */
            if (builtin_type(variant) && builtin_type((VToken){.text = other->name}) &&
                !cf_str_eq(variant.text, other->name)) continue;
            cf_die(variant.line, "V: duplicate variant '%.*s'", CF_STR_FMT(variant.text));
        }
        uint32_t size;
        if (record_type(type)) {
            VRecord *member = record_of(type);
            layout_record(p, member);
            size = member->size;
        } else {
            size = cf_type_size(abi_type(type));
        }
        if (size > INT32_MAX - 15u) cf_die(variant.line, "V: sum type layout is too large");
        sum->has_array |= borrows_array(type);
        add_field(sum, (VField){.name = variant.text, .offset = 8, .type = type}, variant.line);
        if (size + 8 > sum->size) sum->size = size + 8;
    } while (take(p, '|'));
}

static void add_interface_method(VRecord *record, VField method, int at) {
    int index = field_index(record, method.name);
    if (index >= 0) {
        VField *previous = &record->fields[index];
        if (!previous->embedded && !method.embedded)
            cf_die(at, "V: duplicate interface method '%.*s'", CF_STR_FMT(method.name));
        if (previous->type != method.type || previous->mutable != method.mutable)
            cf_die(at, "V: conflicting signatures for interface method '%.*s'", CF_STR_FMT(method.name));
        previous->embedded &= method.embedded;
        return;
    }
    if (record->size > INT32_MAX - 8u) cf_die(at, "V: interface layout is too large");
    method.offset = record->size;
    add_field(record, method, at);
    record->size += 8;
}

static void layout_interface(VParser *p, VRecord *record) {
    expect(p, '{', "'{' after interface name");
    record->size = 16;
    record->alignment = 8;
    bool mutable = false;
    while (!take(p, '}')) {
        if (take(p, V_MUT)) {
            expect(p, ':', "':' after mut");
            mutable = true;
            continue;
        }
        VLexer start = p->lex;
        VToken name = expect_member_name(p, "an interface method or embedded type name");
        if (kind(p) == '(') {
            VCallback sig = parse_callback_signature(p, NULL, true);
            VType callback = callback_tag(sig.result, sig.params, sig.count, sig.mutable_params,
                                          sig.variadic, name.line);
            add_interface_method(record, (VField){.name = name.text, .type = callback, .mutable = mutable}, name.line);
        } else {
            if (kind(p) != '.' && !isupper((unsigned char)name.text.ptr[0]))
                cf_die(name.line, "V: interface fields are unsupported");
            p->lex = start;
            VType parent = parse_type(p);
            if (!interface_type(parent)) cf_die(name.line, "V: an embedded interface must name an interface type");
            VRecord *embedded = record_of(parent);
            layout_record(p, embedded);
            for (uint32_t i = 0; i < embedded->field_count; i++) {
                VField method = embedded->fields[i];
                method.embedded = true;
                add_interface_method(record, method, name.line);
            }
        }
        take(p, ';');
    }
}

static void parse_field_attributes(VParser *p, VField *field) {
    while (take(p, '@')) {
        expect(p, '[', "'[' in field attribute");
        do {
            VToken attr = expect(p, V_NAME, "a field attribute name");
            if (cf_str_eq(attr.text, CF_STR_LIT("required"))) {
                field->required = true;
            } else if (cf_str_eq(attr.text, CF_STR_LIT("json"))) {
                expect(p, ':', "':' after json field attribute");
                expect(p, V_STRING, "a JSON field name");
            } else {
                cf_die(attr.line, "V: unsupported field attribute '%.*s'", CF_STR_FMT(attr.text));
            }
        } while (take(p, ';') && kind(p) != ']');
        expect(p, ']', "']' after field attributes");
    }
}

static void register_array_field_default(VParser *p, VField *field, int at) {
    VLexer start = p->lex;
    bool dynamic_constructor = kind(p) == '[' && peek(p) == ']';
    if (kind(p) == '[' && !dynamic_constructor && !fixed_array_initializer(start)) {
        save_field_default(field, start);
        if (!skip_group(&p->lex, '[', ']')) cf_die(at, "V: unterminated array default");
        take(p, '!');
        return;
    }
    if (underlying(parse_type(p)) != underlying(field->type))
        cf_die(at, "V: array default must match the field type");
    if (dynamic_constructor && kind(p) == '{' && peek(p) != '}') {
        save_field_default(field, start);
        skip_block(&p->lex);
        return;
    }
    expect(p, '{', "'{' after array type");
    expect(p, '}', "'}' for an empty array default");
}

static void layout_fields(VParser *p, VRecord *record) {
    expect(p, '{', "'{' after struct name");
    bool public_fields = false;
    bool mutable_fields = false;
    bool named_fields = false;
    while (!take(p, '}')) {
        if (kind(p) == V_PUB || kind(p) == V_MUT) {
            public_fields = take(p, V_PUB);
            mutable_fields = take(p, V_MUT);
            expect(p, ':', "':' after field visibility");
            continue;
        }
        VLexer start = p->lex;
        VToken field = expect(p, V_NAME, "a struct field name");
        bool embedded = kind(p) == '.' || (isupper((unsigned char)field.text.ptr[0]) &&
            (line(p) != field.line || kind(p) == '}' || kind(p) == ';' || kind(p) == '['));
        if (embedded) p->lex = start;
        VType type = parse_type(p);
        VRecord *nested = record_type(type) ? record_of(type) : NULL;
        if (embedded) {
            if (named_fields) cf_die(field.line, "V: embedded types must precede named fields");
            if (!nested || nested->is_sum || nested->is_union || nested->is_interface || nested->is_map)
                cf_die(field.line, "V: an embedded type must be a struct");
            field.text = nested->generic ? generic_records.data[nested->generic - 1].name
                                         : cf_str_cstr(nested->name);
        }
        named_fields |= !embedded;
        if (field_index(record, field.text) >= 0)
            cf_die(field.line, "V: duplicate field '%.*s'", CF_STR_FMT(field.text));
        if (nested) layout_record(p, nested);
        CType abi = abi_type(type);
        uint32_t alignment = nested ? nested->alignment : cf_type_align(abi);
        uint32_t size = nested ? nested->size : cf_type_size(abi);
        VArrayType array = array_type(type) ? array_of(type) : (VArrayType){0};
        bool inline_array = array.length && !array_type(array.element);
        bool array_binding = mutable_fields && array_type(type) && !array.length && !record->pack &&
                             !record->is_union && record->module != V_C_NAMESPACE;
        if (array_binding) size = V_ARRAY_HEADER;
        if (record->pack && array.length && !inline_array)
            cf_die(field.line, "V: nested fixed array fields in packed structs are unsupported");
        if (inline_array) {
            VType element = array.element;
            VRecord *element_record = record_type(element) ? record_of(element) : NULL;
            if (element_record) layout_record(p, element_record);
            uint64_t bytes = (uint64_t)array.length * element_stride(element);
            if (bytes > INT32_MAX) cf_die(field.line, "V: fixed array field layout is too large");
            size = (uint32_t)bytes;
            alignment = element_record ? element_record->alignment : cf_type_align(abi_type(element));
        }
        bool borrowed = borrows_array(inline_array ? array.element : type);
        if (record->is_union && (borrowed || (!inline_array && !c_abi_scalar(underlying(type)) && !c_pointer(type) &&
            (!nested || nested->is_sum || nested->is_interface))))
            cf_die(field.line, "V: union fields require scalar, pointer, struct, or inline fixed-array storage without borrowed arrays");
        record->has_array |= borrowed;
        if (record->pack && alignment > record->pack) alignment = record->pack;
        uint64_t offset = record->is_union ? 0 : ((uint64_t)record->size + alignment - 1) & ~(uint64_t)(alignment - 1);
        uint32_t record_alignment = alignment > record->alignment ? alignment : record->alignment;
        if (offset + size + record_alignment - 1 > INT32_MAX)
            cf_die(field.line, "V: struct layout is too large");
        VField *member = add_field(record, (VField){.name = field.text, .offset = (uint32_t)offset,
                           .type = type, .public = public_fields,
                           .mutable = mutable_fields || embedded, .embedded = embedded && !record->is_union,
                           .inline_array = inline_array, .array_binding = array_binding}, field.line);
        if (take(p, '=')) {
            if (record->is_union) cf_die(field.line, "V: union fields cannot have defaults");
            if (option_type(type)) {
                VToken none = expect(p, V_NAME, "none as an option field default");
                if (!cf_str_eq(none.text, CF_STR_LIT("none")))
                    cf_die(none.line, "V: expected none as an option field default");
            } else if (channel_type(type)) {
                VLexer start = p->lex;
                if (underlying(parse_type(p)) != underlying(type) || kind(p) != '{')
                    cf_die(field.line, "V: expected a matching channel constructor as a field default");
                save_field_default(member, start);
                skip_block(&p->lex);
            } else if (!defer_named_field_default(p, member, nested != NULL)) {
                if (nested) {
                    if (nested->is_sum || parse_type(p) != type || kind(p) != '{')
                        cf_die(field.line, "V: expected a '%s' literal as a struct field default", nested->name);
                    save_field_default(member, p->lex);
                    skip_block(&p->lex);
                } else if (array_type(type)) {
                    register_array_field_default(p, member, field.line);
                } else {
                    register_field_default(p, member);
                }
            }
        }
        parse_field_attributes(p, member);
        size += (uint32_t)offset;
        if (size > record->size) record->size = size;
        record->alignment = record_alignment;
        take(p, ';');
    }
}

static void layout_record(VParser *p, VRecord *record) {
    if (record->laid_out) return;
    if (record->laying_out) cf_die(line(p), "V: recursive layout for '%s'", record->name);
    record->laying_out = true;
    VLexer after = p->lex;
    uint16_t file = p->file, bindings = p->bindings;
    const char *path = g_cf.diagnostic_file;
    p->file = record->file;
    p->bindings = record->bindings;
    p->lex = record->body;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    if (record->is_sum) layout_sum(p, record);
    else if (record->is_interface) layout_interface(p, record);
    else layout_fields(p, record);
    record->size = record->size ? (record->size + record->alignment - 1) & ~(record->alignment - 1) : 1;
    record->laid_out = true;
    record->laying_out = false;
    p->lex = after;
    p->file = file;
    p->bindings = bindings;
    g_cf.diagnostic_file = path;
}

static VType option_tag(VParser *p, VType payload, int at) {
    for (VType type = VT_RECORD_BASE; type < VT_RECORD_BASE + record_count; type++) {
        const VRecord *option = record_of(type);
        if (option->is_option && option->fields[0].type == payload) return type;
    }

    uint32_t size;
    if (record_type(payload)) {
        VRecord *member = record_of(payload);
        layout_record(p, member);
        size = member->size;
    } else {
        size = cf_type_size(abi_type(payload));
    }
    if (size > INT32_MAX - 15u)
        cf_die(at, "V: option type layout limit exceeded");
    VRecord *option = add_record(at);
    *option = (VRecord){.type = option->type, .size = 8 + ((size + 7) & ~7u), .alignment = 8, .module = V_MAX_MODULES,
                        .public = true, .has_array = borrows_array(payload),
                        .laid_out = true, .is_sum = true, .is_option = true};
    int n = snprintf(option->name, sizeof(option->name), "?%s", type_name(payload));
    if (n < 0 || (size_t)n >= sizeof(option->name)) cf_die(at, "V: option type name is too long");
    add_field(option, (VField){.type = payload, .offset = 8}, at);
    return record_tag(option);
}

typedef struct {
    CfStr export_name;
    uint8_t pack;
    bool inline_hint, no_inline, direct_array_access, unsafe_call, manualfree, params, heap, c_typedef;
    bool markused, noinit, c_extern, no_profile, no_trace, conditional, inactive, noreturn, trusted, ignore_overflow;
    bool cinit;
    VDeprecation deprecated;
} VAttributes;

typedef struct {
    CfStr name, receiver, owner;
    VType collection_receiver;
    VLexer declaration;
    VTypeParams type_params;
    VAttributes attrs;
    uint16_t file, module;
    uint8_t receiver_params, receiver_slots[V_MAX_TYPE_PARAMS];
    bool public;
} VGenericFunction;

static CF_VEC(VGenericFunction) generic_functions;

static CfStr attribute_string(VParser *p) {
    VToken value = expect(p, V_STRING, "an attribute string");
    return cf_str(value.text.ptr + 1, value.text.len - 2);
}

static CfStr deprecation_date(VParser *p, int at) {
    expect(p, ':', "':' before deprecation date");
    CfStr date = attribute_string(p);
    if (date.len != 10) cf_die(at, "V: deprecation date must use YYYY-MM-DD");
    for (size_t i = 0; i < date.len; i++) {
        bool valid = (i == 4 || i == 7) ? date.ptr[i] == '-' : isdigit((unsigned char)date.ptr[i]) != 0;
        if (!valid) cf_die(at, "V: deprecation date must use YYYY-MM-DD");
    }
    return date;
}

static VAttributes declaration_attributes(VParser *p) {
    VAttributes attrs = {0};
    while (take(p, '@')) {
        expect(p, '[', "'[' in attribute");
        do {
            VToken attribute = token(p);
            if (take(p, V_UNSAFE)) {
                attrs.unsafe_call = true;
                continue;
            }
            if (take(p, V_IF)) {
                bool enabled = comptime_condition(p, 1);
                attrs.conditional = true;
                attrs.inactive |= !enabled;
                continue;
            }
            expect(p, V_NAME, "an attribute name");
            if (cf_str_eq(attribute.text, CF_STR_LIT("inline"))) {
                attrs.inline_hint = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("noinline"))) {
                attrs.no_inline = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("direct_array_access"))) {
                attrs.direct_array_access = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("manualfree"))) {
                attrs.manualfree = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("markused"))) {
                attrs.markused = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("noinit"))) {
                attrs.noinit = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("c_extern"))) {
                attrs.c_extern = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("cinit"))) {
                attrs.cinit = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("no_profile"))) {
                attrs.no_profile = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("no_trace"))) {
                attrs.no_trace = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("noreturn"))) {
                attrs.noreturn = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("trusted"))) {
                /* Fixed-signature C declarations are already callable outside unsafe blocks. */
                attrs.trusted = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("ignore_overflow"))) {
                /* Native integer arithmetic already wraps at its result width. */
                attrs.ignore_overflow = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("params"))) {
                attrs.params = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("heap"))) {
                attrs.heap = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("packed")) || cf_str_eq(attribute.text, CF_STR_LIT("_packed"))) {
                attrs.pack = 1;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("_pack"))) {
                expect(p, ':', "':' after _pack");
                CfStr size = attribute_string(p);
                static const char *const sizes[] = {"1", "2", "4", "8", "16"};
                unsigned i = 0;
                while (i < sizeof(sizes) / sizeof(*sizes) && !cf_str_eq(size, cf_str_cstr(sizes[i]))) i++;
                if (i == sizeof(sizes) / sizeof(*sizes)) cf_die(attribute.line, "V: _pack requires 1, 2, 4, 8, or 16");
                attrs.pack = (uint8_t)(1u << i);
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("typedef"))) {
                attrs.c_typedef = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("deprecated"))) {
                attrs.deprecated.present = true;
                if (take(p, ':')) attrs.deprecated.message = attribute_string(p);
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("deprecated_after"))) {
                attrs.deprecated.deadline = deprecation_date(p, attribute.line);
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("export"))) {
                if (attrs.export_name.len) cf_die(attribute.line, "V: duplicate export attribute");
                expect(p, ':', "':' in export attribute");
                VToken string = expect(p, V_STRING, "a C symbol name");
                CfStr name = cf_str(string.text.ptr + 1, string.text.len - 2);
                if (!c_symbol(name) || cf_str_eq(name, CF_STR_LIT("main")))
                    cf_die(string.line, "V: invalid or reserved C export name '%.*s'", CF_STR_FMT(name));
                attrs.export_name = name;
            } else {
                cf_die(attribute.line, "V: unsupported attribute '%.*s'", CF_STR_FMT(attribute.text));
            }
        } while (take(p, ';') && kind(p) != ']');
        expect(p, ']', "']' after attribute");
    }
    if (attrs.inline_hint && attrs.no_inline) cf_die(line(p), "V: conflicting inlining attributes");
    return attrs;
}

static void check_export(CfStr name, VToken function, const VFunction *signature,
                         uint8_t count, VType result, int replaced) {
    if (signature->receiver || (!signature->owner.len && cf_str_eq(function.text, CF_STR_LIT("main"))))
        cf_die(function.line, "V: C exports require a function other than main");
    for (uint32_t i = 0; i < g_cf.core_count; i++)
        if ((int)i != replaced && !g_cf.cores[i].is_static && cf_str_eq(name, cf_str_cstr(g_cf.cores[i].name)))
            cf_die(function.line, "V: duplicate C export '%.*s'", CF_STR_FMT(name));
    if (!c_abi_type(result))
        cf_die(function.line, "V: unsupported C export result type '%s'", type_name(result));
    for (uint8_t i = 0; i < count; i++)
        if (!c_abi_type(signature->params[i]))
            cf_die(function.line, "V: unsupported C export parameter type '%s'", type_name(signature->params[i]));
}

static void check_mutable_parameter(VType type, int at) {
    if (!array_type(type) && !record_type(type))
        cf_die(at, "V: mutable parameters require a struct, array, or map");
}

static void queue_function(uint16_t id, int at) {
    uint16_t *data = cf_vec_reserve(deferred_functions.data, &deferred_functions.capacity,
                                     deferred_functions.count + 1, sizeof(*data));
    if (!data) cf_die(at, "V: cannot allocate deferred functions");
    deferred_functions.data = data;
    data[deferred_functions.count++] = id;
}

static bool operator_method_name(int kind) {
    return kind == '+' || kind == '-' || kind == V_EQ || kind == '<';
}

static CfStr static_method_owner(VParser *p, bool has_receiver, VToken *name) {
    if (has_receiver || !take(p, '.')) return (CfStr){0};
    VToken owner = *name;
    if (!declared_type(current_module(p), owner.text))
        cf_die(owner.line, "V: unknown local type '%.*s' for static method", CF_STR_FMT(owner.text));
    *name = expect_member_name(p, "a static method name");
    return owner.text;
}

static uint16_t register_function(VParser *p, bool public, VAttributes attrs, uint16_t generic) {
    CfStr export_name = attrs.export_name;
    expect(p, V_FN, "a function declaration");
    VFunction function = {.file = p->file, .public = public, .direct_array_access = attrs.direct_array_access,
                          .bindings = p->bindings, .generic = generic,
                          .unsafe_call = attrs.unsafe_call, .deprecated = attrs.deprecated};
    CfStr names[MAX_CALL_ARGS + 1] = {0};
    uint8_t count = 0;
    uint16_t module = current_module(p);
    if (take(p, '(')) {
        bool mutable = take(p, V_MUT);
        names[1] = expect(p, V_NAME, "a method receiver name").text;
        function.borrow_receiver = take(p, '&');
        function.receiver = parse_type(p);
        if (function.borrow_receiver && !record_type(function.receiver) && !array_type(function.receiver))
            cf_die(line(p), "V: a borrowed receiver must be a struct or an array");
        if (method_module(function.receiver) != module)
            cf_die(line(p), "V: method receiver must be a local type");
        if (mutable) {
            check_mutable_parameter(function.receiver, line(p));
            set_parameter_mutable(&function.mutable_params, 0);
        }
        function.params[count++] = function.borrow_receiver && record_type(function.receiver)
            ? typed_pointer_tag(function.receiver, 1, line(p)) : function.receiver;
        expect(p, ')', "')' after method receiver");
    }
    VToken name = token(p);
    bool operator = function.receiver && operator_method_name(name.kind);
    if (operator) v_advance(&p->lex);
    else if (function.receiver) name = expect_member_name(p, "a method name");
    else name = expect(p, V_NAME, "a function or method name");
    function.owner = static_method_owner(p, function.receiver != VT_VOID, &name);
    int replaced = generic ? -1 : find_qualified_function(p, module, name.text, function.receiver, function.owner);
    if (name.text.len >= CF_IDENT_SIZE || (replaced < 0 && g_cf.core_count == MAX_CORES))
        cf_die(name.line, "V: function or name limit exceeded");
    if (replaced >= 0 && !v_source_override(p->program->files[functions[replaced].file].path,
                                            p->program->files[p->file].path))
        cf_die(name.line, "V: duplicate function '%.*s'", CF_STR_FMT(name.text));
    if (generic && take(p, '[')) type_parameter_names(p);
    expect(p, '(', "'(' in function signature");
    if (kind(p) != ')') {
        do {
            uint8_t first = count;
            bool mutable = take(p, V_MUT);
            do {
                if (count == MAX_CALL_ARGS) cf_die(line(p), "V: too many parameters");
                names[++count] = expect(p, V_NAME, "a parameter name").text;
            } while (take(p, ','));
            VType type = parse_parameter_type(p, mutable, &function.variadic);
            if (function.variadic && count != first + 1)
                cf_die(line(p), "V: a variadic parameter must have one name");
            for (uint8_t i = first; i < count; i++) {
                function.params[i] = type;
                if (mutable) set_parameter_mutable(&function.mutable_params, i);
            }
        } while (take(p, ',') && kind(p) != ')');
    }
    expect(p, ')', "')' in function signature");
    VType result = parse_return_type(p);
    uint8_t num_params = native_parameter_count(result, count, name.line);
    if (attrs.conditional && result != VT_VOID)
        cf_die(name.line, "V: conditional functions cannot return values");
    if (operator && (count != 2 || function.variadic || result == VT_VOID))
        cf_die(name.line, "V: a binary operator method requires one argument and a return value");
    if (operator && (name.kind == V_EQ || name.kind == '<') &&
        (result != VT_BOOL || function.params[1] != function.params[0] ||
         has_mutable_parameters(function.mutable_params) ||
         (function.borrow_receiver && !pointer_type(function.params[0]))))
        cf_die(name.line, "V: a comparison method requires two operands of the same type and returns bool");
    bool free_function = !function.receiver && !function.owner.len;
    bool is_main = module == 0 && free_function && cf_str_eq(name.text, CF_STR_LIT("main"));
    if (is_main && (count || result != VT_VOID)) cf_die(name.line, "V: main must have no parameters or return type");
    if (free_function && cf_str_eq(name.text, CF_STR_LIT("init")) && (count || result != VT_VOID))
        cf_die(name.line, "V: init must have no parameters or return type");
    if (export_name.len) check_export(export_name, name, &function, count, result, replaced);
    uint32_t id = replaced < 0 ? g_cf.core_count++ : (uint32_t)replaced;
    IPCore *core = &g_cf.cores[id];
    cf_reset_core(core);
    core->inline_hint = attrs.inline_hint;
    core->no_inline = attrs.no_inline;
    core->no_profile = attrs.no_profile;
    if (export_name.len) cf_str_terminate(core->name, export_name);
    else if (module == 0 && free_function && !generic) cf_str_terminate(core->name, name.text);
    else snprintf(core->name, sizeof(core->name), ".Lcf_v_%u_%u", module, id);
    core->is_static = !is_main && !export_name.len;
    uint8_t hidden = indirect_result(result);
    bool owns = owns_array_result(result);
    core->ret_type = abi_type(is_main ? VT_INT : hidden ? VT_VOID : result);
    core->num_params = num_params;
    core->param_offset = cf_reserve_param_types(core->num_params);
    if (hidden) g_cf.param_types[core->param_offset] = abi_type(result);
    for (uint8_t i = 0; i < count; i++)
        g_cf.param_types[core->param_offset + hidden + i] = abi_type(function.params[i]);
    if (owns) g_cf.param_types[core->param_offset + hidden + count] = abi_type(VT_POINTER);
    core->body_param_offset = cf_save_body_params(names + (hidden ? 0 : 1), core->num_params);
    if (is_main) g_cf.main_core_id = (int32_t)id;
    if (kind(p) != '{') cf_die(line(p), "V: expected a function body");
    function.name = name.text;
    function.body = p->lex;
    function.result = result;
    function.param_count = count;
    function.inactive = attrs.inactive;
    function.noreturn = attrs.noreturn;
    functions[id] = function;
    skip_block(&p->lex);
    return (uint16_t)id;
}

static int parameter_index(const VTypeParams *params, CfStr name) {
    for (uint8_t i = 0; i < params->count; i++)
        if (cf_str_eq(params->names[i], name)) return i;
    return -1;
}

static void read_generic_receiver(VParser *p, VGenericFunction *generic) {
    take(p, V_MUT);
    expect(p, V_NAME, "a method receiver name");
    take(p, '&');
    if (kind(p) == '[' || (kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("map")) && peek(p) == '[')) {
        generic->collection_receiver = parse_type(p);
        if (method_module(generic->collection_receiver) != generic->module)
            cf_die(line(p), "V: method receiver must be a local type");
        expect(p, ')', "')' after method receiver");
        return;
    }
    generic->receiver = expect(p, V_NAME, "a method receiver type").text;
    if (take(p, '[')) {
        unsigned bracket_depth = 1, slot = 0;
        bool first_token = true;
        while (bracket_depth && kind(p)) {
            VToken arg = token(p);
            if (bracket_depth == 1 && first_token && arg.kind == V_NAME && isupper((unsigned char)arg.text.ptr[0]) &&
                (peek(p) == ',' || peek(p) == ']') && !builtin_type(arg) &&
                !find_alias(V_BUILTIN_NAMESPACE, arg.text) &&
                !find_alias(generic->module, arg.text) && !find_record(generic->module, arg.text) &&
                find_generic_record(generic->module, arg.text) < 0 &&
                v_find_import(&p->program->files[p->file], arg.text, true) < 0 &&
                parameter_index(&generic->type_params, arg.text) < 0) {
                if (slot >= V_MAX_TYPE_PARAMS) cf_die(arg.line, "V: too many generic receiver parameters");
                generic->receiver_slots[generic->type_params.count] = (uint8_t)slot;
                generic->type_params.names[generic->type_params.count++] = arg.text;
            }
            first_token = bracket_depth == 1 && arg.kind == ',';
            if (first_token) slot++;
            if (arg.kind == '[') bracket_depth++;
            if (arg.kind == ']') bracket_depth--;
            v_advance(&p->lex);
        }
        if (bracket_depth) cf_die(line(p), "V: unterminated generic receiver type");
    }
    generic->receiver_params = generic->type_params.count;
    expect(p, ')', "')' after method receiver");
}

static bool register_generic_function(VParser *p, bool public, VAttributes attrs) {
    VGenericFunction generic = {.declaration = p->lex, .attrs = attrs, .file = p->file,
                                .module = current_module(p), .public = public};
    expect(p, V_FN, "a function declaration");
    bool has_receiver = take(p, '(');
    if (has_receiver) read_generic_receiver(p, &generic);
    VToken name = token(p);
    if (has_receiver && operator_method_name(name.kind)) v_advance(&p->lex);
    else if (has_receiver) name = expect_member_name(p, "a method name");
    else name = expect(p, V_NAME, "a function or method name");
    generic.owner = static_method_owner(p, has_receiver, &name);
    generic.name = name.text;
    if (take(p, '[')) {
        VTypeParams explicit = type_parameter_names(p);
        for (uint8_t i = 0; i < explicit.count; i++) {
            CfStr param = explicit.names[i];
            int index = parameter_index(&generic.type_params, param);
            if (index < 0) {
                if (generic.type_params.count == V_MAX_TYPE_PARAMS) cf_die(name.line, "V: too many generic parameters");
                index = generic.type_params.count++;
                generic.type_params.names[index] = param;
            }
            generic.type_params.constraints[index] = explicit.constraints[i];
        }
    }
    if (!generic.type_params.count) {
        p->lex = generic.declaration;
        return false;
    }
    if (attrs.export_name.len || (!has_receiver && !generic.owner.len &&
        (cf_str_eq(name.text, CF_STR_LIT("main")) || cf_str_eq(name.text, CF_STR_LIT("init")))))
        cf_die(name.line, "V: entry points and C exports cannot be generic");
    size_t i = 0;
    for (; i < generic_functions.count; i++) {
        const VGenericFunction *other = &generic_functions.data[i];
        if (other->module == generic.module && cf_str_eq(other->name, generic.name) &&
            other->collection_receiver == generic.collection_receiver &&
            cf_str_eq(other->receiver, generic.receiver) && cf_str_eq(other->owner, generic.owner)) {
            if (!v_source_override(p->program->files[other->file].path, p->program->files[p->file].path))
                cf_die(name.line, "V: duplicate generic function '%.*s'", CF_STR_FMT(generic.name));
            break;
        }
    }
    if (i == generic_functions.count) {
        if (generic_functions.count == UINT16_MAX) cf_die(name.line, "V: too many generic functions");
        VGenericFunction *data = cf_vec_reserve(generic_functions.data, &generic_functions.capacity,
                                               i + 1, sizeof(*data));
        if (!data) cf_die(name.line, "V: cannot allocate generic functions");
        generic_functions.data = data;
        generic_functions.count++;
    }
    generic_functions.data[i] = generic;
    while (kind(p) && kind(p) != '{' && kind(p) != '}') v_advance(&p->lex);
    if (kind(p) != '{') cf_die(line(p), "V: expected a generic function body");
    skip_block(&p->lex);
    return true;
}

static int specialize_qualified_function(VParser *p, uint16_t module, VToken name, VType receiver,
                                         CfStr owner, bool explicit_types) {
    CfStr receiver_name = {0};
    const VRecord *record = record_type(receiver) ? record_of(receiver) : NULL;
    VType collection = VT_VOID;
    if (alias_type(receiver)) receiver_name = cf_str_cstr(alias_of(receiver)->name);
    else if (array_type(receiver) || map_type(receiver)) collection = receiver;
    else if (record) receiver_name = record->generic
        ? generic_records.data[record->generic - 1].name : cf_str_cstr(record->name);
    size_t index = 0;
    for (; index < generic_functions.count; index++) {
        const VGenericFunction *candidate = &generic_functions.data[index];
        if (candidate->module == module && cf_str_eq(candidate->name, name.text) &&
            candidate->collection_receiver == collection &&
            cf_str_eq(candidate->receiver, receiver_name) && cf_str_eq(candidate->owner, owner)) break;
    }
    if (index == generic_functions.count) return -1;
    const VGenericFunction *generic = &generic_functions.data[index];
    if (!generic->public && module != current_module(p))
        cf_die(name.line, "V: generic function '%.*s' is private", CF_STR_FMT(name.text));
    if (generic->receiver_params && (!record || !record->bindings))
        cf_die(name.line, "V: generic method requires a specialized receiver");
    VTypeBindings bindings = {.params = generic->type_params};
    for (uint8_t i = 0; i < generic->receiver_params; i++)
        bindings.types[i] = type_bindings.data[record->bindings - 1].types[generic->receiver_slots[i]];
    if (explicit_types) {
        parse_type_arguments(p, &bindings, generic->receiver_params);
    } else if (generic->receiver_params < bindings.params.count) {
        cf_die(name.line, "V: generic function '%.*s' requires type arguments", CF_STR_FMT(name.text));
    }
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const VFunction *function = &functions[i];
        if (function->generic == index + 1 && function->receiver == receiver &&
            !memcmp(type_bindings.data[function->bindings - 1].types, bindings.types,
                    bindings.params.count * sizeof(*bindings.types))) return (int)i;
    }
    VLexer after = p->lex;
    uint16_t file = p->file, caller_bindings = p->bindings;
    const char *path = g_cf.diagnostic_file;
    uint16_t binding_id = save_type_bindings(&bindings, name.line);
    check_type_constraints(p, &bindings, generic->file, binding_id, name.line);
    p->bindings = binding_id;
    p->lex = generic->declaration;
    p->file = generic->file;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    uint16_t id = register_function(p, generic->public, generic->attrs, (uint16_t)(index + 1));
    if (functions[id].receiver != receiver)
        cf_die(name.line, "V: generic receiver does not match the method declaration");
    p->lex = after;
    p->file = file;
    p->bindings = caller_bindings;
    g_cf.diagnostic_file = path;
    queue_function(id, name.line);
    return id;
}

static void skip_directive_space(CfStr *line) {
    while (line->len && isspace((unsigned char)*line->ptr)) {
        line->ptr++;
        line->len--;
    }
}

static CfStr directive_word(CfStr *line, int at) {
    skip_directive_space(line);
    if (!line->len) return *line;
    bool quoted = *line->ptr == '"' || *line->ptr == '\'';
    const char *start = line->ptr + quoted, *end = line->ptr + line->len;
    const char *stop = start;
    while (stop < end && (quoted ? *stop != *line->ptr : !isspace((unsigned char)*stop))) stop++;
    if (quoted && stop == end) cf_die(at, "V: unterminated quoted linker input");
    CfStr word = cf_str_between(start, stop);
    *line = cf_str_between(stop + quoted, end);
    return word;
}

static int directive_target(CfStr word) {
    static const char *const platforms[] = {
        "linux", "windows", "macos", "darwin", "ios", "freebsd", "openbsd", "netbsd", "dragonfly",
        "android", "termux", "solaris", "qnx", "haiku", "serenity", "vinix", "wasm32_emscripten",
    };
    for (size_t i = 0; i < sizeof(platforms) / sizeof(*platforms); i++) {
        const char *name = platforms[i];
        if (cf_str_eq(word, cf_str_cstr(name)))
            return strcmp(v_target_platform(), !strcmp(name, "darwin") ? "macos" : name) == 0;
    }
    if (cf_str_eq(word, CF_STR_LIT("arm64")) || cf_str_eq(word, CF_STR_LIT("aarch64")))
        return g_cf.target_arch == ARCH_ARM64;
    if (cf_str_eq(word, CF_STR_LIT("amd64")) || cf_str_eq(word, CF_STR_LIT("x64")) ||
        cf_str_eq(word, CF_STR_LIT("x86_64")))
        return g_cf.target_arch == ARCH_X64;
    return -1;
}

static bool take_directive_root(CfStr *path, CfStr marker) {
    if (path->len < marker.len || !cf_str_eq(cf_str_clip(*path, marker.len), marker)) return false;
    if (path->len > marker.len && path->ptr[marker.len] != '/') return false;
    size_t prefix = marker.len + (path->len > marker.len);
    *path = cf_str(path->ptr + prefix, path->len - prefix);
    return true;
}

static void directive_path(VParser *p, CfStr input, bool source_relative, char path[PATH_MAX], int at) {
    if (!input.len) cf_die(at, "V: expected a directive path");
    const char *root = p->program->root;
    size_t root_len = strlen(root);
    bool from_source = source_relative;
    if (take_directive_root(&input, CF_STR_LIT("@VEXEROOT"))) {
        root = v_library_root(p->program);
        root_len = strlen(root);
        if (!root_len) cf_die(at, "V: cannot expand @VEXEROOT");
        from_source = false;
    } else if (take_directive_root(&input, CF_STR_LIT("@VMODROOT"))) {
        from_source = false;
    } else if (take_directive_root(&input, CF_STR_LIT("@DIR"))) {
        from_source = true;
    } else if (input.len && *input.ptr == '/') {
        root_len = 0;
        from_source = false;
    }
    const char *source = p->program->files[p->file].path;
    if (from_source && source) {
        const char *slash = strrchr(source, '/');
        root = source;
        root_len = slash ? (size_t)(slash - source + 1) : 0;
    }
    if (!root_len && !input.len) {
        strcpy(path, ".");
        return;
    }
    const char *separator = input.len && root_len && root[root_len - 1] != '/' ? "/" : "";
    int n = snprintf(path, PATH_MAX, "%.*s%s%.*s", (int)root_len, root, separator, CF_STR_FMT(input));
    if (n < 0 || n >= PATH_MAX) cf_die(at, "V: directive path is too long");
}

static void add_source_flag(CfStr flag, const char *prefix, bool link, int at) {
    size_t leading = prefix ? strlen(prefix) : 0;
    char *arg = malloc(leading + flag.len + 1);
    if (!arg) cf_die(at, "V: cannot allocate a native build argument");
    if (leading) memcpy(arg, prefix, leading);
    cf_str_terminate(arg + leading, flag);
    char ***items = link ? &link_artifacts.data : &source_cflags.data;
    size_t *count = link ? &link_artifacts.count : &source_cflags.count;
    size_t *capacity = link ? &link_artifacts.capacity : &source_cflags.capacity;
    char **data = cf_vec_reserve(*items, capacity, *count + 1, sizeof(*data));
    if (!data) cf_die(at, "V: cannot allocate native build arguments");
    *items = data;
    data[(*count)++] = arg;
}

static void add_link_artifact(VParser *p, CfStr input, int at) {
    char path[PATH_MAX];
    directive_path(p, input, false, path, at);
    char *extension = strrchr(path, '.');
    bool object = extension && !strcmp(extension, ".o");
    if (!extension || (!object && strcmp(extension, ".a") && strcmp(extension, ".so") &&
                       strcmp(extension, ".dylib") && strcmp(extension, ".c")))
        cf_die(at, "V: unsupported #flag linker input '%s'", path);
    struct stat status;
    if (object && stat(path, &status) != 0 && errno == ENOENT) extension[1] = 'c';
    if (stat(path, &status) != 0 || !S_ISREG(status.st_mode))
        cf_die(at, "V: cannot open #flag linker input '%s'", path);
    for (size_t i = 0; i < link_artifacts.count; i++)
        if (!strcmp(link_artifacts.data[i], path)) return;
    add_source_flag(cf_str_cstr(path), NULL, true, at);
}

static bool flag_starts(CfStr flag, CfStr prefix) {
    return flag.len >= prefix.len && cf_str_eq(cf_str_clip(flag, prefix.len), prefix);
}

static void register_c_flag(VParser *p, CfStr flag, CfStr *rest, int at) {
    static const char *const prefixes[] = {"-isystem", "-iquote", "-I", "-L", "-F", "-l", "-D", "-U"};
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(*prefixes); i++) {
        CfStr prefix = cf_str_cstr(prefixes[i]);
        if (!flag_starts(flag, prefix)) continue;
        CfStr value = cf_str(flag.ptr + prefix.len, flag.len - prefix.len);
        if (!value.len) value = directive_word(rest, at);
        if (!value.len) cf_die(at, "V: #flag %s requires an argument", prefixes[i]);
        char path[PATH_MAX];
        bool library = cf_str_eq(prefix, CF_STR_LIT("-l"));
        bool link = library || cf_str_eq(prefix, CF_STR_LIT("-L")) || cf_str_eq(prefix, CF_STR_LIT("-F"));
        if (!library && prefix.ptr[1] != 'D' && prefix.ptr[1] != 'U') {
            directive_path(p, value, false, path, at);
            value = cf_str_cstr(path);
        }
        if (!link || !cli_object) add_source_flag(value, prefixes[i], link, at);
        if (cf_str_eq(prefix, CF_STR_LIT("-F"))) add_source_flag(value, "-F", false, at);
        return;
    }
    if (cf_str_eq(flag, CF_STR_LIT("-framework"))) {
        CfStr name = directive_word(rest, at);
        if (!name.len) cf_die(at, "V: #flag -framework requires a name");
        if (!cli_object) {
            add_source_flag(flag, NULL, true, at);
            add_source_flag(name, NULL, true, at);
        }
    } else if (cf_str_eq(flag, CF_STR_LIT("-pthread"))) {
        add_source_flag(flag, NULL, false, at);
        if (!cli_object) add_source_flag(flag, NULL, true, at);
    } else if (flag_starts(flag, CF_STR_LIT("-Wl,"))) {
        if (!cli_object) add_source_flag(flag, NULL, true, at);
    } else if (flag_starts(flag, CF_STR_LIT("-std=")) || flag_starts(flag, CF_STR_LIT("-W")) ||
               flag_starts(flag, CF_STR_LIT("-f")) || flag_starts(flag, CF_STR_LIT("-O")) ||
               flag_starts(flag, CF_STR_LIT("-g"))) {
        add_source_flag(flag, NULL, false, at);
    } else if (flag.ptr[0] != '-') {
        if (cli_object) cf_die(at, "V: #flag file inputs require a hosted link");
        add_link_artifact(p, flag, at);
    } else {
        cf_die(at, "V: unsupported #flag argument '%.*s'", CF_STR_FMT(flag));
    }
}

static void register_pkgconfig(VParser *p, CfStr input, int at) {
    unsigned outputs = 0;
    bool static_link = false;
    char *packages = malloc(input.len + 1);
    if (!packages) cf_die(at, "V: cannot allocate a pkg-config query");
    size_t length = 0;
    for (CfStr word; (word = directive_word(&input, at)).len;) {
        if (flag_starts(word, CF_STR_LIT("//"))) break;
        if (cf_str_eq(word, CF_STR_LIT("--cflags"))) outputs |= CF_PKG_CFLAGS;
        else if (cf_str_eq(word, CF_STR_LIT("--libs"))) outputs |= CF_PKG_LIBS;
        else if (cf_str_eq(word, CF_STR_LIT("--static"))) static_link = true;
        else {
            if (word.ptr[0] == '-') cf_die(at, "V: unsupported #pkgconfig option '%.*s'", CF_STR_FMT(word));
            if (length) packages[length++] = ' ';
            memcpy(packages + length, word.ptr, word.len);
            length += word.len;
        }
    }
    if (!length) cf_die(at, "V: #pkgconfig requires a package name");
    packages[length] = '\0';
    if (!outputs) outputs = CF_PKG_CFLAGS | CF_PKG_LIBS;
    CfPkgConfig *config = source_packages(p);
    size_t first_flag, first_lib;
    cf_pkg_config_cflags(config, &first_flag);
    cf_pkg_config_libs(config, &first_lib);
    if (static_link && (outputs & CF_PKG_LIBS)) outputs |= CF_PKG_STATIC;
    if (cf_pkg_config_query(config, packages, outputs)) {
        size_t count;
        char *const *cflags = cf_pkg_config_cflags(config, &count);
        for (size_t i = first_flag; i < count; i++)
            add_source_flag(cf_str_cstr(cflags[i]), NULL, false, at);
        if (!cli_object) {
            char *const *libs = cf_pkg_config_libs(config, &count);
            for (size_t i = first_lib; i < count; i++)
                add_source_flag(cf_str_cstr(libs[i]), NULL, true, at);
        }
    }
    free(packages);
}

static void register_c_header(VParser *p, CfStr text, int at, bool insert) {
    skip_directive_space(&text);
    if (text.len && isalpha((unsigned char)*text.ptr)) {
        CfStr rest = text;
        int target = directive_target(directive_word(&rest, at));
        if (target == 0) return;
        if (target > 0) {
            text = rest;
            skip_directive_space(&text);
        }
    }
    if (!text.len || (*text.ptr != '"' && (insert || *text.ptr != '<')))
        cf_die(at, insert ? "V: #insert requires a quoted path" :
                           "V: #include requires a quoted path or a system header");
    bool system = *text.ptr == '<';
    const char *end = text.ptr + text.len;
    const char *close = memchr(text.ptr + 1, system ? '>' : '"', text.len - 1);
    if (!close || close == text.ptr + 1) cf_die(at, "V: invalid C header name");
    CfStr header = cf_str_between(text.ptr + 1, close);
    text = cf_str_between(close + 1, end);
    skip_directive_space(&text);
    if (text.len && (text.len < 2 || memcmp(text.ptr, "//", 2)))
        cf_die(at, "V: unexpected text after C header name");
    char path[PATH_MAX];
    if (system) {
        if (header.len >= sizeof(path)) cf_die(at, "V: C header name is too long");
        cf_str_terminate(path, header);
    } else {
        char relative[PATH_MAX];
        directive_path(p, header, true, relative, at);
        if (!realpath(relative, path)) {
            if (insert || header.ptr[0] == '@' || header.ptr[0] == '/' || header.len >= sizeof(path))
                cf_die(at, "V: cannot open C header '%s'", relative);
            cf_str_terminate(path, header);
        }
    }
    if (strpbrk(path, "\"\\<>\r\n")) cf_die(at, "V: invalid character in C header path");
    if (insert) {
        struct stat status;
        if (stat(path, &status) != 0 || !S_ISREG(status.st_mode))
            cf_die(at, "V: #insert requires a regular file '%s'", path);
        v_add_bridge_insert(p->file, path, at);
    } else {
        v_add_bridge_header(p->file, path, system, at);
    }
    p->bridge_context = true;
}

static void register_directive(VParser *p) {
    int at = line(p);
    const char *start = p->lex.next;
    const char *end = start + strcspn(start, "\r\n");
    CfStr text = cf_str_between(start, end);
    CfStr directive = directive_word(&text, at);
    bool define = cf_str_eq(directive, CF_STR_LIT("define"));
    while (define && *end && end > start && end[-1] == '\\') {
        if (*end++ == '\r' && *end == '\n') end++;
        p->lex.token.line++;
        end += strcspn(end, "\r\n");
    }
    if (define) text = cf_str_between(text.ptr, end);
    p->lex.next = end;
    v_advance(&p->lex);
    bool insert = cf_str_eq(directive, CF_STR_LIT("insert"));
    if (insert || cf_str_eq(directive, CF_STR_LIT("include"))) {
        if (!p->declaring_records) register_c_header(p, text, at, insert);
        return;
    }
    if (define) {
        if (!p->declaring_records) {
            if (strspn(text.ptr, " \t") >= text.len)
                cf_die(at, "V: expected a C macro name after #define");
            v_add_bridge_define(p->file, text, at);
            p->bridge_context = true;
        }
        return;
    }
    if (cf_str_eq(directive, CF_STR_LIT("pkgconfig"))) {
        if (p->declaring_records) register_pkgconfig(p, text, at);
        return;
    }
    if (!cf_str_eq(directive, CF_STR_LIT("flag")))
        cf_die(at, "V: unsupported directive '#%.*s'", CF_STR_FMT(directive));
    if (!p->declaring_records) return;
    CfStr input = directive_word(&text, at);
    int target = directive_target(input);
    if (target == 0) return;
    if (target > 0) input = directive_word(&text, at);
    if ((!cli_input && !(g_cf.cli_flags & CLI_HOSTED)) || g_cf.target_arch != HOST_ARCH ||
        strcmp(v_target_platform(), v_host_platform()) != 0)
        cf_die(at, "V: #flag requires a hosted build for this host");
    if (!input.len) cf_die(at, "V: expected an argument after #flag");
    do {
        register_c_flag(p, input, &text, at);
        input = directive_word(&text, at);
    } while (input.len && !flag_starts(input, CF_STR_LIT("//")));
}

static VType global_array_type(VParser *p, int at) {
    expect(p, '[', "'[' in global array length");
    uint32_t length = fixed_array_length(p);
    expect(p, ']', "']' after global array length");
    VType element = parse_type(p);
    if (element != VT_USIZE && element != VT_I64 && element != VT_F64 && element != VT_POINTER)
        cf_die(at, "V: global arrays currently require word-sized scalar elements");
    expect(p, '{', "'{' after global array type");
    expect(p, '}', "'}' for a zero-initialized global array");
    return array_tag(element, length, at);
}

static VToken cinit_name(VParser *p, const char *what) {
    VToken prefix = expect(p, V_NAME, "'C' in a C initializer");
    if (!cf_str_eq(prefix.text, CF_STR_LIT("C")))
        cf_die(prefix.line, "V: expected a C-qualified %s", what);
    expect(p, '.', "'.' after C");
    VToken name = expect(p, V_NAME, what);
    if (!c_symbol(name.text)) cf_die(name.line, "V: invalid C identifier");
    return name;
}

static void register_global(VParser *p, bool cinit) {
    VToken name = expect(p, V_NAME, "a global variable name");
    VGlobal global = {.name = name.text, .line = name.line, .file = p->file, .module = current_module(p)};
    if (cinit) {
        global.c_type = cinit_name(p, "type name");
        expect(p, '=', "'=' in a C-initialized global");
        global.c_initializer = cinit_name(p, "initializer name");
        if (!p->declaring_records) global.type = pointer_tag(global.c_type, 1, true, VT_VOID);
    } else {
        bool typed = line(p) == name.line && type_starts(kind(p));
        if (typed) {
            if (p->declaring_records) skip_alias_target(p);
            else global.type = parse_type(p);
        }
        if (take(p, '=')) {
            if (kind(p) == '[' && peek(p) == ']') {
                if (p->declaring_records) {
                    skip_alias_target(p);
                } else {
                    VType type = parse_type(p);
                    if (!array_type(type) || array_of(type).length || (typed && underlying(global.type) != type))
                        cf_die(name.line, "V: global array initializer must match the declared type");
                    if (!typed) global.type = type;
                }
                expect(p, '{', "'{' after global array type");
                expect(p, '}', "'}' for an empty global array");
            } else if (!typed && kind(p) == '[') {
                global.type = global_array_type(p, name.line);
            } else if (!typed && kind(p) == '?') {
                if (p->declaring_records) skip_alias_target(p);
                else global.type = parse_type(p);
                expect(p, '(', "'(' in global option initializer");
                VToken none = expect(p, V_NAME, "none as a global option initializer");
                if (!cf_str_eq(none.text, CF_STR_LIT("none")))
                    cf_die(none.line, "V: expected none as a global option initializer");
                expect(p, ')', "')' after none");
                global.initial.type = VT_NONE;
            } else if (typed && kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("none"))) {
                v_advance(&p->lex);
                global.initial.type = VT_NONE;
            } else if (kind(p) == V_NAME && peek(p) == '(' && !constant_cast_type(token(p))) {
                global.initializer = expect(p, V_NAME, "a global initializer");
                expect(p, '(', "'(' after global initializer name");
                expect(p, ')', "')' after a parameterless global initializer");
            } else {
                global.initial = parse_static_value(p, name.text);
            }
        } else if (!typed) {
            cf_die(name.line, "V: a global needs a type or an initializer");
        }
    }
    if (p->declaring_records) return;
    if (find_global(global.module, name.text))
        cf_die(name.line, "V: duplicate global '%.*s'", CF_STR_FMT(name.text));
    VGlobal *data = cf_vec_reserve(globals.data, &globals.capacity, globals.count + 1, sizeof(*data));
    if (!data) cf_die(name.line, "V: cannot allocate global variables");
    globals.data = data;
    data[globals.count++] = global;
}

static void register_declarations(VParser *p) {
    while (kind(p) && kind(p) != '}') {
        if (take(p, V_CT_IF)) {
            comptime_control(p, NULL, true);
            continue;
        }
        if (kind(p) == '#') {
            register_directive(p);
            continue;
        }
        VAttributes attrs = declaration_attributes(p);
        bool public = take(p, V_PUB);
        bool foreign = foreign_declaration(p->lex);
        bool foreign_record = foreign_record_declaration(p->lex);
        bool global = kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("__global"));
        if (attrs.params && kind(p) != V_STRUCT)
            cf_die(line(p), "V: params attribute requires a struct");
        if (attrs.noinit && kind(p) != V_STRUCT)
            cf_die(line(p), "V: noinit attribute requires a struct");
        if (attrs.pack && kind(p) != V_STRUCT && kind(p) != V_UNION)
            cf_die(line(p), "V: pack attribute requires a struct or union");
        /* Our supported by-value structs never expose their backing address,
         * so their @heap allocation can be elided. */
        if (attrs.heap && kind(p) != V_STRUCT)
            cf_die(line(p), "V: heap attribute requires a struct");
        if (attrs.c_typedef && !foreign_record)
            cf_die(line(p), "V: typedef attribute requires a foreign C struct");
        if (attrs.cinit && !global)
            cf_die(line(p), "V: cinit attribute requires a global variable");
        /* Layout and normal code generation already visit unused concrete declarations. */
        if (attrs.markused && kind(p) != V_CONST && kind(p) != V_STRUCT && kind(p) != V_FN && kind(p) != V_TYPE)
            cf_die(line(p), "V: markused requires a constant, struct, type, or function declaration");
        if (attrs.c_extern && !foreign)
            cf_die(line(p), "V: c_extern is currently supported on C functions");
        if (attrs.noreturn && kind(p) != V_FN)
            cf_die(line(p), "V: noreturn attribute requires a function");
        if (attrs.trusted && kind(p) != V_FN)
            cf_die(line(p), "V: trusted attribute requires a function");
        if ((foreign || kind(p) != V_FN) &&
            (attrs.export_name.len || attrs.inline_hint || attrs.no_inline || attrs.direct_array_access ||
             attrs.unsafe_call || attrs.manualfree || attrs.no_profile || attrs.no_trace ||
             attrs.conditional || attrs.ignore_overflow || (kind(p) != V_INTERFACE &&
             (attrs.deprecated.present || attrs.deprecated.deadline.len))))
            cf_die(line(p), "V: function attributes require a V function");
        if (foreign) register_foreign(p, attrs.c_extern, attrs.noreturn);
        else if (foreign_record) register_foreign_record(p, attrs.c_typedef);
        else if (take(p, V_TYPE)) register_alias(p, public);
        else if (take(p, V_ENUM)) register_enum(p, public);
        else if (take(p, V_INTERFACE)) register_interface(p, public);
        else if (take(p, V_CONST)) register_constant(p, public, attrs.markused);
        else if (global) {
            v_advance(&p->lex);
            if (take(p, '(')) {
                while (!take(p, ')')) register_global(p, attrs.cinit);
            } else {
                register_global(p, attrs.cinit);
            }
        }
        else if ((kind(p) == V_STRUCT || kind(p) == V_UNION) && p->declaring_records)
            register_record(p, public, attrs.params, attrs.noinit, attrs.pack);
        else if (kind(p) == V_FN && !p->declaring_records) {
            if (!register_generic_function(p, public, attrs)) register_function(p, public, attrs, 0);
        }
        else if (kind(p) == V_STRUCT || kind(p) == V_UNION || kind(p) == V_FN) {
            while (kind(p) && kind(p) != '{' && kind(p) != '}') v_advance(&p->lex);
            if (kind(p) != '{') cf_die(line(p), "V: expected a declaration body");
            skip_block(&p->lex);
        } else {
            cf_die(line(p), "V: expected a function, type, or constant declaration");
        }
    }
}

static uint16_t register_function_literal(VParser *p, int at) {
    if (kind(p) == '[') cf_die(at, "V: function literals with captures are unsupported");
    CfStr names[MAX_CALL_ARGS + 1] = {0};
    VCallback signature = parse_callback_signature(p, names + 1, false);
    if (kind(p) != '{') cf_die(line(p), "V: expected a callback body");
    if (g_cf.core_count == MAX_CORES) cf_die(at, "V: too many functions");
    uint32_t id = g_cf.core_count++;
    queue_function((uint16_t)id, at);
    IPCore *core = &g_cf.cores[id];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), ".Lcf_v_lambda_%u", id);
    core->is_static = true;
    uint8_t hidden = indirect_result(signature.result);
    bool owns = owns_array_result(signature.result);
    core->ret_type = abi_type(hidden ? VT_VOID : signature.result);
    core->num_params = signature.count + hidden + owns;
    core->param_offset = cf_reserve_param_types(core->num_params);
    if (hidden) g_cf.param_types[core->param_offset] = abi_type(signature.result);
    for (uint8_t i = 0; i < signature.count; i++)
        g_cf.param_types[core->param_offset + hidden + i] = abi_type(signature.params[i]);
    if (owns) g_cf.param_types[core->param_offset + hidden + signature.count] = abi_type(VT_POINTER);
    core->body_param_offset = cf_save_body_params(names + (hidden ? 0 : 1), core->num_params);
    VFunction *function = &functions[id];
    *function = (VFunction){.name = cf_str_cstr(core->name), .body = p->lex, .file = p->file,
                            .result = signature.result, .param_count = signature.count,
                            .mutable_params = signature.mutable_params, .variadic = signature.variadic,
                            .bindings = p->bindings};
    memcpy(function->params, signature.params, signature.count * sizeof(*signature.params));
    skip_block(&p->lex);
    return (uint16_t)id;
}

static VValue parse_function_literal(VParser *p, int at) {
    uint16_t id = register_function_literal(p, at);
    return function_reference(p, id, (VToken){functions[id].name, V_FN, at});
}

static unsigned count_function_defers(VLexer lex) {
    unsigned depth = 0, count = 0;
    do {
        if (lex.token.kind == '{') depth++;
        if (lex.token.kind == '}') depth--;
        bool defer = lex.token.kind == V_DEFER;
        v_advance(&lex);
        if (defer && lex.token.kind == '(') count++;
    } while (depth);
    return count;
}

static void lower_function_defer_exit(VParser *p) {
    mark(p, p->return_label);
    /* V drains each defer(fn) site in reverse source order, once per
     * registration, using the bindings' values when the function exits. */
    for (unsigned i = p->function_defer_count; i; i--) {
        uint16_t counter = p->function_defer_base + (uint16_t)(i - 1);
        uint32_t again = label(p), done = label(p);
        mark(p, again);
        VValue remaining = read_slot(p, VT_INT, counter);
        branch(p, OP_BRZ, remaining.wire, done);
        write_slot(p, counter, int_op(p, OP_SUB, remaining, constant(p, VT_INT, 1)));
        replay_defer(p, p->function_defers[i - 1]);
        jump(p, again);
        mark(p, done);
    }
    /* Each return resumes with the lexical cleanup for its own scope. */
    VValue resume = read_slot(p, VT_INT, p->resume_slot);
    for (unsigned i = 0; i + 1 < p->return_count; i++) {
        VValue matches = compare(p, CC_EQ, resume, constant(p, VT_INT, i));
        branch(p, OP_BRNZ, matches.wire, p->return_targets[i]);
    }
    if (p->return_count) jump(p, p->return_targets[p->return_count - 1]);
}

static uint32_t reserve_global_storage(VType type, uint32_t size, int at) {
    if (g_cf.global_count >= MAX_GLOBALS) cf_die(at, "V: too many constants requiring storage");
    CType abi = abi_type(type);
    uint32_t alignment = cf_type_align(abi);
    uint32_t offset = (g_cf.data_used + alignment - 1) & ~(alignment - 1);
    if ((uint64_t)offset + size > DATA_ARENA_SIZE) cf_die(at, "V: constant storage is full");
    uint32_t id = g_cf.global_count++;
    GlobalVar *global = &g_cf.globals[id];
    *global = (GlobalVar){.type = abi, .data_off = offset, .byte_size = size, .is_static = true};
    snprintf(global->name, sizeof(global->name), ".Lcf_v_const_%u", id);
    memset(g_cf.data_arena + g_cf.data_used, 0, offset + size - g_cf.data_used);
    g_cf.data_used = offset + size;
    return offset;
}

static void prepare_globals(VParser *p) {
    for (size_t i = 0; i < globals.count; i++) {
        VGlobal *global = &globals.data[i];
        g_cf.diagnostic_file = p->program->files[global->file].path;
        if (global->c_initializer.kind) {
            const char *path = g_cf.diagnostic_file ? g_cf.diagnostic_file : p->program->root;
            char full[PATH_MAX];
            if (realpath(path, full)) path = full;
            char symbol[CF_IDENT_SIZE];
            snprintf(symbol, sizeof(symbol), "__cf_v_g_%08x_%08x",
                     cf_str_hash(cf_str_cstr(path)), cf_str_hash(global->name));
            global->c_address = declare_external(p, cf_str_cstr(symbol), global->type, NULL, 0, false);
            continue;
        }
        if (array_type(global->type) && !global->initial.type && !global->initializer.kind) {
            VArrayType array = array_of(global->type);
            if (!array.length) {
                global->offset = reserve_global_storage(global->type, V_ARRAY_HEADER, global->line);
                continue;
            }
            if (record_type(array.element)) cf_die(global->line, "V: global arrays of records are unsupported");
            uint32_t stride = element_stride(array.element);
            if (array.length > DATA_ARENA_SIZE / stride)
                cf_die(global->line, "V: global array length out of range");
            global->offset = reserve_global_storage(array.element, array.length * stride, global->line);
            continue;
        }
        if (option_type(global->type) && !global->initializer.kind &&
            (!global->initial.type || global->initial.type == VT_NONE)) {
            if (borrows_array(global->type)) cf_die(global->line, "V: a global cannot store a borrowed array");
            global->offset = reserve_global_storage(global->type, record_of(global->type)->size, global->line);
            continue;
        }
        if (global->initializer.kind) {
            if (g_cf.main_core_id < 0 && !p->tests)
                cf_die(global->line, "V: runtime global initializers need an application or test entry point");
            int id = find_function(p, global->module, global->initializer.text, VT_VOID);
            if (id < 0 || id == g_cf.main_core_id || functions[id].param_count || functions[id].result == VT_VOID)
                cf_die(global->line, "V: a global initializer must be a parameterless function returning a value");
            if (callback_type(functions[id].result) || !c_abi_type(functions[id].result))
                cf_die(global->line, "V: a global initializer must return a scalar value");
            global->initializer_id = (uint16_t)id;
            if (!global->type) global->type = functions[id].result;
        } else if (!global->type) {
            global->type = global->initial.type;
        }
        VType base = underlying(global->type);
        if (base == VT_VOID || callback_type(base) || !c_abi_type(base))
            cf_die(global->line, "V: unsupported global type '%s'", type_name(global->type));
        CType abi = abi_type(base);
        uint32_t size = cf_type_size(abi);
        global->offset = reserve_global_storage(global->type, size, global->line);
        if (global->initializer.kind) continue;

        VStaticValue initial = global->initial;
        if (initial.type && initial.type != base) {
            if (initial.type != VT_INT || base == VT_BOOL || c_pointer(base) ||
                ((base == VT_USIZE || base == VT_RUNE) && initial.value.integer < 0) ||
                (narrow_integer(base) && !fits_narrow_integer(base, initial.value.integer, false)))
                cf_die(global->line, "V: expected a %s global initializer", type_name(global->type));
            initial = cast_static_value(initial, base, global->line);
        }
        uint64_t bits;
        if (base == VT_F32) {
            float value = (float)initial.value.real;
            uint32_t narrow;
            memcpy(&narrow, &value, sizeof(narrow));
            bits = narrow;
        } else if (base == VT_F64) {
            memcpy(&bits, &initial.value.real, sizeof(bits));
        } else if (!initial.type && enum_type(global->type)) {
            bits = enum_members.data[alias_of(global->type)->enum_first].value;
        } else {
            bits = initial.value.integer;
        }
        if (bits) {
            memcpy(g_cf.data_arena + global->offset, &bits, size);
            cf_record_global_initializer((GlobalInit){global->offset, field_memory(base), INIT_VALUE, 0,
                                                      (int64_t)bits});
        }
    }
}

static VValue program_arguments(VParser *p) {
    if (g_cf.main_core_id < 0 && !p->tests)
        cf_die(line(p), "V: arguments() requires a V application or test entry point");
    VType type = array_tag(VT_STRING, 0, line(p));
    if (p->arguments_offset == UINT32_MAX)
        p->arguments_offset = reserve_global_storage(type, V_ARRAY_HEADER, line(p));
    uint16_t wire = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p->arguments_offset);
    return (VValue){.type = type, .wire = wire};
}

static VType infer_constant_type(VParser *p, VConstant *value) {
    if (value->aliased_constant) value = &constants.data[value->aliased_constant - 1];
    if (value->type) return value->type;
    if (value->resolving)
        cf_die(value->expression.token.line, "V: circular reference in constant '%.*s'", CF_STR_FMT(value->name));
    value->resolving = true;
    enter(p);
    uint16_t file = p->file;
    VLexer after = p->lex;
    const char *path = g_cf.diagnostic_file;
    p->file = value->file;
    p->lex = value->expression;
    const VFile *scope = &p->program->files[p->file];
    g_cf.diagnostic_file = scope->path;
    VToken name = expect(p, V_NAME, "a constant initializer");
    int module = -1;
    if (kind(p) == '.')
        module = cf_str_eq(name.text, CF_STR_LIT("C")) ? V_C_NAMESPACE : v_find_import(scope, name.text, false);
    bool qualified = module >= 0;
    if (module >= 0) {
        expect(p, '.', "'.' in qualified initializer");
        name = expect(p, V_NAME, "a qualified initializer name");
    } else {
        module = current_module(p);
    }
    VToken owner = {0};
    int owner_module = -1;
    if (module != V_C_NAMESPACE && dotted_call(p->lex)) {
        owner = name;
        owner_module = qualified ? module : type_member_module(p, owner.text);
        v_advance(&p->lex);
        name = expect_member_name(p, "a static method name");
    }

    VType type;
    if (kind(p) == '(') {
        if (module == V_C_NAMESPACE) {
            type = c_alias_type(p, name);
            if (!type) {
                const VForeign *function = resolve_foreign_call(p, name);
                if (!function || function->constant)
                    cf_die(name.line, "V: undeclared C function '%.*s'", CF_STR_FMT(name.text));
                type = function->result;
            }
        } else if (owner.kind || !(type = call_cast_type(p, name, (uint16_t)module))) {
            int id = -1;
            if (owner.kind) {
                if (owner_module >= 0) id = find_static_method(p, (uint16_t)owner_module, owner, name, false);
            } else {
                id = find_function(p, (uint16_t)module, name.text, VT_VOID);
            }
            if (id < 0 && !owner.kind && module == current_module(p)) {
                int imported = v_find_import(scope, name.text, true);
                if (imported >= 0) id = find_function(p, (uint16_t)imported, name.text, VT_VOID);
            }
            if (id < 0 || id == g_cf.main_core_id)
                cf_die(name.line, "V: unknown constant initializer function '%.*s'", CF_STR_FMT(name.text));
            type = functions[id].result;
        }
        v_advance(&p->lex);
        skip_constant_args(p);
        if (take(p, V_OR_BLOCK)) {
            if (option_type(type)) type = record_of(type)->fields[0].type;
            else if (result_type(type)) type = result_payload_type(type);
            else cf_die(name.line, "V: or requires a result or option value");
            skip_constant_fallback(p);
        }
    } else if (kind(p) == '{') {
        type = record_name_type(p, (uint16_t)module, name);
        if (!type) cf_die(name.line, "V: unknown struct '%.*s'", CF_STR_FMT(name.text));
        skip_block(&p->lex);
    } else {
        const VConstant *target = accessible_constant(p, module, name);
        if (!target && module == current_module(p))
            target = accessible_constant(p, v_find_import(scope, name.text, true), name);
        if (!target) cf_die(name.line, "V: unknown constant '%.*s'", CF_STR_FMT(name.text));
        type = infer_constant_type(p, &constants.data[target - constants.data]);
    }
    while (take(p, '.')) {
        VToken member = expect(p, V_NAME, "a constant field name");
        if (!record_type(type)) cf_die(member.line, "V: constant field access requires a struct");
        const VRecord *record = record_of(type);
        VField field;
        const VRecord *owner = select_field(record, member, &field);
        if (!owner) cf_die(member.line, "V: unknown field '%.*s' of '%s'", CF_STR_FMT(member.text), record->name);
        check_field_access(p, owner, &field, member.line);
        type = field.type;
    }
    if (kind(p) == '+' && type != VT_STRING)
        cf_die(line(p), "V: runtime constant concatenation requires a string");
    value->type = type;
    value->resolving = false;
    p->file = file;
    p->lex = after;
    g_cf.diagnostic_file = path;
    p->depth--;
    return type;
}

static void prepare_constant_getters(VParser *p) {
    for (size_t i = 0; i < constants.count; i++) {
        VConstant *value = &constants.data[i];
        VToken initializer = value->initializer;
        if (!initializer.kind) continue;
        g_cf.diagnostic_file = p->program->files[value->file].path;
        if (g_cf.main_core_id < 0 && !p->tests)
            cf_die(initializer.line, "V: runtime constants need a V application or test entry point");
        int id = find_function(p, value->module, initializer.text, VT_VOID);
        if (id < 0 && cf_str_eq(initializer.text, CF_STR_LIT("arguments"))) {
            value->initializer.kind = 0;
            value->process_arguments = true;
            value->type = array_tag(VT_STRING, 0, initializer.line);
            if (value->markused && p->arguments_offset == UINT32_MAX)
                p->arguments_offset = reserve_global_storage(value->type, V_ARRAY_HEADER, initializer.line);
            continue;
        }
        if (id < 0 || id == g_cf.main_core_id || functions[id].param_count ||
            functions[id].result == VT_VOID)
            cf_die(initializer.line, "V: constant initializer must be a parameterless function returning a value");
        value->initializer_id = (uint16_t)id;
        value->type = functions[id].result;
    }
    for (size_t i = 0; i < constants.count; i++) {
        VConstant *value = &constants.data[i];
        if (!runtime_constant(value)) continue;
        int at = value->expression.token.kind ? value->expression.token.line : value->initializer.line;
        g_cf.diagnostic_file = p->program->files[value->file].path;
        if (g_cf.main_core_id < 0 && !p->tests)
            cf_die(at, "V: runtime constants need a V application or test entry point");
        VType type = infer_constant_type(p, value);
        if (type == VT_VOID || result_type(type))
            cf_die(at, "V: constant initializer must yield a value");
        uint32_t size = record_type(type) ? record_of(type)->size : cf_type_size(abi_type(type));
        value->value_offset = reserve_global_storage(type, size, at);
        value->state_offset = reserve_global_storage(VT_BYTE, 1, at);
        if (g_cf.core_count == MAX_CORES) cf_die(at, "V: too many constant initializer functions");
        value->getter = (uint16_t)g_cf.core_count++;
        functions[value->getter] = (VFunction){0};
        IPCore *core = &g_cf.cores[value->getter];
        cf_reset_core(core);
        snprintf(core->name, sizeof(core->name), ".Lcf_v_const_get_%u", value->getter);
        core->is_static = true;
        core->ret_type = abi_type(value->type);
    }
}

static void lower_constant_getter(VParser *p, const VConstant *value) {
    p->bindings = 0;
    p->noreturn = false;
    p->file = value->file;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    if (value->expression.token.kind) p->lex = value->expression;
    else p->lex.token = value->initializer;
    p->local = -1;
    p->loop = NULL;
    p->result_type = VT_VOID;
    p->expected_enum = VT_VOID;
    p->unsafe = p->direct_array_access = false;
    p->defer_count = p->root_defer_count = p->function_defer_count = 0;
    p->block_depth = 1;
    p->in_constant = true;
    p->core = &g_cf.cores[value->getter];
    p->core->start_node = g_cf.node_count;
    begin_array_scope(p);
    uint16_t state = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, value->state_offset);
    uint16_t address = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, value->value_offset);
    uint16_t current = emit(p, OP_MEM_LD, FLAG_PURE, MEM_U8, state, WIRE_NONE, WIRE_NONE, 0);
    VValue busy = constant(p, VT_INT, 1), done = constant(p, VT_INT, 2);
    VValue status = {.type = VT_INT, .wire = current};
    uint32_t load = label(p), initialize = label(p);
    branch(p, OP_BRNZ, compare(p, CC_EQ, status, done).wire, load);
    branch(p, OP_BRZ, current, initialize);
    failure_exit(p, "V panic: ", string_constant(p, "circular constant initialization"));
    emit(p, OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    mark(p, initialize);
    emit(p, OP_MEM_ST, 0, MEM_U8, state, WIRE_NONE, busy.wire, 0);
    VValue result = value->expression.token.kind ? typed_expression(p, 1, value->type)
        : invoke(p, OP_CORE_CALL, value->initializer_id, value->type, NULL, 0);
    result = coerce(p, value->type, result, line(p), false);
    if (borrows_array(result.type))
        result = transfer_array_value(p, result, application_allocations(p, line(p)));
    uint8_t memory = field_memory(value->type), attrs = flags(value->type);
    bool record = record_type(value->type);
    if (record) copy_record(p, (VValue){.type = value->type, .wire = address}, result);
    else emit(p, OP_MEM_ST, attrs, memory, address, WIRE_NONE, result.wire, 0);
    emit(p, OP_MEM_ST, 0, MEM_U8, state, WIRE_NONE, done.wire, 0);
    mark(p, load);
    uint16_t wire = record ? address
        : emit(p, OP_MEM_LD, FLAG_PURE | attrs, memory, address, WIRE_NONE, WIRE_NONE, 0);
    end_array_scope(p);
    emit(p, OP_RET, attrs, 0, wire, WIRE_NONE, WIRE_NONE, 0);
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
    p->block_depth = 0;
    p->in_constant = false;
}

typedef struct {
    uint16_t modules[V_MAX_MODULES], module_count;
    bool seen_module[V_MAX_MODULES];
    bool seen_core[MAX_CORES];
    VType constant_getter[MAX_CORES];
} VStartup;

static void order_module_init(const VProgram *program, uint16_t module, VStartup *startup) {
    if (startup->seen_module[module]) return;
    startup->seen_module[module] = true;
    for (uint16_t i = 0; i < program->file_count; i++) {
        const VFile *file = &program->files[i];
        if (file->module != module) continue;
        for (size_t j = 0; j < file->import_count; j++) {
            uint16_t dependency = file->imports[j].module;
            if (dependency != V_MATH_MODULE) order_module_init(program, dependency, startup);
        }
    }
    startup->modules[startup->module_count++] = module;
}

/* The initializer may read a constant through several function calls.
 * Walk those direct calls before running the initializer itself. */
static void emit_constant_init(VParser *p, uint32_t core_id, VStartup *startup) {
    if (startup->seen_core[core_id]) return;
    startup->seen_core[core_id] = true;
    const IPCore *core = &g_cf.cores[core_id];
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *node = &g_cf.nodes[i];
        if (node->op == OP_CORE_CALL) emit_constant_init(p, (uint32_t)node->imm, startup);
    }
    VType type = startup->constant_getter[core_id];
    if (type) call(p, OP_CORE_CALL, core_id, type, NULL, 0, 0);
}

static void prepare_program_init(VParser *p) {
    bool needed = false;
    for (uint32_t i = 0; !needed && i < g_cf.core_count; i++)
        needed = !functions[i].receiver && !functions[i].owner.len && cf_str_eq(functions[i].name, CF_STR_LIT("init"));
    for (size_t i = 0; !needed && i < constants.count; i++)
        needed = runtime_constant(&constants.data[i]);
    for (size_t i = 0; !needed && i < globals.count; i++)
        needed = globals.data[i].initializer.kind != 0;
    if (!needed || (g_cf.main_core_id < 0 && !p->tests)) return;
    if (g_cf.core_count == MAX_CORES) cf_die(0, "V: too many functions for module initialization");
    p->startup_core = (int)g_cf.core_count++;
    functions[p->startup_core] = (VFunction){0};
    IPCore *core = &g_cf.cores[p->startup_core];
    cf_reset_core(core);
    strcpy(core->name, ".Lcf_v_startup");
    core->is_static = true;
    core->ret_type = abi_type(VT_VOID);
}

static void lower_program_init(VParser *p) {
    if (p->startup_core < 0) return;
    p->core = &g_cf.cores[p->startup_core];
    p->core->start_node = g_cf.node_count;
    VStartup startup = {0};
    order_module_init(p->program, 0, &startup);
    for (size_t i = 0; i < constants.count; i++) {
        const VConstant *value = &constants.data[i];
        if (runtime_constant(value)) startup.constant_getter[value->getter] = value->type;
    }
    for (uint16_t i = 0; i < startup.module_count; i++) {
        uint16_t module = startup.modules[i];
        for (size_t j = 0; j < constants.count; j++) {
            const VConstant *value = &constants.data[j];
            if (value->module == module && runtime_constant(value)) emit_constant_init(p, value->getter, &startup);
        }
    }
    for (uint16_t i = 0; i < startup.module_count; i++) {
        uint16_t module = startup.modules[i];
        for (size_t j = 0; j < globals.count; j++) {
            const VGlobal *global = &globals.data[j];
            if (global->module != module || !global->initializer.kind) continue;
            p->file = global->file;
            g_cf.diagnostic_file = p->program->files[p->file].path;
            VType result = functions[global->initializer_id].result;
            VValue value = call(p, OP_CORE_CALL, global->initializer_id, result, NULL, 0, 0);
            value = coerce(p, global->type, value, global->line, false);
            store_field(p, global_address(p, global), &(VField){.type = global->type}, value);
        }
    }
    for (uint16_t i = 0; i < startup.module_count; i++) {
        int initializer = find_function(p, startup.modules[i], CF_STR_LIT("init"), VT_VOID);
        if (initializer >= 0) call(p, OP_CORE_CALL, initializer, VT_VOID, NULL, 0, 0);
    }
    emit(p, OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
}

static void lower_function(VParser *p, uint32_t id) {
    p->core = &g_cf.cores[id];
    p->core->start_node = g_cf.node_count;
    VFunction function = functions[id];
    p->lex = function.body;
    p->file = function.file;
    p->bindings = function.bindings;
    p->result_type = function.result;
    bool previous_unsafe = p->unsafe;
    p->unsafe = function.unsafe_call;
    p->direct_array_access = function.direct_array_access;
    p->noreturn = function.noreturn && !function.inactive;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    p->local = -1;
    p->defer_count = p->function_defer_count = p->root_defer_count = p->label_count = p->return_count = 0;
    p->function_defer_base = p->return_slot = WIRE_NONE;
    p->exit_label = UINT32_MAX;
    p->exit_slot = p->array_owner_slot = WIRE_NONE;
    uint8_t hidden = indirect_result(function.result);
    if (hidden) slot(p);
    for (uint8_t i = 0; i < function.param_count; i++) {
        uint16_t index = i + hidden;
        CfStr name = g_cf.body_params[p->core->body_param_offset + index].name;
        VType type = function.params[i];
        bool mutable = parameter_is_mutable(function.mutable_params, i);
        add_local(p, (VToken){name, V_NAME, line(p)}, type, mutable);
        if ((mutable || (!i && function.borrow_receiver)) && array_type(type))
            p->locals[index].borrowed_array = true;
        VType base = underlying(type);
        if (base == VT_INT || base == VT_BOOL || narrow_integer(base) || base == VT_RUNE) {
            write_slot(p, index, normalize_register(p, read_slot(p, type, index)));
        } else if (record_type(type) && !mutable && (i || !function.borrow_receiver)) {
            write_slot(p, index, snapshot_record(p, read_slot(p, type, index)));
        }
    }
    if (owns_array_result(function.result)) p->array_owner_slot = typed_slot(p, VT_POINTER);
    for (uint8_t i = 0; i < function.param_count; i++) {
        VType type = function.params[i];
        uint16_t index = i + hidden;
        if (underlying(type) == VT_STRING) init_string_local(p, index, read_slot(p, type, index));
    }
    begin_array_scope(p);
    unsigned function_defers = function.inactive ? 0 : count_function_defers(p->lex);
    if (function_defers) {
        if (function_defers > V_MAX_DEPTH) cf_die(line(p), "V: too many defer(fn) blocks");
        p->return_label = label(p);
        p->resume_slot = slot(p);
        if (p->core->ret_type.base != VT_VOID) p->return_slot = typed_slot(p, p->core->ret_type.base);
        p->function_defer_base = p->core->num_locals;
        VValue zero = constant(p, VT_INT, 0);
        for (unsigned i = 0; i < function_defers; i++) write_slot(p, slot(p), zero);
    }
    if ((int32_t)id == g_cf.main_core_id && p->startup_core >= 0)
        call(p, OP_CORE_CALL, p->startup_core, VT_VOID, NULL, 0, 0);
    if (function.inactive || !block(p, NULL)) {
        if (p->noreturn)
            cf_die(function.body.token.line, "V: @[noreturn] function '%.*s' can reach the end",
                   CF_STR_FMT(function.name));
        bool void_result = result_type(p->result_type) && result_payload_type(p->result_type) == VT_VOID;
        if (p->result_type != VT_VOID && !void_result && (int32_t)id != g_cf.main_core_id)
            cf_die(function.body.token.line, "V: function '%.*s' can reach the end without returning a value",
                   CF_STR_FMT(function.name));
        if (void_result) return_result(p, (VValue){.type = VT_VOID, .wire = WIRE_NONE}, line(p));
        else return_statement(p, line(p));
    }
    if (p->function_defer_base != WIRE_NONE) lower_function_defer_exit(p);
    if (p->exit_label != UINT32_MAX) {
        mark(p, p->exit_label);
        end_array_scope(p);
        uint16_t wire = p->exit_slot == WIRE_NONE ? WIRE_NONE : read_slot(p, p->exit_type, p->exit_slot).wire;
        emit(p, OP_RET, flags(p->exit_type), 0, wire, WIRE_NONE, WIRE_NONE, 0);
    }
    for (unsigned i = 0; i < p->label_count; i++) {
        VLabel entry = p->labels[i];
        if (!entry.defined) cf_die(entry.name.line, "V: unknown goto label '%.*s'", CF_STR_FMT(entry.name.text));
    }
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
    p->unsafe = previous_unsafe;
}

static bool is_test_file(const char *path) {
    static const char suffix[] = "_test.v";
    size_t len = path ? strlen(path) : 0;
    return len >= sizeof(suffix) - 1 && strcmp(path + len - (sizeof(suffix) - 1), suffix) == 0;
}

static void test_call(VParser *p, int id) {
    const VFunction *function = &functions[id];
    VType type = function->result;
    bool fallible = result_type(type) && result_payload_type(type) == VT_VOID;
    if (function->param_count || (type != VT_VOID && !fallible))
        cf_die(function->body.token.line, "V: test function '%s' must have no parameters or return payload",
               g_cf.cores[id].name);
    VValue result = invoke(p, OP_CORE_CALL, id, type, NULL, 0);
    if (!fallible) return;
    VValue error = load_field(p, result, &result_error_field);
    uint32_t done = label(p);
    branch(p, OP_BRZ, error.wire, done);
    error.type = VT_STRING;
    failure_exit(p, "V test failed: ", error);
    emit(p, OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    mark(p, done);
}

static void lower_test_entry(VParser *p, uint32_t id) {
    p->core = &g_cf.cores[id];
    cf_reset_core(p->core);
    strcpy(p->core->name, "main");
    p->core->ret_type = abi_type(VT_INT);
    p->core->start_node = g_cf.node_count;
    if (p->startup_core >= 0) call(p, OP_CORE_CALL, p->startup_core, VT_VOID, NULL, 0, 0);
    int begin = find_function(p, 0, CF_STR_LIT("testsuite_begin"), VT_VOID);
    int end = find_function(p, 0, CF_STR_LIT("testsuite_end"), VT_VOID);
    if (begin >= 0) test_call(p, begin);
    unsigned tests = 0;
    for (uint32_t i = 0; i < id; i++) {
        if (p->program->files[functions[i].file].module || strncmp(g_cf.cores[i].name, "test_", 5)) continue;
        test_call(p, (int)i);
        tests++;
    }
    if (!tests) cf_die(1, "V: test file has no test_ functions");
    if (end >= 0) test_call(p, end);
    VValue status = constant(p, VT_INT, 0);
    emit(p, OP_RET, 0, 0, status.wire, WIRE_NONE, WIRE_NONE, 0);
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
}

static void wrap_entry(VParser *p) {
    bool arguments = p->arguments_offset != UINT32_MAX;
    bool allocations = p->allocations_offset != UINT32_MAX;
    bool strings = p->strings_offset != UINT32_MAX;
    if (!arguments && !allocations && !strings) return;
    if (g_cf.core_count == MAX_CORES) cf_die(0, "V: too many functions for the application entry point");
    int user_main = g_cf.main_core_id;
    IPCore *body = &g_cf.cores[user_main];
    body->is_static = true;
    strcpy(body->name, ".Lcf_v_main");
    g_cf.main_core_id = (int32_t)g_cf.core_count++;
    p->core = &g_cf.cores[g_cf.main_core_id];
    cf_reset_core(p->core);
    strcpy(p->core->name, "main");
    p->core->ret_type = abi_type(VT_INT);
    p->core->start_node = g_cf.node_count;
    if (arguments) {
        p->core->num_params = 2;
        p->core->param_offset = cf_reserve_param_types(2);
        g_cf.param_types[p->core->param_offset] = abi_type(VT_INT);
        g_cf.param_types[p->core->param_offset + 1] = (CType){.base = TY_I8, .ptr_depth = 2};
        slot(p);
        typed_slot(p, VT_POINTER);
        VValue argc = normalize_register(p, read_slot(p, VT_INT, 0));
        VValue argv = read_slot(p, VT_POINTER, 1);
        init_array(p, program_arguments(p), argv.wire, argc);
    }
    VValue result = call(p, OP_CORE_CALL, user_main, VT_INT, NULL, 0, 0);
    if (strings) release_owned_strings(p);
    if (allocations) release_allocations(p, application_allocations(p, 0));
    emit(p, OP_RET, 0, 0, result.wire, WIRE_NONE, WIRE_NONE, 0);
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
}

static void register_builtin_array(void) {
    VRecord *record = add_record(0);
    *record = (VRecord){.name = "array", .type = VT_ARRAY_VIEW, .module = V_BUILTIN_NAMESPACE,
                        .public = true, .laid_out = true, .has_array = true,
                        .size = V_ARRAY_HEADER, .alignment = 8};
    add_field(record, (VField){.name = CF_STR_LIT("data"), .type = VT_POINTER, .public = true}, 0);
    add_field(record, (VField){.name = CF_STR_LIT("len"), .type = VT_INT, .public = true,
                               .offset = V_ARRAY_LENGTH}, 0);
    add_field(record, (VField){.name = CF_STR_LIT("cap"), .type = VT_INT, .public = true,
                               .offset = V_ARRAY_CAPACITY}, 0);
    add_field(record, (VField){.name = CF_STR_LIT("element_size"), .type = VT_INT, .public = true,
                               .offset = V_ARRAY_ELEMENT_SIZE}, 0);
}

void v_compile_pipeline(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    cf_reset_ir();
    g_cf.str_used = 0;
    g_cf.diagnostic_file = path;
    if ((g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) ||
        (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL)))
        cf_die(0, "V: the frontend requires a hosted ARM64 or x86-64 target");

    v_free_program(&program);
    v_reset_header_bridges();
    for (size_t i = 0; i < link_artifacts.count; i++) free(link_artifacts.data[i]);
    link_artifacts.count = 0;
    for (size_t i = 0; i < source_cflags.count; i++) free(source_cflags.data[i]);
    source_cflags.count = 0;
    v_load_program(&program, path, source);
    v_check_output(&program, output_path);
    VParser p = {.program = &program, .tests = is_test_file(path), .startup_core = -1,
                 .arguments_offset = UINT32_MAX, .allocations_offset = UINT32_MAX, .strings_offset = UINT32_MAX};
    for (VType type = VT_RECORD_BASE; type < VT_RECORD_BASE + record_count; type++) free(record_of(type)->fields);
    record_count = 0;
    *add_record(0) = (VRecord){.name = "Error", .type = VT_RECORD_BASE, .module = V_MAX_MODULES,
                              .public = true, .laid_out = true, .size = 1, .alignment = 1};
    register_builtin_array();
    field_defaults.count = 0;
    initialized_fields.count = 0;
    generic_records.count = 0;
    type_bindings.count = 0;
    named_types.count = 0;
    enum_members.count = 0;
    register_builtin_enums(&p);
    enum_cases.count = 0;
    constants.count = 0;
    register_builtin_constants();
    globals.count = 0;
    array_constants.count = 0;
    static_array_items.count = 0;
    array_items.count = 0;
    callbacks.count = 0;
    results.count = 0;
    channels.count = 0;
    pointer_types.count = 0;
    deferred_functions.count = 0;
    generic_functions.count = 0;
    for (size_t i = 0; i < arrays.count; i++) free(arrays.data[i].name);
    arrays.count = 0;
    empty_array_offset = UINT32_MAX;
    empty_string_offset = UINT32_MAX;
    foreign_count = 0;
    foreign_params.count = 0;
    for (int pass = 0; pass < 2; pass++) {
        p.declaring_records = pass == 0;
        for (uint16_t i = 0; i < program.file_count; i++) {
            p.file = i;
            p.bridge_context = false;
            p.lex = program.files[i].declarations;
            g_cf.diagnostic_file = program.files[i].path;
            register_declarations(&p);
            expect(&p, 0, "end of source");
        }
        if (p.declaring_records) {
            for (size_t i = 0; i < named_types.count; i++) resolve_alias_type(&p, (VType)(VT_ALIAS_BASE + i));
            for (VType type = VT_RECORD_BASE; type < VT_RECORD_BASE + record_count; type++)
                layout_record(&p, record_of(type));
        }
    }
    if (link_artifacts.count && !(g_cf.cli_flags & CLI_HOSTED)) g_cf.cli_flags |= CLI_HOSTED_OBJ;
    int64_t parsed = cf_now_ns();
    uint32_t definitions = g_cf.core_count;
    for (size_t i = 0; i < constants.count; i++) resolve_constant(&p, &constants.data[i]);
    prepare_constant_getters(&p);
    prepare_globals(&p);
    prepare_program_init(&p);
    if (p.tests) {
        if (g_cf.main_core_id >= 0) {
            IPCore *main = &g_cf.cores[g_cf.main_core_id];
            strcpy(main->name, ".Lcf_v_test_main");
            main->is_static = true;
            main->ret_type = abi_type(VT_VOID);
        }
        if (g_cf.core_count == MAX_CORES) cf_die(1, "V: too many functions for a test entry point");
        g_cf.main_core_id = (int32_t)g_cf.core_count++;
        functions[g_cf.main_core_id] = (VFunction){0};
    } else if (g_cf.main_core_id < 0 && !(g_cf.cli_flags & CLI_HOSTED_OBJ) && !cf_link_active()) {
        cf_die(1, "V: expected fn main()");
    }
    for (uint32_t i = 0; i < definitions; i++) lower_function(&p, i);
    for (size_t i = 0; i < constants.count; i++)
        if (runtime_constant(&constants.data[i])) lower_constant_getter(&p, &constants.data[i]);
    for (size_t i = 0; i < deferred_functions.count; i++) lower_function(&p, deferred_functions.data[i]);
    p.bindings = 0;
    lower_program_init(&p);
    if (p.tests) lower_test_entry(&p, (uint32_t)g_cf.main_core_id);
    wrap_entry(&p);
    collect_c_header_bridges(&program);
    if (v_header_bridge_units() && !(g_cf.cli_flags & CLI_HOSTED)) g_cf.cli_flags |= CLI_HOSTED_OBJ;
    cf_pkg_config_free(p.packages);
    cf_codegen(start, parsed, cf_now_ns());
    g_cf.diagnostic_file = NULL;
    v_free_program(&program);
}
