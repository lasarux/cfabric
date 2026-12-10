#ifndef CF_VALA_INTERNAL_H
#define CF_VALA_INTERNAL_H

#include "cfabric_ir.h"
#include "cf_vec.h"

enum VTokenKind {
    V_EOF = 0, V_ID = 256, V_INT, V_REAL, V_TEXT, V_CHAR,
    V_EQ, V_NE, V_LE, V_GE, V_SHL, V_SHR, V_AND, V_OR, V_COALESCE, V_INC, V_DEC,
    V_ADD_EQ, V_SUB_EQ, V_MUL_EQ, V_DIV_EQ, V_MOD_EQ, V_LAMBDA,
    V_AND_EQ, V_OR_EQ, V_XOR_EQ, V_SHL_EQ, V_SHR_EQ, V_DOTS, V_ARROW, V_NULL_MEMBER,
    V_TEMPLATE, V_TEMPLATE_VALUE, V_TEMPLATE_BOUNDARY, V_TEMPLATE_END, V_VERBATIM, V_REGEX, V_MEMBERSHIP
};

typedef struct {
    CfStr text;
    int kind;
    int line;
    uint32_t source;
    uint32_t regex_flags, regex_cache;
} VToken;

static inline unsigned vala_array_rank(const VToken *token) {
    if (token->kind != '[') return 0;
    const VToken *end = token + 1;
    while (end->kind == ',') end++;
    return end->kind == ']' ? (unsigned)(end - token) : 0;
}

typedef struct {
    bool parent_active, selected, had_else;
} VConditional;

typedef struct {
    VConditional stack[64];
    unsigned depth;
    bool active;
} VPreprocessor;

#define V_MAX_GENERIC_PARAMS 8
enum { V_STRING = TY_ARM_VA_LIST + 1, V_NULL, V_DELEGATE_BASE,
       V_GTYPE = V_DELEGATE_BASE + MAX_STRUCTS, V_TYPE_PARAMETER, V_VA_LIST };
typedef struct {
    uint16_t base;
    uint16_t generic; /* Instantiation index + 1, or owner and index for a type parameter. */
    uint8_t stars;
    bool unowned : 1, nullable : 1, boxed_value : 1;
    bool element_nullable : 1, element_boxed : 1, byte_char : 1, unicode_char : 1;
    uint8_t array, enum_kind; /* Array rank, or zero for a non-array type. */
} VType;

#define VT(base_type) ((VType){.base = (base_type)})
#define VP(base_type) ((VType){.base = (base_type), .stars = 1})
#define V_NO_RECORD UINT16_MAX
#define V_MAX_ARRAY_RANK 16
/* Imported VAPI functions occupy declarations without requiring an IR core. */
#define V_MAX_FUNCTIONS (MAX_CORES + MAX_EXTERNS)
#define V_STACK_ARRAY_LIMIT (16u * 1024)

typedef struct {
    VType type;
    bool string_literal;
    int64_t bits;
} VConstant;

typedef struct {
    VConstant value;
    uint32_t label, next;
} VCase;

enum VAccess { V_ACCESS_PUBLIC, V_ACCESS_PROTECTED, V_ACCESS_INTERNAL, V_ACCESS_PRIVATE };

typedef struct {
    CfStr name, space, native_enum, c_name, native_header;
    VConstant value;
    uint32_t initializer, array_offset, array_extents[V_MAX_ARRAY_RANK];
    uint16_t record;
    bool private, protected, evaluating;
} VConstantDecl;

typedef struct {
    CfStr name;
    VType type;
    uint32_t offset;
    uint32_t initializer, initializer_end;
    uint32_t lock_offset, global_offset;
    uint16_t getter, setter, record, gproperty;
    bool private, protected, managed_string, private_storage;
    bool property, readable, writable, storage, locked, static_member, construct, construct_only;
    bool class_member, no_notify;
} VField;

typedef struct {
    VField field;
    CfStr space, c_name;
} VGlobalField;

enum VCollection { V_COLLECTION_NONE, V_COLLECTION_HASH, V_COLLECTION_SET, V_COLLECTION_LIST, V_COLLECTION_SLIST,
                   V_COLLECTION_QUEUE, V_COLLECTION_ARRAY, V_COLLECTION_VALUE_ARRAY,
                   V_COLLECTION_HASH_ITER,
                   V_COLLECTION_GEE_LIST, V_COLLECTION_GEE_MAP };

typedef struct {
    CfStr name, space, member_space, native_prefix;
    CfStr cprefix, ref_function, unref_function, ref_sink_function, dup_function, free_function;
    CfStr c_header, c_class, c_name, c_namespace, dbus_name;
    uint32_t first_field, field_count, size, align, dispatch_table, first_interface, type_test_table;
    int release_core;
    uint16_t parent, destructor, virtual_count, interface_count;
    uint16_t enclosing, allocator, error_core, enum_type_core;
    uint32_t declaration, members;
    const char *void_signal, *type_function;
    char native_type_function[CF_IDENT_SIZE], native_method_prefix[CF_IDENT_SIZE];
    char error_quark[CF_IDENT_SIZE];
    CfStr enum_cprefix;
    uint32_t type_cache, private_offset, private_size, private_member, parent_finalize, class_base_size;
    uint32_t instance_base_size, parent_constructor;
    uint16_t type_core, class_init, instance_init, finalize, native_root;
    uint16_t construct_block, constructor_core, get_property_core, set_property_core;
    uint16_t first_type_property;
    uint16_t static_construct_block, static_init_core;
    uint16_t class_construct_block, base_init;
    uint32_t class_private_size;
    uint16_t struct_copy[2], struct_clear, collection_destroy, collection_compare[2], collection_sort;
    uint16_t collection_visit[2];
    uint32_t static_once;
    VType key_type, element_type, parent_type;
    enum VCollection collection;
    CfStr type_params[V_MAX_GENERIC_PARAMS];
    uint32_t type_param_offset;
    uint8_t enum_kind, access, type_param_count;
    bool is_class, defined, laying_out, foreign, compact, opaque, ref_function_void;
    bool abstract, sealed, interface, dispatch_ready, resolving_dispatch, gobject, fundamental, binding_source;
    bool error_type, managed_fields, no_type_id, native_gvalue, native_weakref, native_c_layout, simple_type;
    bool thread_pool, thread_pool_members, generic_accessors;
} VRecord;

enum VSentinel { V_SENTINEL_NONE, V_SENTINEL_NULL, V_SENTINEL_INT };
enum VFormatAttribute { V_FORMAT_NONE, V_FORMAT_PRINTF, V_FORMAT_SCANF };

