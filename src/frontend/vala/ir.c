#include "vala.h"

uint16_t vala_node(VParser *p, uint8_t op, uint8_t flags, uint8_t aux,
                    uint16_t a, uint16_t b, uint16_t c, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES) cf_die(vala_line(p), "Vala: netlist node limit exceeded");
    if (p->constant_context && op != OP_CONST && op != OP_STR_ADDR)
        return vala_fold_constant(p, op, flags, aux, a, b);
    return cf_ir_append(op, flags, aux, a, b, c, imm);
}

uint16_t vala_op(VParser *p, uint8_t op, uint16_t a, uint16_t b) {
    return vala_node(p, op, FLAG_PURE, 0, a, b, V_NONE, 0);
}

uint16_t vala_int(VParser *p, int64_t number) {
    return vala_node(p, OP_CONST, FLAG_PURE | (number >= 0 ? FLAG_NONNEG : 0),
                     0, V_NONE, V_NONE, V_NONE, (int32_t)cf_add_const(number));
}

void vala_branch(VParser *p, uint8_t op, uint16_t condition, uint32_t label) {
    vala_node(p, op, 0, 0, condition, V_NONE, V_NONE, (int32_t)label);
}

bool vala_types_equal(VType a, VType b) {
    /* Existing type compatibility compares representation. Checked
     * nullability rules use the qualifier separately. */
    return a.base == b.base && a.generic == b.generic && a.stars == b.stars && a.array == b.array &&
           a.boxed_value == b.boxed_value && a.element_boxed == b.element_boxed;
}

bool vala_owns_string(VType type) {
    return vala_types_equal(type, VT(V_STRING)) && !type.unowned;
}

bool vala_is_struct(VParser *p, VType type) {
    return !type.stars && !type.array && !type.enum_kind && !type.boxed_value && type.base >= TY_STRUCT_BASE &&
           type.base < TY_STRUCT_BASE + p->unit->record_count &&
           !p->unit->records[type.base - TY_STRUCT_BASE].is_class;
}

bool vala_is_class(VParser *p, VType type) {
    return !type.stars && !type.array && type.base >= TY_STRUCT_BASE &&
           type.base < TY_STRUCT_BASE + p->unit->record_count &&
           p->unit->records[type.base - TY_STRUCT_BASE].is_class;
}

bool vala_is_compact(VParser *p, VType type) {
    return vala_is_class(p, type) && p->unit->records[type.base - TY_STRUCT_BASE].compact;
}

bool vala_owns_class(VParser *p, VType type) {
    return !type.unowned && vala_is_class(p, type);
}

bool vala_delegate_has_target(VParser *p, VType type) {
    return vala_is_delegate(type) && !p->unit->delegates[type.base - V_DELEGATE_BASE].no_target;
}

bool vala_owns_storage(VParser *p, VType type) {
    /* Unowned delegates can own the adapter that carries their borrowed native target. */
    if (vala_delegate_has_target(p, type)) return true;
    if (type.unowned) return false;
    return vala_owns_string(type) || vala_owns_class(p, type) || vala_owns_value_box(type) ||
           vala_owns_parameter(type) ||
           (vala_is_struct(p, type) && p->unit->records[type.base - TY_STRUCT_BASE].managed_fields);
}

bool vala_owns_field(VParser *p, VType type) {
    return (type.array && !type.unowned) || vala_owns_storage(p, type);
}

bool vala_can_retain_class(VParser *p, VType type) {
    if (!vala_is_compact(p, type)) return true;
    const VRecord *record = &p->unit->records[type.base - TY_STRUCT_BASE];
    return record->error_type || record->ref_function.len != 0;
}

bool vala_is_foreign(VParser *p, VType type) {
    return vala_is_class(p, type) && p->unit->records[type.base - TY_STRUCT_BASE].foreign;
}

bool vala_is_gobject(VParser *p, VType type) {
    return vala_is_class(p, type) && p->unit->records[type.base - TY_STRUCT_BASE].gobject;
}

bool vala_is_fundamental(VParser *p, VType type) {
    return vala_is_class(p, type) && p->unit->records[type.base - TY_STRUCT_BASE].fundamental;
}

bool vala_has_gtype(VParser *p, VType type) {
    return vala_is_gobject(p, type) || vala_is_fundamental(p, type);
}

bool vala_is_subtype(VParser *p, VType type, VType parent) {
    if (!vala_is_class(p, type) || !vala_is_class(p, parent)) return false;
    if (parent.generic) return vala_types_equal(vala_class_view(p, type, parent.base - TY_STRUCT_BASE), parent);
    return vala_record_is_a(p, type.base - TY_STRUCT_BASE, parent.base - TY_STRUCT_BASE);
}

bool vala_is_pointer(VType type) {
    return type.stars || type.array || type.boxed_value || (type.base >= TY_STRUCT_BASE && !type.enum_kind);
}

bool vala_is_numeric(VType type) {
    return !type.stars && !type.array && !type.boxed_value && type.base >= TY_I8 && type.base <= TY_F64;
}

CType vala_abi_type(VType type) {
    bool boxed = type.boxed_value || type.element_boxed;
    CType abi = {.base = type.base, .ptr_depth = type.stars + (type.array != 0) + boxed};
    if (type.enum_kind) {
        abi.base = vala_enum_integer(type).base;
    } else if (boxed && type.base == TY_BOOL && !vala_posix_profile()) {
        abi.base = TY_I32;
    } else if (type.base == V_STRING) {
        abi.base = TY_I8;
        abi.ptr_depth++;
    } else if (type.base >= TY_STRUCT_BASE) {
        abi.base = TY_VOID;
        if (!boxed) abi.ptr_depth++;
    }
    return abi;
}

uint32_t vala_size(VParser *p, VType type) {
    if (vala_is_struct(p, type)) return p->unit->records[type.base - TY_STRUCT_BASE].size;
    if (vala_delegate_has_target(p, type)) return 2 * cf_ptr_size();
    return cf_type_size(vala_abi_type(type));
}

uint32_t vala_field_size(VParser *p, VType type) {
    if (!type.array) return vala_size(p, type);
    uint32_t pointer = cf_ptr_size();
    uint32_t size = pointer + type.array * 4;
    return (size + pointer - 1) & ~(pointer - 1);
}

uint32_t vala_align(VParser *p, VType type) {
    if (vala_is_struct(p, type)) return p->unit->records[type.base - TY_STRUCT_BASE].align;
    return cf_type_align(vala_abi_type(type));
}

uint8_t vala_flags(VType type) {
    CType abi = vala_abi_type(type);
    return ty_is_float(abi) ? FLAG_FLOAT | (abi.base == TY_F32 ? FLAG_F32 : 0) : 0;
}

static uint8_t mem_kind(VType type) {
    if (vala_is_pointer(type)) return cf_ptr_size() == 4 ? MEM_U32 : MEM_I64;
    if (type.base == V_GTYPE) return cf_ptr_size() == 4 ? MEM_U32 : MEM_I64;
    if (type.enum_kind) return type.enum_kind == 2 ? MEM_U32 : MEM_I32;
    static const uint8_t kinds[] = {
        [TY_BOOL] = MEM_U8, [TY_I8] = MEM_I8, [TY_U8] = MEM_U8,
        [TY_I16] = MEM_I16, [TY_U16] = MEM_U16, [TY_I32] = MEM_I32,
        [TY_U32] = MEM_U32, [TY_I64] = MEM_I64, [TY_U64] = MEM_I64,
        [TY_F32] = MEM_F32, [TY_F64] = MEM_F64,
    };
    return kinds[type.base];
}

bool vala_native_bool_reference(const VParam *param) {
    VType type = param->type;
    return !vala_posix_profile() && param->mode != V_IN && type.base == TY_BOOL &&
           type.stars == 1 && !type.boxed_value;
}

void vala_write_bool_reference(VParser *p, uint16_t destination, uint16_t source, bool to_native) {
    uint8_t from = to_native ? MEM_U8 : MEM_I32, to = to_native ? MEM_I32 : MEM_U8;
    uint16_t value = vala_node(p, OP_MEM_LD, FLAG_PURE, from, source, V_NONE, V_NONE, 0);
    uint16_t truth = vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                               value, vala_int(p, 0), V_NONE, 0);
    vala_node(p, OP_MEM_ST, 0, to, destination, V_NONE, truth, 0);
}

uint16_t vala_bridge_bool_reference(VParser *p, uint16_t address, enum VParamMode mode, bool to_native) {
    uint32_t size = to_native ? 4 : 1;
    uint16_t storage = vala_stack(p, size, size);
    if (mode == V_REF) vala_write_bool_reference(p, storage, address, to_native);
    else vala_node(p, OP_MEM_ST, 0, to_native ? MEM_I32 : MEM_U8,
                   storage, V_NONE, vala_int(p, 0), 0);
    return storage;
}

VExpr vala_value(VType type, uint16_t wire) {
    return (VExpr){.type = type, .wire = wire, .length = V_NONE};
}

uint16_t vala_slot(VParser *p, VType type) {
    vala_require_runtime(p);
    if (p->core->num_locals >= MAX_LOCALS) cf_die(vala_line(p), "Vala: too many local slots");
    uint8_t flags = vala_flags(type);
    cf_flop_count(p->core, flags & FLAG_FLOAT);
    return cf_add_core_slot(p->core, (FlopSlot){.is_fp = flags != 0, .is_f32 = (flags & FLAG_F32) != 0});
}

uint16_t vala_stack(VParser *p, uint32_t size, uint32_t alignment) {
    vala_require_runtime(p);
    uint32_t offset = (p->core->local_mem_bytes + alignment - 1) & ~(alignment - 1);
    if ((uint64_t)offset + size > INT32_MAX - 16u) cf_die(vala_line(p), "Vala: local frame too large");
    p->core->local_mem_bytes = offset + size;
    return vala_node(p, OP_STACK_ADDR, FLAG_PURE, 0, V_NONE, V_NONE, V_NONE, (int32_t)offset);
}

static uint16_t read_slot(VParser *p, VType type, uint16_t slot) {
    return vala_node(p, OP_FFLOP_RD, FLAG_PURE | vala_flags(type), 0, V_NONE, V_NONE, V_NONE, slot);
}

uint16_t vala_load_pointer(VParser *p, uint16_t address, int32_t offset) {
    return vala_node(p, OP_MEM_LD, FLAG_PURE, mem_kind(VP(TY_VOID)),
                     address, V_NONE, V_NONE, offset);
}

void vala_store_pointer(VParser *p, uint16_t address, int32_t offset, uint16_t value) {
    vala_node(p, OP_MEM_ST, 0, mem_kind(VP(TY_VOID)), address, V_NONE, value, offset);
}

uint16_t vala_read_parameter(VParser *p, VType type) {
    return read_slot(p, type, vala_slot(p, type));
}

static void check_accessor(VParser *p, uint16_t accessor, bool setter) {
    if (!accessor) cf_die(vala_line(p), "Vala: property has no %s", setter ? "setter" : "getter");
    const VFunction *function = &p->unit->functions[accessor - 1];
    if (function->accessor_origin) function = &p->unit->functions[function->accessor_origin - 1];
    const VField *property = &p->unit->fields[function->accessor_field];
    if (setter && property->construct_only)
        cf_die(vala_line(p), "Vala: construct-only property '%.*s' is writable only during construction",
               CF_STR_FMT(function->name));
    if (!vala_can_access(p, property->record, property->private, property->protected) ||
        !vala_can_access(p, function->record, function->private, function->protected))
        cf_die(vala_line(p), "Vala: property '%.*s' %s is inaccessible",
               CF_STR_FMT(function->name), setter ? "setter" : "getter");
}

VExpr vala_resolve_box(VParser *p, VExpr value) {
    if (value.box_frame_offset) {
        value.wire = vala_load_pointer(p, value.wire, value.box_frame_offset);
        value.box_frame_offset = 0;
    }
    return value;
}

VExpr vala_rvalue(VParser *p, VExpr value) {
    value = vala_resolve_box(p, value);
    if (value.place != V_VALUE) {
        vala_note_assignment(p, value, V_ASSIGN_READ);
        value.assignment_local = 0;
        if (value.type.unowned && vala_delegate_has_target(p, value.type))
            value.borrowed_delegate_ref = true;
    }
    if (value.property) check_accessor(p, value.getter, false);
    if (value.place == V_PROPERTY) {
        const VFunction *getter = &p->unit->functions[value.getter - 1];
        bool acquire = getter->class_method && value.wire == V_NONE;
        VType type = vala_record_type(p, getter->record);
        type.generic = value.member_arguments;
        VExpr receiver = acquire ? vala_class_ref(p, getter->record) : vala_value(type, value.wire);
        receiver.base_receiver = value.base_receiver;
        receiver.class_receiver = getter->class_method;
        VExpr result = vala_call_function(p, getter, receiver, NULL, 0);
        result.persistent_field |= value.persistent_field && !result.owned_reference;
        if (acquire) vala_class_unref(p, receiver);
        return result;
    }
    uint8_t flags = vala_flags(value.type);
    if (value.place == V_SLOT) {
        value.wire = read_slot(p, value.type, value.wire);
        if (value.type.array && !value.fixed_array_lengths) {
            for (unsigned i = 0; i < value.type.array; i++)
                value.lengths[i] = read_slot(p, VT(TY_I32), value.lengths[i]);
        }
        else if (vala_delegate_has_target(p, value.type))
            value.length = read_slot(p, VP(TY_VOID), value.length);
    } else if (value.place == V_MEMORY) {
        if (!vala_is_struct(p, value.type)) {
            if (vala_delegate_has_target(p, value.type))
                value.length = vala_load_pointer(p, value.wire, value.offset + cf_ptr_size());
            for (unsigned i = 0; i < value.type.array; i++)
                value.lengths[i] = vala_node(p, OP_MEM_LD, FLAG_PURE, MEM_I32,
                                             vala_array_length_address(p, value, i), V_NONE, V_NONE, 0);
            VType abi = value.erased_storage ? VP(TY_VOID) : value.type;
            value.wire = vala_node(p, OP_MEM_LD, flags | FLAG_PURE, mem_kind(abi),
                                   value.wire, V_NONE, V_NONE, value.offset);
        } else if (value.offset) {
            value.wire = vala_node(p, OP_ADD_IMM, FLAG_PURE, 0,
                                   value.wire, V_NONE, V_NONE, value.offset);
        }
    }
    value.place = V_VALUE;
    value.offset = 0;
    value.property = false;
    if (value.erased_storage && !vala_is_pointer(value.type))
        value = vala_convert(p, vala_value(VT(TY_I64), value.wire), value.type, true);
    return value;
}

static uint16_t integer_width(VParser *p, uint16_t wire, VType type) {
    static const uint8_t extensions[] = {
        [TY_I8] = OP_SXTB, [TY_U8] = OP_UXTB, [TY_I16] = OP_SXTH,
        [TY_U16] = OP_UXTH, [TY_I32] = OP_SXTW, [TY_U32] = OP_UXTW,
    };
    if (type.base >= sizeof(extensions) || !extensions[type.base]) return wire;
    return vala_op(p, extensions[type.base], wire, V_NONE);
}

static VType box_storage(VType type) {
    VType contents = vala_box_contents(type);
    return contents.base == TY_BOOL && !vala_posix_profile() ? VT(TY_I32) : contents;
}

static VExpr box_value(VParser *p, VExpr value, VType type) {
    VType storage = box_storage(type);
    uint16_t address = vala_allocate(p, vala_size(p, storage));
    if (storage.base == TY_I32 && type.base == TY_BOOL) value.type = storage;
    vala_assign(p, (VExpr){.type = storage, .place = V_MEMORY, .wire = address}, value, true);
    VExpr box = vala_value(type, address);
    box.owned_reference = true;
    return box;
}

static VExpr unbox_value(VParser *p, VExpr value) {
    VType storage = box_storage(value.type);
    vala_abort_unless(p, value.wire);
    VExpr result = vala_rvalue(p, (VExpr){.type = storage, .place = V_MEMORY, .wire = value.wire});
    if (value.type.base == TY_BOOL && storage.base == TY_I32) {
        result = vala_convert(p, result, VT(TY_BOOL), true);
    } else if (value.owned_reference && vala_is_struct(p, storage)) {
        result = vala_own(p, result);
    }
    vala_discard(p, value);
    return result;
}

