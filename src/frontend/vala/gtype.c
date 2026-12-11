#include "vala.h"
#include <ctype.h>
#include <float.h>

/* GObjectClass starts with GTypeClass and five pointer-sized members
 * before its finalize callback. GTypeQuery has two words and two guint fields. */
enum {
    GOBJECT_CONSTRUCTOR_SLOT = 2, GOBJECT_SET_PROPERTY_SLOT = 3, GOBJECT_GET_PROPERTY_SLOT = 4,
    GOBJECT_FINALIZE_SLOT = 6, FUNDAMENTAL_FINALIZE_SLOT = 1, GTYPE_INTERFACE = 2 << 2,
    GTYPE_ABSTRACT = 1 << 4, GTYPE_FUNDAMENTAL_FLAGS = 15, GVALUE_NOCOPY_CONTENTS = 1 << 27,
};
enum { VALUE_INIT, VALUE_FREE, VALUE_COPY, VALUE_PEEK, VALUE_COLLECT, VALUE_LCOPY, VALUE_CORE_COUNT };

static VExpr pointer(uint16_t wire) { return vala_value(VP(TY_VOID), wire); }

static VExpr native(VParser *p, const char *symbol, VType result, VExpr *args, uint8_t count) {
    VBinding binding = {.path = symbol, .symbol = symbol, .result = result,
                        .count = count, .flags = V_BIND_GOBJECT};
    for (uint8_t i = 0; i < count; i++) binding.params[i] = args[i].type;
    return vala_call_binding(p, &binding, args, count);
}

static uint16_t load_int(VParser *p, uint16_t address, int32_t offset, uint8_t kind) {
    return vala_node(p, OP_MEM_LD, FLAG_PURE, kind, address, V_NONE, V_NONE, offset);
}

static void store_int(VParser *p, uint16_t address, int32_t offset, uint8_t kind, uint16_t value) {
    vala_node(p, OP_MEM_ST, 0, kind, address, V_NONE, value, offset);
}

static uint16_t at_offset(VParser *p, uint16_t address, uint32_t offset) {
    return vala_node(p, OP_ADD_IMM, FLAG_PURE, 0, address, V_NONE, V_NONE, offset);
}

static VExpr empty_pointer(VParser *p) { return pointer(vala_int(p, 0)); }

static IPCore *begin_helper(VParser *p, uint16_t id) {
    IPCore *core = p->core = &g_cf.cores[id];
    core->start_node = g_cf.node_count;
    return core;
}

static void end_helper(VParser *p, IPCore *core, uint16_t value) {
    uint8_t flags = ty_is_float(core->ret_type) ?
        FLAG_FLOAT | (core->ret_type.base == TY_F32 ? FLAG_F32 : 0) : 0;
    vala_node(p, OP_RET, flags, 0, value, V_NONE, V_NONE, 0);
    core->end_node = g_cf.node_count;
}

static VExpr literal(VParser *p, const char *text, size_t length) {
    uint32_t offset = cf_store_literal(text, length + 1);
    return vala_value(VT(V_STRING), vala_node(p, OP_STR_ADDR, FLAG_PURE, 0, V_NONE, V_NONE, V_NONE, offset));
}

VExpr vala_native_type_name(VParser *p, const VRecord *record) {
    char name[CF_IDENT_SIZE];
    size_t written = 0;
    bool named_enum = (record->enum_kind || record->error_type) && record->c_name.len;
    CfStr space = named_enum ? (CfStr){0} : record->space;
    CfStr short_name = named_enum ? record->c_name : record->name;
    size_t length = space.len + short_name.len;
    if (length + 3 >= sizeof(name)) cf_die(vala_line(p), "Vala: GType name is too long");
    if (length < 3) {
        name[written++] = 'C';
        name[written++] = 'f';
    }
    for (size_t i = 0; i < space.len; i++)
        if (space.ptr[i] != '.') name[written++] = space.ptr[i];
    memcpy(name + written, short_name.ptr, short_name.len);
    written += short_name.len;
    name[written] = '\0';
    VExpr original = literal(p, name, written);
    if (!g_cf.lib_mode || cf_link_active()) return original;
    VExpr existing = native(p, "g_type_from_name", vala_gtype(), &original, 1);
    uint32_t unit = (uint32_t)(g_cf.jit_buf - g_cf.jit_slab_base);
    int suffix = snprintf(name + written, sizeof(name) - written, "_CfJit%u", unit);
    if (suffix < 0 || (size_t)suffix >= sizeof(name) - written)
        cf_die(vala_line(p), "Vala: GType name is too long");
    VExpr unique = literal(p, name, written + (size_t)suffix);
    return vala_value(VT(V_STRING), vala_node(p, OP_MUX, FLAG_PURE, 0,
                                             unique.wire, original.wire, existing.wire, 0));
}

bool vala_enum_has_gtype(VParser *p, VType type) {
    if (!vala_is_enum(type) || type.base < TY_STRUCT_BASE ||
        type.base >= TY_STRUCT_BASE + p->unit->record_count) return false;
    const VRecord *record = &p->unit->records[type.base - TY_STRUCT_BASE];
    return record->type_function || (!record->binding_source && !record->no_type_id && !vala_posix_profile());
}

static size_t enum_stem(VParser *p, char *name, size_t capacity, const VRecord *record) {
    if (!capacity) cf_die(vala_line(p), "Vala: native symbol is too long");
    size_t used = 0;
    if (record->space.len) {
        used = vala_native_words(p, name, used, capacity - 1, record->space);
        name[used++] = '_';
    }
    return vala_native_words(p, name, used, capacity, record->name);
}

void vala_enum_member_name(VParser *p, char *name, const VRecord *record, const VConstantDecl *entry) {
    if (entry->c_name.len) {
        vala_symbol(p, name, entry->c_name);
        return;
    }
    if (entry->name.len >= CF_IDENT_SIZE - 1) cf_die(vala_line(p), "Vala: enum member name is too long");
    size_t capacity = CF_IDENT_SIZE - entry->name.len - 1;
    size_t used = record->enum_cprefix.len;
    if (used) {
        if (used > capacity) cf_die(vala_line(p), "Vala: enum member name is too long");
        memcpy(name, record->enum_cprefix.ptr, used);
    } else {
        if (record->binding_source && record->native_prefix.len) {
            used = vala_native_words(p, name, 0, capacity - 1, record->native_prefix);
            if (name[used - 1] != '_') name[used++] = '_';
            used = vala_native_words(p, name, used, capacity - 1, record->name);
        } else {
            used = enum_stem(p, name, capacity - 1, record);
        }
        for (size_t j = 0; j < used; j++) name[j] = (char)toupper((unsigned char)name[j]);
        name[used++] = '_';
    }
    cf_str_terminate(name + used, entry->name);
}

static void prepare_enum_type(VParser *p, VRecord *record) {
    if (record->enum_type_core) return;
    uint16_t core = vala_native_core(p, "enum_type", 0);
    IPCore *getter = &g_cf.cores[core];
    getter->ret_type = vala_abi_type(vala_gtype());
    getter->is_static = record->access != V_ACCESS_PUBLIC;
    size_t used = enum_stem(p, getter->name, sizeof(getter->name) - sizeof("_get_type"), record);
    memcpy(getter->name + used, "_get_type", sizeof("_get_type"));
    record->enum_type_core = core + 1;
    record->type_cache = vala_global_storage(p, "enum_type_cache", cf_ptr_size(), false);
}

VExpr vala_source_enum_gtype(VParser *p, VRecord *record) {
    prepare_enum_type(p, record);
    VType type = vala_gtype();
    return vala_value(type, vala_call_abi(p, OP_CORE_CALL, record->enum_type_core - 1, type, NULL, 0, 0));
}

static VExpr enum_name(VParser *p, const char *name) {
    VExpr value = literal(p, name, strlen(name));
    return native(p, "g_intern_string", VT(V_STRING), &value, 1);
}

static uint16_t enum_values(VParser *p, uint16_t id, const VRecord *record) {
    unsigned word = cf_ptr_size();
    uint32_t count = 0;
    for (size_t i = 0; i < p->unit->constant_count; i++)
        count += p->unit->constants[i].record == id;
    /* GLib keeps the entries and strings alive for the lifetime of the GType. */
    uint16_t values = vala_allocate(p, (count + 1) * 3 * word);
    uint32_t offset = 0;
    for (size_t i = 0; i < p->unit->constant_count; i++) {
        const VConstantDecl *entry = &p->unit->constants[i];
        if (entry->record != id) continue;
        char name[CF_IDENT_SIZE], nick[CF_IDENT_SIZE];
        if (entry->name.len >= sizeof(nick)) cf_die(vala_line(p), "Vala: enum member name is too long");
        vala_enum_member_name(p, name, record, entry);
        for (size_t j = 0; j < entry->name.len; j++) {
            unsigned char c = entry->name.ptr[j];
            nick[j] = c == '_' ? '-' : (char)tolower(c);
        }
        nick[entry->name.len] = '\0';
        store_int(p, values, offset, MEM_I32, vala_int(p, entry->value.bits));
        vala_store_pointer(p, values, offset + word, enum_name(p, name).wire);
        vala_store_pointer(p, values, offset + 2 * word, enum_name(p, nick).wire);
        offset += 3 * word;
    }
    return values;
}

void vala_emit_enum_types(VParser *p) {
    if (vala_posix_profile() || (g_cf.cli_flags & CLI_VERILOG)) return;
    for (uint16_t id = 0; id < p->unit->record_count; id++) {
        VRecord *record = &p->unit->records[id];
        if (record->binding_source || record->no_type_id ||
            (!record->enum_kind && !record->error_core)) continue;
        if (!record->enum_type_core && !record->error_core && !(g_cf.cli_flags & CLI_HOSTED_OBJ)) continue;
        p->pos = record->declaration;
        prepare_enum_type(p, record);
        IPCore *core = begin_helper(p, record->enum_type_core - 1);
        uint16_t cache = vala_global_address(p, record->type_cache);
        VExpr address = pointer(cache);
        VExpr init = native(p, "g_once_init_enter", VT(TY_BOOL), &address, 1);
        uint32_t done = cf_new_label(vala_line(p));
        vala_branch(p, OP_BRZ, init.wire, done);
        uint16_t values = enum_values(p, id, record);
        const char *registry = record->enum_kind == 2 ? "g_flags_register_static" : "g_enum_register_static";
        VExpr type = native(p, registry, vala_gtype(),
                            (VExpr[]){vala_native_type_name(p, record), pointer(values)}, 2);
        vala_abort_unless(p, type.wire);
        native(p, "g_once_init_leave", VT(TY_VOID), (VExpr[]){address, type}, 2);
        vala_branch(p, OP_LABEL, V_NONE, done);
        end_helper(p, core, vala_load_pointer(p, cache, 0));
    }
}

static void prepare_fundamental_helpers(VParser *p) {
    VUnit *unit = p->unit;
    if (unit->fundamental_ref != V_NONE) return;
    unit->fundamental_ref = vala_native_core(p, "fundamental_ref", 1);
    unit->fundamental_unref = vala_native_core(p, "fundamental_unref", 1);
    g_cf.cores[unit->fundamental_ref].ret_type = vala_abi_type(VP(TY_VOID));
    static const char *const names[VALUE_CORE_COUNT] = {
        "value_init", "value_free", "value_copy", "value_peek", "value_collect", "value_lcopy",
    };
    static const uint8_t counts[VALUE_CORE_COUNT] = {1, 1, 2, 1, 4, 4};
    for (unsigned i = 0; i < VALUE_CORE_COUNT; i++) {
        uint16_t core = vala_native_core(p, names[i], counts[i]);
        unit->fundamental_value_cores[i] = core;
        if (i >= VALUE_PEEK) g_cf.cores[core].ret_type = vala_abi_type(VP(TY_VOID));
        if (counts[i] == 4) {
            uint32_t offset = g_cf.cores[core].param_offset;
            g_cf.param_types[offset + 1] = g_cf.param_types[offset + 3] = vala_abi_type(VT(TY_U32));
        }
    }
}