enum VParamMode { V_IN, V_REF, V_OUT };
enum VCallbackScope { V_CALLBACK_CALL, V_CALLBACK_NOTIFIED, V_CALLBACK_ONCE };

typedef struct {
    CfStr name;
    VType type;
    enum VParamMode mode;
    bool length_first, no_length, default_null, native_delegate_ref, owned_array, native_closure;
    bool owned_value, native_terminated_array;
    uint32_t initializer;
    uint16_t default_function;
    uint8_t native_length_base;
    enum VCallbackScope callback_scope;
} VParam;

typedef struct {
    uint16_t domain;
    CfStr code;
} VErrorSpec;

typedef struct {
    CfStr name, space;
    VType result;
    uint32_t errors, error_count;
    uint32_t params, body, body_end, captures, specialization, interface_table, accessor_field;
    uint32_t requires, ensures, first_guard, guard_count;
    uint32_t native_offset, native_result_params;
    CfStr native_member, native_header, export_name, async_owner, dbus_name;
    const char *native_array_size;
    uint16_t record, core, virtual_slot, interface_implementation, interface_thunk;
    uint16_t constructor_target, accessor_origin, contract_core, dispatch_origin, override_thunk;
    uint16_t async_finish, async_resume, async_continue, async_finish_thunk;
    uint8_t count;
    uint8_t abi_count, abi_order[MAX_CALL_ARGS], native_array_length, async_outputs;
    uint16_t capture_count;
    bool receiver, receiver_last, ctor, entry, private, external, variadic, floating_result, expression_body;
    bool parameter_default, local_function;
    bool closure_context, modifies_receiver, protected, virtual_decl, abstract, override;
    bool property_accessor, setter, automatic_accessor, class_constructor, native_generic_property;
    bool class_block, class_method;
    bool native_virtual, native_required, native_slot_needed, native_array_terminated, native_record_bridge;
    bool binding_override;
    bool async, public_api, main_block, native_owned_string, destroys_receiver;
    enum VSentinel variadic_sentinel;
    enum VFormatAttribute format;
    int32_t sentinel_value;
} VFunction;

typedef struct {
    uint16_t wire;
    int line;
    uint32_t source, batch;
} VContractGuard;

typedef struct {
    uint16_t function;
    int line;
    uint32_t source;
    uint64_t known[CF_PARAM_WORDS], arguments[MAX_CALL_ARGS];
} VContractCall;

typedef struct {
    size_t offset;
    uint32_t count;
} VObjectBatch;

typedef CF_VEC(Node) VObjectNodes;

typedef struct {
    uint32_t batch, first, end;
} VObjectBody;

typedef struct {
    CfStr name, space;
    CfStr params[V_MAX_GENERIC_PARAMS];
    uint32_t declaration;
    uint8_t count;
    uint16_t modifiers;
} VGeneric;

typedef struct {
    VType arguments[V_MAX_GENERIC_PARAMS];
    uint16_t generic, function;
} VSpecialization;

typedef struct {
    VType arguments[V_MAX_GENERIC_PARAMS];
    uint16_t record;
} VInstantiation;

enum { V_GENERIC_TYPE, V_GENERIC_COPY, V_GENERIC_DESTROY, V_GENERIC_WORDS };

enum VNativeCallback {
    V_NATIVE_CALLBACK_RETAINED,
    V_NATIVE_CALLBACK_ONCE,
    V_NATIVE_CALLBACK_BORROWED_CLOSURE,
    V_NATIVE_CALLBACK_BORROWED_FUNCTION,
    V_NATIVE_CALLBACK_COUNT,
};

typedef struct {
    CfStr name, space, c_name;
    VType result;
    uint32_t params, errors, error_count;
    uint8_t count, access;
    uint16_t enclosing, local_function;
    uint16_t native_callback[V_NATIVE_CALLBACK_COUNT], native_import;
    uint8_t target_index;
    enum VCallbackScope scope;
    bool no_target, binding_source;
} VDelegate;

typedef struct {
    CfStr cname, cprefix, lower_case_cprefix, lower_case_csuffix, type_id, quark_function;
    CfStr c_header, c_class, vfunc_name, finish_name, dbus_name;
    CfStr ref_function, unref_function, ref_sink_function, dup_function, free_function;
    CfStr array_length_type;
    double length_pos, position, instance_pos, delegate_target_pos, destroy_notify_pos, error_pos;
    enum VCallbackScope scope;
    bool compact, opaque, no_length, null_terminated, length_pos_set, receiver_last, ref_function_void, no_target, flags;
    bool modifies_receiver, floating_result, destroys_receiver;
    bool position_set, instance_pos_set, delegate_target_pos_set, destroy_notify_pos_set, scope_set;
    bool sentinel_set, native_closure;
    enum VSentinel sentinel;
    enum VFormatAttribute format;
    int32_t sentinel_value;
    bool error_pos_set;
    bool signal_detailed, signal_action, signal_no_recurse, signal_no_hooks;
    bool no_type_id, no_notify, no_accessor_method, no_wrapper;
    bool generic_accessors, simple_type;
    uint8_t signal_run;
} VAttributes;

enum VSignalFlags {
    V_SIGNAL_FIRST = 1, V_SIGNAL_LAST = 2, V_SIGNAL_CLEANUP = 4,
    V_SIGNAL_NO_RECURSE = 8, V_SIGNAL_DETAILED = 16, V_SIGNAL_ACTION = 32, V_SIGNAL_NO_HOOKS = 64,
};

typedef struct {
    CfStr name;
    VType result;
    uint32_t params;
    uint16_t record, handler;
    uint8_t count, flags;
    bool external, private, protected;
} VNativeSignal;

typedef struct {
    CfStr name;
    VType type;
    uint32_t offset;
    bool sender, boxed;
    VConstant constant;
} VCapture;

typedef struct {
    VType type;
    uint16_t core;
    uint8_t offset;
} VBoxCleanup;

typedef struct {
    uint32_t first, end;
    uint16_t core;
} VClosureCleanup;

typedef struct {
    VType type, receiver;
    uint16_t method, core;
    bool base_receiver;
} VBoundDelegate;

typedef struct {
    uint16_t method, implementation, core;
} VNativeResultBridge;

typedef struct {
    VNativeSignal signal;
    uint16_t method, core;
    bool base_receiver, sender_argument;
} VSignalMethod;

typedef struct {
    CfStr space, sender_parameter, async_owner;
    VType result, sender_type;
    uint32_t body, body_end, captures, count, params;
    uint16_t callback, destroy, record;
    uint8_t parameter_count;
    bool expression_body;
} VSignalClosure;