static bool is_gvalue(VParser *p, VType type) {
    return vala_is_struct(p, type) && p->unit->records[type.base - TY_STRUCT_BASE].native_gvalue;
}

VExpr vala_convert(VParser *p, VExpr value, VType type, bool explicit_cast) {
    value = vala_rvalue(p, value);
    VType from = value.type;
    if (vala_types_equal(from, type) || vala_is_subtype(p, from, type) ||
        (from.array && from.array == type.array &&
         vala_is_subtype(p, vala_array_element(from), vala_array_element(type)))) {
        value.type = type;
        return value;
    }
    if (from.base == V_VA_LIST || type.base == V_VA_LIST)
        cf_die(vala_line(p), "Vala: va_list can only be used as a cursor");
    if (vala_is_delegate(from) && vala_is_delegate(type)) {
        uint16_t function = p->unit->delegates[from.base - V_DELEGATE_BASE].local_function;
        if (function) return vala_delegate_function(p, &p->unit->functions[function - 1], type, value);
    }
    if (explicit_cast && vala_raw_callback(p, type) && vala_is_delegate(from) &&
        !vala_delegate_has_target(p, from))
        return vala_value(type, value.wire);
    if (!from.boxed_value && from.base != V_NULL && is_gvalue(p, type))
        return vala_value_from_expression(p, type, value);
    if (type.boxed_value && !type.stars && !type.array && !from.boxed_value && from.base != V_NULL) {
        if (type.unowned) cf_die(vala_line(p), "Vala: a new value box requires owning storage");
        return box_value(p, vala_convert(p, value, vala_box_contents(type), explicit_cast), type);
    }
    if (from.boxed_value && !from.stars && !from.array &&
        (!vala_is_pointer(type) || vala_is_struct(p, type)))
        return vala_convert(p, unbox_value(p, value), type, explicit_cast);
    if (explicit_cast && vala_types_equal(from, VP(TY_VOID)) && vala_is_class(p, type)) {
        type.unowned = true;
        return vala_value(type, value.wire);
    }
    if (explicit_cast && vala_is_class(p, from) && vala_is_class(p, type) &&
        !vala_is_compact(p, from) && !vala_is_compact(p, type) &&
        (vala_is_subtype(p, type, from) || p->unit->records[from.base - TY_STRUCT_BASE].interface ||
         p->unit->records[type.base - TY_STRUCT_BASE].interface))
        return vala_safe_cast(p, value, type);
    if (type.array && from.base == V_NULL) {
        value.type = type;
        for (unsigned i = 0; i < type.array; i++) value.lengths[i] = value.wire;
        return value;
    }

    if (explicit_cast && vala_types_equal(type, VT(V_STRING)) && from.array == 1 &&
        (vala_types_equal(vala_array_element(from), VT(TY_U8)) ||
         vala_types_equal(vala_array_element(from), VT(TY_I8)))) {
        VExpr string = vala_value(type, value.wire);
        if (value.owned_reference) {
            string = vala_own(p, string);
            vala_discard(p, value);
        }
        return string;
    }

    if (explicit_cast && vala_types_equal(from, VT(TY_BOOL)) && vala_is_numeric(type))
        from = VT(TY_I32);
    if (vala_is_enum(from) && vala_is_numeric(type) &&
        (explicit_cast || (from.enum_kind <= 2 && !vala_flags(type)))) {
        value.type = vala_enum_integer(from);
        return vala_convert(p, value, type, explicit_cast);
    }
    if (vala_is_enum(type) && vala_is_numeric(from) &&
        (explicit_cast || (type.enum_kind <= 2 && !vala_flags(from)))) {
        value = vala_convert(p, value, vala_enum_integer(type), explicit_cast);
        value.type = type;
        return value;
    }
    if (vala_is_enum(type) && vala_is_numeric(from) && !vala_flags(from) && value.wire != V_NONE &&
        g_cf.nodes[value.wire].op == OP_CONST && !g_cf.consts[g_cf.nodes[value.wire].imm]) {
        value.type = type;
        return value;
    }
    if (vala_is_numeric(from) && vala_is_numeric(type)) {
        uint8_t src_flags = vala_flags(from), dst_flags = vala_flags(type);
        uint16_t wire = value.wire;
        if (src_flags && dst_flags) {
            uint8_t op = dst_flags & FLAG_F32 ? OP_F64_TO_F32 : OP_F32_TO_F64;
            wire = vala_node(p, op, FLAG_PURE | dst_flags, 0, wire, V_NONE, V_NONE, 0);
        } else if (dst_flags) {
            uint8_t op = ty_is_unsigned(vala_abi_type(from)) ? OP_UTOF : OP_ITOF;
            wire = vala_node(p, op, FLAG_PURE | dst_flags, 0, wire, V_NONE, V_NONE, 0);
        } else {
            if (src_flags) {
                if (!explicit_cast) cf_die(vala_line(p), "Vala: floating-point to integer conversion requires a cast");
                uint8_t op = ty_is_unsigned(vala_abi_type(type)) ? OP_FTOU : OP_FTOI;
                wire = vala_node(p, op, FLAG_PURE | (src_flags & FLAG_F32), 0, wire, V_NONE, V_NONE, 0);
            }
            wire = integer_width(p, wire, type);
        }
        return vala_value(type, wire);
    }
    if (explicit_cast && vala_types_equal(type, VT(TY_BOOL)) &&
        (vala_is_numeric(from) || (vala_is_pointer(from) && !vala_is_struct(p, from)))) {
        uint8_t flags = vala_flags(from);
        uint16_t zero = flags ? vala_node(p, OP_CONST, FLAG_PURE | flags, 0, V_NONE, V_NONE,
                                          V_NONE, cf_add_const(0)) : vala_int(p, 0);
        uint16_t wire = vala_node(p, flags ? OP_FCMP : OP_CMP,
                                  FLAG_PURE | FLAG_BOOL | (flags & FLAG_F32),
                                  CC_NE, value.wire, zero, V_NONE, 0);
        vala_discard(p, value);
        return vala_value(type, wire);
    }
    if (vala_is_pointer(type) && !vala_is_struct(p, type) && !type.array &&
        !vala_is_struct(p, from) &&
        (from.base == V_NULL || (type.stars && vala_is_pointer(from) && !value.owned_reference &&
         !vala_delegate_has_target(p, from) &&
         (type.base == TY_VOID || (explicit_cast && !vala_is_class(p, from)))))) {
        return vala_value(type, value.wire);
    }
    cf_die(vala_line(p), "Vala: incompatible types");
}

uint16_t vala_bool(VParser *p, VExpr value) {
    if (value.type.boxed_value && value.type.base == TY_BOOL)
        value = vala_convert(p, value, VT(TY_BOOL), false);
    if (!vala_types_equal(value.type, VT(TY_BOOL)))
        cf_die(vala_line(p), "Vala: condition must be bool");
    return vala_rvalue(p, value).wire;
}

VExpr vala_field_storage(VParser *p, const VField *field, uint16_t receiver) {
    if (field->class_member) return vala_class_storage(p, field, vala_load_pointer(p, receiver, 0));
    bool persistent = field->static_member;
    uint16_t instance = receiver;
    if (field->static_member) {
        receiver = vala_global_address(p, field->global_offset);
    } else if (field->record != V_NO_RECORD) {
        const VRecord *record = &p->unit->records[field->record];
        persistent = record->is_class && receiver == p->self;
        if (field->private_storage) receiver = vala_native_field_address(p, record, receiver);
        else if (record->gobject && !record->foreign) receiver = vala_gobject_instance_address(p, record, receiver);
    }
    VExpr value = vala_field_place(field, receiver);
    value.persistent_field = persistent;
    if (field->type.base == V_TYPE_PARAMETER) {
        value.generic_receiver = instance + 1;
        value.generic_parameter = field->type.generic;
    }
    return value;
}

VExpr vala_field_place(const VField *field, uint16_t address) {
    return (VExpr){.type = field->type, .place = V_MEMORY, .wire = address,
                   .length = V_NONE, .offset = (int32_t)field->offset, .managed_string = field->managed_string,
                   .inline_array_length = field->type.array, .managed_array = field->type.array && !field->type.unowned};
}

VExpr vala_member(VParser *p, const VField *field, uint16_t receiver) {
    if (!field->property) return vala_field_storage(p, field, receiver);
    if (field->class_member)
        return vala_class_property(field, receiver == V_NONE ? V_NONE : vala_load_pointer(p, receiver, 0));
    bool dispatch = !field->storage || field->gproperty || field->type.array ||
        field->type.base == V_TYPE_PARAMETER ||
        (field->getter && p->unit->functions[field->getter - 1].virtual_slot) ||
        (field->setter && p->unit->functions[field->setter - 1].virtual_slot);
    VExpr value = dispatch ? vala_value(field->type, receiver) : vala_field_storage(p, field, receiver);
    if (dispatch) {
        value.place = V_PROPERTY;
        value.persistent_field = field->getter && p->unit->functions[field->getter - 1].automatic_accessor &&
            (field->static_member || (receiver != V_NONE && receiver == p->self));
    }
    value.property = true;
    value.getter = field->getter;
    value.setter = field->setter;
    return value;
}

VExpr vala_project_member(VParser *p, const VField *field, VExpr receiver) {
    VExpr value = vala_member(p, field, vala_rvalue(p, receiver).wire);
    value.type = vala_generic_view(p, field->type, receiver.type);
    value.member_arguments = vala_class_view(p, receiver.type, field->record).generic;
    value.erased_storage = value.place == V_MEMORY && field->type.base == V_TYPE_PARAMETER;
    if (value.erased_storage) value.managed_string = vala_owns_string(value.type);
    return value;
}

VExpr vala_class_property(const VField *field, uint16_t klass) {
    VExpr value = vala_value(field->type, klass);
    value.place = V_PROPERTY;
    value.property = true;
    value.getter = field->getter;
    value.setter = field->setter;
    return value;
}

uint16_t vala_field_mutex(VParser *p, const VField *field, uint16_t receiver) {
    if (field->static_member) return vala_global_address(p, field->lock_offset);
    const VRecord *record = &p->unit->records[field->record];
    uint16_t data = vala_native_field_address(p, record, receiver);
    return field->lock_offset ? vala_node(p, OP_ADD_IMM, FLAG_PURE, 0, data, V_NONE, V_NONE,
                                         (int32_t)field->lock_offset) : data;
}

void vala_mutex_call(VParser *p, uint16_t mutex, const char *symbol) {
    VBinding binding = {.path = symbol, .symbol = symbol, .result = VT(TY_VOID),
                        .params = {VP(TY_VOID)}, .count = 1, .flags = V_BIND_GLIB};
    VExpr arg = vala_value(VP(TY_VOID), mutex);
    vala_call_binding(p, &binding, &arg, 1);
}

void vala_initialize_global(uint32_t offset, VConstant constant) {
    cf_record_global_initializer((GlobalInit){offset, mem_kind(constant.type),
        constant.string_literal ? INIT_STRING : INIT_VALUE, 0, constant.bits});
}

void vala_copy(VParser *p, uint16_t dest, uint16_t source, uint32_t size, uint32_t alignment) {
    if (size > 64 && cf_bulk_mem_ok()) {
        vala_node(p, OP_MEM_BLOCK, 0, 0, dest, source, V_NONE, (int32_t)size);
        return;
    }
    uint8_t kind = alignment >= 8 ? MEM_I64 : alignment >= 4 ? MEM_U32 : alignment >= 2 ? MEM_U16 : MEM_U8;
    uint16_t zero = source == V_NONE ? vala_int(p, 0) : V_NONE;
    for (uint32_t i = 0; i < size; i += cf_mem_width(kind)) {
        uint16_t wire = source == V_NONE ? zero :
            vala_node(p, OP_MEM_LD, FLAG_PURE, kind, source, V_NONE, V_NONE, (int32_t)i);
        vala_node(p, OP_MEM_ST, 0, kind, dest, V_NONE, wire, (int32_t)i);
    }
}

static void copy_record(VParser *p, VType type, uint16_t destination, uint16_t source, bool initialize);

static void copy_record_fields(VParser *p, const VRecord *record, uint16_t destination,
                               uint16_t source, bool initialize) {
    for (uint32_t i = 0; i < record->field_count; i++) {
        VField *field = &p->unit->fields[record->first_field + i];
        VExpr target = vala_member(p, field, destination);
        if (source != V_NONE) {
            vala_assign(p, target, vala_member(p, field, source), initialize);
        } else if (vala_is_struct(p, field->type)) {
            copy_record(p, field->type, vala_rvalue(p, target).wire, V_NONE, true);
        } else {
            uint8_t flags = vala_flags(field->type);
            uint16_t zero = flags ? vala_node(p, OP_CONST, FLAG_PURE | flags, 0, V_NONE, V_NONE,
                                              V_NONE, cf_add_const(0)) : vala_int(p, 0);
            VExpr value = vala_value(field->type, zero);
            for (unsigned i = 0; i < field->type.array; i++) value.lengths[i] = zero;
            vala_assign(p, target, value, true);
        }
    }
}

static void copy_record(VParser *p, VType type, uint16_t destination, uint16_t source, bool initialize) {
    VRecord *record = &p->unit->records[type.base - TY_STRUCT_BASE];
    if (record->managed_fields && source != V_NONE) {
        uint16_t *core = &record->struct_copy[initialize];
        if (!*core) *core = vala_native_core(p, initialize ? "copy_struct" : "assign_struct", 2) + 1;
        VExpr args[] = {vala_value(VP(TY_VOID), destination), vala_value(VP(TY_VOID), source)};
        vala_call_abi(p, OP_CORE_CALL, *core - 1, VT(TY_VOID), args, 2, 2);
    } else if (record->size > 64 || record->managed_fields || record->native_c_layout) {
        vala_copy(p, destination, source, record->size, record->align);
    } else {
        /* Keep small, typed fields visible to scalar replacement. */
        copy_record_fields(p, record, destination, source, initialize);
    }
}

static void clear_record(VParser *p, VType type, uint16_t address) {
    VRecord *record = &p->unit->records[type.base - TY_STRUCT_BASE];
    if (!record->managed_fields) return;
    if (!record->struct_clear) record->struct_clear = vala_native_core(p, "clear_struct", 1) + 1;
    VExpr arg = vala_value(VP(TY_VOID), address);
    vala_call_abi(p, OP_CORE_CALL, record->struct_clear - 1, VT(TY_VOID), &arg, 1, 1);
}