typedef struct {
    const char *suffix;
    VType abi;
    int64_t minimum, maximum;
    bool ranged;
} VPropertyType;

static VPropertyType property_type(VParser *p, VType type) {
    if (vala_is_strv(type)) return (VPropertyType){"boxed", VP(TY_VOID), 0, 0, false};
    if (vala_is_gobject(p, type)) return (VPropertyType){"object", VP(TY_VOID), 0, 0, false};
    if (vala_enum_has_gtype(p, type))
        return (VPropertyType){type.enum_kind == 2 ? "flags" : "enum", vala_enum_integer(type), 0, 0, false};
    if (type.array || type.stars || type.boxed_value || vala_is_enum(type)) return (VPropertyType){0};
    switch (type.base) {
    case TY_BOOL: return (VPropertyType){"boolean", VT(TY_BOOL), 0, 0, false};
    case TY_I8: return (VPropertyType){"schar", VT(TY_I8), INT8_MIN, INT8_MAX, true};
    case TY_U8: return (VPropertyType){"uchar", VT(TY_U8), 0, UINT8_MAX, true};
    case TY_I16: return (VPropertyType){"int", VT(TY_I32), INT16_MIN, INT16_MAX, true};
    case TY_U16: return (VPropertyType){"uint", VT(TY_U32), 0, UINT16_MAX, true};
    case TY_I32: return (VPropertyType){"int", VT(TY_I32), INT32_MIN, INT32_MAX, true};
    case TY_U32: return (VPropertyType){"uint", VT(TY_U32), 0, UINT32_MAX, true};
    case TY_I64: return (VPropertyType){"int64", VT(TY_I64), INT64_MIN, INT64_MAX, true};
    case TY_U64: return (VPropertyType){"uint64", VT(TY_U64), 0, -1, true};
    case TY_F32: return (VPropertyType){"float", VT(TY_F32), 0, 0, true};
    case TY_F64: return (VPropertyType){"double", VT(TY_F64), 0, 0, true};
    case V_STRING: return (VPropertyType){"string", VT(V_STRING), 0, 0, false};
    default: return (VPropertyType){0};
    }
}

static bool public_accessor(VParser *p, uint16_t accessor) {
    return accessor && !p->unit->functions[accessor - 1].private &&
        !p->unit->functions[accessor - 1].protected;
}

static void prepare_properties(VParser *p, VRecord *record) {
    bool get = false, set = false;
    uint16_t id = 0;
    for (uint32_t i = 0; i < record->field_count; i++) {
        VField *field = &p->unit->fields[record->first_field + i];
        if (!field->property || field->static_member || field->class_member ||
            field->private || field->protected) continue;
        uint16_t accessor = field->getter ? field->getter : field->setter;
        if (p->unit->functions[accessor - 1].override) continue;
        if (!property_type(p, field->type).suffix) {
            if (field->construct || field->construct_only)
                cf_die(vala_line(p), "Vala: unsupported native construction property type");
            continue;
        }
        bool readable = public_accessor(p, field->getter);
        bool writable = public_accessor(p, field->setter);
        if (!readable && !writable) continue;
        field->gproperty = ++id;
        get |= readable;
        set |= writable;
    }
    if (record->type_param_count) {
        record->first_type_property = id + 1;
        get = set = true;
    }
    if (get) record->get_property_core = vala_native_core(p, "get_property", 4) + 1;
    if (set) record->set_property_core = vala_native_core(p, "set_property", 4) + 1;
    if (get) g_cf.param_types[g_cf.cores[record->get_property_core - 1].param_offset + 1] = vala_abi_type(VT(TY_U32));
    if (set) g_cf.param_types[g_cf.cores[record->set_property_core - 1].param_offset + 1] = vala_abi_type(VT(TY_U32));
}

static void install_properties(VParser *p, const VRecord *record, uint16_t klass);
static void install_signals(VParser *p, uint16_t record, uint16_t klass);
static void emit_property_bridge(VParser *p, const VRecord *record, bool setter);

static bool supported_signal_type(VParser *p, VType type) {
    if (type.unowned || type.array || type.boxed_value) return false;
    if (vala_is_compact(p, type)) {
        const VRecord *record = &p->unit->records[type.base - TY_STRUCT_BASE];
        return record->type_function && vala_can_retain_class(p, type);
    }
    return type.stars || type.base == V_GTYPE || property_type(p, type).suffix;
}

void vala_prepare_gtypes(VParser *p) {
    for (size_t i = 0; i < p->unit->native_signal_count; i++) {
        const VNativeSignal *signal = &p->unit->native_signals[i];
        if (signal->external) continue;
        if (!p->unit->records[signal->record].gobject)
            cf_die(vala_line(p), "Vala: source signals require a GObject class or interface");
        if (!vala_types_equal(signal->result, VT(TY_VOID)) && !supported_signal_type(p, signal->result))
            cf_die(vala_line(p), "Vala: unsupported result type for GObject signal '%.*s'", CF_STR_FMT(signal->name));
        for (uint8_t j = 0; j < signal->count; j++) {
            VType type = p->unit->params[signal->params + j].type;
            type.unowned = false;
            if (!supported_signal_type(p, type.array ? vala_array_element(type) : type))
                cf_die(vala_line(p), "Vala: unsupported parameter type for GObject signal '%.*s'",
                       CF_STR_FMT(signal->name));
        }
    }
    for (uint16_t id = 0; id < p->unit->record_count; id++) {
        VRecord *record = &p->unit->records[id];
        if (record->construct_block && !record->gobject)
            cf_die(vala_line(p), "Vala: a construction block requires a GObject subclass");
        if ((!record->gobject && !record->fundamental) || record->foreign) continue;
        uint32_t word_size = cf_ptr_size();
        record->type_core = vala_native_core(p, "get_type", 0);
        g_cf.cores[record->type_core].ret_type = vala_abi_type(vala_gtype());
        record->type_cache = vala_global_storage(p, "type_cache", word_size, false);
        record->class_init = vala_native_core(p, "class_init", 2);
        if (record->interface) continue;
        if (record->class_construct_block || record->class_private_size)
            record->base_init = vala_native_core(p, "base_init", 1) + 1;
        if (record->gobject) prepare_properties(p, record);
        if (record->fundamental) prepare_fundamental_helpers(p);
        for (uint16_t i = 0; i < record->interface_count; i++)
            p->unit->interfaces[record->first_interface + i].init_core = vala_native_core(p, "interface_init", 2);
        if (record->gobject && record->native_root == id)
            record->class_base_size = vala_global_storage(p, "class_base_size", word_size, false);
        if (record->gobject)
            record->instance_base_size = vala_global_storage(p, "instance_base_size", word_size, false);
        if (record->construct_block) {
            record->parent_constructor = vala_global_storage(p, "parent_constructor", word_size, false);
            record->constructor_core = vala_native_core(p, "construct", 3);
            IPCore *core = &g_cf.cores[record->constructor_core];
            core->ret_type = vala_abi_type(VP(TY_VOID));
            g_cf.param_types[core->param_offset] = vala_abi_type(vala_gtype());
            g_cf.param_types[core->param_offset + 1] = vala_abi_type(VT(TY_U32));
        }
        if (record->private_size)
            record->private_offset = vala_global_storage(p, "private_offset", word_size, false);
        record->instance_init = V_NONE;
        if (record->field_count || (record->fundamental && record->parent == V_NO_RECORD))
            record->instance_init = vala_native_core(p, "instance_init", 2);
        record->finalize = V_NONE;
        if (record->field_count || record->destructor || (record->fundamental && record->parent == V_NO_RECORD)) {
            if (record->parent != V_NO_RECORD)
                record->parent_finalize = vala_global_storage(p, "parent_finalize", word_size, false);
            record->finalize = vala_native_core(p, "finalize", 1);
        }
    }
}

uint16_t vala_native_field_address(VParser *p, const VRecord *record, uint16_t receiver) {
    uint16_t offset = load_int(p, vala_global_address(p, record->private_offset), 0, MEM_I32);
    return vala_op(p, OP_ADD, receiver, offset);
}

VExpr vala_class_storage(VParser *p, const VField *field, uint16_t klass) {
    VExpr type = vala_typeof(p, VT(TY_STRUCT_BASE + field->record));
    VExpr data = native(p, "g_type_class_get_private", VP(TY_VOID), (VExpr[]){pointer(klass), type}, 2);
    VExpr value = vala_field_place(field, data.wire);
    value.persistent_field = true;
    return value;
}

VExpr vala_class_ref(VParser *p, uint16_t record) {
    VExpr type = vala_typeof(p, VT(TY_STRUCT_BASE + record));
    return native(p, "g_type_class_ref", VP(TY_VOID), &type, 1);
}

void vala_class_unref(VParser *p, VExpr klass) {
    native(p, "g_type_class_unref", VT(TY_VOID), &klass, 1);
}

uint16_t vala_gobject_instance_address(VParser *p, const VRecord *record, uint16_t receiver) {
    uint16_t prefix = vala_load_pointer(p, vala_global_address(p, record->instance_base_size), 0);
    return vala_op(p, OP_ADD, receiver, prefix);
}

uint16_t vala_native_virtual_address(VParser *p, const VRecord *record, uint16_t klass, uint16_t slot) {
    if (record->fundamental) return at_offset(p, klass, (slot + 1) * cf_ptr_size());
    const VRecord *root = &p->unit->records[record->native_root];
    uint16_t base_size = vala_load_pointer(p, vala_global_address(p, root->class_base_size), 0);
    uint16_t base = vala_op(p, OP_ADD, klass, base_size);
    return slot == 1 ? base : at_offset(p, base, (slot - 1) * cf_ptr_size());
}

static int32_t interface_slot(uint16_t slot) { return (slot + 1) * cf_ptr_size(); }

static uint16_t native_interface_table(VParser *p, uint16_t owner, uint16_t klass) {
    VExpr type = vala_typeof(p, VT(TY_STRUCT_BASE + owner));
    return native(p, "g_type_interface_peek", VP(TY_VOID), (VExpr[]){pointer(klass), type}, 2).wire;
}

uint16_t vala_native_interface_target(VParser *p, const VFunction *method, uint16_t klass) {
    uint16_t table = native_interface_table(p, method->record, klass);
    int32_t offset = method->native_virtual ? (int32_t)vala_native_slot(p, method) : interface_slot(method->virtual_slot);
    return vala_load_pointer(p, table, offset);
}

VExpr vala_native_interface_metadata(VParser *p, uint16_t owner, uint16_t instance, unsigned word) {
    uint16_t table = native_interface_table(p, owner, vala_load_pointer(p, instance, 0));
    uint16_t target = vala_load_pointer(p, table, interface_slot(word + 1));
    VType type = word % V_GENERIC_WORDS == V_GENERIC_TYPE ? vala_gtype() : VP(TY_VOID);
    VExpr receiver = pointer(instance);
    return vala_value(type, vala_call_abi(p, OP_CALL_IND, target, type, &receiver, 1, 1));
}

uint16_t vala_native_base_target(VParser *p, const VFunction *method) {
    uint16_t parent = p->unit->records[p->record].parent;
    VExpr type = vala_typeof(p, VT(TY_STRUCT_BASE + parent));
    VExpr klass = native(p, "g_type_class_peek", VP(TY_VOID), &type, 1);
    uint16_t target = vala_load_pointer(p, klass.wire, (int32_t)vala_native_slot(p, method));
    vala_abort_unless(p, target);
    return target;
}