typedef struct {
    char *text;
    const char *path;
    uint32_t first;
    bool project, posix;
} VBindingSource;

typedef struct {
    CfStr name, scope;
    uint32_t first, end, position;
} VImport;

typedef struct {
    uint16_t record, init_core, generic;
} VInterface;

enum VAssignmentKind {
    V_ASSIGN_READ, V_ASSIGN_WRITE, V_ASSIGN_RESET, V_ASSIGN_OUT_READ, V_ASSIGN_FALLTHROUGH, V_ASSIGN_LOOP_TEST
};

typedef struct {
    CfStr name;
    uint32_t node, source, label;
    int line;
    uint16_t local;
    enum VAssignmentKind kind;
} VAssignment;

typedef struct VLocal VLocal;
typedef struct VMemberInitializer VMemberInitializer;
typedef CF_VEC(VMemberInitializer) VMemberInitializers;

typedef struct {
    VToken *tokens;
    VAssignment *assignments;
    size_t assignment_count, assignment_capacity;
    VLocal *saved_locals;
    size_t saved_local_count, saved_local_capacity;
    size_t token_count, token_capacity;
    VBindingSource *sources;
    size_t source_count, source_capacity;
    uint32_t *binding_skip;
    size_t binding_skip_capacity;
    VErrorSpec *error_specs;
    size_t error_count, error_capacity;
    uint16_t error_record;
    VParam *params;
    size_t param_count, param_capacity;
    VField *fields;
    size_t field_count, field_capacity;
    VGlobalField *global_fields;
    size_t global_field_count, global_field_capacity;
    VInterface *interfaces;
    size_t interface_count, interface_capacity;
    VConstantDecl *constants;
    size_t constant_count, constant_capacity;
    VCase *cases;
    size_t case_count, case_capacity;
    VMemberInitializers member_initializers;
    VObjectBatch *object_batches;
    VObjectNodes object_nodes;
    VObjectBody object_bodies[MAX_CORES];
    size_t object_batch_count, object_batch_capacity, object_batch_next;
    VContractGuard *contract_guards;
    size_t contract_guard_count, contract_guard_capacity;
    VContractCall *contract_calls;
    size_t contract_call_count, contract_call_capacity;
    VRecord records[MAX_STRUCTS];
    VFunction functions[V_MAX_FUNCTIONS];
    VGeneric generics[MAX_STRUCTS];
    VSpecialization *specializations;
    size_t specialization_count, specialization_capacity;
    VInstantiation *instantiations;
    size_t instantiation_count, instantiation_capacity;
    uint16_t generic_count;
    VDelegate delegates[MAX_STRUCTS];
    VImport *imports;
    size_t import_count, import_capacity;
    uint32_t lex_source;
    const char *source_path;
    const char *const *paths;
    char **inputs;
    size_t input_count, input_capacity;
    char namespaces[MAX_STRUCTS][CF_IDENT_SIZE];
    bool namespace_declared[MAX_STRUCTS];
    uint16_t namespace_count;
    uint16_t record_count, function_count, delegate_count;
    int retain_core, release_core, closure_release_core;
    uint16_t collection_retain, collection_release, thread_pool_worker, checked_worker;
    uint16_t fundamental_ref, fundamental_unref, fundamental_value_cores[6];
    VCapture *captures;
    VSignalClosure *closures;
    size_t capture_count, capture_capacity;
    size_t closure_count, closure_capacity;
    VBoxCleanup *box_cleanups;
    size_t box_cleanup_count, box_cleanup_capacity;
    VClosureCleanup *closure_cleanups;
    size_t closure_cleanup_count, closure_cleanup_capacity;
    VBoundDelegate *bound_delegates;
    size_t bound_delegate_count, bound_delegate_capacity;
    VNativeResultBridge *native_result_bridges;
    size_t native_result_bridge_count, native_result_bridge_capacity;
    VSignalMethod *signal_methods;
    size_t signal_method_count, signal_method_capacity;
    uint16_t native_callback_cleanup, native_import_cleanup, native_closure_cleanup;
    VNativeSignal *native_signals;
    size_t native_signal_count, native_signal_capacity;
    uint16_t async_callback, async_delegate, async_source_destroy;
} VUnit;

enum VPlace { V_VALUE, V_SLOT, V_MEMORY, V_SUBSCRIPT, V_PROPERTY };

typedef struct {
    VType type;
    uint16_t wire;       /* value wire, slot number, or memory address */
    union {
        uint16_t length; /* Rank-one length or delegate target. */
        uint16_t lengths[V_MAX_ARRAY_RANK]; /* Wires, slots, or addresses by place. */
    };
    int32_t offset;      /* field displacement for a memory place */
    int32_t box_frame_offset; /* Nonzero when wire addresses the async frame holding the box. */
    uint16_t getter, setter;
    uint16_t generic_receiver; /* Instance wire + 1 for an erased field. */
    uint16_t generic_parameter;
    uint16_t member_arguments;
    uint16_t assignment_local;
    uint32_t error_code;
    enum VPlace place;
    enum VParamMode argument_mode;
    bool owned_reference; /* temporary whose ownership can be transferred */
    bool borrowed_delegate_ref; /* owns only an adapter for a borrowed native delegate */
    bool managed_string;  /* owning string storage or a borrow from it */
    bool temporary_record, read_only, constant, boxed;
    bool subscript_owner, subscript_key_owner;
    bool stack_array, managed_array, inline_array_length, fixed_array_lengths, persistent_field;
    bool property, base_receiver, class_receiver, assignment_out, never_returns;
    bool erased_storage, temporary_receiver;
} VExpr;

struct VMemberInitializer {
    uint32_t field;
    VExpr value;
};

typedef struct {
    VFunction *method;
    VExpr receiver;
    uint32_t end;
} VSignalReference;

typedef struct {
    CfStr name;
    VExpr value;
} VObjectArgument;

struct VLocal {
    CfStr name;
    VExpr value;
    bool owns, owns_box, unlock;
    uint16_t out_parameter, out_lengths[V_MAX_ARRAY_RANK];
    VConstant constant;
};

typedef struct VTry {
    const struct VTry *parent;
    uint32_t handler, finally_body, catches, catch_count;
    uint16_t locals;
    VExpr error;
} VTry;

typedef struct {
    uint32_t label;
    uint16_t suspend;
} VResumePoint;

typedef struct {
    VResumePoint *points;
    size_t count, capacity;
    uint32_t size, first, body_start;
    uint16_t task, result, source, frame;
} VAsyncState;

