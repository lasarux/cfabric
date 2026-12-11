typedef struct {
    uint16_t callee, thunk;
} VSpawnEntry;

static CF_VEC(VSpawnEntry) spawn_entries;

static VValue active_workers(VParser *p) {
    return (VValue){.type = VT_POINTER,
        .wire = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p->workers_offset)};
}

static void count_worker(VParser *p, int delta) {
    VValue address = active_workers(p), change = constant(p, VT_INT, delta);
    emit(p, OP_ATOMIC_RMW, 0, MEM_U32, address.wire, change.wire, WIRE_NONE,
         ATOMIC_ACQ_REL | (ATOMIC_RMW_ADD << ATOMIC_ORDER_BITS));
}

static uint16_t spawn_entry(int callee, int at) {
    for (size_t i = 0; i < spawn_entries.count; i++)
        if (spawn_entries.data[i].callee == callee) return spawn_entries.data[i].thunk;
    if (g_cf.core_count == MAX_CORES) cf_die(at, "V: too many functions for spawn");
    VSpawnEntry *data = cf_vec_reserve(spawn_entries.data, &spawn_entries.capacity,
                                      spawn_entries.count + 1, sizeof(*data));
    if (!data) cf_die(at, "V: cannot collect spawn entry points");
    spawn_entries.data = data;
    uint16_t thunk = (uint16_t)g_cf.core_count++;
    data[spawn_entries.count++] = (VSpawnEntry){.callee = (uint16_t)callee, .thunk = thunk};
    functions[thunk] = (VFunction){0};
    IPCore *core = &g_cf.cores[thunk];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), ".Lcf_v_spawn_%u", thunk);
    core->is_static = true;
    core->ret_type = abi_type(VT_POINTER);
    core->num_params = 1;
    core->param_offset = cf_reserve_param_types(1);
    g_cf.param_types[core->param_offset] = abi_type(VT_POINTER);
    return thunk;
}

static bool spawn_value_type(VType type) {
    type = underlying(type);
    if (channel_type(type) || enum_type(type) || c_abi_scalar(type) || type == VT_STRING) return true;
    if (!record_type(type)) return false;
    const VRecord *record = record_of(type);
    if (record->is_sum || record->is_union || record->is_interface || record->is_map ||
        record->module == V_C_NAMESPACE || record->has_array) return false;
    for (uint32_t i = 0; i < record->field_count; i++)
        if (!spawn_value_type(record->fields[i].type)) return false;
    return true;
}

static uint32_t spawn_value_size(VType type) {
    return record_type(type) ? (record_of(type)->size + 7u) & ~7u : 8;
}

static void store_spawn_value(VParser *p, VValue base, const VField *field, VValue value, int at) {
    if (record_type(value.type)) {
        const VRecord *record = record_of(value.type);
        VValue output = record_at(p, base, value.type, field->offset);
        for (uint32_t i = 0; i < record->field_count; i++) {
            const VField *member = &record->fields[i];
            store_spawn_value(p, output, member, load_field(p, value, member), at);
        }
        return;
    }
    if (underlying(value.type) == VT_STRING) value = clone_string(p, value, at);
    store_field(p, base, field, value);
}