static uint16_t type_info(VParser *p, const VRecord *record, uint16_t class_size, uint16_t instance_size) {
    /* GTypeInfo has aligned pointer fields around its 16-bit class and instance sizes. */
    uint32_t word = cf_ptr_size();
    uint16_t info = vala_stack(p, 9 * word, word);
    vala_copy(p, info, V_NONE, 9 * word, word);
    store_int(p, info, 0, MEM_U16, class_size);
    if (record->base_init) vala_store_pointer(p, info, word, vala_core_pointer(p, record->base_init - 1));
    vala_store_pointer(p, info, 3 * word, vala_core_pointer(p, record->class_init));
    store_int(p, info, 6 * word, MEM_U16, instance_size);
    if (!record->interface && record->instance_init != V_NONE)
        vala_store_pointer(p, info, 7 * word, vala_core_pointer(p, record->instance_init));
    return info;
}

static VExpr register_type(VParser *p, const VRecord *record, VExpr parent,
                           uint16_t class_size, uint16_t instance_size) {
    VExpr flags = vala_value(VT(TY_U32), vala_int(p, record->abstract ? GTYPE_ABSTRACT : 0));
    if (record->base_init) {
        uint16_t info = type_info(p, record, class_size, instance_size);
        VExpr registered = native(p, "g_type_register_static", vala_gtype(),
                                 (VExpr[]){parent, vala_native_type_name(p, record), pointer(info), flags}, 4);
        vala_abort_unless(p, registered.wire);
        return registered;
    }
    VExpr registered = native(p, "g_type_register_static_simple", vala_gtype(), (VExpr[]){
        parent, vala_native_type_name(p, record), vala_value(VT(TY_U32), class_size),
        pointer(vala_core_pointer(p, record->class_init)), vala_value(VT(TY_U32), instance_size),
        !record->interface && record->instance_init != V_NONE ?
            pointer(vala_core_pointer(p, record->instance_init)) : empty_pointer(p),
        flags,
    }, 7);
    vala_abort_unless(p, registered.wire);
    return registered;
}

static void add_prerequisite(VParser *p, VExpr iface, uint16_t prerequisite) {
    VExpr type = vala_typeof(p, VT(TY_STRUCT_BASE + prerequisite));
    native(p, "g_type_interface_add_prerequisite", VT(TY_VOID), (VExpr[]){iface, type}, 2);
}

static VExpr register_interface(VParser *p, const VRecord *record) {
    VExpr parent = vala_value(vala_gtype(), vala_int(p, GTYPE_INTERFACE));
    uint16_t size = vala_int(p, (record->virtual_count + 2) * cf_ptr_size());
    VExpr iface = register_type(p, record, parent, size, vala_int(p, 0));
    if (record->parent != V_NO_RECORD) add_prerequisite(p, iface, record->parent);
    for (uint16_t i = 0; i < record->interface_count; i++)
        add_prerequisite(p, iface, p->unit->interfaces[record->first_interface + i].record);
    return iface;
}

static void add_interface(VParser *p, VExpr instance_type, const VRecord *record, uint16_t index,
                          uint16_t info, bool *added) {
    if (added[index]) return;
    const VInterface *entry = &p->unit->interfaces[record->first_interface + index];
    const VRecord *iface = &p->unit->records[entry->record];
    for (uint16_t i = 0; i < iface->interface_count; i++) {
        uint16_t needed = p->unit->interfaces[iface->first_interface + i].record;
        for (uint16_t j = 0; j < record->interface_count; j++)
            if (p->unit->interfaces[record->first_interface + j].record == needed)
                add_interface(p, instance_type, record, j, info, added);
    }
    vala_store_pointer(p, info, 0, vala_core_pointer(p, entry->init_core));
    VExpr type = vala_typeof(p, VT(TY_STRUCT_BASE + entry->record));
    native(p, "g_type_add_interface_static", VT(TY_VOID), (VExpr[]){instance_type, type, pointer(info)}, 3);
    added[index] = true;
}

static VExpr register_fundamental(VParser *p, const VRecord *record, uint16_t class_size) {
    uint32_t word = cf_ptr_size();
    uint16_t table = vala_stack(p, 8 * word, word);
    uint16_t *value_cores = p->unit->fundamental_value_cores;
    for (unsigned i = VALUE_INIT; i <= VALUE_PEEK; i++)
        vala_store_pointer(p, table, i * word, vala_core_pointer(p, value_cores[i]));
    uint16_t format = literal(p, "p", 1).wire;
    vala_store_pointer(p, table, 4 * word, format);
    vala_store_pointer(p, table, 5 * word, vala_core_pointer(p, value_cores[VALUE_COLLECT]));
    vala_store_pointer(p, table, 6 * word, format);
    vala_store_pointer(p, table, 7 * word, vala_core_pointer(p, value_cores[VALUE_LCOPY]));

    uint16_t info = type_info(p, record, class_size, vala_int(p, record->size));
    vala_store_pointer(p, info, 8 * word, table);

    uint16_t flags = vala_stack(p, 4, 4);
    store_int(p, flags, 0, MEM_U32, vala_int(p, GTYPE_FUNDAMENTAL_FLAGS));
    VExpr next = native(p, "g_type_fundamental_next", vala_gtype(), NULL, 0);
    VExpr registered = native(p, "g_type_register_fundamental", vala_gtype(), (VExpr[]){
        next, vala_native_type_name(p, record), pointer(info), pointer(flags),
        vala_value(VT(TY_U32), vala_int(p, record->abstract ? GTYPE_ABSTRACT : 0)),
    }, 5);
    vala_abort_unless(p, registered.wire);
    return registered;
}

static VExpr register_class(VParser *p, uint16_t id, const VRecord *record) {
    uint32_t word_size = cf_ptr_size();
    VExpr registered;
    if (record->fundamental) {
        if (record->size > UINT16_MAX) cf_die(vala_line(p), "Vala: GType instance exceeds the native size limit");
        uint16_t class_size = vala_int(p, (2 + record->virtual_count) * word_size);
        if (record->parent == V_NO_RECORD) {
            registered = register_fundamental(p, record, class_size);
        } else {
            VExpr parent = vala_typeof(p, VT(TY_STRUCT_BASE + record->parent));
            registered = register_type(p, record, parent, class_size, vala_int(p, record->size));
        }
    } else {
        VExpr parent = vala_typeof(p, VT(TY_STRUCT_BASE + record->parent));
        uint16_t query = vala_stack(p, word_size * 2 + 8, word_size);
        native(p, "g_type_query", VT(TY_VOID), (VExpr[]){parent, pointer(query)}, 2);
        uint16_t class_size = load_int(p, query, word_size * 2, MEM_U32);
        uint16_t instance_size = load_int(p, query, word_size * 2 + 4, MEM_U32);
        if (record->native_root == id)
            vala_store_pointer(p, vala_global_address(p, record->class_base_size), 0, class_size);
        vala_store_pointer(p, vala_global_address(p, record->instance_base_size), 0, instance_size);
        uint16_t inherited = p->unit->records[record->parent].virtual_count;
        if (record->virtual_count > inherited)
            class_size = vala_op(p, OP_ADD, class_size, vala_int(p, (record->virtual_count - inherited) * word_size));
        instance_size = vala_op(p, OP_ADD, instance_size, vala_int(p, record->size));
        registered = register_type(p, record, parent, class_size, instance_size);
    }
    if (record->class_private_size) {
        VType size_type = VT(word_size == 4 ? TY_U32 : TY_U64);
        native(p, "g_type_add_class_private", VT(TY_VOID), (VExpr[]){
            registered, vala_value(size_type, vala_int(p, record->class_private_size)),
        }, 2);
    }
    if (record->private_size) {
        VType size_type = VT(word_size == 4 ? TY_U32 : TY_U64);
        VExpr offset = native(p, "g_type_add_instance_private", VT(TY_I32), (VExpr[]){
            registered, vala_value(size_type, vala_int(p, record->private_size)),
        }, 2);
        store_int(p, vala_global_address(p, record->private_offset), 0, MEM_I32, offset.wire);
    }
    if (record->interface_count) {
        uint16_t info = vala_stack(p, 3 * word_size, word_size);
        uint16_t zero = vala_int(p, 0);
        vala_store_pointer(p, info, word_size, zero);
        vala_store_pointer(p, info, 2 * word_size, zero);
        bool added[MAX_STRUCTS] = {0};
        for (uint16_t i = 0; i < record->interface_count; i++) add_interface(p, registered, record, i, info, added);
    }
    return registered;
}

static void emit_type_getter(VParser *p, uint16_t id, const VRecord *record) {
    IPCore *core = begin_helper(p, record->type_core);
    uint16_t cache = vala_global_address(p, record->type_cache);
    VExpr entered = native(p, "g_once_init_enter", VT(TY_BOOL), (VExpr[]){pointer(cache)}, 1);
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, entered.wire, done);

    VExpr registered = record->interface ? register_interface(p, record) : register_class(p, id, record);
    native(p, "g_once_init_leave", VT(TY_VOID), (VExpr[]){pointer(cache), registered}, 2);
    vala_branch(p, OP_LABEL, V_NONE, done);
    end_helper(p, core, vala_load_pointer(p, cache, 0));
}

static void emit_base_init(VParser *p, const VRecord *record) {
    IPCore *core = begin_helper(p, record->base_init - 1);
    uint16_t klass = vala_read_parameter(p, VP(TY_VOID));
    if (record->class_private_size) {
        uint16_t current = vala_load_pointer(p, klass, 0);
        uint16_t owner = vala_load_pointer(p, vala_global_address(p, record->type_cache), 0);
        uint16_t own_class = vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, current, owner, V_NONE, 0);
        uint32_t done = cf_new_label(vala_line(p));
        vala_branch(p, OP_BRNZ, own_class, done);
        /* GLib copies the parent's class storage before calling base_init. */
        for (uint32_t i = 0; i < record->field_count; i++) {
            const VField *field = &p->unit->fields[record->first_field + i];
            if (!field->class_member || !field->storage || !vala_owns_field(p, field->type)) continue;
            VExpr storage = vala_class_storage(p, field, klass);
            vala_assign(p, storage, vala_own(p, storage), true);
        }
        vala_branch(p, OP_LABEL, V_NONE, done);
    }
    if (record->class_construct_block) {
        uint16_t body = p->unit->functions[record->class_construct_block - 1].core;
        VExpr arg = pointer(klass);
        vala_call_abi(p, OP_CORE_CALL, body, VT(TY_VOID), &arg, 1, 1);
    }
    end_helper(p, core, V_NONE);
}

static void initialize_class_fields(VParser *p, uint16_t id, uint16_t klass) {
    const VRecord *record = &p->unit->records[id];
    VParser context = {.unit = p->unit, .core = p->core, .record = id, .space = record->space,
                       .self = V_NONE, .class_self = klass, .class_context = true};
    for (uint32_t i = 0; i < record->field_count; i++) {
        const VField *field = &p->unit->fields[record->first_field + i];
        if (!field->class_member || !field->initializer) continue;
        context.pos = field->initializer;
        VExpr value = vala_expected_expr(&context, field->type);
        vala_expect(&context, ';', "';' after class field initializer");
        vala_assign(&context, vala_class_storage(&context, field, klass), value, false);
    }
}

static uint16_t native_result_bridge(VParser *p, const VFunction *method, uint16_t implementation) {
    VUnit *u = p->unit;
    uint16_t id = (uint16_t)(method - u->functions);
    for (size_t i = 0; i < u->native_result_bridge_count; i++) {
        const VNativeResultBridge *bridge = &u->native_result_bridges[i];
        if (bridge->method == id && bridge->implementation == implementation) return bridge->core;
    }
    uint16_t core = vala_native_core(p, "native_result_bridge", method->abi_count);
    IPCore *bridge = &g_cf.cores[core];
    bridge->ret_type = vala_abi_type(method->result);
    memcpy(g_cf.param_types + bridge->param_offset, g_cf.param_types + method->native_result_params,
           method->abi_count * sizeof(*g_cf.param_types));
    u->native_result_bridges = vala_grow(u->native_result_bridges, &u->native_result_bridge_capacity,
                                       sizeof(*u->native_result_bridges), u->native_result_bridge_count + 1);
    u->native_result_bridges[u->native_result_bridge_count++] =
        (VNativeResultBridge){.method = id, .implementation = implementation, .core = core};
    return core;
}