typedef struct VLoop {
    const struct VLoop *parent;
    const VTry *error_scope;
    uint32_t next, end;
    uint16_t locals;
    bool *has_break;
} VLoop;

typedef struct {
    VUnit *unit;
    uint32_t pos, member_limit;
    CfStr space;
    CfStr native_prefix, native_header, native_namespace, native_prefix_space;
    uint16_t record;
    uint32_t specialization;
    VFunction *function;
    IPCore *core;
    VLocal locals[MAX_LOCALS];
    uint16_t local_count;
    uint16_t self, result;
    const uint16_t *constructor_generics;
    uint16_t result_lengths[V_MAX_ARRAY_RANK];
    uint16_t class_self;
    uint16_t depth;
    uint16_t type_angles;
    uint32_t split_type_end;
    const VLoop *loop;
    const VTry *error_scope, *finally_boundary;
    uint16_t error_out;
    VAsyncState *async;
    bool yielding;
    const struct VTemporary *temporaries;
    bool inside_finally, constructor_object;
    const VExpr *contract_result;
    uint64_t address_taken[16];
    uint64_t captured_names[16];
    uint8_t array_assignments[256];
    VType expected;
    VSignalReference *signal_reference;
    bool constant_context, binding_source;
    bool in_precondition, class_context;
} VParser;

typedef struct VTemporary {
    const struct VTemporary *parent;
    const VExpr *value; /* NULL for a VInitializerTemporaries range. */
} VTemporary;

typedef struct {
    VTemporary temporary;
    size_t start, end;
} VInitializerTemporaries;

enum VBindingFlags {
    V_BIND_GLIB = 1,
    V_BIND_OUT_STRING = 2, /* leading char ** output and negative status on error */
    V_BIND_OWNED_RESULT = 4,
    V_BIND_GOBJECT = 8,
};

typedef struct {
    const char *path, *symbol;
    VType result;
    VType params[16];
    uint8_t count;
    bool variadic;
    uint8_t flags;
} VBinding;

void *vala_grow(void *data, size_t *capacity, size_t element, size_t needed);

static inline void *vala_reserve_scratch(void *data, size_t *capacity, size_t count, size_t element) {
    void *result = cf_vec_reserve(data, capacity, count, element);
    if (!result && count) cf_die(0, "Vala: cannot grow analysis scratch storage");
    return result;
}
void vala_lex(VUnit *unit, const char *source, const char *path);
void vala_warn(const VUnit *u, uint32_t source, int line, const char *fmt, ...);
void vala_check_views(VParser *p);
const VFunction *vala_checked_worker(VParser *p, int line);
VExpr vala_checked_thread(VParser *p, int line);
void vala_emit_checked_worker(VParser *p);
void vala_note_assignment(VParser *p, VExpr value, enum VAssignmentKind kind);
void vala_check_assignments(VParser *p);
void vala_note_fallthrough(VParser *p);
void vala_note_loop_test(VParser *p, uint32_t label);
void vala_load_bindings(VUnit *unit);
void vala_project_bindings(VUnit *unit, uint32_t source_end);
bool vala_binding_package(const char *name);
void vala_binding_record(VParser *p, VRecord *record, VAttributes attr);
void vala_api_symbol(VParser *p, const VFunction *fn, const VRecord *record, CfStr name, char *symbol);
VAttributes vala_attributes(VParser *p);
void vala_symbol(VParser *p, char *out, CfStr symbol);
size_t vala_native_words(VParser *p, char *out, size_t used, size_t capacity, CfStr name);
const char *vala_preprocess(VPreprocessor *pp, const char *directive, int line);
uint32_t vala_string(VToken token);
bool vala_contract_value(VParser *p, uint16_t wire, uint64_t *value);
bool vala_contract_guard(VParser *p, const Node *nodes, uint16_t wire, const VContractCall *call, uint64_t *value);
VExpr vala_number(VParser *p, VToken token);
uint16_t vala_builtin_type(CfStr name, CfStr space);
VType vala_type(VParser *p, bool required);
VType vala_instantiate(VParser *p, uint16_t record, const VType *arguments);
VType vala_parent_type(VParser *p, VType type);
VType vala_class_view(VParser *p, VType type, uint16_t owner);
VType vala_interface_type(VParser *p, VType receiver, const VInterface *entry);
VType vala_generic_view(VParser *p, VType type, VType receiver);
VType vala_generic_argument(VParser *p, VType type, unsigned index);
bool vala_generic_argument_supported(VParser *p, VType type);
VType vala_type_parameter(uint16_t record, unsigned index);
VType vala_formal_type(VParser *p, uint16_t record);
VType vala_self_type(VParser *p);
VExpr vala_generic_metadata(VParser *p, VType parameter, uint16_t instance, unsigned kind);
VExpr vala_generic_argument_metadata(VParser *p, VType argument, uint16_t instance, unsigned kind);
void vala_generic_arguments(VParser *p, VType type, VExpr *arguments);
CfStr vala_generic_property_name(VParser *p, const VRecord *record, unsigned word, char *name);
void vala_store_generic_metadata(VParser *p, uint16_t record, uint16_t instance, const uint16_t *metadata);
bool vala_owns_parameter(VType type);
VExpr vala_generic_reference(VParser *p, VExpr value, bool copy);
VType vala_nullable_type(VParser *p, VType type);
int vala_find_record(const VParser *p, CfStr space, CfStr name);
bool vala_import_visible(const VParser *p, const VImport *import);
bool vala_is_imported(const VParser *p, CfStr name);
VField *vala_field(VParser *p, uint16_t record, CfStr name);
VField *vala_qualified_field(VParser *p, uint16_t record, CfStr name);
const VField *vala_global_field(VParser *p, CfStr space, CfStr name);
VField *vala_class_field(VParser *p, uint16_t record, CfStr name);
bool vala_can_access(VParser *p, uint16_t record, bool private, bool protected);
bool vala_can_call(VParser *p, const VFunction *fn);
CfStr vala_qualified_space(const VParser *p, CfStr space);
uint16_t vala_enclosing_record(const VParser *p, uint16_t record);
VFunction *vala_function(VParser *p, uint16_t record, CfStr space, CfStr name, bool ctor);
VFunction *vala_class_function(VParser *p, uint16_t record, CfStr name);
bool vala_record_is_a(VParser *p, uint16_t record, uint16_t parent);
VFunction *vala_specialize(VParser *p, CfStr space, CfStr name);
VExpr vala_expr(VParser *p);
uint16_t vala_equal(VParser *p, VExpr a, VExpr b);
VExpr vala_expected_expr(VParser *p, VType type);
void vala_array_initializer_extents(VParser *p, VType type, uint32_t *extents);
VExpr vala_array_initializer(VParser *p, VType type, const uint16_t *sizes);
bool vala_lambda_start(const VParser *p);
VExpr vala_lambda(VParser *p, VType type);
bool vala_raw_callback(const VParser *p, VType type);
VExpr vala_delegate_function(VParser *p, VFunction *function, VType type, VExpr receiver);
VExpr vala_call_delegate(VParser *p, VExpr delegate, VExpr *args, uint8_t count);
uint16_t vala_invoke_delegate(VParser *p, VExpr callee, VExpr *args, uint8_t count, VExpr error);
bool vala_delegate_has_target(VParser *p, VType type);
bool vala_owns_storage(VParser *p, VType type);
/* The tag identifies a heap adapter without dereferencing an unowned target
 * whose original Vala closure may already have been freed. */