void vala_assign(VParser *p, VExpr target, VExpr source, bool initialize) {
    vala_require_runtime(p);
    if (target.constant) cf_die(vala_line(p), "Vala: cannot assign to a constant");
    if (!initialize && target.read_only)
        cf_die(vala_line(p), "Vala: writing a captured variable is unsupported");
    if (target.place == V_VALUE) cf_die(vala_line(p), "Vala: assignment requires writable storage");
    if (target.property && !initialize) check_accessor(p, target.setter, true);
    if (target.place == V_PROPERTY) {
        if (!target.setter) cf_die(vala_line(p), "Vala: property has no setter");
        const VFunction *setter = &p->unit->functions[target.setter - 1];
        bool acquire = setter->class_method && target.wire == V_NONE;
        VType type = vala_record_type(p, setter->record);
        type.generic = target.member_arguments;
        VExpr receiver = acquire ? vala_class_ref(p, setter->record) : vala_value(type, target.wire);
        receiver.base_receiver = target.base_receiver;
        receiver.class_receiver = setter->class_method;
        vala_call_function(p, setter, receiver, &source, 1);
        if (acquire) vala_class_unref(p, receiver);
        return;
    }
    source = vala_convert(p, source, target.type, false);
    target = vala_resolve_box(p, target);
    vala_note_assignment(p, target, V_ASSIGN_WRITE);
    target.assignment_local = 0;
    uint8_t flags = vala_flags(target.type);
    if (vala_is_struct(p, target.type)) {
        uint16_t address = vala_rvalue(p, target).wire;
        if (target.type.unowned) {
            const VRecord *record = &p->unit->records[target.type.base - TY_STRUCT_BASE];
            if (source.owned_reference && record->managed_fields)
                cf_die(vala_line(p), "Vala: bind the owning struct before borrowing it");
            vala_copy(p, address, source.wire, record->size, record->align);
        } else {
            copy_record(p, target.type, address, source.wire, initialize);
        }
        vala_discard(p, source);
        return;
    }
    bool delegate = vala_delegate_has_target(p, target.type);
    if (delegate && target.type.unowned && source.owned_reference && !source.borrowed_delegate_ref)
        cf_die(vala_line(p), "Vala: owned value requires an owning destination");
    if (target.managed_string || target.managed_array || vala_owns_class(p, target.type) ||
        vala_owns_parameter(target.type) || vala_owns_value_box(target.type) || delegate) {
        source = vala_own(p, source);
        if (!initialize) {
            VExpr storage = target;
            storage.property = false;
            VExpr old = vala_rvalue(p, storage);
            old.owned_reference = true;
            vala_discard(p, old);
        }
    } else if (source.owned_reference) {
        cf_die(vala_line(p), "Vala: owned value requires an owning destination");
    }
    if (target.place == V_SLOT) {
        vala_node(p, OP_FFLOP_WR, flags, 0, source.wire, V_NONE, V_NONE, target.wire);
        if (!target.fixed_array_lengths)
            for (unsigned i = 0; i < target.type.array; i++)
                vala_node(p, OP_FFLOP_WR, 0, 0, source.lengths[i], V_NONE, V_NONE, target.lengths[i]);
        if (delegate)
            vala_node(p, OP_FFLOP_WR, 0, 0, source.length == V_NONE ? vala_int(p, 0) : source.length,
                      V_NONE, V_NONE, target.length);
    } else {
        VType abi = target.erased_storage ? VP(TY_VOID) : target.type;
        vala_node(p, OP_MEM_ST, flags, mem_kind(abi), target.wire, V_NONE, source.wire, target.offset);
        if (delegate)
            vala_store_pointer(p, target.wire, target.offset + cf_ptr_size(),
                               source.length == V_NONE ? vala_int(p, 0) : source.length);
        for (unsigned i = 0; i < target.type.array; i++)
            vala_node(p, OP_MEM_ST, 0, MEM_I32, vala_array_length_address(p, target, i),
                      V_NONE, source.lengths[i], 0);
    }
}

uint16_t vala_call_abi(VParser *p, uint8_t op, int id, VType result,
                     VExpr *args, uint8_t count, uint8_t fixed) {
    uint8_t gp = 0, fp = 0;
    for (uint8_t i = 0; i < count; i++) {
        uint8_t flags = vala_flags(args[i].type);
        uint16_t arg = vala_node(p, OP_ARG, flags, flags ? fp++ : gp++, args[i].wire,
                                 V_NONE, V_NONE, (int32_t)cf_type_size(vala_abi_type(args[i].type)));
        g_cf.nodes[arg].next = i < fixed ? UINT16_MAX : i - fixed;
    }
    uint16_t callee = op == OP_CALL_IND ? (uint16_t)id : V_NONE;
    if (op == OP_CALL_IND) {
        uint8_t flags = vala_flags(result);
        id = vala_types_equal(result, VT(TY_VOID)) ? 0 : flags & FLAG_F32 ? 3 : flags ? 2 : 1;
    }
    uint16_t wire = vala_node(p, op, vala_flags(result), count, callee, V_NONE, V_NONE, id);
    g_cf.nodes[wire].next = count - fixed;
    if (vala_is_numeric(result) && !vala_flags(result)) return integer_width(p, wire, result);
    if (vala_is_enum(result)) return integer_width(p, wire, vala_enum_integer(result));
    if (vala_types_equal(result, VT(TY_BOOL)))
        return vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                         integer_width(p, wire, VT(TY_I32)), vala_int(p, 0), V_NONE, 0);
    return wire;
}

static VType promoted_vararg(VType type) {
    if (vala_types_equal(type, VT(TY_F32))) return VT(TY_F64);
    if (!vala_is_pointer(type) && type.base < TY_I32) return VT(TY_I32);
    return type;
}

VExpr vala_va_arg(VParser *p, VExpr list, VType type) {
    vala_require_runtime(p);
    if (type.array || type.base == V_VA_LIST || type.base == V_TYPE_PARAMETER ||
        vala_is_struct(p, type) || vala_delegate_has_target(p, type) || vala_types_equal(type, VT(TY_VOID)))
        cf_die(vala_line(p), "Vala: va_list.arg requires a scalar or a reference type");
    if (vala_owns_storage(p, type)) type.unowned = true;
    VType promoted = promoted_vararg(type);
    uint16_t cursor = vala_rvalue(p, list).wire;
    uint16_t next;
    uint16_t address = cf_ir_va_arg(cursor, vala_abi_type(promoted), &next, vala_line(p));
    if (next != V_NONE && list.place != V_VALUE)
        vala_assign(p, list, vala_value(list.type, next), false);
    VExpr value = {.type = promoted, .place = V_MEMORY, .wire = address};
    return vala_convert(p, value, type, true);
}

static VExpr variadic_arg(VParser *p, VExpr arg) {
    VType type = arg.type;
    if (arg.argument_mode != V_IN || type.array || type.base == V_VA_LIST || vala_is_struct(p, type) ||
        vala_types_equal(type, VT(TY_VOID)))
        cf_die(vala_line(p), "Vala: invalid variadic argument");
    if (vala_is_class(p, type))
        return vala_value(VP(TY_VOID), vala_rvalue(p, arg).wire);
    if (vala_types_equal(type, VT(TY_BOOL)))
        return vala_value(VT(TY_I32), vala_rvalue(p, arg).wire);
    return vala_convert(p, arg, promoted_vararg(type), false);
}

static VExpr copy_terminated_array(VParser *p, VExpr value, bool copy_elements) {
    value.owned_reference = false;
    /* Borrowed results can refer to an element, so copy only the table. */
    if (!copy_elements) value.type = (VType){.base = TY_VOID, .stars = 1, .array = 1};
    return vala_own(p, value);
}

static VExpr convert_argument(VParser *p, VExpr *argument, VType type) {
    VExpr value = *argument;
    /* A void* parameter borrows the address. The caller still releases the
     * original argument after the call. */
    if (vala_types_equal(type, VP(TY_VOID)) &&
        (vala_types_equal(value.type, VT(V_STRING)) || value.type.array || vala_is_class(p, value.type)))
        value.owned_reference = false;
    if (value.type.boxed_value && !type.boxed_value) value.owned_reference = false;
    if ((type.boxed_value && !value.type.boxed_value) ||
        (is_gvalue(p, type) && !is_gvalue(p, value.type))) {
        type.unowned = false;
        *argument = vala_convert(p, value, type, false);
        return *argument;
    }
    return vala_convert(p, value, type, false);
}

VExpr vala_error_argument(VParser *p) {
    VType pointer = {.base = TY_VOID, .stars = 2};
    uint16_t address = vala_stack(p, cf_ptr_size(), cf_ptr_size());
    vala_store_pointer(p, address, 0, vala_int(p, 0));
    return vala_value(pointer, address);
}

void vala_check_call_error(VParser *p, uint16_t address, VExpr receiver, VExpr *args, uint8_t count,
                             const VExpr *outputs, uint8_t output_count) {
    VExpr error = vala_value(vala_error_type(p), vala_load_pointer(p, address, 0));
    error.owned_reference = true;
    uint32_t success = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, error.wire, success);
    for (uint8_t i = 0; i < output_count; i++) vala_discard(p, outputs[i]);
    for (uint8_t i = count; i > 0; i--) vala_discard(p, args[i - 1]);
    vala_discard(p, receiver);
    vala_raise(p, error);
    vala_branch(p, OP_LABEL, V_NONE, success);
}

static void check_argument_mode(VParser *p, VExpr argument, const VParam *param) {
    if (argument.argument_mode != param->mode ||
        (param->mode != V_IN && (!vala_types_equal(argument.type, param->type) ||
                                argument.type.unowned != param->type.unowned)))
        cf_die(vala_line(p), "Vala: ref/out argument does not match parameter '%.*s'", CF_STR_FMT(param->name));
}

static VExpr temporary_output(VParser *p, VType pointer) {
    VType type = pointer;
    type.stars--;
    uint32_t size = vala_field_size(p, type), align = vala_align(p, type);
    uint16_t address = vala_stack(p, size, align);
    vala_copy(p, address, V_NONE, size, align);
    return (VExpr){.type = type, .place = V_MEMORY, .wire = address,
                   .owned_reference = vala_owns_field(p, type), .inline_array_length = type.array};
}

static VExpr argument_storage(VExpr argument, VType type) {
    VExpr storage = {.type = type, .place = V_MEMORY, .wire = argument.wire,
                     .managed_array = type.array && !type.unowned,
                     .managed_string = vala_owns_string(type), .assignment_local = argument.assignment_local};
    memcpy(storage.lengths, argument.lengths, type.array * sizeof(*storage.lengths));
    return storage;
}

void vala_write_array_lengths(VParser *p, VExpr value, const uint16_t *addresses) {
    vala_write_native_array_lengths(p, value, addresses, VT(TY_I32));
}

void vala_write_native_array_lengths(VParser *p, VExpr value, const uint16_t *addresses, VType length_type) {
    for (unsigned i = 0; i < value.type.array; i++) {
        uint32_t done = cf_new_label(vala_line(p));
        vala_branch(p, OP_BRZ, addresses[i], done);
        vala_node(p, OP_MEM_ST, 0, mem_kind(length_type), addresses[i], V_NONE, value.lengths[i], 0);
        vala_branch(p, OP_LABEL, V_NONE, done);
    }
}

void vala_write_array_output(VParser *p, VExpr value, uint16_t address, const uint16_t *length_addresses) {
    value = vala_rvalue(p, value);
    vala_write_array_lengths(p, value, length_addresses);
    uint32_t skip = cf_new_label(vala_line(p)), done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, address, skip);
    vala_store_pointer(p, address, 0, value.wire);
    vala_branch(p, OP_JMP, V_NONE, done);
    vala_branch(p, OP_LABEL, V_NONE, skip);
    vala_discard(p, value);
    vala_branch(p, OP_LABEL, V_NONE, done);
}

static uint16_t checked_array_count(VParser *p, VExpr value) {
    uint16_t max = vala_int(p, INT32_MAX), count = value.length;
    for (unsigned i = 0; i < value.type.array; i++)
        vala_abort_unless(p, vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LS,
                                      value.lengths[i], max, V_NONE, 0));
    if (value.type.array == 1) return count;

    uint16_t empty = vala_op(p, OP_LNOT, count, V_NONE);
    for (unsigned i = 1; i < value.type.array; i++)
        empty = vala_op(p, OP_OR, empty, vala_op(p, OP_LNOT, value.lengths[i], V_NONE));
    /* Once any dimension is zero, every partial product can stay zero. */
    count = vala_op(p, OP_MUL, count, vala_op(p, OP_LNOT, empty, V_NONE));
    for (unsigned i = 1; i < value.type.array; i++) {
        count = vala_op(p, OP_MUL, count, value.lengths[i]);
        vala_abort_unless(p, vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LS, count, max, V_NONE, 0));
    }
    return count;
}

void vala_validate_native_array(VParser *p, VExpr value) {
    uint16_t count = checked_array_count(p, value);
    uint16_t valid = vala_op(p, OP_OR, value.wire, vala_op(p, OP_LNOT, count, V_NONE));
    vala_abort_unless(p, valid);
}

void vala_assign_output(VParser *p, VExpr argument, VExpr output) {
    VExpr target = argument_storage(argument, output.type);
    if (!argument.assignment_out) {
        if (output.place == V_MEMORY && !output.owned_reference && !output.type.array) {
            vala_copy(p, argument.wire, output.wire, vala_size(p, output.type), vala_align(p, output.type));
            vala_note_assignment(p, argument, V_ASSIGN_WRITE);
        } else {
            vala_assign(p, target, output, false);
        }
        return;
    }
    if (output.type.array) {
        vala_write_array_output(p, output, argument.wire, argument.lengths);
        return;
    }
    /* A forwarding thunk receives native out storage, which can be null or uninitialized. */
    uint32_t skip = cf_new_label(vala_line(p)), done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, argument.wire, skip);
    vala_assign(p, target, output, true);
    vala_branch(p, OP_JMP, V_NONE, done);
    vala_branch(p, OP_LABEL, V_NONE, skip);
    vala_discard(p, output);
    vala_branch(p, OP_LABEL, V_NONE, done);
}

bool vala_raw_callback(const VParser *p, VType type) {
    if (!vala_is_delegate(type)) return false;
    const VDelegate *delegate = &p->unit->delegates[type.base - V_DELEGATE_BASE];
    return delegate->no_target && cf_str_eq(delegate->space, CF_STR_LIT("GLib")) &&
           cf_str_eq(delegate->name, CF_STR_LIT("Callback"));
}

static VExpr box_context(VParser *p, VType type, uint16_t entry);

VExpr vala_delegate_function(VParser *p, VFunction *function, VType type, VExpr receiver) {
    vala_require_runtime(p);
    const VDelegate *delegate = &p->unit->delegates[type.base - V_DELEGATE_BASE];
    if ((!function->error_count != !delegate->error_count) ||
        !vala_errors_compatible(p, function->errors, function->error_count, delegate->errors, delegate->error_count))
        cf_die(vala_line(p), "Vala: method and delegate have incompatible error declarations");
    if (!vala_can_call(p, function))
        cf_die(vala_line(p), "Vala: method '%.*s' is inaccessible", CF_STR_FMT(function->name));
    if (vala_raw_callback(p, type)) {
        if (function->receiver || function->closure_context || function->entry || function->async || function->error_count ||
            function->core == V_NONE)
            cf_die(vala_line(p), "Vala: GLib.Callback requires a static function with a native address");
        return vala_value(type, vala_node(p, OP_CORE_ADDR, FLAG_PURE, function->external,
                                         V_NONE, V_NONE, V_NONE, function->core));
    }
    if (function->entry || function->variadic || function->async ||
        function->count != delegate->count || !vala_types_equal(function->result, delegate->result))
        cf_die(vala_line(p), "Vala: function does not match the delegate signature");
    for (uint8_t i = 0; i < delegate->count; i++) {
        const VParam *actual = &p->unit->params[function->params + i];
        const VParam *expected = &p->unit->params[delegate->params + i];
        if (actual->mode != expected->mode || !vala_types_equal(actual->type, expected->type) ||
            actual->type.unowned != expected->type.unowned || actual->owned_value != expected->owned_value)
            cf_die(vala_line(p), "Vala: function does not match the delegate signature");
    }
    if (function->local_function) {
        if (delegate->no_target && vala_delegate_has_target(p, receiver.type))
            cf_die(vala_line(p), "Vala: non-static local function requires a stateful delegate");
        receiver.type = type;
        return receiver;
    }
    if (function->receiver) {
        if (delegate->no_target || receiver.wire == V_NONE || !vala_is_class(p, receiver.type))
            cf_die(vala_line(p), "Vala: a bound method requires a class instance and a stateful delegate");
        VUnit *u = p->unit;
        uint16_t method = (uint16_t)(function - u->functions), core = V_NONE;
        VType stored = receiver.type;
        stored.unowned = false;
        for (size_t i = 0; i < u->bound_delegate_count; i++) {
            const VBoundDelegate *bound = &u->bound_delegates[i];
            if (bound->method == method && bound->type.base == type.base &&
                vala_types_equal(bound->receiver, stored) && bound->base_receiver == receiver.base_receiver) {
                core = bound->core;
                break;
            }
        }
        if (core == V_NONE) {
            core = vala_native_core(p, "bound_delegate", delegate->count + 1 + (delegate->error_count != 0));
            u->bound_delegates = vala_grow(u->bound_delegates, &u->bound_delegate_capacity,
                                           sizeof(*u->bound_delegates), u->bound_delegate_count + 1);
            u->bound_delegates[u->bound_delegate_count++] = (VBoundDelegate){
                .type = type, .receiver = stored, .method = method, .core = core,
                .base_receiver = receiver.base_receiver,
            };
        }
        uint16_t entry = vala_core_pointer(p, core);
        VExpr context = box_context(p, stored, entry);
        vala_assign(p, context, receiver, true);
        VExpr value = vala_value(type, entry);
        value.length = context.wire;
        value.owned_reference = true;
        return value;
    }
    if (function->external && function->abi_count)
        for (uint8_t i = 0; i < function->abi_count; i++)
            if (function->abi_order[i] != i)
                cf_die(vala_line(p), "Vala: reordered extern parameters require a callback wrapper");
    return vala_value(type, vala_node(p, OP_CORE_ADDR, FLAG_PURE, function->external,
                                     V_NONE, V_NONE, V_NONE, function->core));
}

