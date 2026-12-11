/* Hosted ARM64 and x86-64 use user addresses below bit 63. Native C
 * function pointers keep their ABI representation. A V closure sets the
 * high bit and points at application storage whose first word is code. */
static const VField closure_code = {.type = VT_POINTER};

static VValue callback_is_closure(VParser *p, VValue callback) {
    callback.type = VT_I64;
    return compare(p, CC_LT, callback, constant(p, VT_I64, 0));
}

static VValue foreign_callback_value(VParser *p, VValue callback) {
    if (g_cf.nodes[callback.wire].op == OP_CORE_ADDR) return callback;
    VValue captured = callback_is_closure(p, callback);
    uint16_t plain = op(p, OP_LNOT, captured.wire, WIRE_NONE);
    guard_or_panic(p, plain, "a capturing V function cannot cross the C callback ABI");
    return callback;
}

static VValue invoke_v_callback(VParser *p, VValue callback, VType type, const VValue *args, uint8_t count) {
    uint16_t valid = compare(p, CC_NE, callback, constant(p, VT_POINTER, 0)).wire;
    guard_or_panic(p, valid, "cannot call a nil function");
    if (native_parameter_count(type, count, line(p)) == MAX_CALL_ARGS)
        return invoke(p, OP_CALL_IND, callback.wire, type, args, count);

    uint32_t captured = label(p), done = label(p);
    uint16_t result = type ? typed_slot(p, type) : WIRE_NONE;
    branch(p, OP_BRNZ, callback_is_closure(p, callback).wire, captured);
    VValue plain = invoke(p, OP_CALL_IND, callback.wire, type, args, count);
    if (result != WIRE_NONE) write_slot(p, result, plain);
    jump(p, done);
    mark(p, captured);
    VValue mask = constant(p, VT_I64, INT64_MAX);
    VValue context = {.type = VT_POINTER, .wire = op(p, OP_AND, callback.wire, mask.wire)};
    VValue code = load_field(p, context, &closure_code);
    VValue closed = invoke_with_context(p, OP_CALL_IND, code.wire, type, args, count, context);
    if (result != WIRE_NONE) write_slot(p, result, closed);
    mark(p, done);
    return result != WIRE_NONE ? read_slot(p, type, result) : (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static uint32_t read_closure_captures(VParser *p, uint32_t start) {
    uint32_t size = 8; /* Code pointer at offset zero. */
    if (!take(p, '[')) return size;
    while (!take(p, ']')) {
        bool mutable = take(p, V_MUT);
        VToken name = expect(p, V_NAME, "a captured variable name");
        int local = find_local(p, name.text);
        if (local < 0) cf_die(name.line, "V: unknown capture '%.*s'", CF_STR_FMT(name.text));
        if (mutable && !p->locals[local].mutable)
            cf_die(name.line, "V: cannot capture immutable '%.*s' as mutable", CF_STR_FMT(name.text));
        for (size_t i = start; i < closure_captures.count; i++)
            if (cf_str_eq(name.text, closure_captures.data[i].name))
                cf_die(name.line, "V: duplicate closure capture '%.*s'", CF_STR_FMT(name.text));
        VType type = p->locals[local].type;
        bool binding = mutable && array_type(type) && !array_of(type).length;
        bool borrowed_record = mutable && p->locals[local].borrowed_record && record_of(type)->heap;
        size = (size + 7u) & ~7u;
        uint32_t bytes = binding ? V_ARRAY_HEADER :
            record_type(type) && !borrowed_record ? record_of(type)->size : cf_type_size(abi_type(type));
        if (bytes > INT32_MAX - size - 7u) cf_die(name.line, "V: closure storage is too large");
        if (closure_captures.count == UINT32_MAX) cf_die(name.line, "V: too many closure captures");
        VField *data = cf_vec_reserve(closure_captures.data, &closure_captures.capacity,
                                     closure_captures.count + 1, sizeof(*data));
        if (!data) cf_die(name.line, "V: cannot allocate closure captures");
        closure_captures.data = data;
        data[closure_captures.count++] = (VField){.name = name.text, .type = type, .offset = size,
            .mutable = mutable, .array_binding = binding, .borrowed_record = borrowed_record};
        size += bytes;
        if (!take(p, ',') && kind(p) != ']') cf_die(line(p), "V: expected ',' or ']' after closure capture");
    }
    return size;
}

static VValue capture_closure(VParser *p, const VFunction *function, VValue code, int at) {
    if (!function->capture_count) return code;
    VValue size = constant(p, VT_USIZE, function->capture_size);
    VValue context = allocate_application(p, size, "closures", at);
    store_field(p, context, &closure_code, code);
    for (uint16_t i = 0; i < function->capture_count; i++) {
        const VField *capture = &closure_captures.data[function->capture_start + i];
        VValue value = local_value(p, find_local(p, capture->name));
        if (capture->borrowed_record) {
            value.type = VT_POINTER;
            store_field(p, context, &(VField){.type = VT_POINTER, .offset = capture->offset}, value);
            continue;
        }
        if (borrows_array(value.type)) {
            VValue owner = application_allocations(p, at);
            value = transfer_array_value(p, value, owner);
            if (capture->array_binding) {
                store_array_binding(p, record_at(p, context, capture->type, capture->offset), value, owner);
                continue;
            }
        }
        store_field(p, context, capture, value);
    }
    VValue tag = constant(p, VT_I64, INT64_MIN);
    return (VValue){.type = code.type, .wire = op(p, OP_OR, context.wire, tag.wire)};
}

static void bind_closure_captures(VParser *p, const VFunction *function) {
    if (!function->capture_count) return;
    VValue context = read_slot(p, VT_POINTER, typed_slot(p, VT_POINTER));
    for (uint16_t i = 0; i < function->capture_count; i++) {
        const VField *capture = &closure_captures.data[function->capture_start + i];
        VToken name = {capture->name, V_NAME, line(p)};
        uint16_t local = add_local(p, name, capture->type, capture->mutable);
        VValue storage = record_at(p, context, VT_POINTER, capture->offset);
        if (capture->borrowed_record) storage = load_field(p, storage, &closure_code);
        write_slot(p, local, storage);
        VLocal *binding = &p->locals[local];
        binding->addressable_record = record_type(capture->type);
        binding->borrowed_record = capture->borrowed_record;
        binding->stable_record = binding->addressable_record;
        binding->array_binding = capture->array_binding;
        binding->element_ref = !binding->addressable_record && !binding->array_binding;
    }
}