enum { V_CONTEXT_PAYLOAD = 16, V_CONTEXT_BORROWED = 1 };
/* A delegate closure owns one immutable entry point followed by its captures. */
enum { V_CLOSURE_ENTRY = V_CONTEXT_PAYLOAD, V_CLOSURE_PAYLOAD = 24 };
VExpr vala_box_place(VType type, uint16_t address);
VExpr vala_box(VParser *p, VType type);
void vala_box_retain(VParser *p, uint16_t pointer);
void vala_box_release(VParser *p, uint16_t pointer);
uint16_t vala_untag_context(VParser *p, uint16_t context);
uint16_t vala_context_new(VParser *p, uint32_t size, uint16_t destroy);
uint16_t vala_closure_context(VParser *p, uint32_t size, uint16_t destroy, uint16_t entry);
uint16_t vala_context_destroy(VParser *p);
void vala_emit_delegates(VParser *p);
uint16_t vala_signal_method(VParser *p, VNativeSignal signal, const VSignalReference *reference);
uint16_t vala_native_callback(VParser *p, VExpr delegate, enum VCallbackScope scope, VExpr *args);
VExpr vala_native_closure(VParser *p, VExpr delegate);
typedef struct {
    VType type;
    uint16_t address, storage, alias;
} VDelegateReference;
uint16_t vala_delegate_ref_alias(VParser *p, const VDelegateReference *prior, uint8_t count,
                                 VType type, uint16_t address);
uint16_t vala_native_delegate_reference(VParser *p, VType type, uint16_t destination,
                                       enum VParamMode mode, uint16_t alias, VExpr *args);
VExpr vala_adopt_native_delegate(VParser *p, VType type, uint16_t storage, bool preserve_native);
uint16_t vala_export_native_delegate(VParser *p, VExpr value, uint16_t target, uint16_t destroy);
bool vala_native_bool_reference(const VParam *param);
uint16_t vala_bridge_bool_reference(VParser *p, uint16_t address, enum VParamMode mode, bool to_native);
void vala_write_bool_reference(VParser *p, uint16_t destination, uint16_t source, bool to_native);
uint16_t vala_load_pointer(VParser *p, uint16_t address, int32_t offset);
void vala_store_pointer(VParser *p, uint16_t address, int32_t offset, uint16_t value);
int vala_collection_type(VParser *p, CfStr space, CfStr name);
uint8_t vala_native_array_length_base(CfStr name);
int vala_thread_pool_type(VParser *p, CfStr space, CfStr name);
void vala_declare_thread_pool_members(VParser *p, uint16_t record);
VExpr vala_thread_pool_worker(VParser *p, VType callback);
void vala_emit_thread_pool_worker(VParser *p);
typedef struct {
    const char *name, *symbol;
    uint8_t count;
    bool store;
    uint16_t result;
    enum { V_HASH_READ, V_HASH_LOOKUP, V_HASH_MUTATE } effect;
} VHashMethod;
const VHashMethod *vala_hash_method(CfStr name);
VExpr vala_collection_construct(VParser *p, VType type, CfStr name, VExpr *args, uint8_t count);
VExpr vala_collection_method(VParser *p, VExpr storage, VExpr receiver, CfStr name, VExpr *args, uint8_t count);
VType vala_collection_sort_type(VParser *p, VType array, bool no_target);
void vala_collection_sort(VParser *p, VExpr array, VExpr compare, bool no_target);
VType vala_collection_foreach_type(VParser *p, VType type, bool remove);
VExpr vala_collection_foreach(VParser *p, VExpr table, VExpr callback, bool remove);
bool vala_collection_release(VParser *p, VExpr value);
bool vala_collection_property(VParser *p, VExpr receiver, CfStr name, VExpr *result);
bool vala_collection_index(VParser *p, VExpr receiver, VExpr index, bool temporary, VExpr *result);
VExpr vala_collection_set(VParser *p, VExpr target, VExpr value);
bool vala_is_list(VParser *p, VType type);
VExpr vala_list_element(VParser *p, VType type, uint16_t node);
VExpr vala_list_next(VParser *p, uint16_t node);
bool vala_glib_callback(VParser *p, CfStr name, VExpr *result);
VConstant vala_constant_expression(VParser *p, VType type);
bool vala_constant_initializer(VParser *p, uint32_t end);
VExpr vala_constant(VParser *p, VConstant constant);
VExpr vala_fold_string(VParser *p, int op, VExpr left, VExpr right);
uint16_t vala_fold_constant(VParser *p, uint8_t op, uint8_t flags, uint8_t cc,
                            uint16_t a, uint16_t b);
VConstantDecl *vala_find_constant(VParser *p, CfStr space, uint16_t record, CfStr name);
void vala_evaluate_constant(VParser *p, VConstantDecl *decl);
VExpr vala_constant_ref(VParser *p, VConstantDecl *decl);
void vala_initialize_fields(VParser *p, uint16_t record, uint16_t address);
void vala_initialize_static_fields(VParser *p, uint16_t record);
void vala_cleanup_fields(VParser *p, uint16_t record, uint16_t address);
VNativeSignal vala_find_signal(VParser *p, uint16_t record, CfStr name);
VType vala_signal_abi(VType type);
uint8_t vala_signal_arity(const VUnit *u, VNativeSignal signal);
void vala_signal_signature(const VUnit *u, VNativeSignal signal, IPCore *core);
VExpr vala_signal_name(VParser *p, VNativeSignal signal, VExpr detail);
VExpr vala_connect_signal(VParser *p, VExpr receiver, VExpr sender, VNativeSignal signal, VExpr detail, bool after);
VExpr vala_disconnect_signal(VParser *p, VExpr receiver, VNativeSignal signal, VExpr detail);
void vala_disconnect_signal_method(VParser *p, VExpr receiver, VNativeSignal signal, VExpr detail,
                                   uint16_t method, VExpr target);