static uint16_t invoke_delegate_abi(VParser *p, VExpr callee, VType result, VExpr *lowered,
                                    uint8_t count, VExpr error, bool throws) {
    uint8_t direct_count = count + throws;
    if (throws) lowered[count] = error;
    uint16_t wire;
    if (callee.length == V_NONE) {
        wire = vala_call_abi(p, OP_CALL_IND, callee.wire, result, lowered, direct_count, direct_count);
    } else {
        uint32_t direct = cf_new_label(vala_line(p)), end = cf_new_label(vala_line(p));
        uint8_t flags = vala_flags(result);
        bool returns = !vala_types_equal(result, VT(TY_VOID));
        uint16_t slot = returns ? vala_slot(p, result) : V_NONE;
        vala_branch(p, OP_BRZ, callee.length, direct);
        lowered[count] = vala_value(VP(TY_VOID), callee.length);
        if (throws) lowered[count + 1] = error;
        wire = vala_call_abi(p, OP_CALL_IND, callee.wire, result, lowered, direct_count + 1, direct_count + 1);
        if (returns) vala_node(p, OP_FFLOP_WR, flags, 0, wire, V_NONE, V_NONE, slot);
        vala_branch(p, OP_JMP, V_NONE, end);
        vala_branch(p, OP_LABEL, V_NONE, direct);
        if (throws) lowered[count] = error;
        wire = vala_call_abi(p, OP_CALL_IND, callee.wire, result, lowered, direct_count, direct_count);
        if (returns) vala_node(p, OP_FFLOP_WR, flags, 0, wire, V_NONE, V_NONE, slot);
        vala_branch(p, OP_LABEL, V_NONE, end);
        wire = returns ? read_slot(p, result, slot) : V_NONE;
    }
    return wire;
}

uint16_t vala_invoke_delegate(VParser *p, VExpr callee, VExpr *lowered, uint8_t count, VExpr error) {
    const VDelegate *delegate = &p->unit->delegates[callee.type.base - V_DELEGATE_BASE];
    return invoke_delegate_abi(p, callee, delegate->result, lowered, count, error, delegate->error_count != 0);
}

VExpr vala_call_delegate(VParser *p, VExpr callee, VExpr *args, uint8_t count) {
    vala_require_runtime(p);
    const VDelegate *delegate = &p->unit->delegates[callee.type.base - V_DELEGATE_BASE];
    if (count != delegate->count) cf_die(vala_line(p), "Vala: wrong number of delegate arguments");
    VExpr lowered[MAX_CALL_ARGS];
    VExpr outputs[MAX_CALL_ARGS] = {0};
    for (uint8_t i = 0; i < count; i++) {
        const VParam *param = &p->unit->params[delegate->params + i];
        check_argument_mode(p, args[i], param);
        lowered[i] = convert_argument(p, &args[i], param->type);
        if (param->mode == V_OUT) {
            outputs[i] = temporary_output(p, param->type);
            lowered[i].wire = outputs[i].wire;
        }
    }
    bool throws = delegate->error_count != 0;
    for (uint32_t i = 0; i < delegate->error_count; i++)
        vala_check_error_effect(p, p->unit->error_specs[delegate->errors + i]);
    VExpr error = throws ? vala_error_argument(p) : (VExpr){0};
    uint16_t wire = vala_invoke_delegate(p, callee, lowered, count, error);
    if (throws) vala_check_call_error(p, error.wire, callee, args, count, outputs, count);
    for (uint8_t i = 0; i < count; i++)
        if (args[i].argument_mode == V_OUT) vala_assign_output(p, args[i], outputs[i]);
    for (uint8_t i = 0; i < count; i++) vala_discard(p, args[i]);
    vala_discard(p, callee);
    VType result = delegate->result;
    VExpr value = vala_value(result, wire);
    value.owned_reference = vala_owns_class(p, result) || vala_owns_string(result) || vala_owns_value_box(result);
    return value;
}

uint16_t vala_terminated_array_length(VParser *p, VExpr array) {
    VType element = vala_array_element(array.type);
    VType integer = VT(TY_I32);
    VExpr count = {.type = integer, .place = V_SLOT, .wire = vala_slot(p, integer)};
    VType pointer = VP(TY_VOID);
    VExpr base = {.type = pointer, .place = V_SLOT, .wire = vala_slot(p, pointer)};
    vala_assign(p, base, vala_value(pointer, array.wire), true);
    VExpr limit = {.type = integer, .place = V_SLOT, .wire = V_NONE};
    if (array.length != V_NONE) {
        limit.wire = vala_slot(p, integer);
        vala_assign(p, limit, vala_value(integer, array.length), true);
    }
    uint16_t zero = vala_int(p, 0);
    vala_assign(p, count, vala_value(integer, zero), true);
    uint32_t loop = cf_new_label(vala_line(p)), done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, array.wire, done);
    vala_branch(p, OP_LABEL, V_NONE, loop);
    uint16_t index = vala_rvalue(p, count).wire;
    if (limit.wire != V_NONE) {
        uint16_t end = vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, index,
                                 vala_rvalue(p, limit).wire, V_NONE, 0);
        vala_branch(p, OP_BRNZ, end, done);
    }
    uint16_t offset = vala_op(p, OP_MUL, index, vala_int(p, vala_size(p, element)));
    uint16_t address = vala_op(p, OP_ADD, vala_rvalue(p, base).wire, offset);
    uint8_t flags = vala_flags(element);
    uint16_t terminator = flags ? vala_convert(p, vala_value(integer, vala_int(p, 0)), element, false).wire :
                                  vala_int(p, 0);
    uint16_t value = vala_node(p, OP_MEM_LD, FLAG_PURE | flags, mem_kind(element), address, V_NONE, V_NONE, 0);
    uint16_t end = vala_node(p, flags ? OP_FCMP : OP_CMP, FLAG_PURE | FLAG_BOOL | (flags & FLAG_F32),
                              CC_EQ, value, terminator, V_NONE, 0);
    vala_branch(p, OP_BRNZ, end, done);
    uint16_t in_range = vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, index,
                                 vala_int(p, INT32_MAX), V_NONE, 0);
    vala_abort_unless(p, in_range);
    vala_assign(p, count, vala_value(integer, vala_op(p, OP_ADD, index, vala_int(p, 1))), false);
    vala_branch(p, OP_JMP, V_NONE, loop);
    vala_branch(p, OP_LABEL, V_NONE, done);
    return vala_rvalue(p, count).wire;
}

static VExpr reference_call(VParser *p, const char *symbol, VType result, uint16_t pointer, uint8_t flags);

static const VFunction *native_interface_wrapper(VParser *p, const VFunction *method) {
    const VRecord *record = &p->unit->records[method->record];
    for (uint16_t i = 0; i < record->interface_count; i++) {
        uint16_t iface = p->unit->interfaces[record->first_interface + i].record;
        VFunction *candidate = vala_function(p, iface, (CfStr){0}, method->name, false);
        if (!candidate || !candidate->external || candidate->core == V_NONE || candidate->count != method->count ||
            !vala_types_equal(candidate->result, method->result)) continue;
        bool match = true;
        for (uint8_t j = 0; j < candidate->count; j++) {
            const VParam *left = &p->unit->params[candidate->params + j];
            const VParam *right = &p->unit->params[method->params + j];
            match &= left->mode == right->mode && vala_types_equal(left->type, right->type) &&
                     left->owned_array == right->owned_array && left->owned_value == right->owned_value;
        }
        if (match) return candidate;
    }
    return NULL;
}

static bool native_record_fields(VParser *p, VType type, bool trivial) {
    const VRecord *record = &p->unit->records[type.base - TY_STRUCT_BASE];
    if (record->native_weakref || (trivial && !record->native_c_layout)) return false;
    for (uint32_t i = 0; i < record->field_count; i++) {
        VType field = p->unit->fields[record->first_field + i].type;
        if (field.array || field.boxed_value || vala_is_delegate(field) || field.base == V_TYPE_PARAMETER ||
            (!vala_posix_profile() && vala_types_equal(field, VT(TY_BOOL)))) return false;
        if (trivial) {
            field.unowned = false;
            if (vala_owns_field(p, field)) return false;
        }
        if (vala_is_struct(p, field) && !native_record_fields(p, field, trivial)) return false;
    }
    return true;
}

static void check_native_record(VParser *p, const VFunction *function, VType type) {
    bool simple = p->unit->records[type.base - TY_STRUCT_BASE].simple_type;
    if (simple && !function->native_record_bridge)
        cf_die(vala_line(p), "Vala: a native struct passed by value requires its --vala-c-header bridge");
    if (!native_record_fields(p, type, simple))
        cf_die(vala_line(p), "Vala: unsupported native record layout");
}