static void emit_class_init(VParser *p, uint16_t id, const VRecord *record) {
    IPCore *core = begin_helper(p, record->class_init);
    uint16_t klass = vala_read_parameter(p, VP(TY_VOID));
    (void)vala_slot(p, VP(TY_VOID));
    if (record->private_size)
        native(p, "g_type_class_adjust_private_offset", VT(TY_VOID), (VExpr[]){
            pointer(klass), pointer(vala_global_address(p, record->private_offset)),
        }, 2);
    if (record->construct_block) {
        int32_t offset = GOBJECT_CONSTRUCTOR_SLOT * cf_ptr_size();
        uint16_t parent = vala_load_pointer(p, klass, offset);
        vala_store_pointer(p, vala_global_address(p, record->parent_constructor), 0, parent);
        vala_store_pointer(p, klass, offset, vala_core_pointer(p, record->constructor_core));
    }
    if (!record->interface && record->finalize != V_NONE) {
        unsigned slot = record->fundamental ? FUNDAMENTAL_FINALIZE_SLOT : GOBJECT_FINALIZE_SLOT;
        int32_t offset = slot * cf_ptr_size();
        if (record->parent != V_NO_RECORD) {
            uint16_t parent = vala_load_pointer(p, klass, offset);
            vala_store_pointer(p, vala_global_address(p, record->parent_finalize), 0, parent);
        }
        vala_store_pointer(p, klass, offset, vala_core_pointer(p, record->finalize));
    }
    for (uint16_t i = 0; i < p->unit->function_count; i++) {
        const VFunction *fn = &p->unit->functions[i];
        if (fn->record != id || fn->abstract) continue;
        const VFunction *origin = vala_dispatch_origin(p, fn);
        bool imported = origin->native_virtual && !p->unit->records[origin->record].interface;
        if (!fn->virtual_slot && !imported) continue;
        uint16_t target = fn->override_thunk ? fn->override_thunk - 1 : fn->core;
        if (imported && vala_native_virtual_result_bridge(p, origin))
            target = native_result_bridge(p, origin, target);
        uint16_t implementation = vala_core_pointer(p, target);
        if (imported) {
            vala_store_pointer(p, klass, (int32_t)vala_native_slot(p, origin), implementation);
        } else if (record->interface) {
            vala_store_pointer(p, klass, interface_slot(fn->virtual_slot), implementation);
            if (fn->async) vala_store_pointer(p, klass, interface_slot(fn->virtual_slot + 1),
                                              vala_core_pointer(p, fn->async_finish));
        } else {
            uint16_t address = vala_native_virtual_address(p, record, klass, fn->virtual_slot);
            vala_store_pointer(p, address, 0, implementation);
            if (fn->async) vala_store_pointer(p, address, cf_ptr_size(), vala_core_pointer(p, fn->async_finish));
        }
    }
    install_properties(p, record, klass);
    install_signals(p, id, klass);
    if (record->class_private_size) initialize_class_fields(p, id, klass);
    vala_initialize_static_fields(p, id);
    end_helper(p, core, V_NONE);
}

static uint16_t interface_thunk(VParser *p, const VFunction *implementation, bool finish) {
    VFunction *fn = &p->unit->functions[implementation - p->unit->functions];
    uint16_t *id = finish ? &fn->async_finish_thunk : &fn->interface_thunk;
    if (!*id) {
        const IPCore *method = &g_cf.cores[finish ? fn->async_finish : fn->core];
        *id = vala_native_core(p, "interface_thunk", method->num_params) + 1;
        IPCore *thunk = &g_cf.cores[*id - 1];
        thunk->ret_type = method->ret_type;
        memcpy(g_cf.param_types + thunk->param_offset, g_cf.param_types + method->param_offset,
               method->num_params * sizeof(*g_cf.param_types));
    }
    return *id - 1;
}

static void emit_erased_bridge(VParser *p, uint16_t bridge, uint16_t implementation);

static uint16_t emit_interface_metadata(VParser *p, VType iface, unsigned word) {
    uint16_t id = vala_native_core(p, "interface_generic_metadata", 1);
    IPCore *core = begin_helper(p, id);
    uint16_t instance = vala_read_parameter(p, VP(TY_VOID));
    VType argument = vala_generic_argument(p, iface, word / V_GENERIC_WORDS);
    VExpr metadata = vala_generic_argument_metadata(p, argument, instance, word % V_GENERIC_WORDS);
    core->ret_type = vala_abi_type(metadata.type);
    end_helper(p, core, metadata.wire);
    return id;
}

static void emit_interface_init(VParser *p, uint16_t record, const VInterface *entry) {
    const VRecord *iface = &p->unit->records[entry->record];
    unsigned metadata_count = iface->generic_accessors ? iface->type_param_count * V_GENERIC_WORDS : 0;
    uint16_t metadata[V_MAX_GENERIC_PARAMS * V_GENERIC_WORDS];
    if (metadata_count) {
        VType type = vala_interface_type(p, vala_formal_type(p, record), entry);
        for (unsigned i = 0; i < metadata_count; i++) metadata[i] = emit_interface_metadata(p, type, i);
    }
    uint16_t bridges[MAX_CORES];
    if (iface->type_param_count) {
        memset(bridges, 0, g_cf.core_count * sizeof(*bridges));
        for (uint16_t i = 0; i < p->unit->function_count; i++) {
            const VFunction *fn = &p->unit->functions[i];
            if (fn->record != entry->record || !fn->virtual_slot || fn->async) continue;
            const VFunction *impl = vala_interface_implementation(p, record, fn);
            if (impl == fn) continue;
            uint16_t target = impl->virtual_slot ? interface_thunk(p, impl, false) : impl->core;
            uint16_t bridge = vala_prepare_erased_bridge(p, fn->core, target);
            if (bridge) emit_erased_bridge(p, bridge - 1, target);
            bridges[fn->core] = bridge;
        }
    }
    IPCore *core = begin_helper(p, entry->init_core);
    uint16_t table = vala_read_parameter(p, VP(TY_VOID));
    (void)vala_slot(p, VP(TY_VOID));
    for (unsigned i = 0; i < metadata_count; i++)
        vala_store_pointer(p, table, interface_slot(i + 1), vala_core_pointer(p, metadata[i]));
    for (uint16_t i = 0; i < p->unit->function_count; i++) {
        const VFunction *fn = &p->unit->functions[i];
        if (fn->record != entry->record || (!fn->virtual_slot && !fn->native_virtual)) continue;
        const VFunction *impl = vala_interface_implementation(p, record, fn);
        if (impl == fn) continue;
        uint16_t target = impl->virtual_slot ? interface_thunk(p, impl, false) : impl->core;
        if (iface->type_param_count && fn->virtual_slot && bridges[fn->core])
            target = bridges[fn->core] - 1;
        if (vala_native_virtual_result_bridge(p, fn))
            target = native_result_bridge(p, fn, target);
        int32_t offset = fn->native_virtual ? (int32_t)vala_native_slot(p, fn) : interface_slot(fn->virtual_slot);
        vala_store_pointer(p, table, offset, vala_core_pointer(p, target));
        if (fn->async) {
            uint16_t finish = impl->virtual_slot ? interface_thunk(p, impl, true) : impl->async_finish;
            vala_store_pointer(p, table, interface_slot(fn->virtual_slot + 1), vala_core_pointer(p, finish));
        }
    }
    end_helper(p, core, V_NONE);
}

static VType lowered_type(CType type) {
    return (VType){.base = type.base, .stars = type.ptr_depth};
}

static uint16_t adapt_slot_value(VParser *p, uint16_t value, VType from, VType to) {
    if (vala_is_pointer(from) && !vala_is_pointer(to))
        return vala_convert(p, vala_value(VT(TY_I64), value), to, true).wire;
    return value;
}

static void emit_native_result_bridge(VParser *p, VNativeResultBridge bridge) {
    const VFunction *method = &p->unit->functions[bridge.method];
    IPCore *core = begin_helper(p, bridge.core);
    const IPCore *body = &g_cf.cores[bridge.implementation];
    VExpr native_args[MAX_CALL_ARGS];
    for (uint8_t i = 0; i < core->num_params; i++) {
        VType type = lowered_type(g_cf.param_types[core->param_offset + i]);
        native_args[method->abi_order[i]] = vala_value(type, vala_read_parameter(p, type));
    }

    VType result = method->result;
    bool counted_array = result.array && !method->native_array_terminated && !method->native_array_size;
    VExpr body_args[MAX_CALL_ARGS];
    uint8_t count = 0;
    uint16_t storage = V_NONE;
    if (!result.array) {
        uint32_t word = cf_ptr_size();
        storage = vala_stack(p, word, word);
        vala_store_pointer(p, storage, 0, vala_int(p, 0));
        body_args[count++] = pointer(storage);
    }
    uint8_t receiver = count++;
    unsigned at = !method->receiver_last;
    if (!method->receiver_last) body_args[receiver] = native_args[0];
    VType integer = VT(TY_I32);
    for (uint8_t i = 0; i < method->count; i++) {
        const VParam *param = &p->unit->params[method->params + i];
        unsigned rank = param->no_length ? 0 : param->type.array;
        VExpr argument = native_args[at + (param->length_first ? rank : 0)];
        body_args[count++] = argument;
        VExpr array = vala_value(param->type, argument.wire);
        if (param->no_length && param->native_terminated_array) {
            body_args[count++] = vala_value(integer, vala_terminated_array_length(p, array));
        }
        for (unsigned dim = 0; dim < rank; dim++)
            array.lengths[dim] = native_args[at + !param->length_first + dim].wire;
        if (rank && param->mode == V_IN) vala_validate_native_array(p, array);
        for (unsigned dim = 0; dim < rank; dim++)
            body_args[count++] = vala_value(param->mode == V_IN ? integer : VP(TY_I32), array.lengths[dim]);
        at += 1 + rank;
    }
    if (method->receiver_last) body_args[receiver] = native_args[at++];
    uint16_t lengths[V_MAX_ARRAY_RANK], outputs[V_MAX_ARRAY_RANK];
    uint16_t target = V_NONE, destroy = V_NONE;
    if (result.array) {
        for (unsigned dim = 0; dim < result.array; dim++) {
            lengths[dim] = vala_stack(p, 4, 4);
            vala_assign(p, (VExpr){.type = integer, .place = V_MEMORY, .wire = lengths[dim]},
                        vala_value(integer, vala_int(p, 0)), true);
            body_args[count++] = vala_value(VP(TY_I32), lengths[dim]);
            if (counted_array) outputs[dim] = native_args[at++].wire;
        }
    } else {
        target = native_args[at++].wire;
        if (!result.unowned) destroy = native_args[at++].wire;
    }
    if (body->num_params > count && method->error_count) body_args[count++] = native_args[at];
    if (body->num_params != count)
        cf_die(vala_line(p), "Vala: inconsistent native virtual result implementation");
    uint16_t wire = vala_call_abi(p, OP_CORE_CALL, bridge.implementation, result, body_args, count, count);
    VExpr value = vala_value(result, wire);
    if (result.array) {
        for (unsigned dim = 0; dim < result.array; dim++)
            value.lengths[dim] = vala_rvalue(p, (VExpr){.type = integer, .place = V_MEMORY, .wire = lengths[dim]}).wire;
        if (counted_array) {
            VType length_type = VT(method->native_array_length ? method->native_array_length : TY_I32);
            vala_write_native_array_lengths(p, value, outputs, length_type);
        } else if (method->native_array_terminated && !result.unowned) {
            wire = vala_terminate_owned_array(p, value);
        }
    } else {
        value.length = vala_load_pointer(p, storage, 0);
        value.owned_reference = true;
        value.borrowed_delegate_ref = result.unowned;
        wire = vala_export_native_delegate(p, value, target, destroy);
    }
    end_helper(p, core, wire);
}