VExpr vala_emit_signal(VParser *p, VExpr receiver, VNativeSignal signal, VExpr detail, VExpr *args, uint8_t count);
void vala_import_gobject(VParser *p);
bool vala_gobject_constant(VParser *p, CfStr path, VExpr *out);
VExpr vala_typeof(VParser *p, VType type);
bool vala_enum_has_gtype(VParser *p, VType type);
void vala_enum_member_name(VParser *p, char *name, const VRecord *record, const VConstantDecl *entry);
VExpr vala_source_enum_gtype(VParser *p, VRecord *record);
void vala_emit_enum_types(VParser *p);
VExpr vala_native_type_name(VParser *p, const VRecord *record);
bool vala_is_subtype(VParser *p, VType type, VType parent);
bool vala_is_foreign(VParser *p, VType type);
bool vala_is_gobject(VParser *p, VType type);
bool vala_is_fundamental(VParser *p, VType type);
bool vala_has_gtype(VParser *p, VType type);
VExpr vala_ref_sink(VParser *p, VExpr object);
uint32_t vala_global_storage(VParser *p, const char *name, uint32_t size, bool initialized);
uint16_t vala_global_address(VParser *p, uint32_t offset);
uint16_t vala_core_pointer(VParser *p, uint16_t core);
uint16_t vala_call_abi(VParser *p, uint8_t op, int id, VType result,
                       VExpr *args, uint8_t count, uint8_t fixed);
void vala_prepare_gtypes(VParser *p);
void vala_emit_public_api(VParser *p);
void vala_emit_gtypes(VParser *p);
void vala_notify_property(VParser *p, const VFunction *setter);
void vala_native_parameter_order(VFunction *fn, CType *types, const double *positions, uint8_t count);
void vala_define_async(VParser *p, VFunction *fn, const CType *types, const double *positions,
                       uint8_t abi_count, const char *symbol, CfStr finish_name);
void vala_async_enter(VParser *p, VAsyncState *state);
void vala_async_leave(VParser *p);
void vala_preserve_async_values(VParser *p);
void vala_emit_async_dispatcher(VParser *p);
void vala_clear_object_batches(VUnit *unit);
bool vala_core_lowered(VParser *p, const IPCore *core);
void vala_save_object_batch(VParser *p, bool final);
bool vala_load_object_batch(void *context);
void vala_async_complete(VParser *p, VExpr value);
VExpr vala_async_local(VParser *p, VType type);
VExpr vala_async_box(VParser *p, VType type);
VExpr vala_resolve_box(VParser *p, VExpr value);
VExpr vala_async_parameter(VParser *p, VType type);
VExpr vala_async_call(VParser *p, const VFunction *fn, VExpr receiver, VExpr *args, uint8_t count,
                      VExpr callback, bool wait);
VExpr vala_async_end(VParser *p, const VFunction *fn, VExpr receiver, VExpr result,
                    const VExpr *outputs, uint8_t count);
VExpr vala_async_source(VParser *p, bool timeout, VExpr interval, VExpr priority);
VExpr vala_async_resume_value(VParser *p);
CfStr vala_async_owner(const VParser *p);
unsigned vala_async_callback_tokens(const VToken *token, CfStr owner);
VExpr vala_captured_async_callback(VParser *p);
bool vala_take_checked_idle(VParser *p, const VFunction *fn);
void vala_async_checked_idle(VParser *p);
void vala_async_pause(VParser *p);
VType vala_async_callback_type(VParser *p);
void vala_emit_async_callback(VParser *p);
bool vala_param_spec_field(VParser *p, VExpr receiver, CfStr name, VExpr *out);
void vala_define_gvalue(VParser *p, VRecord *record);
VExpr vala_construct_gvalue(VParser *p, VType type, VExpr *args, uint8_t count);
VExpr vala_value_from_expression(VParser *p, VType type, VExpr source);
void vala_copy_gvalue(VParser *p, uint16_t destination, uint16_t source, bool initialize);
void vala_clear_gvalue(VParser *p, uint16_t value);
VExpr vala_construct_weakref(VParser *p, VType type, VExpr *args, uint8_t count);
void vala_copy_weakref(VParser *p, uint16_t destination, uint16_t source, bool initialize);
void vala_clear_weakref(VParser *p, uint16_t value);
VExpr vala_new_gobject(VParser *p, VType type);
VExpr vala_new_gobject_with(VParser *p, VType type, uint16_t gtype, VObjectArgument *properties, uint8_t count);
VExpr vala_new_gobject_metadata(VParser *p, VType type, uint16_t gtype, VObjectArgument *properties,
                                uint8_t count, const uint16_t *metadata);
VExpr vala_new_fundamental(VParser *p, VType type);
uint16_t vala_native_field_address(VParser *p, const VRecord *record, uint16_t receiver);
uint16_t vala_gobject_instance_address(VParser *p, const VRecord *record, uint16_t receiver);
uint16_t vala_native_virtual_address(VParser *p, const VRecord *record, uint16_t klass, uint16_t slot);
uint16_t vala_native_interface_target(VParser *p, const VFunction *method, uint16_t klass);
VExpr vala_native_interface_metadata(VParser *p, uint16_t owner, uint16_t instance, unsigned word);
VExpr vala_fundamental_reference(VParser *p, VExpr value, bool retain);
uint16_t vala_allocate(VParser *p, uint32_t size);
void vala_free(VParser *p, uint16_t pointer);
void vala_abort_unless(VParser *p, uint16_t condition);
VExpr vala_new_array(VParser *p, VExpr shape);
VExpr vala_array_item(VParser *p, VExpr array, uint16_t index);
uint16_t vala_array_count(VParser *p, VExpr array);
uint16_t vala_array_length_address(VParser *p, VExpr storage, unsigned dimension);
void vala_write_array_lengths(VParser *p, VExpr value, const uint16_t *addresses);
void vala_write_native_array_lengths(VParser *p, VExpr value, const uint16_t *addresses, VType length_type);
void vala_validate_native_array(VParser *p, VExpr value);
uint16_t vala_terminate_owned_array(VParser *p, VExpr array);
bool vala_native_virtual_result_bridge(VParser *p, const VFunction *method);
void vala_write_array_output(VParser *p, VExpr value, uint16_t address, const uint16_t *length_addresses);
uint16_t vala_terminated_array_length(VParser *p, VExpr array);
VExpr vala_append_array(VParser *p, VExpr target, VExpr element);
uint16_t vala_read_parameter(VParser *p, VType type);
uint16_t vala_native_core(VParser *p, const char *name, uint8_t count);