static VExpr call_function(VParser *p, const VFunction *function, VExpr receiver,
                           VExpr *args, uint8_t count, bool dispatch_body, const VExpr *metadata) {
    vala_require_runtime(p);
    if (function->entry) cf_die(vala_line(p), "Vala: cannot call the program entry point");
    const VFunction *origin = vala_dispatch_origin(p, function);
    if (!receiver.base_receiver && origin->native_virtual && origin->core == V_NONE) {
        /* Vala exposes some interface implementations as wrapper-less class slots. */
        const VFunction *wrapper = native_interface_wrapper(p, origin);
        if (wrapper) function = wrapper;
        else if (p->unit->records[origin->record].interface && !vala_native_virtual_result_bridge(p, origin))
            cf_die(vala_line(p), "Vala: native interface method has no direct C wrapper");
    }
    if (function->abstract && function->record != V_NO_RECORD &&
        p->unit->records[function->record].dbus_name.len) {
        if (count) cf_die(vala_line(p), "Vala: D-Bus method inputs are unsupported");
        return vala_dbus_call(p, function, receiver);
    }
    if (count < function->count) {
        VExpr borrowed[MAX_CALL_ARGS];
        for (uint8_t i = 0; i < count; i++) {
            borrowed[i] = args[i];
            borrowed[i].owned_reference = false;
        }
        for (; count < function->count; count++) {
            const VParam *param = &p->unit->params[function->params + count];
            if (param->default_null) {
                args[count] = vala_value(VT(V_NULL), vala_int(p, 0));
            } else {
                if (!param->initializer) break;
                const VFunction *thunk = &p->unit->functions[param->default_function];
                args[count] = vala_call_function(p, thunk, vala_value(VT(TY_VOID), V_NONE), borrowed, count);
            }
            borrowed[count] = args[count];
            borrowed[count].owned_reference = false;
        }
    }
    if (count < function->count || (!function->variadic && count != function->count))
        cf_die(vala_line(p), "Vala: '%.*s' expects %u arguments, got %u",
               CF_STR_FMT(function->name), function->count, count);
    if (function->external && function->core != V_NONE &&
        !strcmp(g_cf.externs[function->core].name, "G_TYPE_FROM_INSTANCE")) {
        VExpr instance = vala_rvalue(p, function->receiver ? receiver : args[0]);
        uint16_t klass = vala_load_pointer(p, instance.wire, 0);
        VExpr type = vala_value(function->result, vala_load_pointer(p, klass, 0));
        vala_discard(p, instance);
        return type;
    }
    if (function->native_generic_property) return vala_native_property(p, function, receiver, args);
    if (function->external && function->core != V_NONE && function->receiver && !count &&
        !strcmp(g_cf.externs[function->core].name, "G_OBJECT_GET_CLASS")) {
        uint16_t instance = vala_rvalue(p, receiver).wire;
        VExpr klass = vala_value(function->result, vala_load_pointer(p, instance, 0));
        vala_discard(p, receiver);
        return klass;
    }
    if (function->modifies_receiver &&
        ((receiver.place != V_SLOT && receiver.place != V_MEMORY) || receiver.property ||
         receiver.read_only || receiver.type.unowned))
        cf_die(vala_line(p), "Vala: native pointer update requires an owning variable");
    const VFunction *dispatch = receiver.base_receiver ? function : vala_dispatch_origin(p, function);
    bool native_dispatch = !receiver.base_receiver && dispatch->native_virtual;
    bool delegate_result = vala_delegate_has_target(p, function->result);
    bool native_result_dispatch = native_dispatch && vala_native_virtual_result_bridge(p, dispatch);
    const VFunction *signature = (function->virtual_slot || native_dispatch) && !receiver.base_receiver ?
                                 vala_virtual_signature(p, function) : function;
    if (native_result_dispatch) signature = dispatch;
    bool native_call = function->external || native_result_dispatch;
    const VFunction *parameter_owner = native_result_dispatch ? signature : function;
    bool receiver_last = parameter_owner->receiver_last;
    bool throws = function->error_count || dispatch->error_count;
    for (uint32_t i = 0; i < dispatch->error_count; i++)
        vala_check_error_effect(p, p->unit->error_specs[dispatch->errors + i]);
    if (throws && count == MAX_CALL_ARGS) cf_die(vala_line(p), "Vala: too many call arguments");

    if (function->destroys_receiver) {
        if (receiver.owned_reference || vala_can_retain_class(p, receiver.type)) {
            receiver = vala_own(p, receiver);
        } else {
            if ((receiver.place != V_SLOT && receiver.place != V_MEMORY) || receiver.property ||
                receiver.read_only || receiver.type.unowned)
                cf_die(vala_line(p), "Vala: consuming a compact receiver requires an owning variable");
            receiver = vala_move(p, receiver);
        }
        receiver.owned_reference = false;
    }
    VExpr lowered[MAX_CALL_ARGS];
    VExpr outputs[MAX_CALL_ARGS] = {0};
    uint16_t callbacks[MAX_CALL_ARGS];
    VExpr terminated_arrays[MAX_CALL_ARGS];
    uint8_t terminated_count = 0;
    VDelegateReference native_references[MAX_CALL_ARGS] = {0};
    uint16_t bool_references[MAX_CALL_ARGS] = {0};
    bool omitted_out[MAX_CALL_ARGS] = {0};
    uint8_t callback_count = 0;
    uint8_t used = 0;
    bool indirect = vala_is_struct(p, function->result);
    bool native_record_result = indirect && function->external;
    bool native_delegate_result = delegate_result && native_call;
    uint16_t native_result = V_NONE;
    VExpr result = vala_value(function->result, V_NONE);
    if (indirect) {
        result.temporary_record = true;
        result.wire = vala_stack(p, vala_size(p, result.type), vala_align(p, result.type));
        if (native_record_result) {
            check_native_record(p, function, result.type);
            vala_copy(p, result.wire, V_NONE, vala_size(p, result.type), vala_align(p, result.type));
            result.owned_reference = vala_owns_storage(p, result.type);
        } else {
            lowered[used++] = vala_value(VP(TY_VOID), result.wire);
        }
    } else if (delegate_result && !native_delegate_result) {
        result.length = vala_stack(p, cf_ptr_size(), cf_ptr_size());
        lowered[used++] = vala_value(VP(TY_VOID), result.length);
    }
    VType receiver_type = vala_is_enum(receiver.type) ? receiver.type : VP(TY_VOID);
    if (function->receiver && !receiver_last) {
        uint16_t wire = vala_rvalue(p, receiver).wire;
        if (function->class_method && !receiver.class_receiver)
            wire = vala_load_pointer(p, wire, 0);
        lowered[used++] = vala_value(receiver_type, wire);
    }
    if (metadata) {
        unsigned words = p->unit->records[function->record].type_param_count * V_GENERIC_WORDS;
        memcpy(lowered + used, metadata, words * sizeof(*metadata));
        used += words;
    }
    for (uint8_t i = 0; i < function->count; i++) {
        const VParam *param = &p->unit->params[parameter_owner->params + i];
        const VParam *abi = &p->unit->params[signature->params + i];
        VType type = vala_generic_view(p, param->type, receiver.type);
        if (param->mode == V_OUT && !type.array && args[i].type.base == V_NULL) {
            omitted_out[i] = true;
            lowered[used++] = vala_value(type, args[i].wire);
            if (param->native_delegate_ref) {
                VType pointer = {.base = TY_VOID, .stars = 2};
                lowered[used++] = vala_value(pointer, args[i].wire);
                if (!type.unowned) lowered[used++] = vala_value(pointer, args[i].wire);
            }
            continue;
        }
        check_argument_mode(p, args[i], param);
        VExpr arg = convert_argument(p, &args[i], type);
        if (type.base == V_VA_LIST) {
            if (type.stars || type.array || type.nullable || param->mode != V_IN || function->async)
                cf_die(vala_line(p), "Vala: unsupported va_list parameter ABI");
            if (cf_ir_uses_arm_va_record())
                arg.wire = cf_ir_va_copy(p->core, V_NONE, arg.wire, vala_line(p));
        }
        if (native_call && param->mode == V_IN && vala_is_struct(p, type)) {
            check_native_record(p, function, type);
            uint32_t size = vala_size(p, type), align = vala_align(p, type);
            uint16_t copy = vala_stack(p, size, align);
            /* The native callee borrows the fields of the caller's value copy. */
            vala_copy(p, copy, arg.wire, size, align);
            arg = vala_value(VP(TY_VOID), copy);
        }
        if (param->native_terminated_array) {
            /* An arbitrary Vala array or slice need not have a terminator. */
            VExpr terminated = copy_terminated_array(p, arg, param->owned_array);
            if (!param->owned_array) terminated_arrays[terminated_count++] = terminated;
            arg.wire = terminated.wire;
        } else if (param->owned_array || param->owned_value) {
            if (vala_owns_field(p, type)) arg = vala_own(p, arg);
            args[i].owned_reference = false;
        }
        if (param->native_delegate_ref) {
            VType delegate = type;
            delegate.stars--;
            VDelegateReference *reference = &native_references[i];
            reference->alias = V_NONE;
            if (param->mode == V_REF) {
                reference->type = delegate;
                reference->address = arg.wire;
                reference->alias = vala_delegate_ref_alias(p, native_references, i, delegate, arg.wire);
            }
            reference->storage = vala_native_delegate_reference(p, delegate, arg.wire, param->mode,
                                                                reference->alias, lowered + used);
            used += 3 - delegate.unowned;
            continue;
        }
        if (param->mode == V_OUT) {
            outputs[i] = temporary_output(p, type);
            arg.wire = outputs[i].wire;
            for (unsigned j = 0; j < type.array; j++)
                arg.lengths[j] = vala_array_length_address(p, outputs[i], j);
        }
        if (native_call && vala_native_bool_reference(param)) {
            bool_references[i] = vala_bridge_bool_reference(p, arg.wire, param->mode, true);
            arg = vala_value(VP(TY_I32), bool_references[i]);
        }
        uint8_t length_base = param->native_length_base ? param->native_length_base : TY_I32;
        VType length_type = param->mode == V_IN ? VT(length_base) : VP(length_base);
        VExpr lengths[V_MAX_ARRAY_RANK];
        if (!param->no_length)
            for (unsigned j = 0; j < type.array; j++) {
                VExpr length = vala_value(param->mode == V_IN ? VT(TY_I32) : length_type, arg.lengths[j]);
                lengths[j] = vala_convert(p, length, length_type, false);
            }
        if (param->length_first)
            for (unsigned j = 0; j < type.array; j++)
                lowered[used++] = lengths[j];
        if (param->native_closure) {
            lowered[used++] = vala_native_closure(p, arg);
        } else if (vala_delegate_has_target(p, type)) {
            if (native_call) {
                uint16_t release = vala_native_callback(p, arg, param->callback_scope, lowered + used);
                if (release != V_NONE) callbacks[callback_count++] = release;
                used += 2 + (param->callback_scope == V_CALLBACK_NOTIFIED);
            } else {
                lowered[used++] = vala_value(VP(TY_VOID), arg.wire);
                lowered[used++] = vala_value(VP(TY_VOID), arg.length == V_NONE ? vala_int(p, 0) : arg.length);
            }
        } else if (abi->type.base == V_TYPE_PARAMETER) {
            lowered[used++] = vala_value(VP(TY_VOID), arg.wire);
        } else {
            lowered[used++] = arg;
        }
        if (!param->length_first && !param->no_length)
            for (unsigned j = 0; j < type.array; j++)
                lowered[used++] = lengths[j];
    }
    if (function->receiver && receiver_last)
        lowered[used++] = vala_value(receiver_type, vala_rvalue(p, receiver).wire);
    const VFunction *array_abi = parameter_owner;
    VType length_type = VT(array_abi->native_array_length ? array_abi->native_array_length : TY_I32);
    if (!array_abi->native_array_terminated && !array_abi->native_array_size) {
        for (unsigned i = 0; i < function->result.array; i++) {
            uint16_t address = vala_stack(p, vala_size(p, length_type), vala_align(p, length_type));
            result.lengths[i] = address;
            if (native_call)
                vala_assign(p, (VExpr){.type = length_type, .place = V_MEMORY, .wire = address},
                            vala_value(length_type, vala_int(p, 0)), true);
            lowered[used++] = vala_value(VP(length_type.base), address);
        }
    }
    if (native_record_result) {
        lowered[used++] = vala_value(VP(TY_VOID), result.wire);
    } else if (native_delegate_result) {
        VExpr slots[3];
        native_result = vala_native_delegate_reference(p, result.type, V_NONE, V_OUT, V_NONE, slots);
        lowered[used++] = slots[1];
        if (!result.type.unowned) lowered[used++] = slots[2];
    }
    if (used + count - function->count + throws + (function->local_function && receiver.length != V_NONE) +
        (function->variadic_sentinel != V_SENTINEL_NONE) > MAX_CALL_ARGS)
        cf_die(vala_line(p), "Vala: too many call arguments");
    uint16_t error_address = V_NONE;
    if (throws) {
        VExpr error = vala_error_argument(p);
        error_address = error.wire;
        lowered[used++] = error;
    }
    uint8_t fixed = used;
    if ((native_result_dispatch || native_delegate_result) && signature->abi_count != fixed)
        cf_die(vala_line(p), "Vala: inconsistent native result signature");
    if (signature->external && signature->abi_count == fixed) {
        VExpr original[MAX_CALL_ARGS];
        memcpy(original, lowered, fixed * sizeof(*lowered));
        for (uint8_t i = 0; i < fixed; i++) lowered[i] = original[signature->abi_order[i]];
    }
    bool property_values = function->external && function->core != V_NONE &&
                           !strcmp(g_cf.externs[function->core].name, "g_object_set");
    for (uint8_t i = function->count; i < count; i++) {
        if (function->external && args[i].argument_mode == V_OUT) {
            VType type = args[i].type;
            VType value = type;
            value.stars--;
            if (value.array || vala_delegate_has_target(p, value))
                cf_die(vala_line(p), "Vala: unsupported variadic output type");
            outputs[i] = temporary_output(p, type);
            uint16_t address = outputs[i].wire;
            if (vala_native_bool_reference(&(VParam){.type = type, .mode = V_OUT})) {
                address = bool_references[i] = vala_bridge_bool_reference(p, address, V_OUT, true);
                type = VP(TY_I32);
            }
            lowered[used++] = vala_value(type, address);
        } else if (property_values && args[i].argument_mode == V_IN && vala_is_strv(args[i].type)) {
            VExpr terminated = copy_terminated_array(p, args[i], false);
            terminated_arrays[terminated_count++] = terminated;
            lowered[used++] = vala_value(VP(TY_VOID), terminated.wire);
        } else {
            lowered[used++] = variadic_arg(p, args[i]);
        }
    }
    if (function->variadic_sentinel == V_SENTINEL_NULL)
        lowered[used++] = vala_value(VP(TY_VOID), vala_int(p, 0));
    else if (function->variadic_sentinel == V_SENTINEL_INT)
        lowered[used++] = vala_value(VT(TY_I32), vala_int(p, function->sentinel_value));
    VType abi_result = function->modifies_receiver ? VP(TY_VOID) : indirect ? VT(TY_VOID) :
                       signature->result.base == V_TYPE_PARAMETER ? signature->result : function->result;
    uint8_t op = function->external ? OP_EXTERN_CALL : OP_CORE_CALL;
    uint16_t target = function->core;
    const VFunction *contracts = function;
    if (native_dispatch) {
        if (dispatch->core == V_NONE) {
            uint16_t klass = vala_load_pointer(p, vala_rvalue(p, receiver).wire, 0);
            op = OP_CALL_IND;
            target = p->unit->records[dispatch->record].interface ?
                vala_native_interface_target(p, dispatch, klass) :
                vala_load_pointer(p, klass, (int32_t)vala_native_slot(p, dispatch));
        } else {
            op = OP_EXTERN_CALL;
            target = dispatch->core;
        }
    } else if (receiver.base_receiver && function->native_virtual) {
        if (function->native_required)
            cf_die(vala_line(p), "Vala: cannot call an abstract base method");
        op = OP_CALL_IND;
        target = vala_native_base_target(p, function);
    } else if (function->virtual_slot && !receiver.base_receiver) {
        if (!dispatch_body && dispatch->contract_core) {
            contracts = dispatch;
            target = dispatch->contract_core - 1;
        } else {
            op = OP_CALL_IND;
            target = vala_virtual_target(p, function, vala_rvalue(p, receiver).wire);
        }
    } else if (function->abstract) {
        cf_die(vala_line(p), "Vala: cannot call an abstract base method");
    }
    uint16_t wire = function->local_function ?
        invoke_delegate_abi(p, receiver, abi_result, lowered, used, (VExpr){0}, false) :
        vala_call_abi(p, op, target, abi_result, lowered, used, fixed);
    for (uint8_t i = 0; i < callback_count; i++) vala_box_release(p, callbacks[i]);
    for (uint8_t i = 0; i < terminated_count; i++) vala_discard(p, terminated_arrays[i]);
    for (uint8_t i = 0; i < function->count; i++) {
        if (omitted_out[i]) continue;
        const VParam *param = &p->unit->params[parameter_owner->params + i];
        if (native_call && vala_native_bool_reference(param)) {
            uint16_t destination = param->mode == V_OUT ? outputs[i].wire : args[i].wire;
            vala_write_bool_reference(p, destination, bool_references[i], false);
        }
        if (!param->native_delegate_ref) continue;
        VType type = param->type;
        type.stars--;
        const VDelegateReference *reference = &native_references[i];
        uint32_t skip = cf_new_label(vala_line(p));
        if (reference->alias != V_NONE) vala_branch(p, OP_BRNZ, reference->alias, skip);
        VExpr delegate = vala_adopt_native_delegate(p, type, reference->storage, false);
        if (param->mode == V_OUT) outputs[i] = delegate;
        else vala_assign(p, argument_storage(args[i], type), delegate, false);
        if (reference->alias != V_NONE) vala_branch(p, OP_LABEL, V_NONE, skip);
    }
    for (uint8_t i = function->count; i < count; i++) {
        if (bool_references[i]) vala_write_bool_reference(p, outputs[i].wire, bool_references[i], false);
    }
    if (native_delegate_result) {
        vala_store_pointer(p, native_result, 0, wire);
        result = vala_adopt_native_delegate(p, result.type, native_result, false);
    }
    if (throws) {
        VTemporary returned = {p->temporaries, &result};
        if (result.owned_reference) p->temporaries = &returned;
        vala_check_call_error(p, error_address, receiver, args, count, outputs, count);
        p->temporaries = returned.parent;
    }
    if (native_call) for (uint8_t i = 0; i < function->count; i++) {
        const VParam *param = &p->unit->params[parameter_owner->params + i];
        if (!param->type.array || param->mode == V_IN) continue;
        VType value_type = param->type;
        value_type.stars--;
        VExpr storage = param->mode == V_OUT ? outputs[i] : argument_storage(args[i], value_type);
        vala_validate_native_array(p, vala_rvalue(p, storage));
    }
    if (!function->parameter_default) {
        for (uint8_t i = 0; i < count; i++)
            if (args[i].argument_mode == V_OUT) vala_assign_output(p, args[i], outputs[i]);
    }
    if (op == OP_CORE_CALL && contracts->requires) {
        VUnit *u = p->unit;
        u->contract_calls = vala_grow(u->contract_calls, &u->contract_call_capacity,
                                     sizeof(*u->contract_calls), u->contract_call_count + 1);
        VContractCall *site = &u->contract_calls[u->contract_call_count++];
        VToken token = vala_peek(p);
        *site = (VContractCall){.function = (uint16_t)(contracts - u->functions),
                                .line = token.line, .source = token.source};
        for (uint8_t i = 0; i < used; i++)
            if (vala_contract_value(p, lowered[i].wire, &site->arguments[i]))
                site->known[i / 64] |= UINT64_C(1) << (i % 64);
    }
    if (function->modifies_receiver) {
        VExpr head = vala_value(receiver.type, wire);
        head.owned_reference = true;
        vala_assign(p, receiver, head, true);
        wire = V_NONE;
    }
    if (!indirect && !native_delegate_result) result.wire = wire;
    if (delegate_result && !native_delegate_result) result.length = vala_load_pointer(p, result.length, 0);
    else if (array_abi->native_array_terminated) {
        result.length = vala_terminated_array_length(p, result);
    } else if (array_abi->native_array_size) {
        VExpr size = reference_call(p, array_abi->native_array_size, vala_gtype(),
                                    vala_rvalue(p, receiver).wire, 0);
        result.length = vala_convert(p, size, VT(TY_I32), true).wire;
    } else if (function->result.array) {
        for (unsigned i = 0; i < function->result.array; i++)
            result.lengths[i] = vala_node(p, OP_MEM_LD, FLAG_PURE, mem_kind(length_type),
                                          result.lengths[i], V_NONE, V_NONE, 0);
        if (native_call) vala_validate_native_array(p, result);
    }
    if ((function->external && function->ctor) || function->floating_result) {
        CfStr sink = {0};
        if (vala_is_class(p, result.type)) {
            for (uint16_t id = result.type.base - TY_STRUCT_BASE; id != V_NO_RECORD; id = p->unit->records[id].parent) {
                sink = p->unit->records[id].ref_sink_function;
                if (sink.len) break;
            }
        }
        if (sink.len) {
            char symbol[CF_IDENT_SIZE];
            vala_symbol(p, symbol, sink);
            uint32_t done = cf_new_label(vala_line(p));
            vala_branch(p, OP_BRZ, result.wire, done);
            reference_call(p, symbol, VP(TY_VOID), result.wire, 0);
            vala_branch(p, OP_LABEL, V_NONE, done);
        } else if (function->floating_result) {
            if (!vala_is_gobject(p, result.type))
                cf_die(vala_line(p), "Vala: floating native result requires a reference sink function");
            result = vala_ref_sink(p, result);
        }
    }
    VType projected = vala_generic_view(p, result.type, receiver.type);
    if (abi_result.base == V_TYPE_PARAMETER && !vala_is_pointer(projected))
        result = vala_convert(p, vala_value(VT(TY_I64), result.wire), projected, true);
    result.type = projected;
    result.borrowed_delegate_ref = delegate_result && result.type.unowned;
    result.owned_reference = delegate_result || (indirect && vala_owns_storage(p, result.type)) ||
                             vala_owns_class(p, result.type) || vala_owns_value_box(result.type) ||
                             vala_owns_parameter(result.type) ||
                             (result.type.array && !result.type.unowned) ||
                             ((!dispatch->external || dispatch->error_count || function->native_owned_string ||
                               function->result.base == V_TYPE_PARAMETER) &&
                              vala_owns_string(result.type));
    if (receiver.temporary_receiver && abi_result.base == V_TYPE_PARAMETER && result.type.unowned) {
        /* Secure the borrowed result while the temporary instance is alive. */
        result.type.unowned = false;
        if (vala_owns_storage(p, result.type)) result = vala_own(p, result);
    }
    if (function->receiver || function->local_function) vala_discard(p, receiver);
    for (uint8_t i = 0; i < count; i++) vala_discard(p, args[i]);
    return result;
}

VExpr vala_call_function(VParser *p, const VFunction *function, VExpr receiver,
                         VExpr *args, uint8_t count) {
    return call_function(p, function, receiver, args, count, false, NULL);
}