static void emit_erased_bridge(VParser *p, uint16_t bridge, uint16_t implementation) {
    IPCore *core = begin_helper(p, bridge);
    const IPCore *body = &g_cf.cores[implementation];
    VExpr args[MAX_CALL_ARGS];
    for (unsigned i = 0; i < body->num_params; i++) {
        VType from = lowered_type(g_cf.param_types[core->param_offset + i]);
        VType to = lowered_type(g_cf.param_types[body->param_offset + i]);
        uint16_t value = vala_read_parameter(p, from);
        args[i] = vala_value(to, adapt_slot_value(p, value, from, to));
    }
    VType body_result = lowered_type(body->ret_type);
    uint16_t result = vala_call_abi(p, OP_CORE_CALL, implementation, body_result,
                                   args, body->num_params, body->num_params);
    end_helper(p, core, vala_types_equal(body_result, VT(TY_VOID)) ? V_NONE : result);
}

static void emit_interface_thunk(VParser *p, const VFunction *method, bool finish) {
    uint16_t id = finish ? method->async_finish_thunk : method->interface_thunk;
    IPCore *core = begin_helper(p, id - 1);
    VExpr args[MAX_CALL_ARGS];
    for (uint8_t i = 0; i < core->num_params; i++) {
        VType type = lowered_type(g_cf.param_types[core->param_offset + i]);
        args[i] = vala_value(type, vala_read_parameter(p, type));
    }
    bool hidden_result = vala_is_struct(p, method->result) || vala_delegate_has_target(p, method->result);
    VFunction dispatch = *method;
    dispatch.virtual_slot += finish;
    uint16_t target = vala_virtual_target(p, &dispatch, args[hidden_result].wire);
    VType result = vala_is_struct(p, method->result) || (method->async && !finish) ? VT(TY_VOID) : method->result;
    const VFunction *signature = finish ? method : vala_virtual_signature(p, method);
    VType slot_result = result;
    uint8_t count = core->num_params;
    if (signature != method) {
        const IPCore *slot = &g_cf.cores[signature->core];
        for (unsigned i = 0; i < slot->num_params; i++) {
            VType type = lowered_type(g_cf.param_types[slot->param_offset + i]);
            uint16_t wire = i < count ? adapt_slot_value(p, args[i].wire, args[i].type, type) : vala_int(p, 0);
            args[i] = vala_value(type, wire);
        }
        count = slot->num_params;
        slot_result = lowered_type(slot->ret_type);
    }
    uint16_t value = vala_call_abi(p, OP_CALL_IND, target, slot_result, args, count, count);
    value = adapt_slot_value(p, value, slot_result, result);
    end_helper(p, core, vala_types_equal(result, VT(TY_VOID)) ? V_NONE : value);
}

static void emit_construct_block(VParser *p, const VRecord *record) {
    IPCore *core = begin_helper(p, record->constructor_core);
    VType type = vala_gtype(), count = VT(TY_U32), pointer_type = VP(TY_VOID);
    VExpr args[] = {
        vala_value(type, vala_read_parameter(p, type)),
        vala_value(count, vala_read_parameter(p, count)),
        pointer(vala_read_parameter(p, pointer_type)),
    };
    uint16_t parent = vala_load_pointer(p, vala_global_address(p, record->parent_constructor), 0);
    VExpr object = pointer(vala_call_abi(p, OP_CALL_IND, parent, pointer_type, args, 3, 3));
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, object.wire, done);
    const VFunction *body = &p->unit->functions[record->construct_block - 1];
    vala_call_abi(p, OP_CORE_CALL, body->core, VT(TY_VOID), &object, 1, 1);
    vala_branch(p, OP_LABEL, V_NONE, done);
    end_helper(p, core, object.wire);
}

VExpr vala_fundamental_reference(VParser *p, VExpr value, bool retain) {
    uint16_t core = retain ? p->unit->fundamental_ref : p->unit->fundamental_unref;
    VExpr arg = pointer(vala_rvalue(p, value).wire);
    uint16_t wire = vala_call_abi(p, OP_CORE_CALL, core, retain ? VP(TY_VOID) : VT(TY_VOID), &arg, 1, 1);
    return vala_value(retain ? value.type : VT(TY_VOID), wire);
}

static void emit_fundamental_reference(VParser *p, bool retain) {
    uint16_t id = retain ? p->unit->fundamental_ref : p->unit->fundamental_unref;
    IPCore *core = begin_helper(p, id);
    uint16_t self = vala_read_parameter(p, VP(TY_VOID));
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, self, done);
    VExpr count = vala_value(VP(TY_I32), at_offset(p, self, cf_ptr_size()));
    if (retain) {
        native(p, "g_atomic_int_inc", VT(TY_VOID), &count, 1);
    } else {
        VExpr last = native(p, "g_atomic_int_dec_and_test", VT(TY_BOOL), &count, 1);
        vala_branch(p, OP_BRZ, last.wire, done);
        uint16_t klass = vala_load_pointer(p, self, 0);
        uint16_t finalize = vala_load_pointer(p, klass, FUNDAMENTAL_FINALIZE_SLOT * cf_ptr_size());
        VExpr arg = pointer(self);
        vala_call_abi(p, OP_CALL_IND, finalize, VT(TY_VOID), &arg, 1, 1);
        native(p, "g_type_free_instance", VT(TY_VOID), &arg, 1);
    }
    vala_branch(p, OP_LABEL, V_NONE, done);
    end_helper(p, core, retain ? self : V_NONE);
}

static uint16_t value_error(VParser *p, const char *message) {
    VExpr text = literal(p, message, strlen(message));
    return native(p, "g_strdup", VT(V_STRING), &text, 1).wire;
}

static uint32_t gvalue_data_offset(VParser *p) {
    uint32_t align = vala_align(p, VT(TY_I64));
    return (cf_ptr_size() + align - 1) & ~(align - 1);
}

void vala_define_gvalue(VParser *p, VRecord *record) {
    record->native_gvalue = record->managed_fields = record->defined = true;
    record->cprefix = CF_STR_LIT("g_value_");
    record->size = gvalue_data_offset(p) + 16;
    record->align = vala_align(p, VT(TY_I64));
}

VExpr vala_construct_gvalue(VParser *p, VType type, VExpr *args, uint8_t count) {
    if (count != 1 || args[0].argument_mode != V_IN)
        cf_die(vala_line(p), "Vala: GLib.Value requires one GType argument");
    VExpr actual = vala_convert(p, args[0], vala_gtype(), false);
    uint32_t size = vala_size(p, type), align = vala_align(p, type);
    uint16_t address = vala_stack(p, size, align);
    vala_copy(p, address, V_NONE, size, align);
    native(p, "g_value_init", VP(TY_VOID), (VExpr[]){pointer(address), actual}, 2);
    VExpr value = vala_value(type, address);
    value.temporary_record = value.owned_reference = true;
    return value;
}

void vala_clear_gvalue(VParser *p, uint16_t value) {
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, vala_load_pointer(p, value, 0), done);
    native(p, "g_value_unset", VT(TY_VOID), (VExpr[]){pointer(value)}, 1);
    vala_branch(p, OP_LABEL, V_NONE, done);
}

void vala_copy_gvalue(VParser *p, uint16_t destination, uint16_t source, bool initialize) {
    uint32_t done = cf_new_label(vala_line(p));
    if (initialize) {
        vala_copy(p, destination, V_NONE, gvalue_data_offset(p) + 16, vala_align(p, VT(TY_I64)));
    } else {
        uint16_t same = vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, destination, source, V_NONE, 0);
        vala_branch(p, OP_BRNZ, same, done);
        vala_clear_gvalue(p, destination);
    }
    uint16_t type = vala_load_pointer(p, source, 0);
    vala_branch(p, OP_BRZ, type, done);
    VExpr target = pointer(destination);
    native(p, "g_value_init", VP(TY_VOID), (VExpr[]){target, vala_value(vala_gtype(), type)}, 2);
    native(p, "g_value_copy", VT(TY_VOID), (VExpr[]){pointer(source), target}, 2);
    vala_branch(p, OP_LABEL, V_NONE, done);
}

VExpr vala_construct_weakref(VParser *p, VType type, VExpr *args, uint8_t count) {
    if (count != 1 || args[0].argument_mode != V_IN)
        cf_die(vala_line(p), "Vala: GLib.WeakRef requires one nullable object");
    VExpr value = vala_rvalue(p, args[0]);
    if (value.type.base != V_NULL && !vala_is_gobject(p, value.type))
        cf_die(vala_line(p), "Vala: GLib.WeakRef requires a GObject");
    uint16_t address = vala_stack(p, cf_ptr_size(), cf_ptr_size());
    native(p, "g_weak_ref_init", VT(TY_VOID), (VExpr[]){pointer(address), pointer(value.wire)}, 2);
    vala_discard(p, value);
    VExpr result = vala_value(type, address);
    result.temporary_record = result.owned_reference = true;
    return result;
}

void vala_copy_weakref(VParser *p, uint16_t destination, uint16_t source, bool initialize) {
    VExpr object = native(p, "g_weak_ref_get", VP(TY_VOID), (VExpr[]){pointer(source)}, 1);
    native(p, initialize ? "g_weak_ref_init" : "g_weak_ref_set", VT(TY_VOID),
           (VExpr[]){pointer(destination), object}, 2);
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, object.wire, done);
    native(p, "g_object_unref", VT(TY_VOID), &object, 1);
    vala_branch(p, OP_LABEL, V_NONE, done);
}

void vala_clear_weakref(VParser *p, uint16_t value) {
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, vala_load_pointer(p, value, 0), done);
    native(p, "g_weak_ref_clear", VT(TY_VOID), (VExpr[]){pointer(value)}, 1);
    vala_branch(p, OP_LABEL, V_NONE, done);
}

static void emit_value_callback(VParser *p, unsigned kind) {
    IPCore *core = begin_helper(p, p->unit->fundamental_value_cores[kind]);
    uint16_t value = vala_read_parameter(p, VP(TY_VOID));
    uint32_t data = gvalue_data_offset(p);
    uint16_t result = V_NONE;
    if (kind == VALUE_INIT) {
        vala_store_pointer(p, value, data, vala_int(p, 0));
    } else if (kind == VALUE_FREE) {
        vala_fundamental_reference(p, pointer(vala_load_pointer(p, value, data)), false);
    } else if (kind == VALUE_COPY) {
        uint16_t target = vala_read_parameter(p, VP(TY_VOID));
        VExpr ref = vala_fundamental_reference(p, pointer(vala_load_pointer(p, value, data)), true);
        vala_store_pointer(p, target, data, ref.wire);
    } else if (kind == VALUE_PEEK) {
        result = vala_load_pointer(p, value, data);
    } else {
        (void)vala_slot(p, VT(TY_U32));
        uint16_t params = vala_read_parameter(p, VP(TY_VOID));
        uint16_t flags = vala_read_parameter(p, VT(TY_U32));
        uint16_t supplied = vala_load_pointer(p, params, 0);
        uint32_t finish = cf_new_label(vala_line(p));
        uint32_t invalid = cf_new_label(vala_line(p));
        if (kind == VALUE_COLLECT) {
            vala_store_pointer(p, value, data, vala_int(p, 0));
            vala_branch(p, OP_BRZ, supplied, finish);
            VExpr type = vala_value(vala_gtype(), vala_load_pointer(p, value, 0));
            VExpr valid = native(p, "g_type_check_instance_is_a", VT(TY_BOOL), (VExpr[]){pointer(supplied), type}, 2);
            vala_branch(p, OP_BRZ, valid.wire, invalid);
            VExpr ref = vala_fundamental_reference(p, pointer(supplied), true);
            vala_store_pointer(p, value, data, ref.wire);
        } else {
            vala_branch(p, OP_BRZ, supplied, invalid);
            uint16_t object = vala_load_pointer(p, value, data);
            vala_store_pointer(p, supplied, 0, object);
            uint16_t no_copy = vala_op(p, OP_AND, flags, vala_int(p, GVALUE_NOCOPY_CONTENTS));
            vala_branch(p, OP_BRNZ, no_copy, finish);
            vala_fundamental_reference(p, pointer(object), true);
        }
        vala_branch(p, OP_JMP, V_NONE, finish);
        vala_branch(p, OP_LABEL, V_NONE, invalid);
        uint16_t error = value_error(p, kind == VALUE_COLLECT ? "incompatible Vala instance" : "missing Vala value location");
        vala_node(p, OP_RET, 0, 0, error, V_NONE, V_NONE, 0);
        vala_branch(p, OP_LABEL, V_NONE, finish);
        result = vala_int(p, 0);
    }
    end_helper(p, core, result);
}