bool vala_native_signature_matches(const char *name, CType result, const CType *types, uint8_t count);
VExpr vala_destroy_notify(VParser *p, VType type);
VExpr vala_native_property(VParser *p, const VFunction *function, VExpr receiver, VExpr *args);
int vala_extern(VParser *p, const char *name, CType result, const CType *types,
                uint8_t count, bool variadic);
void vala_reset_header_bridges(void);
int vala_header_extern(VParser *p, VFunction *fn, const char *name, CfStr header, CType result,
                       const CType *types, const uint16_t *value_records, uint8_t record_result);
const VBinding *vala_binding(CfStr path, bool posix);
bool vala_posix_constant(CfStr name, int64_t *value);
const char *vala_native_struct_name(CfStr space, CfStr name);
void vala_native_record_layout(VParser *p, VRecord *record);
int64_t vala_native_constant(VParser *p, CfStr header, CfStr name);
uint32_t vala_native_string_constant(VParser *p, CfStr header, CfStr name);
const VBinding *vala_method_binding(VType receiver, CfStr name);
void vala_import_error(VParser *p);
void vala_error_domain(VParser *p, VRecord *record, VAttributes attr);
bool vala_is_error(VParser *p, VType type);
VType vala_error_type(const VParser *p);
VErrorSpec vala_error_spec(VParser *p);
void vala_add_error_spec(VParser *p, VErrorSpec spec);
VConstantDecl *vala_error_code(VParser *p, VErrorSpec spec);
bool vala_error_covered(const VParser *p, uint32_t first, uint32_t count, VErrorSpec effect);
bool vala_errors_compatible(const VParser *p, uint32_t first, uint32_t count, uint32_t allowed, uint32_t capacity);
VExpr vala_error_quark(VParser *p, uint16_t domain);
void vala_error_quark_symbol(VParser *p, const VRecord *record, char *out);
void vala_error_quark_name(VParser *p, const VRecord *record, char *out);
void vala_prepare_error_domains(VParser *p);
void vala_emit_error_domains(VParser *p);
VExpr vala_new_error(VParser *p, VErrorSpec spec, CfStr constructor, VExpr *args, uint8_t count);
VExpr vala_error_field(VParser *p, VExpr error, CfStr name);
uint16_t vala_error_matches(VParser *p, VExpr error, VErrorSpec spec);
void vala_propagate_error(VParser *p, VExpr error);
void vala_raise(VParser *p, VExpr error);
void vala_check_error_effect(VParser *p, VErrorSpec effect);
bool vala_has_glib(void);
VExpr vala_call_binding(VParser *p, const VBinding *binding, VExpr *args, uint8_t count);
VExpr vala_dbus_proxy(VParser *p, VType type, VExpr *args, uint8_t count);
VExpr vala_dbus_call(VParser *p, const VFunction *fn, VExpr receiver);
VExpr vala_error_argument(VParser *p);
void vala_check_call_error(VParser *p, uint16_t address, VExpr receiver, VExpr *args, uint8_t count,
                           const VExpr *outputs, uint8_t output_count);
VExpr vala_binding_address(VParser *p, const VBinding *binding);
VExpr vala_call_function(VParser *p, const VFunction *function, VExpr receiver,
                         VExpr *args, uint8_t count);
VExpr vala_dispatch_body(VParser *p, const VFunction *function, VExpr receiver,
                         VExpr *args, uint8_t count);
VExpr vala_allocate_class(VParser *p, VType type, uint16_t allocator);
void vala_emit_class_allocators(VParser *p);
void vala_failed_precondition(VParser *p);
VExpr vala_base_construct(VParser *p, VType type, uint16_t receiver, CfStr name,
                          VExpr *args, uint8_t count, VType instance, const uint16_t *metadata);
void vala_chain_constructor(VParser *p);
uint32_t vala_class_header(void);
void vala_resolve_dispatch(VParser *p);
void vala_prepare_native_slots(VParser *p);
uint32_t vala_native_slot(VParser *p, const VFunction *function);
const VFunction *vala_dispatch_origin(VParser *p, const VFunction *function);
const VFunction *vala_virtual_signature(VParser *p, const VFunction *function);
uint16_t vala_prepare_erased_bridge(VParser *p, uint16_t signature, uint16_t implementation);
uint16_t vala_native_base_target(VParser *p, const VFunction *method);
uint16_t vala_class_table(VParser *p, uint16_t record);
uint16_t vala_virtual_target(VParser *p, const VFunction *function, uint16_t receiver);
const VFunction *vala_interface_implementation(VParser *p, uint16_t record, const VFunction *method);
uint16_t vala_type_test(VParser *p, VExpr value, VType target);
VExpr vala_safe_cast(VParser *p, VExpr value, VType target);
void vala_emit_dispatch_tables(VParser *p);
void vala_prepare_static_fields(VParser *p);
void vala_prepare_global_fields(VParser *p);
void vala_emit_static_fields(VParser *p);
void vala_run_static_init(VParser *p, uint16_t record);
VExpr vala_construct(VParser *p, uint16_t record, const VFunction *constructor,
                     VExpr *args, uint8_t count);
VExpr vala_construct_typed(VParser *p, VType type, const VFunction *constructor,
                           VExpr *args, uint8_t count, const VExpr *metadata);
void vala_emit_reference_helpers(VParser *p);
void vala_emit_collection_helpers(VParser *p);
VExpr vala_class_storage(VParser *p, const VField *field, uint16_t klass);
VExpr vala_class_ref(VParser *p, uint16_t record);
void vala_class_unref(VParser *p, VExpr klass);
VExpr vala_own(VParser *p, VExpr value);
VExpr vala_move(VParser *p, VExpr source);
void vala_discard(VParser *p, VExpr value);
bool vala_owns_string(VType type);

CType vala_abi_type(VType type);
bool vala_types_equal(VType a, VType b);
bool vala_is_struct(VParser *p, VType type);
bool vala_is_class(VParser *p, VType type);
bool vala_is_compact(VParser *p, VType type);
bool vala_owns_class(VParser *p, VType type);
bool vala_can_retain_class(VParser *p, VType type);
bool vala_is_numeric(VType type);
bool vala_is_pointer(VType type);
uint32_t vala_size(VParser *p, VType type);
uint32_t vala_align(VParser *p, VType type);
uint8_t vala_flags(VType type);
VExpr vala_value(VType type, uint16_t wire);
VExpr vala_rvalue(VParser *p, VExpr value);
VExpr vala_convert(VParser *p, VExpr value, VType type, bool explicit_cast);
VExpr vala_va_arg(VParser *p, VExpr list, VType type);
void vala_assign(VParser *p, VExpr target, VExpr source, bool initialize);
void vala_assign_output(VParser *p, VExpr argument, VExpr output);
uint16_t vala_bool(VParser *p, VExpr value);
uint16_t vala_int(VParser *p, int64_t number);
uint16_t vala_node(VParser *p, uint8_t op, uint8_t flags, uint8_t aux,
                    uint16_t a, uint16_t b, uint16_t c, int32_t imm);