VExpr vala_dispatch_body(VParser *p, const VFunction *function, VExpr receiver,
                         VExpr *args, uint8_t count) {
    return call_function(p, function, receiver, args, count, true, NULL);
}

static bool same_native_abi(CType a, CType b) {
    if (a.ptr_depth && b.ptr_depth) return true;
    if (a.ptr_depth != b.ptr_depth) return false;
    if (a.base == b.base) return true;
    return (a.base == TY_I32 && b.base == TY_U32) || (a.base == TY_U32 && b.base == TY_I32) ||
           (a.base == TY_I64 && b.base == TY_U64) || (a.base == TY_U64 && b.base == TY_I64);
}

static int native_signature(const char *name, CType result, const CType *types, uint8_t count, bool variadic) {
    for (uint32_t i = 0; i < g_cf.extern_count; i++) {
        const ExternFn *external = &g_cf.externs[i];
        if (strcmp(name, external->name)) continue;
        if (external->num_params != count || external->is_variadic != variadic ||
            !same_native_abi(external->ret_type, result)) return -2;
        for (uint8_t j = 0; j < count; j++) {
            CType type = g_cf.param_types[external->param_offset + j];
            if (!same_native_abi(type, types[j])) return -2;
        }
        return (int)i;
    }
    return -1;
}

bool vala_native_signature_matches(const char *name, CType result, const CType *types, uint8_t count) {
    return native_signature(name, result, types, count, false) != -2;
}

int vala_extern(VParser *p, const char *name, CType result, const CType *types,
                uint8_t count, bool variadic) {
    int existing = native_signature(name, result, types, count, variadic);
    if (existing >= 0) return existing;
    if (existing == -2) cf_die(vala_line(p), "Vala: conflicting ABI for external symbol '%s'", name);
    if (g_cf.extern_count == MAX_EXTERNS) cf_die(vala_line(p), "Vala: too many external symbols");
    int id = (int)g_cf.extern_count++;
    ExternFn *external = &g_cf.externs[id];
    *external = (ExternFn){.ret_type = result, .num_params = count, .is_variadic = variadic,
                           .param_offset = cf_reserve_param_types(count)};
    strcpy(external->name, name);
    if (count) memcpy(g_cf.param_types + external->param_offset, types, count * sizeof(*types));
    return id;
}

void vala_abort_unless(VParser *p, uint16_t condition) {
    uint64_t valid;
    if (vala_contract_value(p, condition, &valid) && valid) return;
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRNZ, condition, done);
    const VBinding abort_fn = {.path = "abort", .symbol = "abort", .result = VT(TY_VOID)};
    vala_call_binding(p, &abort_fn, NULL, 0);
    vala_branch(p, OP_LABEL, V_NONE, done);
}

static void require_binding(VParser *p, const VBinding *binding) {
    vala_require_runtime(p);
    uint32_t libraries = 0;
    if (binding->flags & V_BIND_GLIB) libraries |= CF_RUNTIME_GLIB;
    if (binding->flags & V_BIND_GOBJECT) libraries |= CF_RUNTIME_GOBJECT;
    if (libraries) {
        g_cf.required_libraries |= libraries;
        if (!cf_link_active()) cf_load_runtime_libraries(libraries, vala_line(p));
    }
}

VExpr vala_binding_address(VParser *p, const VBinding *binding) {
    require_binding(p, binding);
    CType types[sizeof(binding->params) / sizeof(*binding->params)];
    for (uint8_t i = 0; i < binding->count; i++) types[i] = vala_abi_type(binding->params[i]);
    int id = vala_extern(p, binding->symbol, vala_abi_type(binding->result), types,
                         binding->count, binding->variadic);
    return vala_value(VP(TY_VOID), vala_node(p, OP_CORE_ADDR, FLAG_PURE, 1, V_NONE, V_NONE, V_NONE, id));
}

VExpr vala_call_binding(VParser *p, const VBinding *binding, VExpr *args, uint8_t count) {
    require_binding(p, binding);
    if (count < binding->count || (!binding->variadic && count != binding->count))
        cf_die(vala_line(p), "Vala: wrong number of arguments to '%s'", binding->path);
    bool out_string = (binding->flags & V_BIND_OUT_STRING) != 0;
    if (out_string && count == MAX_CALL_ARGS)
        cf_die(vala_line(p), "Vala: too many call arguments");
    CType types[sizeof(binding->params) / sizeof(*binding->params) + 1];
    VExpr lowered[MAX_CALL_ARGS];
    VExpr output = {.type = VT(V_STRING), .place = V_MEMORY};
    if (out_string) {
        VType pointer = VP(V_STRING);
        output.wire = vala_stack(p, vala_size(p, output.type), vala_align(p, output.type));
        types[0] = vala_abi_type(pointer);
        lowered[0] = vala_value(pointer, output.wire);
    }
    uint8_t fixed = binding->count + out_string;
    for (uint8_t i = 0; i < binding->count; i++) types[i + out_string] = vala_abi_type(binding->params[i]);
    /* Vala's print discards libc printf's integer result. */
    VType abi_result = out_string || !strcmp(binding->symbol, "printf") ? VT(TY_I32) : binding->result;
    int id = vala_extern(p, binding->symbol, vala_abi_type(abi_result), types,
                         fixed, binding->variadic);
    for (uint8_t i = 0; i < count; i++) {
        if (args[i].argument_mode != V_IN)
            cf_die(vala_line(p), "Vala: '%s' expects value arguments", binding->path);
        lowered[i + out_string] = i < binding->count ?
            convert_argument(p, &args[i], binding->params[i]) : variadic_arg(p, args[i]);
    }
    VType call_result = out_string ? abi_result : binding->result;
    uint16_t wire = vala_call_abi(p, OP_EXTERN_CALL, id, call_result, lowered, count + out_string, fixed);
    for (uint8_t i = 0; i < count; i++) vala_discard(p, args[i]);
    if (out_string) {
        vala_abort_unless(p, vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE,
                                  wire, vala_int(p, 0), V_NONE, 0));
        output = vala_rvalue(p, output);
        output.owned_reference = true;
        return output;
    }
    VExpr value = vala_value(binding->result, wire);
    value.owned_reference = (binding->flags & V_BIND_OWNED_RESULT) != 0;
    return value;
}

uint16_t vala_native_core(VParser *p, const char *name, uint8_t count) {
    if (g_cf.core_count == MAX_CORES) cf_die(vala_line(p), "Vala: too many functions");
    uint16_t id = (uint16_t)g_cf.core_count++;
    IPCore *core = &g_cf.cores[id];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), "__cf_vala_%s_%u", name, id);
    core->is_defined = core->is_static = true;
    core->num_params = count;
    core->param_offset = cf_reserve_param_types(count);
    for (uint8_t i = 0; i < count; i++)
        g_cf.param_types[core->param_offset + i] = vala_abi_type(VP(TY_VOID));
    return id;
}

static VExpr reference_call(VParser *p, const char *symbol, VType result, uint16_t pointer, uint8_t flags) {
    VExpr arg = vala_value(VP(TY_VOID), pointer);
    VBinding binding = {.path = symbol, .symbol = symbol, .result = result,
                        .params = {VP(TY_VOID)}, .count = 1, .flags = flags};
    return vala_call_binding(p, &binding, &arg, 1);
}

VExpr vala_ref_sink(VParser *p, VExpr object) {
    object.wire = reference_call(p, "g_object_ref_sink", VP(TY_VOID), object.wire, 0).wire;
    return object;
}

static VExpr boxed_reference_call(VParser *p, const VRecord *record, const char *symbol,
                                  VType result, uint16_t address) {
    if (!record->type_function)
        cf_die(vala_line(p), "Vala: boxed ownership hooks for '%.*s' require a GType getter",
               CF_STR_FMT(record->name));
    VBinding getter = {.path = record->type_function, .symbol = record->type_function,
                       .result = vala_gtype(), .flags = V_BIND_GOBJECT};
    VBinding binding = {.path = symbol, .symbol = symbol, .result = result,
                        .params = {vala_gtype(), VP(TY_VOID)}, .count = 2, .flags = V_BIND_GOBJECT};
    VExpr type = vala_call_binding(p, &getter, NULL, 0);
    VExpr args[] = {type, vala_value(VP(TY_VOID), address)};
    return vala_call_binding(p, &binding, args, 2);
}

static VExpr foreign_reference(VParser *p, VExpr value, bool retain) {
    uint16_t address = vala_rvalue(p, value).wire;
    if (address != V_NONE && g_cf.nodes[address].op == OP_CONST && !g_cf.consts[g_cf.nodes[address].imm])
        return vala_value(value.type, address);
    VRecord *record = &p->unit->records[value.type.base - TY_STRUCT_BASE];
    char name[CF_IDENT_SIZE];
    const char *symbol = retain ? "g_object_ref" : "g_object_unref";
    bool copied = false;
    bool use_result = retain;
    if (record->compact || (retain ? record->ref_function.len : record->unref_function.len)) {
        CfStr hook;
        if (retain) {
            hook = record->ref_function.len ? record->ref_function : record->dup_function;
            copied = !record->ref_function.len && record->dup_function.len;
            use_result = copied || !record->ref_function_void;
            if (!hook.len) cf_die(vala_line(p), "Vala: use unowned to borrow a compact class");
        } else {
            hook = record->unref_function.len ? record->unref_function : record->free_function;
            if (!hook.len) cf_die(vala_line(p), "Vala: owning external compact classes require a cleanup function");
        }
        vala_symbol(p, name, hook);
        symbol = name;
    }
    VExpr slot;
    if (copied) {
        slot = (VExpr){.type = VP(TY_VOID), .place = V_SLOT, .wire = vala_slot(p, VP(TY_VOID))};
        vala_assign(p, slot, vala_value(slot.type, address), true);
    }
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, address, done);
    VType result_type = use_result ? VP(TY_VOID) : VT(TY_VOID);
    bool boxed = !strcmp(symbol, "g_boxed_copy") || !strcmp(symbol, "g_boxed_free");
    uint8_t flags = (record->collection || record->error_type) ? V_BIND_GLIB :
                    record->gobject ? V_BIND_GOBJECT : 0;
    VExpr result;
    if (boxed) {
        result = boxed_reference_call(p, record, symbol, result_type, address);
    } else if (!retain && !strcmp(symbol, "g_string_free")) {
        VType pointer = VP(TY_VOID);
        VBinding free_string = {.path = symbol, .symbol = symbol, .result = pointer,
                               .params = {pointer, VT(TY_BOOL)}, .count = 2, .flags = V_BIND_GLIB};
        VExpr args[] = {vala_value(pointer, address), vala_value(VT(TY_BOOL), vala_int(p, 1))};
        result = vala_call_binding(p, &free_string, args, 2);
    } else if (record->thread_pool) {
        VType pointer = VP(TY_VOID), boolean = VT(TY_BOOL);
        VBinding free_pool = {.path = symbol, .symbol = symbol, .result = VT(TY_VOID),
                             .params = {pointer, boolean, boolean}, .count = 3, .flags = V_BIND_GLIB};
        VExpr args[] = {vala_value(pointer, address), vala_value(boolean, vala_int(p, 0)),
                        vala_value(boolean, vala_int(p, 1))};
        vala_call_binding(p, &free_pool, args, 3);
    } else {
        result = reference_call(p, symbol, result_type, address, flags);
    }
    if (copied) vala_assign(p, slot, result, true);
    vala_branch(p, OP_LABEL, V_NONE, done);
    return vala_value(value.type, copied ? vala_rvalue(p, slot).wire : address);
}

static void copy_array(VParser *p, VExpr destination, VExpr source);
static void release_array(VParser *p, VExpr array);

VExpr vala_move(VParser *p, VExpr source) {
    VExpr value = vala_rvalue(p, source);
    if (source.type.array && source.place == V_MEMORY) {
        VExpr snapshot = {.type = source.type, .place = V_SLOT, .wire = vala_slot(p, source.type)};
        for (unsigned i = 0; i < source.type.array; i++)
            snapshot.lengths[i] = vala_slot(p, VT(TY_I32));
        vala_assign(p, snapshot, value, true);
        value = vala_rvalue(p, snapshot);
    }
    source.managed_array = false;
    vala_assign(p, source, vala_value(VT(V_NULL), vala_int(p, 0)), true);
    value.owned_reference = true;
    value.managed_string = false;
    return value;
}

static void update_delegate_context(VParser *p, uint16_t context, bool retain, bool borrowed) {
    if (context == V_NONE) return;
    uint32_t done = cf_new_label(vala_line(p));
    uint16_t tag = vala_op(p, OP_AND, context, vala_int(p, V_CONTEXT_BORROWED));
    vala_branch(p, borrowed ? OP_BRZ : OP_BRNZ, tag, done);
    if (retain) vala_box_retain(p, context);
    else vala_box_release(p, context);
    vala_branch(p, OP_LABEL, V_NONE, done);
}

VExpr vala_own(VParser *p, VExpr value) {
    value = vala_rvalue(p, value);
    if (value.owned_reference) {
        if (value.borrowed_delegate_ref && !value.type.unowned && vala_delegate_has_target(p, value.type)) {
            /* A tagged adapter already carries the transferred ref. Acquire an ordinary closure if needed. */
            update_delegate_context(p, value.length, true, false);
            value.borrowed_delegate_ref = false;
        }
        return value;
    }
    if (value.type.base == V_TYPE_PARAMETER) return vala_generic_reference(p, value, true);
    if (vala_owns_value_box(value.type)) {
        VExpr copy = {.type = VP(TY_VOID), .place = V_SLOT, .wire = vala_slot(p, VP(TY_VOID))};
        vala_assign(p, copy, vala_value(copy.type, vala_int(p, 0)), true);
        uint32_t done = cf_new_label(vala_line(p));
        vala_branch(p, OP_BRZ, value.wire, done);
        VType storage = box_storage(value.type);
        uint16_t address = vala_allocate(p, vala_size(p, storage));
        if (vala_is_struct(p, storage))
            copy_record(p, storage, address, value.wire, true);
        else
            vala_copy(p, address, value.wire, vala_size(p, storage), vala_align(p, storage));
        vala_assign(p, copy, vala_value(copy.type, address), true);
        vala_branch(p, OP_LABEL, V_NONE, done);
        value.wire = vala_rvalue(p, copy).wire;
    } else if (vala_is_struct(p, value.type)) {
        uint16_t address = vala_stack(p, vala_size(p, value.type), vala_align(p, value.type));
        copy_record(p, value.type, address, value.wire, true);
        value.wire = address;
        value.temporary_record = true;
    } else if (value.type.array) {
        VType pointer = VP(TY_VOID);
        VExpr storage = {.type = pointer, .place = V_SLOT, .wire = vala_slot(p, pointer)};
        vala_assign(p, storage, vala_value(pointer, vala_int(p, 0)), true);
        uint32_t done = cf_new_label(vala_line(p));
        vala_branch(p, OP_BRZ, value.wire, done);
        VExpr copy = vala_new_array(p, value);
        copy_array(p, copy, value);
        vala_assign(p, storage, vala_value(pointer, copy.wire), false);
        vala_branch(p, OP_LABEL, V_NONE, done);
        value.type.unowned = false;
        value.wire = vala_rvalue(p, storage).wire;
    } else if (vala_types_equal(value.type, VT(V_STRING))) {
        const char *symbol = vala_posix_profile() ? "strdup" : "g_strdup";
        const VBinding strdup_fn = {.path = symbol, .symbol = symbol, .result = VT(V_STRING),
                                    .params = {VT(V_STRING)}, .count = 1,
                                    .flags = vala_posix_profile() ? 0 : V_BIND_GLIB};
        VExpr copy = {.type = value.type, .place = V_SLOT, .wire = vala_slot(p, value.type)};
        vala_assign(p, copy, vala_value(value.type, vala_int(p, 0)), true);
        uint32_t done = cf_new_label(vala_line(p));
        vala_branch(p, OP_BRZ, value.wire, done);
        VExpr duplicate = vala_call_binding(p, &strdup_fn, &value, 1);
        vala_abort_unless(p, duplicate.wire);
        vala_assign(p, copy, duplicate, true);
        vala_branch(p, OP_LABEL, V_NONE, done);
        value = vala_rvalue(p, copy);
    } else if (vala_delegate_has_target(p, value.type)) {
        if (value.type.unowned) update_delegate_context(p, value.length, true, true);
        else vala_box_retain(p, value.length);
        value.borrowed_delegate_ref = value.type.unowned;
    } else if (vala_is_fundamental(p, value.type)) {
        value = vala_fundamental_reference(p, value, true);
    } else if (vala_is_foreign(p, value.type) || vala_is_gobject(p, value.type)) {
        value = foreign_reference(p, value, true);
    } else if (vala_is_compact(p, value.type)) {
        if (value.wire == V_NONE || g_cf.nodes[value.wire].op != OP_CONST ||
            g_cf.consts[g_cf.nodes[value.wire].imm] != 0)
            cf_die(vala_line(p), "Vala: use unowned to borrow a compact class");
    } else {
        if (p->unit->retain_core < 0) p->unit->retain_core = vala_native_core(p, "retain", 1);
        VExpr arg = vala_value(VP(TY_VOID), value.wire);
        vala_call_abi(p, OP_CORE_CALL, p->unit->retain_core, VT(TY_VOID), &arg, 1, 1);
    }
    value.owned_reference = true;
    return value;
}