void vala_emit_gtypes(VParser *p) {
    if (g_cf.cli_flags & CLI_VERILOG) return;
    for (uint16_t id = 0; id < p->unit->record_count; id++) {
        const VRecord *record = &p->unit->records[id];
        if ((!record->gobject && !record->fundamental) || record->foreign) continue;
        emit_type_getter(p, id, record);
        emit_class_init(p, id, record);
        if (record->base_init) emit_base_init(p, record);
        if (record->get_property_core) emit_property_bridge(p, record, false);
        if (record->set_property_core) emit_property_bridge(p, record, true);
        if (record->construct_block) emit_construct_block(p, record);
        if (!record->interface) {
            for (uint16_t i = 0; i < record->interface_count; i++)
                emit_interface_init(p, id, &p->unit->interfaces[record->first_interface + i]);
        }
        if (!record->interface && record->instance_init != V_NONE) {
            IPCore *core = begin_helper(p, record->instance_init);
            uint16_t self = vala_read_parameter(p, VP(TY_VOID));
            (void)vala_slot(p, VP(TY_VOID));
            if (record->fundamental && record->parent == V_NO_RECORD)
                store_int(p, self, cf_ptr_size(), MEM_I32, vala_int(p, 1));
            if (record->private_size) {
                uint16_t instance = record->gobject ? vala_gobject_instance_address(p, record, self) : self;
                vala_store_pointer(p, instance, record->private_member, vala_native_field_address(p, record, self));
            }
            vala_initialize_fields(p, id, self);
            end_helper(p, core, V_NONE);
        }
        if (!record->interface && record->finalize != V_NONE) {
            IPCore *core = begin_helper(p, record->finalize);
            uint16_t self = vala_read_parameter(p, VP(TY_VOID));
            vala_cleanup_fields(p, id, self);
            VExpr receiver = pointer(self);
            if (record->parent != V_NO_RECORD) {
                uint16_t parent = vala_load_pointer(p, vala_global_address(p, record->parent_finalize), 0);
                vala_call_abi(p, OP_CALL_IND, parent, VT(TY_VOID), &receiver, 1, 1);
            } else {
                native(p, "g_signal_handlers_destroy", VT(TY_VOID), &receiver, 1);
            }
            end_helper(p, core, V_NONE);
        }
        vala_save_object_batch(p, false);
    }
    for (uint16_t i = 0; i < p->unit->function_count; i++) {
        const VFunction *method = &p->unit->functions[i];
        if (method->override_thunk) emit_erased_bridge(p, method->override_thunk - 1, method->core);
        if (method->interface_thunk) emit_interface_thunk(p, method, false);
        if (method->async_finish_thunk) emit_interface_thunk(p, method, true);
    }
    for (size_t i = 0; i < p->unit->native_result_bridge_count; i++)
        emit_native_result_bridge(p, p->unit->native_result_bridges[i]);
    if (p->unit->fundamental_ref != V_NONE) {
        emit_fundamental_reference(p, true);
        emit_fundamental_reference(p, false);
        for (unsigned i = 0; i < VALUE_CORE_COUNT; i++) emit_value_callback(p, i);
    }
}

static uint16_t equals(VParser *p, uint16_t value, uint32_t expected) {
    return vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, value, vala_int(p, expected), V_NONE, 0);
}

static VExpr property_name(VParser *p, CfStr name) {
    char text[CF_IDENT_SIZE];
    if (name.len >= sizeof(text)) cf_die(vala_line(p), "Vala: GObject member name is too long");
    for (size_t i = 0; i < name.len; i++) text[i] = name.ptr[i] == '_' ? '-' : name.ptr[i];
    text[name.len] = '\0';
    return literal(p, text, name.len);
}

VNativeSignal vala_find_signal(VParser *p, uint16_t record, CfStr name) {
    for (uint16_t id = record; id != V_NO_RECORD; id = p->unit->records[id].parent) {
        const VRecord *klass = &p->unit->records[id];
        for (size_t i = 0; i < p->unit->native_signal_count; i++) {
            VNativeSignal signal = p->unit->native_signals[i];
            if (signal.record == id && cf_str_eq(signal.name, name)) return signal;
        }
        if (klass->void_signal && cf_str_eq(name, cf_str_cstr(klass->void_signal)))
            return (VNativeSignal){.name = name, .record = id, .external = true};
        for (uint16_t i = 0; i < klass->interface_count; i++) {
            uint16_t iface = p->unit->interfaces[klass->first_interface + i].record;
            VNativeSignal signal = vala_find_signal(p, iface, name);
            if (signal.name.len) return signal;
        }
    }
    return (VNativeSignal){0};
}

VType vala_signal_abi(VType type) {
    if (type.stars || type.array || type.boxed_value) return type;
    if (type.base == TY_BOOL || type.base == TY_I16) return VT(TY_I32);
    if (type.base == TY_U16) return VT(TY_U32);
    return type;
}

uint8_t vala_signal_arity(const VUnit *u, VNativeSignal signal) {
    uint8_t count = signal.count;
    for (uint8_t i = 0; i < signal.count; i++) count += u->params[signal.params + i].type.array;
    return count;
}

void vala_signal_signature(const VUnit *u, VNativeSignal signal, IPCore *core) {
    core->ret_type = vala_abi_type(vala_signal_abi(signal.result));
    CType *types = g_cf.param_types + core->param_offset + 1;
    for (uint8_t i = 0; i < signal.count; i++) {
        VType param = u->params[signal.params + i].type;
        *types++ = vala_abi_type(vala_signal_abi(param));
        if (param.array) *types++ = vala_abi_type(VT(TY_I32));
    }
}

static VExpr signal_type(VParser *p, VType type) {
    if (vala_is_strv(type)) return native(p, "g_strv_get_type", vala_gtype(), NULL, 0);
    if (type.array) return vala_typeof(p, VP(TY_VOID));
    if (type.base == V_GTYPE && !type.stars) return native(p, "g_gtype_get_type", vala_gtype(), NULL, 0);
    return vala_typeof(p, type);
}

VExpr vala_signal_name(VParser *p, VNativeSignal signal, VExpr detail) {
    VExpr name = property_name(p, signal.name);
    if (detail.wire == V_NONE) return name;
    VBinding concat = {.path = "signal detail", .symbol = "g_strconcat", .result = VT(V_STRING),
                       .params = {VT(V_STRING)}, .count = 1, .variadic = true,
                       .flags = V_BIND_GLIB | V_BIND_OWNED_RESULT};
    VExpr separator = literal(p, "::", 2), zero = empty_pointer(p);
    uint16_t present = vala_op(p, OP_LNOT, vala_op(p, OP_LNOT, detail.wire, V_NONE), V_NONE);
    separator.wire = vala_node(p, OP_MUX, FLAG_PURE, 0, separator.wire, zero.wire, present, 0);
    VExpr args[] = {name, separator, detail, zero};
    return vala_call_binding(p, &concat, args, 4);
}

void vala_disconnect_signal_method(VParser *p, VExpr receiver, VNativeSignal signal, VExpr detail,
                                   uint16_t method, VExpr target) {
    enum { MATCH_ID = 1u << 0, MATCH_DETAIL = 1u << 1, MATCH_FUNC = 1u << 3, MATCH_DATA = 1u << 4 };
    bool detailed = detail.wire != V_NONE;
    uint16_t id = vala_stack(p, 4, 4);
    uint16_t quark = detailed ? vala_stack(p, 4, 4) : V_NONE;
    VExpr instance = vala_rvalue(p, receiver);
    VExpr type = vala_typeof(p, VT(TY_STRUCT_BASE + signal.record));
    VExpr parsed = native(p, "g_signal_parse_name", VT(TY_I32), (VExpr[]){
        vala_signal_name(p, signal, detail), type, pointer(id),
        detailed ? pointer(quark) : empty_pointer(p),
        vala_value(VT(TY_I32), vala_int(p, detailed)),
    }, 5);
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, parsed.wire, done);
    uint32_t mask = MATCH_ID | MATCH_FUNC | MATCH_DATA | (detailed ? MATCH_DETAIL : 0u);
    native(p, "g_signal_handlers_disconnect_matched", VT(TY_U32), (VExpr[]){
        pointer(instance.wire), vala_value(VT(TY_U32), vala_int(p, mask)),
        vala_value(VT(TY_U32), load_int(p, id, 0, MEM_I32)),
        vala_value(VT(TY_U32), detailed ? load_int(p, quark, 0, MEM_I32) : vala_int(p, 0)),
        empty_pointer(p), pointer(vala_core_pointer(p, method)),
        target.wire == V_NONE ? empty_pointer(p) : pointer(target.wire),
    }, 7);
    vala_branch(p, OP_LABEL, V_NONE, done);
    vala_discard(p, target);
    vala_discard(p, instance);
}

VExpr vala_emit_signal(VParser *p, VExpr receiver, VNativeSignal signal, VExpr detail, VExpr *args, uint8_t count) {
    if (count != signal.count)
        cf_die(vala_line(p), "Vala: wrong number of arguments to signal '%.*s'", CF_STR_FMT(signal.name));
    VBinding binding = {.path = "signal emission", .symbol = "g_signal_emit_by_name",
                        .result = VT(TY_VOID), .params = {VP(TY_VOID), VT(V_STRING)},
                        .count = 2, .variadic = true, .flags = V_BIND_GOBJECT};
    VExpr instance = vala_rvalue(p, receiver);
    VExpr values[MAX_CALL_ARGS] = {pointer(instance.wire), vala_signal_name(p, signal, detail)};
    VExpr objects[MAX_CALL_ARGS - 2] = {0};
    uint8_t used = 2;
    for (uint8_t i = 0; i < count; i++) {
        if (args[i].argument_mode != V_IN)
            cf_die(vala_line(p), "Vala: signal arguments must be passed by value");
        VExpr value = vala_convert(p, args[i], p->unit->params[signal.params + i].type, false);
        if (vala_is_strv(value.type)) {
            VExpr borrowed = value;
            borrowed.owned_reference = false;
            VExpr terminated = vala_own(p, borrowed);
            vala_discard(p, value);
            value = terminated;
        }
        if (vala_is_class(p, value.type) || value.type.array) {
            objects[i] = value;
            values[used++] = pointer(value.wire);
            if (value.type.array) values[used++] = vala_value(VT(TY_I32), value.length);
        } else {
            values[used++] = value;
        }
    }
    VType abi = vala_signal_abi(signal.result);
    VExpr result = vala_value(VT(TY_VOID), V_NONE);
    bool returns = !vala_types_equal(signal.result, VT(TY_VOID));
    if (returns) {
        result = (VExpr){.type = abi, .place = V_MEMORY,
                         .wire = vala_stack(p, vala_size(p, abi), vala_align(p, abi))};
        vala_copy(p, result.wire, V_NONE, vala_size(p, abi), vala_align(p, abi));
        values[used++] = pointer(result.wire);
    }
    vala_call_binding(p, &binding, values, used);
    for (uint8_t i = 0; i < count; i++) vala_discard(p, objects[i]);
    vala_discard(p, instance);
    if (!returns) return result;
    result = vala_convert(p, result, signal.result, true);
    result.owned_reference = vala_owns_storage(p, signal.result);
    return result;
}

