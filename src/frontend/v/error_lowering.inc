enum { V_ERROR_HEADER = 40 };
static const VField error_code_field = {.type = VT_INT, .offset = 4};
static const VField error_message_field = {.type = VT_STRING, .offset = 16};
static const VField error_message_method = {.type = VT_POINTER, .offset = 24};
static const VField error_code_method = {.type = VT_POINTER, .offset = 32};

static VValue static_error(VParser *p, VType tag, int32_t code, const char *text, uint32_t size, int at) {
    uint32_t offset = reserve_global_storage(VT_POINTER, V_ERROR_HEADER + size, at);
    uint8_t *data = g_cf.data_arena + offset;
    memcpy(data, &tag, sizeof(tag));
    memcpy(data + error_code_field.offset, &code, sizeof(code));
    cf_record_global_initializer((GlobalInit){offset, MEM_I32, INIT_VALUE, 0, tag});
    if (code) cf_record_global_initializer((GlobalInit){offset + error_code_field.offset,
                                                        MEM_I32, INIT_VALUE, 0, code});
    if (text) {
        memcpy(data + V_ERROR_HEADER, text, size);
        for (uint32_t i = 0; i < size;) {
            uint32_t width = size - i >= 8 ? 8 : 1;
            int64_t bits = 0;
            memcpy(&bits, text + i, width);
            if (bits) cf_record_global_initializer((GlobalInit){offset + V_ERROR_HEADER + i,
                                                                width == 8 ? MEM_I64 : MEM_U8, INIT_VALUE, 0, bits});
            i += width;
        }
    }
    return (VValue){.type = VT_ERROR, .wire = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0,
                                                  WIRE_NONE, WIRE_NONE, WIRE_NONE, offset)};
}

static VValue new_error(VParser *p, VType tag, VValue data, VValue message, VValue code,
                        VValue msg_fn, VValue code_fn, int at) {
    VValue error = allocate_application(p, constant(p, VT_USIZE, V_ERROR_HEADER), "error values", at);
    error.type = VT_ERROR;
    store_field(p, error, &sum_tag_field, constant(p, VT_INT, tag));
    store_field(p, error, &interface_data_field, data);
    store_field(p, error, &error_message_field, message);
    store_field(p, error, &error_code_field, code);
    store_field(p, error, &error_message_method, msg_fn);
    store_field(p, error, &error_code_method, code_fn);
    return error;
}

static VValue message_error(VParser *p, VValue message, VValue code, int at) {
    const Node *literal = &g_cf.nodes[message.wire], *number = &g_cf.nodes[code.wire];
    if (literal->op == OP_STR_ADDR && number->op == OP_CONST) {
        const char *text = g_cf.str_pool + literal->imm;
        return static_error(p, VT_ERROR, (int32_t)g_cf.consts[number->imm], text, (uint32_t)strlen(text) + 1, at);
    }
    VValue nil = constant(p, VT_POINTER, 0);
    return new_error(p, VT_ERROR, nil, message, code, nil, nil, at);
}

static bool error_method(const VParser *p, VType type, CfStr name, VType result,
                         bool inherited, int *id) {
    *id = find_function(p, record_of(type)->module, name, type);
    if (*id < 0) return inherited;
    const VFunction *function = &functions[*id];
    return function->result == result && function->param_count == 1 && !function->variadic &&
           !function->inactive && !function->unsafe_call && !has_mutable_parameters(function->mutable_params);
}

static bool empty_error_record(VType type) {
    const VRecord *record = record_of(type);
    for (uint32_t i = 0; i < record->field_count; i++) {
        const VField *field = &record->fields[i];
        if (!field->embedded || !record_type(field->type) || !empty_error_record(field->type)) return false;
    }
    return true;
}

static VValue pack_record_error(VParser *p, VValue value, int at) {
    VType tag = interface_tag(value.type);
    if (!record_type(tag)) return (VValue){0};
    bool inherited = embeds_error(tag);
    int msg, code;
    if (!error_method(p, tag, CF_STR_LIT("msg"), VT_STRING, inherited, &msg) ||
        !error_method(p, tag, CF_STR_LIT("code"), VT_INT, inherited, &code)) return (VValue){0};
    if (record_type(value.type)) {
        if (msg < 0 && code < 0 && empty_error_record(tag))
            return static_error(p, tag, 0, NULL, record_of(tag)->size, at);
        if (borrows_array(value.type))
            value = transfer_array_value(p, value, application_allocations(p, at));
        VValue storage = allocate_application(p, constant(p, VT_USIZE, record_of(tag)->size), "error values", at);
        copy_record(p, record_at(p, storage, tag, 0), value);
        value = storage;
    } else {
        value.type = VT_POINTER;
    }
    VValue msg_fn = msg < 0 ? constant(p, VT_POINTER, 0) : (VValue){.type = VT_POINTER,
        .wire = emit(p, OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, msg)};
    VValue code_fn = code < 0 ? constant(p, VT_POINTER, 0) : (VValue){.type = VT_POINTER,
        .wire = emit(p, OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, code)};
    return new_error(p, tag, value, string_constant(p, ""), constant(p, VT_INT, 0), msg_fn, code_fn, at);
}

static VValue error_inline_data(VParser *p, VValue error, VValue data) {
    VValue address = record_at(p, error, data.type, V_ERROR_HEADER);
    data.wire = emit(p, OP_MUX, FLAG_PURE, 0, data.wire, address.wire, data.wire, 0);
    return data;
}

static VValue error_value(VParser *p, VValue error, bool message) {
    VType type = message ? VT_STRING : VT_INT;
    VValue empty = message ? string_constant(p, "") : constant(p, VT_INT, 0);
    uint16_t result = typed_slot(p, type);
    uint32_t done = label(p);
    write_slot(p, result, empty);
    branch(p, OP_BRZ, error.wire, done);
    VValue fallback = load_field(p, error, message ? &error_message_field : &error_code_field);
    if (message) fallback = error_inline_data(p, error, fallback);
    write_slot(p, result, fallback);
    VValue callable = load_field(p, error, message ? &error_message_method : &error_code_method);
    branch(p, OP_BRZ, callable.wire, done);
    VValue data = load_field(p, error, &interface_data_field);
    write_slot(p, result, invoke(p, OP_CALL_IND, callable.wire, type, &data, 1));
    mark(p, done);
    return read_slot(p, type, result);
}

static VValue error_tag(VParser *p, VValue error) {
    uint16_t tag = typed_slot(p, VT_INT);
    uint32_t done = label(p);
    write_slot(p, tag, constant(p, VT_INT, 0));
    branch(p, OP_BRZ, error.wire, done);
    write_slot(p, tag, load_field(p, error, &sum_tag_field));
    mark(p, done);
    return read_slot(p, VT_INT, tag);
}