void vala_discard(VParser *p, VExpr value) {
    if (!value.owned_reference) return;
    if (value.type.base == V_TYPE_PARAMETER) {
        vala_generic_reference(p, value, false);
        return;
    }
    if (value.type.boxed_value) {
        uint16_t address = vala_rvalue(p, value).wire;
        VType storage = vala_box_contents(value.type);
        if (vala_is_struct(p, storage) && vala_owns_storage(p, storage)) {
            uint32_t done = cf_new_label(vala_line(p));
            vala_branch(p, OP_BRZ, address, done);
            clear_record(p, storage, address);
            vala_branch(p, OP_LABEL, V_NONE, done);
        }
        vala_free(p, address);
        return;
    }
    if (vala_is_struct(p, value.type)) {
        clear_record(p, value.type, vala_rvalue(p, value).wire);
        return;
    }
    if (value.type.array) {
        release_array(p, vala_rvalue(p, value));
        return;
    }
    if (vala_types_equal(value.type, VT(V_STRING))) {
        value = vala_value(VP(TY_VOID), vala_rvalue(p, value).wire);
        const char *symbol = vala_posix_profile() ? "free" : "g_free";
        VBinding release = {.path = symbol, .symbol = symbol, .result = VT(TY_VOID),
                            .params = {VP(TY_VOID)}, .count = 1,
                            .flags = vala_posix_profile() ? 0 : V_BIND_GLIB};
        vala_call_binding(p, &release, &value, 1);
        return;
    }
    if (vala_delegate_has_target(p, value.type)) {
        value = vala_rvalue(p, value);
        if (value.borrowed_delegate_ref) update_delegate_context(p, value.length, false, true);
        else vala_box_release(p, value.length);
        return;
    }
    if (vala_is_fundamental(p, value.type)) {
        vala_fundamental_reference(p, value, false);
        return;
    }
    if (vala_is_foreign(p, value.type) || vala_is_gobject(p, value.type)) {
        if (vala_collection_release(p, value)) return;
        foreign_reference(p, value, false);
        return;
    }
    VRecord *record = &p->unit->records[value.type.base - TY_STRUCT_BASE];
    int *release = record->compact ? &record->release_core : &p->unit->release_core;
    if (*release < 0) *release = vala_native_core(p, "release", 1);
    VExpr arg = vala_value(VP(TY_VOID), vala_rvalue(p, value).wire);
    vala_call_abi(p, OP_CORE_CALL, *release, VT(TY_VOID), &arg, 1, 1);
}

static uint16_t allocate(VParser *p, uint16_t bytes) {
    VType size_type = VT(cf_ptr_size() == 4 ? TY_U32 : TY_U64);
    VExpr sizes[] = {vala_value(size_type, vala_int(p, 1)), vala_value(size_type, bytes)};
    VBinding calloc_fn = {.path = "calloc", .symbol = "calloc", .result = VP(TY_VOID),
                          .params = {size_type, size_type}, .count = 2};
    uint16_t address = vala_call_binding(p, &calloc_fn, sizes, 2).wire;
    vala_abort_unless(p, address);
    return address;
}

uint16_t vala_allocate(VParser *p, uint32_t size) {
    return allocate(p, vala_int(p, size));
}

static uint16_t array_bytes(VParser *p, VType type, uint16_t length) {
    uint32_t size = vala_size(p, vala_array_element(type));
    return size == 1 ? length : vala_op(p, OP_MUL, length, vala_int(p, size));
}

static bool array_has_pointer_terminator(VParser *p, VType element) {
    return element.stars || vala_owns_string(element) || vala_is_class(p, element) || vala_owns_value_box(element);
}

VExpr vala_array_item(VParser *p, VExpr array, uint16_t index) {
    VType type = vala_array_element(array.type);
    uint16_t offset = array_bytes(p, array.type, index);
    return (VExpr){.type = type, .place = V_MEMORY, .length = V_NONE,
                   .wire = vala_op(p, OP_ADD, array.wire, offset), .managed_string = vala_owns_string(type),
                   .constant = array.constant, .read_only = array.read_only,
                   .persistent_field = array.persistent_field};
}

uint16_t vala_array_count(VParser *p, VExpr array) {
    uint16_t count = array.length;
    for (unsigned i = 1; i < array.type.array; i++)
        count = vala_op(p, OP_MUL, count, array.lengths[i]);
    return count;
}

uint16_t vala_array_length_address(VParser *p, VExpr storage, unsigned dimension) {
    storage = vala_resolve_box(p, storage);
    return storage.inline_array_length ?
        vala_node(p, OP_ADD_IMM, FLAG_PURE, 0, storage.wire, V_NONE, V_NONE,
                  storage.offset + cf_ptr_size() + dimension * 4) :
        storage.lengths[dimension];
}

static void manage_array_items(VParser *p, VExpr source, VExpr destination) {
    VType integer = VT(TY_I32);
    VType pointer = VP(TY_VOID);
    /* Reload the addresses and bounds on every trip through the loop. */
    VExpr cursor = {.type = integer, .place = V_SLOT, .wire = vala_slot(p, integer)};
    VExpr count = cursor;
    count.wire = vala_slot(p, integer);
    VExpr data = {.type = pointer, .place = V_SLOT, .wire = vala_slot(p, pointer)};
    vala_assign(p, count, vala_value(integer, vala_array_count(p, source)), true);
    vala_assign(p, data, vala_value(pointer, source.wire), true);
    bool copy = destination.wire != V_NONE;
    VExpr output = data;
    if (copy) {
        output.wire = vala_slot(p, pointer);
        vala_assign(p, output, vala_value(pointer, destination.wire), true);
    }
    vala_assign(p, cursor, vala_value(integer, vala_int(p, 0)), true);
    uint32_t loop = cf_new_label(vala_line(p)), done = cf_new_label(vala_line(p));
    vala_branch(p, OP_LABEL, V_NONE, loop);
    uint16_t index = vala_rvalue(p, cursor).wire;
    uint16_t end = vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, index,
                              vala_rvalue(p, count).wire, V_NONE, 0);
    vala_branch(p, OP_BRNZ, end, done);
    source.wire = vala_rvalue(p, data).wire;
    VExpr item = vala_array_item(p, source, index);
    if (copy) {
        destination.wire = vala_rvalue(p, output).wire;
        vala_assign(p, vala_array_item(p, destination, index), item, true);
    } else {
        item.owned_reference = true;
        vala_discard(p, item);
    }
    vala_assign(p, cursor, vala_value(integer, vala_op(p, OP_ADD, index, vala_int(p, 1))), false);
    vala_branch(p, OP_JMP, V_NONE, loop);
    vala_branch(p, OP_LABEL, V_NONE, done);
}

static void release_array(VParser *p, VExpr array) {
    if (vala_owns_storage(p, vala_array_element(array.type)))
        manage_array_items(p, array, vala_value(array.type, V_NONE));
    vala_free(p, array.wire);
}

VExpr vala_new_array(VParser *p, VExpr shape) {
    VType type = shape.type;
    uint16_t length = checked_array_count(p, shape);
    uint16_t bytes = array_bytes(p, type, length);
    uint32_t extra = array_has_pointer_terminator(p, vala_array_element(type)) ? cf_ptr_size() : 1;
    uint16_t max = vala_int(p, cf_ptr_size() == 4 ? UINT32_MAX - extra : INT64_MAX);
    vala_abort_unless(p, vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LS, bytes, max, V_NONE, 0));
    type.unowned = false;
    VExpr result = vala_value(type, allocate(p, vala_op(p, OP_ADD, bytes, vala_int(p, extra))));
    memcpy(result.lengths, shape.lengths, type.array * sizeof(*result.lengths));
    result.owned_reference = true;
    return result;
}

static void copy_array(VParser *p, VExpr destination, VExpr source) {
    if (vala_owns_storage(p, vala_array_element(destination.type))) {
        manage_array_items(p, source, destination);
        return;
    }
    VType size_type = VT(cf_ptr_size() == 4 ? TY_U32 : TY_U64);
    VBinding copy = {.path = "memcpy", .symbol = "memcpy", .result = VP(TY_VOID),
                     .params = {VP(TY_VOID), VP(TY_VOID), size_type}, .count = 3};
    uint16_t count = vala_array_count(p, source);
    VExpr args[] = {vala_value(VP(TY_VOID), destination.wire), vala_value(VP(TY_VOID), source.wire),
                    vala_value(size_type, array_bytes(p, destination.type, count))};
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, count, done);
    vala_call_binding(p, &copy, args, 3);
    vala_branch(p, OP_LABEL, V_NONE, done);
}

static uint16_t resize_array(VParser *p, uint16_t array, uint16_t bytes) {
    VType size = VT(cf_ptr_size() == 4 ? TY_U32 : TY_U64);
    if (cf_ptr_size() == 4)
        vala_abort_unless(p, vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LS, bytes,
                                      vala_int(p, UINT32_MAX), V_NONE, 0));
    VBinding resize = {.path = "realloc", .symbol = "realloc", .result = VP(TY_VOID),
                       .params = {VP(TY_VOID), size}, .count = 2};
    VExpr args[] = {vala_value(VP(TY_VOID), array), vala_value(size, bytes)};
    uint16_t address = vala_call_binding(p, &resize, args, 2).wire;
    vala_abort_unless(p, address);
    return address;
}

uint16_t vala_terminate_owned_array(VParser *p, VExpr array) {
    VType pointer = VP(TY_VOID);
    VExpr output = {.type = pointer, .place = V_SLOT, .wire = vala_slot(p, pointer)};
    vala_assign(p, output, vala_value(pointer, array.wire), true);
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, array.wire, done);
    VType element = vala_array_element(array.type);
    uint16_t count = vala_op(p, OP_ADD, array.length, vala_int(p, 1));
    array.wire = resize_array(p, array.wire, array_bytes(p, array.type, count));
    VExpr last = vala_array_item(p, array, array.length);
    vala_copy(p, last.wire, V_NONE, vala_size(p, element), vala_align(p, element));
    vala_assign(p, output, vala_value(pointer, array.wire), true);
    vala_branch(p, OP_LABEL, V_NONE, done);
    return vala_rvalue(p, output).wire;
}

VExpr vala_append_array(VParser *p, VExpr target, VExpr element) {
    if (target.type.array != 1)
        cf_die(vala_line(p), "Vala: append requires a one-dimensional array");
    if (!target.managed_array || target.read_only ||
        (target.place != V_SLOT && target.place != V_MEMORY))
        cf_die(vala_line(p), "Vala: array append requires an owning array variable");
    VType type = vala_array_element(target.type);
    element = vala_convert(p, element, type, false);
    if (vala_is_struct(p, type)) element = vala_own(p, element);
    VExpr value = vala_rvalue(p, target);
    vala_abort_unless(p, vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, value.length,
                                  vala_int(p, INT32_MAX), V_NONE, 0));
    uint16_t length = vala_op(p, OP_ADD, value.length, vala_int(p, 1));
    uint16_t bytes = array_bytes(p, target.type, length);
    bool terminated = array_has_pointer_terminator(p, type);
    if (terminated) bytes = vala_op(p, OP_ADD, bytes, vala_int(p, cf_ptr_size()));
    uint16_t address = resize_array(p, value.wire, bytes);
    VExpr result = vala_value(target.type, address);
    result.length = length;
    result.owned_reference = true;
    vala_assign(p, vala_array_item(p, result, value.length), element, true);
    if (terminated) {
        VExpr terminator = vala_array_item(p, result, length);
        vala_store_pointer(p, terminator.wire, 0, vala_int(p, 0));
    }
    /* realloc consumed the previous storage. */
    vala_assign(p, target, result, true);
    return vala_rvalue(p, target);
}

void vala_free(VParser *p, uint16_t pointer) {
    VExpr arg = vala_value(VP(TY_VOID), pointer);
    VBinding free_fn = {.path = "free", .symbol = "free", .result = VT(TY_VOID),
                        .params = {VP(TY_VOID)}, .count = 1};
    vala_call_binding(p, &free_fn, &arg, 1);
}

uint16_t vala_context_new(VParser *p, uint32_t size, uint16_t destroy) {
    uint16_t address = vala_allocate(p, V_CONTEXT_PAYLOAD + size);
    vala_node(p, OP_MEM_ST, 0, MEM_U32, address, V_NONE, vala_int(p, 1), 0);
    if (destroy != V_NONE) vala_store_pointer(p, address, 8, vala_core_pointer(p, destroy));
    return address;
}

uint16_t vala_closure_context(VParser *p, uint32_t size, uint16_t destroy, uint16_t entry) {
    uint16_t address = vala_context_new(p, size + V_CLOSURE_PAYLOAD - V_CONTEXT_PAYLOAD, destroy);
    if (entry != V_NONE) vala_store_pointer(p, address, V_CLOSURE_ENTRY, entry);
    return address;
}

VExpr vala_box_place(VType type, uint16_t address) {
    return (VExpr){.type = type, .place = V_MEMORY, .offset = V_CONTEXT_PAYLOAD, .boxed = true,
                   .managed_string = vala_owns_string(type), .managed_array = type.array && !type.unowned,
                   .inline_array_length = type.array != 0, .length = V_NONE, .wire = address};
}

static VExpr box_context(VParser *p, VType type, uint16_t entry) {
    uint8_t offset = entry == V_NONE ? V_CONTEXT_PAYLOAD : V_CLOSURE_PAYLOAD;
    uint16_t destroy = V_NONE;
    if (vala_owns_field(p, type)) {
        VUnit *u = p->unit;
        size_t i = 0;
        while (i < u->box_cleanup_count &&
               (u->box_cleanups[i].offset != offset || !vala_types_equal(u->box_cleanups[i].type, type) ||
                u->box_cleanups[i].type.unowned != type.unowned))
            i++;
        if (i == u->box_cleanup_count) {
            u->box_cleanups = vala_grow(u->box_cleanups, &u->box_cleanup_capacity,
                                       sizeof(*u->box_cleanups), i + 1);
            u->box_cleanups[i] = (VBoxCleanup){type, vala_native_core(p, "box_cleanup", 1), offset};
            u->box_cleanup_count++;
        }
        destroy = u->box_cleanups[i].core;
    }
    uint32_t size = vala_field_size(p, type);
    uint16_t address = entry == V_NONE ? vala_context_new(p, size, destroy)
                                      : vala_closure_context(p, size, destroy, entry);
    VExpr value = vala_box_place(type, address);
    value.offset = offset;
    return value;
}

VExpr vala_box(VParser *p, VType type) { return box_context(p, type, V_NONE); }