uint16_t vala_op(VParser *p, uint8_t op, uint16_t a, uint16_t b);
uint16_t vala_slot(VParser *p, VType type);
uint16_t vala_stack(VParser *p, uint32_t size, uint32_t alignment);
VExpr vala_member(VParser *p, const VField *field, uint16_t receiver);
VExpr vala_project_member(VParser *p, const VField *field, VExpr receiver);
VExpr vala_class_property(const VField *field, uint16_t klass);
VExpr vala_field_storage(VParser *p, const VField *field, uint16_t receiver);
VExpr vala_field_place(const VField *field, uint16_t address);
uint32_t vala_field_size(VParser *p, VType type);
bool vala_owns_field(VParser *p, VType type);
uint16_t vala_field_mutex(VParser *p, const VField *field, uint16_t receiver);
void vala_mutex_call(VParser *p, uint16_t mutex, const char *symbol);
void vala_initialize_global(uint32_t offset, VConstant constant);
void vala_copy(VParser *p, uint16_t dest, uint16_t source, uint32_t size, uint32_t alignment);
void vala_branch(VParser *p, uint8_t op, uint16_t condition, uint32_t label);

#define V_NONE WIRE_NONE

static inline const char *vala_source_path(const VUnit *u, uint32_t source) {
    if (source < u->input_count) return u->paths[source];
    if (source == 0 && u->source_path) return u->source_path;
    if (source < u->lex_source && u->lex_source - source <= u->source_count)
        return u->sources[u->source_count - (u->lex_source - source)].path;
    return NULL;
}
static inline VToken vala_peek(const VParser *p) {
    VToken token = p->unit->tokens[p->pos];
    if (p->split_type_end == p->pos + 1) token.kind = '>';
    g_cf.diagnostic_file = vala_source_path(p->unit, token.source);
    return token;
}
static inline int vala_kind(const VParser *p) { return vala_peek(p).kind; }
static inline int vala_line(const VParser *p) { return vala_peek(p).line; }
static inline bool vala_posix_profile(void) { return g_cf.vala_profile == CF_VALA_PROFILE_POSIX; }
static inline bool vala_is_delegate(VType type) {
    return type.base >= V_DELEGATE_BASE && type.base < V_DELEGATE_BASE + MAX_STRUCTS &&
           !type.array && !type.stars;
}
static inline VType vala_record_type(const VParser *p, uint16_t record) {
    if (record == V_NO_RECORD) return VT(TY_VOID);
    return (VType){.base = TY_STRUCT_BASE + record, .enum_kind = p->unit->records[record].enum_kind};
}
static inline bool vala_is_enum(VType type) {
    return type.enum_kind && !type.stars && !type.array && !type.boxed_value;
}
static inline bool vala_owns_value_box(VType type) {
    return type.boxed_value && !type.stars && !type.array && !type.unowned;
}
static inline VType vala_array_element(VType array) {
    array.nullable = array.element_nullable;
    array.boxed_value = array.element_boxed;
    array.array = array.unowned = array.element_nullable = array.element_boxed = false;
    return array;
}
static inline bool vala_is_strv(VType type) {
    return type.array == 1 && type.base == V_STRING && !type.stars && !type.element_boxed;
}
static inline VType vala_box_contents(VType type) {
    type.boxed_value = type.nullable = type.unowned = false;
    return type;
}
static inline CfStr vala_parent_namespace(CfStr name) {
    size_t i = name.len;
    while (i && name.ptr[i - 1] != '.') i--;
    return cf_str(name.ptr, i ? i - 1 : 0);
}

static inline VType vala_enum_integer(VType type) {
    if (type.base == V_GTYPE) return VT(cf_ptr_size() == 4 ? TY_U32 : TY_U64);
    return VT(type.enum_kind == 2 ? TY_U32 : TY_I32);
}

static inline VType vala_gtype(void) {
    return (VType){.base = V_GTYPE, .enum_kind = 3};
}
static inline void vala_require_runtime(VParser *p) {
    if (p->constant_context) cf_die(vala_line(p), "Vala: expected a constant expression");
}
static inline bool vala_take(VParser *p, int kind) {
    if (vala_kind(p) != kind) return false;
    if (p->split_type_end == p->pos + 1) p->split_type_end = 0;
    p->pos++;
    return true;
}
static inline bool vala_word(VToken token, CfStr word) {
    return token.kind == V_ID && cf_str_eq(token.text, word);
}
static inline bool vala_at_word(VParser *p, CfStr word) {
    return vala_word(vala_peek(p), word);
}
static inline bool vala_take_word(VParser *p, CfStr word) {
    if (!vala_at_word(p, word)) return false;
    p->pos++;
    return true;
}
static inline void vala_expect(VParser *p, int kind, const char *description) {
    if (!vala_take(p, kind)) cf_die(vala_line(p), "Vala: expected %s", description);
}
static inline CfStr vala_name(VParser *p) {
    VToken token = vala_peek(p);
    vala_expect(p, V_ID, "a name");
    return token.text;
}
static inline void vala_enter(VParser *p) {
    if (++p->depth > 256) cf_die(vala_line(p), "Vala: syntax is nested too deeply");
}
static inline bool vala_take_type_open(VParser *p) {
    if (!vala_take(p, '<')) return false;
    vala_enter(p);
    p->type_angles++;
    return true;
}
static inline void vala_expect_type_open(VParser *p, const char *description) {
    if (!vala_take_type_open(p)) cf_die(vala_line(p), "Vala: expected %s", description);
}
static inline void vala_type_close(VParser *p, const char *description) {
    /* A shift token closes two nested argument lists. The inner list
     * leaves its second angle at the same token position for the caller. */
    if (p->type_angles > 1 && vala_kind(p) == V_SHR) p->split_type_end = p->pos + 1;
    else vala_expect(p, '>', description);
    p->type_angles--;
    p->depth--;
}

static inline enum VParamMode vala_arg_mode(VParser *p) {
    if (vala_take_word(p, CF_STR_LIT("ref"))) return V_REF;
    if (vala_take_word(p, CF_STR_LIT("out"))) return V_OUT;
    return V_IN;
}

#endif