static void spawn_statement(VParser *p, int at) {
    if ((g_cf.target_os != CF_OS_DARWIN && g_cf.target_os != CF_OS_LINUX) || g_cf.main_core_id < 0)
        cf_die(at, "V: spawn requires a macOS or Linux V application or test entry point");
    VToken name = expect(p, V_NAME, "a function to spawn");
    uint16_t module = current_module(p);
    const VFile *file = &p->program->files[p->file];
    if (take(p, '.')) {
        int imported = v_find_import(file, name.text, false);
        if (imported < 0) cf_die(at, "V: spawn requires a named function");
        module = (uint16_t)imported;
        name = expect(p, V_NAME, "an imported function to spawn");
    } else if (find_function(p, module, name.text, VT_VOID) < 0) {
        int imported = v_find_import(file, name.text, true);
        if (imported >= 0) module = (uint16_t)imported;
    }
    int id = find_function(p, module, name.text, VT_VOID);
    if (id < 0 || id == g_cf.main_core_id)
        cf_die(at, "V: unknown spawn function '%.*s'", CF_STR_FMT(name.text));
    const VFunction *function = &functions[id];
    if (module != current_module(p) && !function->public)
        cf_die(at, "V: function '%.*s' is private", CF_STR_FMT(name.text));
    if (function->result != VT_VOID || function->variadic || has_mutable_parameters(function->mutable_params))
        cf_die(at, "V: spawn requires a void function without mutable or variadic parameters");
    if (function->unsafe_call && !p->unsafe) cf_die(at, "V: spawning an unsafe function requires unsafe");
    report_deprecation(p, function, at);
    uint8_t count = function->param_count;
    uint32_t size = 0;
    for (uint8_t i = 0; i < count; i++) {
        VType type = function->params[i];
        if (!spawn_value_type(type))
            cf_die(at, "V: cannot pass a value of type '%s' to spawn", type_name(type));
        uint32_t bytes = spawn_value_size(type);
        if (bytes > INT32_MAX - size) cf_die(at, "V: spawn arguments are too large");
        size += bytes;
    }
    expect(p, '(', "'(' after spawn function name");
    uint32_t first_arg = g_cf.node_count;
    VValue args[MAX_CALL_ARGS];
    parse_call_arguments(p, function->params, 0, count, function->mutable_params, false, args, function);
    if (function->inactive) {
        g_cf.node_count = first_arg;
        return;
    }
    if (p->workers_offset == UINT32_MAX) p->workers_offset = reserve_global_storage(VT_INT, 4, at);
    VValue nil = constant(p, VT_POINTER, 0), context = nil;
    if (count) {
        context = allocate_bytes(p, constant(p, VT_USIZE, size), "cannot allocate V spawn arguments");
        uint32_t offset = 0;
        for (uint8_t i = 0; i < count; i++) {
            VType type = function->params[i];
            store_spawn_value(p, context, &(VField){.type = type, .offset = offset}, args[i], at);
            offset += spawn_value_size(type);
        }
    }
    uint16_t thunk = spawn_entry(id, at);
    VValue entry = {.type = VT_POINTER,
        .wire = emit(p, OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, thunk)};
    VValue handle = stack_value(p, VT_POINTER, reserve_stack(p, 8, 8));
    VValue create_args[] = {handle, nil, entry, context};
    count_worker(p, 1);
    VValue status = native_call(p, "pthread_create", VT_INT, create_args, 4, 4);
    VValue ok = compare(p, CC_EQ, status, constant(p, VT_INT, 0));
    guard_or_panic(p, ok.wire, "cannot create V worker thread");
    VValue thread = load_field(p, handle, &(VField){.type = VT_POINTER});
    status = native_call(p, "pthread_detach", VT_INT, &thread, 1, 1);
    ok = compare(p, CC_EQ, status, constant(p, VT_INT, 0));
    guard_or_panic(p, ok.wire, "cannot detach V worker thread");
}

static void lower_spawn_entry(VParser *p, VSpawnEntry entry) {
    const VFunction *function = &functions[entry.callee];
    p->core = &g_cf.cores[entry.thunk];
    p->core->start_node = g_cf.node_count;
    VValue context = read_slot(p, VT_POINTER, typed_slot(p, VT_POINTER));
    VValue args[MAX_CALL_ARGS];
    uint32_t offset = 0;
    for (uint8_t i = 0; i < function->param_count; i++) {
        VType type = function->params[i];
        args[i] = load_field(p, context, &(VField){.type = type, .offset = offset});
        offset += spawn_value_size(type);
    }
    invoke(p, OP_CORE_CALL, entry.callee, VT_VOID, args, function->param_count);
    if (function->param_count) native_call(p, "free", VT_VOID, &context, 1, 1);
    count_worker(p, -1);
    VValue nil = constant(p, VT_POINTER, 0);
    emit(p, OP_RET, 0, 0, nil.wire, WIRE_NONE, WIRE_NONE, 0);
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
}