static uint16_t change_context_count(VParser *p, uint16_t pointer, int delta) {
    if (g_cf.target_arch == ARCH_ARM64 && !(g_cf.cli_flags & CLI_VERILOG)) {
        uint16_t old = vala_node(p, OP_ATOMIC_RMW, 0, MEM_U32, pointer, vala_int(p, delta),
                                 V_NONE, ATOMIC_ACQ_REL | (ATOMIC_RMW_ADD << ATOMIC_ORDER_BITS));
        return vala_op(p, OP_ADD, old, vala_int(p, delta));
    }
    if (!vala_posix_profile()) {
        const char *name = delta > 0 ? "g_atomic_int_inc" : "g_atomic_int_dec_and_test";
        VBinding binding = {.path = name, .symbol = name, .result = delta > 0 ? VT(TY_VOID) : VT(TY_BOOL),
                            .params = {VP(TY_VOID)}, .count = 1, .flags = V_BIND_GLIB};
        VExpr arg = vala_value(VP(TY_VOID), pointer);
        VExpr result = vala_call_binding(p, &binding, &arg, 1);
        return delta > 0 ? V_NONE : vala_op(p, OP_LNOT, result.wire, V_NONE);
    }
    uint16_t count = vala_node(p, OP_MEM_LD, FLAG_PURE, MEM_U32, pointer, V_NONE, V_NONE, 0);
    count = vala_op(p, OP_ADD, count, vala_int(p, delta));
    vala_node(p, OP_MEM_ST, 0, MEM_U32, pointer, V_NONE, count, 0);
    return count;
}

uint16_t vala_untag_context(VParser *p, uint16_t context) {
    return vala_op(p, OP_AND, context, vala_int(p, ~(int64_t)V_CONTEXT_BORROWED));
}

void vala_box_retain(VParser *p, uint16_t pointer) {
    if (pointer == V_NONE) return;
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, pointer, done);
    change_context_count(p, vala_untag_context(p, pointer), 1);
    vala_branch(p, OP_LABEL, V_NONE, done);
}

uint16_t vala_context_destroy(VParser *p) {
    if (p->unit->closure_release_core < 0)
        p->unit->closure_release_core = vala_native_core(p, "closure_release", 1);
    return (uint16_t)p->unit->closure_release_core;
}

void vala_box_release(VParser *p, uint16_t pointer) {
    if (pointer == V_NONE) return;
    VExpr arg = vala_value(VP(TY_VOID), pointer);
    vala_call_abi(p, OP_CORE_CALL, vala_context_destroy(p), VT(TY_VOID), &arg, 1, 1);
}

static void emit_closure_release(VParser *p, int id) {
    IPCore *core = p->core = &g_cf.cores[id];
    core->start_node = g_cf.node_count;
    uint16_t context = vala_read_parameter(p, VP(TY_VOID));
    uint32_t free_context = cf_new_label(vala_line(p));
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, context, done);
    context = vala_untag_context(p, context);
    vala_branch(p, OP_BRNZ, change_context_count(p, context, -1), done);
    uint16_t destroy = vala_load_pointer(p, context, 8);
    vala_branch(p, OP_BRZ, destroy, free_context);
    VExpr argument = vala_value(VP(TY_VOID), context);
    vala_call_abi(p, OP_CALL_IND, destroy, VT(TY_VOID), &argument, 1, 1);
    vala_branch(p, OP_LABEL, V_NONE, free_context);
    vala_free(p, context);
    vala_branch(p, OP_LABEL, V_NONE, done);
    vala_node(p, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
    core->end_node = g_cf.node_count;
}

uint32_t vala_class_header(void) { return 8 + cf_ptr_size(); }

VExpr vala_base_construct(VParser *p, VType type, uint16_t address, CfStr name,
                          VExpr *args, uint8_t count, VType instance, const uint16_t *metadata) {
    uint16_t record_id = type.base - TY_STRUCT_BASE;
    const VRecord *record = &p->unit->records[record_id];
    if (record->foreign) {
        if (name.len || count) cf_die(vala_line(p), "Vala: imported base constructors cannot take arguments");
        return vala_new_gobject_metadata(p, instance, address, NULL, 0, metadata);
    }
    VFunction *ctor = vala_function(p, record_id, (CfStr){0}, name, true);
    if (ctor) {
        if (record->type_param_count) {
            VExpr parent_metadata[V_MAX_GENERIC_PARAMS * V_GENERIC_WORDS];
            vala_generic_arguments(p, type, parent_metadata);
            return call_function(p, ctor, vala_value(type, address), args, count, false, parent_metadata);
        }
        VType receiver = ctor->class_constructor ? VP(TY_VOID) : type;
        return vala_call_function(p, ctor, vala_value(receiver, address), args, count);
    }
    if (name.len || count) cf_die(vala_line(p), "Vala: no matching base constructor");
    if (record->parent != V_NO_RECORD) {
        VType parent = vala_parent_type(p, type);
        if (!record->type_param_count)
            return vala_base_construct(p, parent, address, name, args, count, instance, metadata);
        VExpr parent_metadata[V_MAX_GENERIC_PARAMS * V_GENERIC_WORDS];
        uint16_t wires[V_MAX_GENERIC_PARAMS * V_GENERIC_WORDS];
        vala_generic_arguments(p, type, parent_metadata);
        for (unsigned i = 0; i < record->type_param_count * V_GENERIC_WORDS; i++) wires[i] = parent_metadata[i].wire;
        VExpr value = vala_base_construct(p, parent, address, name, args, count, type, wires);
        vala_store_generic_metadata(p, record_id, value.wire, wires);
        return value;
    }
    return vala_allocate_class(p, type, address);
}

VExpr vala_construct(VParser *p, uint16_t record_id, const VFunction *constructor,
                     VExpr *args, uint8_t count) {
    return vala_construct_typed(p, vala_record_type(p, record_id), constructor, args, count, NULL);
}

VExpr vala_construct_typed(VParser *p, VType type, const VFunction *constructor,
                           VExpr *args, uint8_t count, const VExpr *metadata) {
    uint16_t record_id = type.base - TY_STRUCT_BASE;
    VRecord *record = &p->unit->records[record_id];
    if (record->interface) cf_die(vala_line(p), "Vala: cannot instantiate an interface");
    if (record->abstract) cf_die(vala_line(p), "Vala: cannot instantiate an abstract class");
    if (record->native_gvalue) return vala_construct_gvalue(p, type, args, count);
    if (record->native_weakref) return vala_construct_weakref(p, type, args, count);
    VExpr value = vala_value(type, V_NONE);
    if (record->foreign) {
        if (record->type_param_count) {
            if (!type.generic || !constructor)
                cf_die(vala_line(p), "Vala: this imported class requires a constructor and type arguments");
            VExpr arguments[V_MAX_GENERIC_PARAMS * V_GENERIC_WORDS];
            vala_generic_arguments(p, type, arguments);
            value = call_function(p, constructor, value, args, count, false, arguments);
            value.type = type;
            return value;
        }
        if (!constructor && record->gobject && !count && record->parent == V_NO_RECORD)
            return vala_new_gobject(p, type);
        if (!constructor) cf_die(vala_line(p), "Vala: no constructor for this imported class");
        return vala_call_function(p, constructor, vala_value(VT(TY_VOID), V_NONE), args, count);
    }
    if (record->gobject) {
        uint16_t actual = vala_typeof(p, type).wire;
        if (record->type_param_count) {
            VExpr inferred[V_MAX_GENERIC_PARAMS * V_GENERIC_WORDS];
            if (!metadata) {
                if (!type.generic) cf_die(vala_line(p), "Vala: a generic constructor requires type arguments");
                vala_generic_arguments(p, type, inferred);
                metadata = inferred;
            }
            if (constructor) {
                value = call_function(p, constructor, vala_value(type, actual), args, count, false, metadata);
                value.type = type;
                return value;
            }
            if (count) cf_die(vala_line(p), "Vala: default constructor takes no arguments");
            uint16_t wires[V_MAX_GENERIC_PARAMS * V_GENERIC_WORDS];
            for (unsigned i = 0; i < record->type_param_count * V_GENERIC_WORDS; i++) wires[i] = metadata[i].wire;
            const uint16_t *previous = p->constructor_generics;
            if (!type.generic) p->constructor_generics = wires;
            value = vala_base_construct(p, vala_parent_type(p, type), actual, (CfStr){0}, NULL, 0, type, wires);
            p->constructor_generics = previous;
            vala_store_generic_metadata(p, record_id, value.wire, wires);
            value.type = type;
            return value;
        }
        value = vala_base_construct(p, type, actual, constructor ? constructor->name : (CfStr){0},
                                    args, count, type, NULL);
        value.type = type;
        return value;
    }
    if (record->is_class) {
        if (!record->allocator) record->allocator = vala_native_core(p, "allocate_class", 0) + 1;
        if (!constructor && record->parent == V_NO_RECORD && !count) {
            value.wire = vala_call_abi(p, OP_CORE_CALL, record->allocator - 1, type, NULL, 0, 0);
            value.owned_reference = true;
            return value;
        }
        uint16_t allocator = vala_core_pointer(p, record->allocator - 1);
        value = vala_base_construct(p, type, allocator,
                                    constructor ? constructor->name : (CfStr){0}, args, count, type, NULL);
        value.type = type;
        return value;
    }
    value.temporary_record = true;
    value.wire = vala_stack(p, record->size, record->align);
    copy_record(p, type, value.wire, V_NONE, true);
    vala_initialize_fields(p, record_id, value.wire);
    value.owned_reference = record->managed_fields;
    if (constructor) {
        VTemporary temporary = {p->temporaries, &value};
        if (value.owned_reference) p->temporaries = &temporary;
        VExpr receiver = value;
        receiver.owned_reference = false;
        vala_call_function(p, constructor, receiver, args, count);
        p->temporaries = temporary.parent;
    }
    else if (count) cf_die(vala_line(p), "Vala: default constructor takes no arguments");
    return value;
}

VExpr vala_allocate_class(VParser *p, VType type, uint16_t allocator) {
    VExpr value = vala_value(type, vala_call_abi(p, OP_CALL_IND, allocator, type, NULL, 0, 0));
    value.owned_reference = true;
    return value;
}

void vala_emit_class_allocators(VParser *p) {
    /* Field initializers can introduce another allocator during this pass. */
    bool progress;
    do {
        progress = false;
        for (uint16_t id = 0; id < p->unit->record_count; id++) {
            VRecord *record = &p->unit->records[id];
            if (!record->allocator) continue;
            IPCore *core = &g_cf.cores[record->allocator - 1];
            if (vala_core_lowered(p, core)) continue;
            p->core = core;
            p->record = id;
            p->space = record->space;
            p->pos = record->declaration;
            p->function = NULL;
            p->local_count = 0;
            core->ret_type = vala_abi_type(VP(TY_VOID));
            core->start_node = g_cf.node_count;
            VType type = VT(TY_STRUCT_BASE + id);
            uint16_t address;
            if (record->fundamental) {
                address = vala_new_fundamental(p, type).wire;
            } else {
                vala_run_static_init(p, id);
                address = vala_allocate(p, record->size);
                if (!record->compact) {
                    vala_node(p, OP_MEM_ST, 0, MEM_I64, address, V_NONE, vala_int(p, 1), 0);
                    if (record->release_core < 0) record->release_core = vala_native_core(p, "finalize", 1);
                    vala_store_pointer(p, address, 8, vala_class_table(p, id));
                }
                vala_initialize_fields(p, id, address);
            }
            vala_node(p, OP_RET, 0, 0, address, V_NONE, V_NONE, 0);
            core->end_node = g_cf.node_count;
            core->local_mem_bytes = (core->local_mem_bytes + 15u) & ~15u;
            progress = true;
        }
    } while (progress);
}

static void emit_reference_helper(VParser *p, int id, bool retain) {
    IPCore *core = &g_cf.cores[id];
    p->core = core;
    core->start_node = g_cf.node_count;
    uint16_t address = vala_read_parameter(p, VP(TY_VOID));
    uint32_t end = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, address, end);
    uint16_t refs = cf_ir_update_refcount(address, 0, retain, UINT32_MAX);
    if (!retain) {
        vala_branch(p, OP_BRNZ, refs, end);
        /* Destructors can call methods on the still-live instance. */
        vala_node(p, OP_MEM_ST, 0, MEM_I64, address, V_NONE, vala_int(p, 1), 0);
        uint16_t table = vala_load_pointer(p, address, 8);
        uint16_t finalize = vala_load_pointer(p, table, 0);
        VExpr arg = vala_value(VP(TY_VOID), address);
        vala_call_abi(p, OP_CALL_IND, finalize, VT(TY_VOID), &arg, 1, 1);
    }
    vala_branch(p, OP_LABEL, V_NONE, end);
    vala_node(p, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
    core->end_node = g_cf.node_count;
}

void vala_cleanup_fields(VParser *p, uint16_t record_id, uint16_t address) {
    const VRecord *record = &p->unit->records[record_id];
    VExpr receiver = vala_value(VP(TY_VOID), address);
    if (record->destructor) {
        const VFunction *destructor = &p->unit->functions[record->destructor - 1];
        vala_call_abi(p, OP_CORE_CALL, destructor->core, VT(TY_VOID), &receiver, 1, 1);
    }
    for (uint32_t i = 0; i < record->field_count; i++) {
        VField *field = &p->unit->fields[record->first_field + i];
        if (field->static_member || field->class_member) continue;
        if (field->locked && (record->gobject || record->fundamental))
            vala_mutex_call(p, vala_field_mutex(p, field, address), "g_rec_mutex_clear");
        if (!field->storage) continue;
        if (!vala_owns_field(p, field->type)) continue;
        VExpr value = vala_field_storage(p, field, address);
        value.owned_reference = true;
        vala_discard(p, value);
    }
}

static void emit_finalizer(VParser *p, const VRecord *record) {
    IPCore *core = &g_cf.cores[record->release_core];
    p->core = core;
    core->start_node = g_cf.node_count;
    uint16_t address = vala_read_parameter(p, VP(TY_VOID));
    uint32_t end = cf_new_label(vala_line(p));
    if (record->compact) vala_branch(p, OP_BRZ, address, end);
    for (;;) {
        vala_cleanup_fields(p, (uint16_t)(record - p->unit->records), address);
        if (record->parent == V_NO_RECORD) break;
        record = &p->unit->records[record->parent];
    }
    vala_free(p, address);
    if (record->compact) vala_branch(p, OP_LABEL, V_NONE, end);
    vala_node(p, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
    core->end_node = g_cf.node_count;
}

static bool emit_struct_helpers(VParser *p, uint16_t id) {
    const VRecord *record = &p->unit->records[id];
    bool emitted = false;
    for (unsigned i = 0; i < 3; i++) {
        uint16_t helper = i < 2 ? record->struct_copy[i] : record->struct_clear;
        if (!helper || vala_core_lowered(p, &g_cf.cores[helper - 1])) continue;
        IPCore *core = p->core = &g_cf.cores[helper - 1];
        core->start_node = g_cf.node_count;
        uint16_t destination = vala_read_parameter(p, VP(TY_VOID));
        if (i < 2) {
            uint16_t source = vala_read_parameter(p, VP(TY_VOID));
            if (record->native_gvalue) vala_copy_gvalue(p, destination, source, i != 0);
            else if (record->native_weakref) vala_copy_weakref(p, destination, source, i != 0);
            else copy_record_fields(p, record, destination, source, i != 0);
        } else if (record->native_gvalue) {
            vala_clear_gvalue(p, destination);
        } else if (record->native_weakref) {
            vala_clear_weakref(p, destination);
        } else {
            vala_cleanup_fields(p, id, destination);
        }
        vala_node(p, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
        core->end_node = g_cf.node_count;
        core->local_mem_bytes = (core->local_mem_bytes + 15u) & ~15u;
        emitted = true;
    }
    return emitted;
}

void vala_emit_reference_helpers(VParser *p) {
    /* Releasing a record can discover a dependency on another record's release core. */
    bool progress;
    do {
        progress = false;
        for (uint16_t i = 0; i < p->unit->record_count; i++) {
            VRecord *record = &p->unit->records[i];
            if (record->managed_fields) progress |= emit_struct_helpers(p, i);
            if (record->release_core < 0 || vala_core_lowered(p, &g_cf.cores[record->release_core])) continue;
            emit_finalizer(p, record);
            progress = true;
        }
    } while (progress);
    if (p->unit->closure_release_core >= 0) emit_closure_release(p, p->unit->closure_release_core);
    if (p->unit->retain_core >= 0) emit_reference_helper(p, p->unit->retain_core, true);
    if (p->unit->release_core >= 0) emit_reference_helper(p, p->unit->release_core, false);
}