static void install_signals(VParser *p, uint16_t record, uint16_t klass) {
    VType gtype = vala_gtype();
    unsigned word = cf_ptr_size();
    for (size_t i = 0; i < p->unit->native_signal_count; i++) {
        const VNativeSignal *signal = &p->unit->native_signals[i];
        if (signal->record != record || signal->external) continue;
        VExpr types = empty_pointer(p);
        uint8_t arity = vala_signal_arity(p->unit, *signal);
        if (arity) {
            types = pointer(vala_stack(p, word * arity, word));
            uint32_t offset = 0;
            for (uint8_t j = 0; j < signal->count; j++) {
                VType param = p->unit->params[signal->params + j].type;
                vala_store_pointer(p, types.wire, offset, signal_type(p, param).wire);
                offset += word;
                if (param.array) {
                    vala_store_pointer(p, types.wire, offset, signal_type(p, VT(TY_I32)).wire);
                    offset += word;
                }
            }
        }
        VExpr zero = empty_pointer(p);
        VExpr owner = vala_value(gtype, vala_load_pointer(p, klass, 0));
        VExpr closure = zero;
        if (signal->handler) {
            const VFunction *handler = &p->unit->functions[signal->handler - 1];
            if (handler->virtual_slot) {
                const VRecord *type = &p->unit->records[record];
                uint16_t offset_wire;
                if (type->interface) {
                    offset_wire = vala_int(p, interface_slot(handler->virtual_slot));
                } else {
                    uint16_t slot = vala_native_virtual_address(p, type, klass, handler->virtual_slot);
                    offset_wire = vala_op(p, OP_SUB, slot, klass);
                }
                VExpr offset = vala_value(VT(TY_U32), offset_wire);
                closure = native(p, "g_signal_type_cclosure_new", VP(TY_VOID), (VExpr[]){owner, offset}, 2);
            } else {
                VExpr callback = pointer(vala_core_pointer(p, handler->core));
                closure = native(p, "g_cclosure_new", VP(TY_VOID), (VExpr[]){callback, zero, zero}, 3);
            }
        }
        native(p, "g_signal_newv", VT(TY_U32), (VExpr[]){
            property_name(p, signal->name), owner,
            vala_value(VT(TY_U32), vala_int(p, signal->flags)),
            closure, zero, zero, zero, signal_type(p, signal->result),
            vala_value(VT(TY_U32), vala_int(p, arity)), types,
        }, 10);
    }
}

VExpr vala_native_property(VParser *p, const VFunction *function, VExpr receiver, VExpr *args) {
    VType type = function->setter ? p->unit->params[function->params].type : function->result;
    VType abi = property_type(p, type).abi;
    if (type.stars) abi = VP(TY_VOID);
    if (vala_types_equal(abi, VT(TY_VOID)))
        cf_die(vala_line(p), "Vala: unsupported GObject property type for '%.*s'", CF_STR_FMT(function->name));
    const char *symbol = function->setter ? "g_object_set" : "g_object_get";
    VType ptr = VP(TY_VOID);
    const VBinding call = {.path = symbol, .symbol = symbol, .result = VT(TY_VOID),
                           .params = {ptr, VT(V_STRING)}, .count = 2, .variadic = true, .flags = V_BIND_GOBJECT};
    VExpr object = pointer(vala_rvalue(p, receiver).wire);
    VExpr name = property_name(p, function->name);
    VExpr nil = pointer(vala_int(p, 0));
    VExpr result = vala_value(VT(TY_VOID), V_NONE);
    if (function->setter) {
        VExpr value = vala_convert(p, args[0], type, false);
        vala_call_binding(p, &call, (VExpr[]){object, name, value, nil}, 4);
    } else {
        if (vala_types_equal(abi, VT(TY_BOOL))) abi = VT(TY_I32);
        uint32_t size = vala_size(p, abi), align = vala_align(p, abi);
        uint16_t address = vala_stack(p, size, align);
        vala_copy(p, address, V_NONE, size, align);
        vala_call_binding(p, &call, (VExpr[]){object, name, pointer(address), nil}, 4);
        if (vala_is_pointer(type)) abi = type;
        VExpr output = {.type = abi, .place = V_MEMORY, .wire = address};
        result = vala_convert(p, output, type, true);
        result.owned_reference = vala_owns_storage(p, type);
    }
    vala_discard(p, receiver);
    return result;
}

static VExpr property_default(VParser *p, const VField *field, VType type) {
    if (field->initializer && !vala_is_gobject(p, field->type)) {
        uint32_t pos = p->pos;
        CfStr space = p->space;
        uint16_t record = p->record;
        p->pos = field->initializer;
        p->record = field->record;
        p->space = p->unit->records[field->record].space;
        bool constant = vala_constant_initializer(p, field->initializer_end);
        VConstant value = constant ? vala_constant_expression(p, field->type) : (VConstant){0};
        p->pos = pos;
        p->record = record;
        p->space = space;
        if (constant) return vala_convert(p, vala_constant(p, value), type, true);
    }
    return vala_constant(p, (VConstant){.type = type});
}

static VExpr property_bound(VParser *p, VPropertyType type, bool maximum) {
    VConstant value = {.type = type.abi, .bits = maximum ? type.maximum : type.minimum};
    if (type.abi.base == TY_F32) {
        float bound = maximum ? FLT_MAX : -FLT_MAX;
        uint32_t bits;
        memcpy(&bits, &bound, sizeof(bits));
        value.bits = bits;
    } else if (type.abi.base == TY_F64) {
        double bound = maximum ? DBL_MAX : -DBL_MAX;
        memcpy(&value.bits, &bound, sizeof(bound));
    }
    return vala_constant(p, value);
}

static void install_properties(VParser *p, const VRecord *record, uint16_t klass) {
    if (!record->get_property_core && !record->set_property_core) return;
    if (record->set_property_core)
        vala_store_pointer(p, klass, GOBJECT_SET_PROPERTY_SLOT * cf_ptr_size(),
                           vala_core_pointer(p, record->set_property_core - 1));
    if (record->get_property_core)
        vala_store_pointer(p, klass, GOBJECT_GET_PROPERTY_SLOT * cf_ptr_size(),
                           vala_core_pointer(p, record->get_property_core - 1));
    for (uint32_t i = 0; i < record->field_count; i++) {
        const VField *field = &p->unit->fields[record->first_field + i];
        if (!field->gproperty) continue;
        VPropertyType type = property_type(p, field->type);
        VExpr name = property_name(p, field->name);
        VExpr args[7] = {name, name, name};
        uint8_t count = 3;
        bool object = vala_is_gobject(p, field->type);
        bool strv = vala_is_strv(field->type);
        if (object || vala_is_enum(field->type)) args[count++] = vala_typeof(p, field->type);
        else if (strv) args[count++] = native(p, "g_strv_get_type", vala_gtype(), NULL, 0);
        if (type.ranged) {
            args[count++] = property_bound(p, type, false);
            args[count++] = property_bound(p, type, true);
        }
        if (!object && !strv) args[count++] = property_default(p, field, type.abi);
        unsigned flags = (public_accessor(p, field->getter) ? 1u : 0u) |
            (public_accessor(p, field->setter) ? 2u : 0u) |
            (field->construct ? 4u : 0u) | (field->construct_only ? 8u : 0u) | (1u << 30);
        args[count++] = vala_value(VT(TY_U32), vala_int(p, flags));
        char symbol[48];
        snprintf(symbol, sizeof(symbol), "g_param_spec_%s", !strcmp(type.suffix, "schar") ? "char" : type.suffix);
        VExpr spec = native(p, symbol, VP(TY_VOID), args, count);
        VExpr property_id = vala_value(VT(TY_U32), vala_int(p, field->gproperty));
        native(p, "g_object_class_install_property", VT(TY_VOID), (VExpr[]){pointer(klass), property_id, spec}, 3);
    }
    for (unsigned i = 0; i < record->type_param_count * V_GENERIC_WORDS; i++) {
        char buffer[CF_IDENT_SIZE];
        VExpr name = property_name(p, vala_generic_property_name(p, record, i, buffer));
        /* G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS */
        VExpr flags = vala_value(VT(TY_U32), vala_int(p, 1u | 2u | 8u | (7u << 5)));
        VExpr spec;
        if (i % V_GENERIC_WORDS == V_GENERIC_TYPE) {
            VExpr none = vala_typeof(p, VT(TY_VOID));
            spec = native(p, "g_param_spec_gtype", VP(TY_VOID), (VExpr[]){name, name, name, none, flags}, 5);
        } else {
            spec = native(p, "g_param_spec_pointer", VP(TY_VOID), (VExpr[]){name, name, name, flags}, 4);
        }
        VExpr property_id = vala_value(VT(TY_U32), vala_int(p, record->first_type_property + i));
        native(p, "g_object_class_install_property", VT(TY_VOID), (VExpr[]){pointer(klass), property_id, spec}, 3);
    }
}

static VExpr copy_property_strv(VParser *p, VExpr value) {
    value = vala_rvalue(p, value);
    VExpr prefix = value;
    prefix.owned_reference = false;
    prefix.length = vala_terminated_array_length(p, prefix);
    VExpr copy = vala_own(p, prefix);
    vala_discard(p, value);
    return pointer(copy.wire);
}

VExpr vala_value_from_expression(VParser *p, VType type, VExpr source) {
    VType input = source.type;
    bool strv = vala_is_strv(input);
    VPropertyType storage = property_type(p, input);
    if (!storage.suffix && input.stars && !input.array)
        storage = (VPropertyType){.suffix = "pointer", .abi = VP(TY_VOID)};
    if (!storage.suffix)
        cf_die(vala_line(p), "Vala: expression cannot be converted to a GLib.Value");
    VExpr gtype = strv ? native(p, "g_strv_get_type", vala_gtype(), NULL, 0) : vala_typeof(p, input);
    VExpr value = vala_construct_gvalue(p, type, &gtype, 1);
    char symbol[48];
    snprintf(symbol, sizeof(symbol), "g_value_%s_%s", strv ? "take" : "set", storage.suffix);
    VExpr argument = source;
    argument.owned_reference = false;
    if (strv) argument = copy_property_strv(p, argument);
    native(p, symbol, VT(TY_VOID), (VExpr[]){
        pointer(value.wire), vala_convert(p, argument, storage.abi, true),
    }, 2);
    vala_discard(p, source);
    return value;
}

