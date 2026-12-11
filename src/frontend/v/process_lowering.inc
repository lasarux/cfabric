static const VField exit_callback_field = {.type = VT_POINTER, .offset = 8};

static VValue exit_callback_list(VParser *p) {
    return (VValue){.type = VT_POINTER, .wire = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0,
                                                  WIRE_NONE, WIRE_NONE, WIRE_NONE, p->exit_callbacks_offset)};
}

static VValue register_exit_callback(VParser *p, int at) {
    VType params[1];
    params[0] = callback_tag(VT_VOID, params, 0, (VParameterMask){0}, false, at);
    VValue args[MAX_CALL_ARGS];
    parse_args(p, params, 0, 1, (VParameterMask){0}, false, args);
    if (g_cf.main_core_id < 0 && !p->tests) {
        cf_die(at, "V: at_exit requires a V application or test entry point");
    }
    if (p->exit_callbacks_offset == UINT32_MAX)
        p->exit_callbacks_offset = reserve_global_storage(VT_POINTER, 16, at);
    VValue result = new_result(p, result_tag(VT_VOID, at));
    VValue zero = constant(p, VT_ERROR, 0);
    VValue failure = message_error(p, string_constant(p, "at_exit failed"), constant(p, VT_INT, 1), at);
    store_field(p, result, &result_error_field, failure);
    uint32_t done = label(p);
    branch(p, OP_BRZ, args[0].wire, done);
    VValue size = constant(p, VT_USIZE, 16);
    VValue node = native_call(p, "malloc", VT_POINTER, &size, 1, 1);
    branch(p, OP_BRZ, node.wire, done);
    VValue list = exit_callback_list(p), lock = record_at(p, list, VT_POINTER, 8);
    store_field(p, node, &exit_callback_field, args[0]);
    lock_word(p, lock);
    store_field(p, node, &allocation_link, load_field(p, list, &allocation_link));
    store_field(p, list, &allocation_link, node);
    unlock_word(p, lock);
    store_field(p, result, &result_error_field, zero);
    mark(p, done);
    return result;
}

static void run_exit_callbacks(VParser *p) {
    if (p->exit_callbacks_offset == UINT32_MAX) return;
    VValue list = exit_callback_list(p), lock = record_at(p, list, VT_POINTER, 8);
    uint32_t next = label(p), done = label(p);
    mark(p, next);
    lock_word(p, lock);
    VValue node = load_field(p, list, &allocation_link);
    branch(p, OP_BRZ, node.wire, done);
    store_field(p, list, &allocation_link, load_field(p, node, &allocation_link));
    unlock_word(p, lock);
    VValue callback = load_field(p, node, &exit_callback_field);
    native_call(p, "free", VT_VOID, &node, 1, 1);
    invoke_v_callback(p, callback, VT_VOID, NULL, 0);
    jump(p, next);
    mark(p, done);
    unlock_word(p, lock);
}

static void exit_program(VParser *p, VValue status) {
    if (p->exit_core < 0) {
        if (g_cf.core_count == MAX_CORES) cf_die(line(p), "V: too many functions for process exit");
        p->exit_core = (int)g_cf.core_count++;
        functions[p->exit_core] = (VFunction){0};
        IPCore *core = &g_cf.cores[p->exit_core];
        cf_reset_core(core);
        strcpy(core->name, ".Lcf_v_exit");
        core->is_static = true;
        core->ret_type = abi_type(VT_VOID);
        core->num_params = 1;
        core->param_offset = cf_reserve_param_types(1);
        g_cf.param_types[core->param_offset] = abi_type(VT_INT);
    }
    call(p, OP_CORE_CALL, p->exit_core, VT_VOID, &status, 1, 1);
}

static void failure_exit(VParser *p, const char *prefix, VValue detail) {
    if (p->failure_core < 0) {
        if (g_cf.core_count == MAX_CORES) cf_die(line(p), "V: too many functions for failure reporting");
        p->failure_core = (int)g_cf.core_count++;
        functions[p->failure_core] = (VFunction){0};
        IPCore *core = &g_cf.cores[p->failure_core];
        cf_reset_core(core);
        strcpy(core->name, ".Lcf_v_failure");
        core->is_static = true;
        core->no_inline = true;
        core->ret_type = abi_type(VT_VOID);
        core->num_params = 2;
        core->param_offset = cf_reserve_param_types(2);
        g_cf.param_types[core->param_offset] = abi_type(VT_STRING);
        g_cf.param_types[core->param_offset + 1] = abi_type(VT_STRING);
    }
    VValue args[] = {string_constant(p, prefix), detail};
    call(p, OP_CORE_CALL, p->failure_core, VT_VOID, args, 2, 2);
}

static void write_stderr(VParser *p, VValue text) {
    bool windows = cf_target_windows();
    VValue size = native_call(p, "strlen", TY_U64, &text, 1, 1);
    if (windows) size.type = TY_U32;
    text.type = VT_POINTER;
    VValue args[] = {constant(p, VT_INT, 2), text, size};
    native_call(p, windows ? "_write" : "write", windows ? VT_INT : VT_I64, args, 3, 3);
}

static VValue allocation_failure(VParser *p) {
    const VType params[] = {VT_STRING, VT_INT};
    VValue args[MAX_CALL_ARGS];
    parse_args(p, params, 0, 2, (VParameterMask){0}, false, args);
    enum { DETAILS_SIZE = 24 };
    VValue details = stack_value(p, VT_STRING, reserve_stack(p, DETAILS_SIZE, 1));
    VValue format_args[] = {
        details, constant(p, VT_USIZE, DETAILS_SIZE), string_constant(p, "(%d)\n"), args[1],
    };
    native_call(p, "snprintf", VT_INT, format_args, 4, 3);
    write_stderr(p, args[0]);
    write_stderr(p, details);
    failure_exit(p, "V panic: ", string_constant(p, "memory allocation failure"));
    return terminating_call(p, (VValue){.type = VT_VOID, .wire = WIRE_NONE});
}

static void lower_program_failure(VParser *p) {
    if (p->failure_core < 0) return;
    p->core = &g_cf.cores[p->failure_core];
    p->core->start_node = g_cf.node_count;
    uint16_t prefix_slot = typed_slot(p, VT_STRING), detail_slot = typed_slot(p, VT_STRING);
    write_stderr(p, read_slot(p, VT_STRING, prefix_slot));
    write_stderr(p, read_slot(p, VT_STRING, detail_slot));
    write_stderr(p, string_constant(p, "\n"));
    exit_program(p, constant(p, VT_INT, 1));
    emit(p, OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
}

static void lower_program_exit(VParser *p) {
    if (p->exit_core < 0) return;
    p->core = &g_cf.cores[p->exit_core];
    p->core->start_node = g_cf.node_count;
    uint16_t status = typed_slot(p, VT_INT);
    run_exit_callbacks(p);
    VValue value = read_slot(p, VT_INT, status);
    native_call(p, "exit", VT_VOID, &value, 1, 1);
    emit(p, OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    p->core->end_node = g_cf.node_count;
    p->core->is_defined = true;
}