static void emit_property_bridge(VParser *p, const VRecord *record, bool setter) {
    IPCore *core = begin_helper(p, (setter ? record->set_property_core : record->get_property_core) - 1);
    uint16_t object = vala_read_parameter(p, VP(TY_VOID));
    uint16_t id = vala_read_parameter(p, VT(TY_U32));
    VExpr value = pointer(vala_read_parameter(p, VP(TY_VOID)));
    (void)vala_slot(p, VP(TY_VOID));
    for (uint32_t i = 0; i < record->field_count; i++) {
        const VField *field = &p->unit->fields[record->first_field + i];
        uint16_t accessor = setter ? field->setter : field->getter;
        if (!field->gproperty || !public_accessor(p, accessor)) continue;
        const VFunction *function = &p->unit->functions[accessor - 1];
        VPropertyType type = property_type(p, field->type);
        bool strv = vala_is_strv(field->type);
        uint32_t next = cf_new_label(vala_line(p));
        vala_branch(p, OP_BRZ, equals(p, id, field->gproperty), next);
        VExpr receiver = vala_value(VT(TY_STRUCT_BASE + field->record), object);
        char symbol[48];
        if (setter) {
            snprintf(symbol, sizeof(symbol), "g_value_get_%s", type.suffix);
            VExpr argument = native(p, symbol, type.abi, &value, 1);
            if (vala_is_gobject(p, field->type) || vala_is_enum(field->type)) argument.type = field->type;
            if (strv) {
                argument.type = field->type;
                argument.length = vala_terminated_array_length(p, argument);
            }
            vala_call_function(p, function, receiver, &argument, 1);
        } else {
            VExpr result = vala_call_function(p, function, receiver, NULL, 0);
            bool transfer = strv || (result.owned_reference &&
                (vala_types_equal(field->type, VT(V_STRING)) || vala_is_gobject(p, field->type)));
            snprintf(symbol, sizeof(symbol), "g_value_%s_%s", transfer ? "take" : "set", type.suffix);
            VExpr argument = strv ? copy_property_strv(p, result) : vala_value(type.abi, result.wire);
            native(p, symbol, VT(TY_VOID), (VExpr[]){value, argument}, 2);
        }
        vala_node(p, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
        vala_branch(p, OP_LABEL, V_NONE, next);
    }
    if (record->type_param_count) {
        uint16_t storage = vala_native_field_address(p, record, object);
        for (unsigned i = 0; i < record->type_param_count * V_GENERIC_WORDS; i++) {
            unsigned id_value = record->first_type_property + i;
            uint32_t next = cf_new_label(vala_line(p));
            vala_branch(p, OP_BRZ, equals(p, id, id_value), next);
            int32_t offset = record->type_param_offset + i * cf_ptr_size();
            bool gtype = i % V_GENERIC_WORDS == V_GENERIC_TYPE;
            VType abi = gtype ? vala_gtype() : VP(TY_VOID);
            if (setter) {
                const char *symbol = gtype ? "g_value_get_gtype" : "g_value_get_pointer";
                VExpr word = native(p, symbol, abi, &value, 1);
                vala_store_pointer(p, storage, offset, word.wire);
            } else {
                const char *symbol = gtype ? "g_value_set_gtype" : "g_value_set_pointer";
                VExpr word = vala_value(abi, vala_load_pointer(p, storage, offset));
                native(p, symbol, VT(TY_VOID), (VExpr[]){value, word}, 2);
            }
            vala_node(p, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
            vala_branch(p, OP_LABEL, V_NONE, next);
        }
    }
    end_helper(p, core, V_NONE);
}

void vala_notify_property(VParser *p, const VFunction *setter) {
    const VFunction *origin = vala_dispatch_origin(p, setter);
    const VField *field = &p->unit->fields[origin->accessor_field];
    if (!field->gproperty || field->no_notify) return;
    native(p, "g_object_notify", VT(TY_VOID), (VExpr[]){pointer(p->self), property_name(p, field->name)}, 2);
}

static void collect_property(VParser *p, uint16_t value, VExpr type, VExpr source, uint16_t collected) {
    vala_copy(p, value, V_NONE, gvalue_data_offset(p) + 16, vala_align(p, VT(TY_I64)));
    native(p, "g_value_init", VP(TY_VOID), (VExpr[]){pointer(value), type}, 2);
    if (vala_is_strv(source.type)) {
        VExpr strv = native(p, "g_strv_get_type", vala_gtype(), NULL, 0);
        vala_abort_unless(p, vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, type.wire, strv.wire, V_NONE, 0));
        native(p, "g_value_take_boxed", VT(TY_VOID), (VExpr[]){pointer(value), copy_property_strv(p, source)}, 2);
        return;
    }
    VExpr table = native(p, "g_type_value_table_peek", VP(TY_VOID), &type, 1);
    vala_abort_unless(p, table.wire);
    uint32_t word = cf_ptr_size();
    uint16_t format = vala_load_pointer(p, table.wire, 4 * word);
    vala_abort_unless(p, format);
    uint16_t code = load_int(p, format, 0, MEM_U8);
    vala_abort_unless(p, equals(p, load_int(p, format, 1, MEM_U8), 0));
    uint16_t compatible;
    if (vala_flags(source.type) & FLAG_FLOAT) {
        compatible = equals(p, code, 'd');
        VExpr number = vala_convert(p, source, VT(TY_F64), true);
        vala_node(p, OP_MEM_ST, FLAG_FLOAT, MEM_F64, collected, V_NONE, number.wire, 0);
    } else if (vala_is_numeric(source.type) || vala_is_enum(source.type) ||
               vala_types_equal(source.type, VT(TY_BOOL))) {
        bool wide = vala_size(p, source.type) > 4;
        compatible = equals(p, code, wide ? 'q' : 'i');
        if (wide == (word == 8))
            compatible = vala_op(p, OP_OR, compatible, equals(p, code, 'l'));
        store_int(p, collected, 0, wide ? MEM_I64 : MEM_I32, source.wire);
    } else if (source.type.base == V_NULL || vala_types_equal(source.type, VT(V_STRING)) ||
               vala_has_gtype(p, source.type) || source.type.stars) {
        compatible = equals(p, code, 'p');
        if (source.type.base != V_NULL) {
            uint16_t representation;
            if (vala_has_gtype(p, source.type)) {
                VExpr source_type = vala_typeof(p, source.type);
                representation = native(p, "g_type_is_a", VT(TY_BOOL), (VExpr[]){source_type, type}, 2).wire;
            } else {
                uint32_t base = source.type.stars ? 17 : 16;
                VExpr fundamental = native(p, "g_type_fundamental", vala_gtype(), &type, 1);
                representation = equals(p, fundamental.wire, base << 2);
            }
            compatible = vala_op(p, OP_AND, compatible, representation);
        }
        vala_store_pointer(p, collected, 0, source.wire);
    } else {
        cf_die(vala_line(p), "Vala: unsupported construction property value");
    }
    vala_abort_unless(p, compatible);
    uint16_t collect = vala_load_pointer(p, table.wire, 5 * word);
    VExpr args[] = {pointer(value), vala_value(VT(TY_U32), vala_int(p, 1)), pointer(collected),
                    vala_value(VT(TY_U32), vala_int(p, 0))};
    uint16_t error = vala_call_abi(p, OP_CALL_IND, collect, VP(TY_VOID), args, 4, 4);
    vala_abort_unless(p, equals(p, error, 0));
    vala_discard(p, source);
}

static VExpr param_spec_type(VParser *p, uint16_t spec, bool owner) {
    /* The type follows the class pointer, interned name and GParamFlags. */
    return vala_value(vala_gtype(), vala_load_pointer(p, spec, cf_ptr_size() * (owner ? 4 : 3)));
}

bool vala_param_spec_field(VParser *p, VExpr receiver, CfStr name, VExpr *out) {
    int record = vala_find_record(p, CF_STR_LIT("GLib"), CF_STR_LIT("ParamSpec"));
    if (record < 0 || !vala_is_subtype(p, receiver.type, VT(TY_STRUCT_BASE + record))) return false;
    bool flags = cf_str_eq(name, CF_STR_LIT("flags"));
    bool interned_name = cf_str_eq(name, CF_STR_LIT("name"));
    bool owner = cf_str_eq(name, CF_STR_LIT("owner_type"));
    if (!flags && !interned_name && !owner && !cf_str_eq(name, CF_STR_LIT("value_type"))) return false;
    receiver = vala_rvalue(p, receiver);
    if (flags) {
        int kind = vala_find_record(p, CF_STR_LIT("GLib"), CF_STR_LIT("ParamFlags"));
        if (kind < 0) cf_die(vala_line(p), "Vala: a binding for GLib.ParamFlags is required");
        uint16_t value = vala_node(p, OP_MEM_LD, FLAG_PURE, MEM_U32, receiver.wire, V_NONE, V_NONE,
                                   (int32_t)cf_ptr_size() * 2);
        *out = vala_value(vala_record_type(p, (uint16_t)kind), value);
    } else if (interned_name) {
        VType text = {.base = V_STRING, .unowned = true};
        *out = vala_value(text, vala_load_pointer(p, receiver.wire, cf_ptr_size()));
    } else {
        *out = param_spec_type(p, receiver.wire, owner);
    }
    vala_discard(p, receiver);
    return true;
}

VExpr vala_new_gobject_with(VParser *p, VType type, uint16_t gtype, VObjectArgument *properties, uint8_t count) {
    return vala_new_gobject_metadata(p, type, gtype, properties, count, NULL);
}

VExpr vala_new_gobject_metadata(VParser *p, VType type, uint16_t gtype, VObjectArgument *properties,
                                uint8_t count, const uint16_t *metadata) {
    VExpr actual = vala_value(vala_gtype(), gtype);
    VExpr names = empty_pointer(p), values = empty_pointer(p);
    uint32_t word = cf_ptr_size();
    uint32_t value_size = gvalue_data_offset(p) + 16;
    const VRecord *record = metadata ? &p->unit->records[type.base - TY_STRUCT_BASE] : NULL;
    unsigned generic_count = record ? record->type_param_count * V_GENERIC_WORDS : 0;
    unsigned total = count + generic_count;
    if (total) {
        names = pointer(vala_stack(p, word * total, word));
        values = pointer(vala_stack(p, value_size * total, vala_align(p, VT(TY_I64))));
    }
    if (count) {
        VExpr klass = native(p, "g_type_class_ref", VP(TY_VOID), &actual, 1);
        vala_abort_unless(p, klass.wire);
        uint16_t collected = vala_stack(p, 8, 8);
        for (uint8_t i = 0; i < count; i++) {
            VExpr name = property_name(p, properties[i].name);
            vala_store_pointer(p, names.wire, i * word, name.wire);
            VExpr spec = native(p, "g_object_class_find_property", VP(TY_VOID), (VExpr[]){klass, name}, 2);
            vala_abort_unless(p, spec.wire);
            VExpr property_type = param_spec_type(p, spec.wire, false);
            collect_property(p, at_offset(p, values.wire, i * value_size), property_type,
                             properties[i].value, collected);
        }
        native(p, "g_type_class_unref", VT(TY_VOID), &klass, 1);
    }
    for (unsigned i = 0; i < generic_count; i++) {
        char buffer[CF_IDENT_SIZE];
        VExpr name = property_name(p, vala_generic_property_name(p, record, i, buffer));
        vala_store_pointer(p, names.wire, (count + i) * word, name.wire);
        bool is_gtype = i % V_GENERIC_WORDS == V_GENERIC_TYPE;
        VExpr property_type = is_gtype ? native(p, "g_gtype_get_type", vala_gtype(), NULL, 0) :
                               vala_typeof(p, VP(TY_VOID));
        uint16_t address = at_offset(p, values.wire, (count + i) * value_size);
        vala_copy(p, address, V_NONE, value_size, vala_align(p, VT(TY_I64)));
        VExpr value = pointer(address);
        native(p, "g_value_init", VP(TY_VOID), (VExpr[]){value, property_type}, 2);
        VExpr input = vala_value(is_gtype ? vala_gtype() : VP(TY_VOID), metadata[i]);
        native(p, is_gtype ? "g_value_set_gtype" : "g_value_set_pointer", VT(TY_VOID),
               (VExpr[]){value, input}, 2);
    }
    VExpr object = native(p, "g_object_new_with_properties", VP(TY_VOID), (VExpr[]){
        actual, vala_value(VT(TY_U32), vala_int(p, total)), names, values,
    }, 4);
    for (unsigned i = 0; i < total; i++)
        native(p, "g_value_unset", VT(TY_VOID), (VExpr[]){pointer(at_offset(p, values.wire, i * value_size))}, 1);
    vala_abort_unless(p, object.wire);
    VExpr floating = native(p, "g_object_is_floating", VT(TY_BOOL), &object, 1);
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, floating.wire, done);
    vala_ref_sink(p, object);
    vala_branch(p, OP_LABEL, V_NONE, done);
    object.type = type;
    object.owned_reference = true;
    return object;
}

VExpr vala_new_gobject(VParser *p, VType type) {
    return vala_new_gobject_with(p, type, vala_typeof(p, type).wire, NULL, 0);
}

VExpr vala_new_fundamental(VParser *p, VType type) {
    VExpr gtype = vala_typeof(p, type);
    VExpr instance = native(p, "g_type_create_instance", VP(TY_VOID), &gtype, 1);
    vala_abort_unless(p, instance.wire);
    instance.type = type;
    instance.owned_reference = true;
    return instance;
}
