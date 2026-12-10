#include "vala.h"
#include "pkgconfig/pkgconfig.h"
#include <stdlib.h>

enum {
    ASYNC_STATE = 0, ASYNC_TICKET = 4, ASYNC_VALUE = 8,
    ASYNC_ERROR = ASYNC_VALUE + 8 + V_MAX_ARRAY_RANK * 4,
    ASYNC_WAITING = ASYNC_ERROR + 8, ASYNC_PARAMS = ASYNC_WAITING + 8,
};

static bool checked_async(void) {
    return (g_cf.cli_flags & CLI_CHECKED_VIEWS) != 0;
}

static unsigned async_parameters_offset(void) {
    return ASYNC_PARAMS + (checked_async() ? cf_ptr_size() : 0);
}

static VExpr pointer(uint16_t wire) { return vala_value(VP(TY_VOID), wire); }

static VExpr native(VParser *p, const char *name, VType type, VExpr *args, uint8_t count) {
    VBinding binding = {.path = name, .symbol = name, .result = type, .count = count,
                        .flags = V_BIND_GOBJECT};
    for (uint8_t i = 0; i < count; i++) binding.params[i] = args[i].type;
    return vala_call_binding(p, &binding, args, count);
}

static void check_async_thread(VParser *p, uint16_t frame) {
    VExpr current = native(p, "g_thread_self", VP(TY_VOID), NULL, 0);
    uint16_t owner = vala_load_pointer(p, frame, ASYNC_PARAMS);
    uint16_t same = vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, current.wire, owner, V_NONE, 0);
    vala_abort_unless(p, same);
}

static VExpr frame_value(VType type, uint16_t frame, uint32_t offset) {
    return (VExpr){.type = type, .place = V_MEMORY, .wire = frame, .offset = (int32_t)offset,
                   .managed_string = vala_owns_string(type),
                   .managed_array = type.array && !type.unowned, .inline_array_length = type.array != 0};
}

static bool async_owns(VParser *p, VType type) {
    return vala_owns_field(p, type);
}

static bool async_type(VParser *p, VType type) {
    return !type.array && !vala_is_delegate(type) && !vala_is_struct(p, type);
}

static void core_signature(uint16_t id, const char *symbol, CType result, const CType *types,
                           uint8_t count, bool private) {
    IPCore *core = &g_cf.cores[id];
    if (symbol != core->name) strcpy(core->name, symbol);
    core->is_static = private;
    core->ret_type = result;
    core->num_params = count;
    core->param_offset = cf_reserve_param_types(count);
    memcpy(g_cf.param_types + core->param_offset, types, count * sizeof(*types));
}

void vala_define_async(VParser *p, VFunction *fn, const CType *types, const double *positions,
                       uint8_t count, const char *symbol, CfStr finish_name) {
    if (vala_posix_profile() || !cf_pkg_config_has(g_cf.packages, "gio-2.0"))
        cf_die(vala_line(p), "Vala: async requires the GObject profile and --pkg gio-2.0");
    bool array_result = !fn->external && fn->result.array;
    if (fn->variadic || fn->receiver_last || fn->modifies_receiver || fn->destroys_receiver ||
        (!array_result && !async_type(p, fn->result)))
        cf_die(vala_line(p), "Vala: unsupported async signature");
    for (uint8_t i = 0; i < fn->count; i++) {
        const VParam *param = &p->unit->params[fn->params + i];
        if (param->mode == V_OUT) {
            VType output = param->type;
            output.stars--;
            if (!async_type(p, output)) cf_die(vala_line(p), "Vala: unsupported async output type");
            fn->async_outputs++;
            continue;
        }
        bool aggregate = param->type.array || vala_is_delegate(param->type);
        bool borrowed_compact = vala_is_compact(p, param->type) && !vala_can_retain_class(p, param->type);
        if (param->mode != V_IN || fn->async_outputs || (!async_type(p, param->type) && !aggregate) ||
            (!fn->external && param->type.unowned && !borrowed_compact &&
             (vala_is_class(p, param->type) || param->type.base == V_STRING || param->type.boxed_value)))
            cf_die(vala_line(p), "Vala: unsupported async parameter");
    }
    const CType pointer_type = vala_abi_type(VP(TY_VOID));
    const CType void_type = vala_abi_type(VT(TY_VOID));
    const CType error_type = {.base = TY_VOID, .ptr_depth = 2};
    CType begin[MAX_CALL_ARGS];
    uint8_t input = count - (fn->error_count != 0) - fn->async_outputs;
    if (input > MAX_CALL_ARGS - 2) cf_die(vala_line(p), "Vala: too many async parameters");
    if (input) memcpy(begin, types, input * sizeof(*types));
    if (fn->external) vala_native_parameter_order(fn, begin, positions, input);
    begin[input++] = pointer_type;
    begin[input++] = pointer_type;
    CType finish[MAX_CALL_ARGS];
    uint8_t outputs = 0;
    if (fn->receiver) finish[outputs++] = pointer_type;
    finish[outputs++] = pointer_type;
    if (outputs + fn->async_outputs + fn->result.array + !!fn->error_count > MAX_CALL_ARGS)
        cf_die(vala_line(p), "Vala: too many async finish parameters");
    for (uint8_t i = fn->count - fn->async_outputs; i < fn->count; i++)
        finish[outputs++] = vala_abi_type(p->unit->params[fn->params + i].type);
    for (unsigned i = 0; i < fn->result.array; i++) finish[outputs++] = vala_abi_type(VP(TY_I32));
    if (fn->error_count) finish[outputs++] = error_type;
    char name[CF_IDENT_SIZE];
    if (finish_name.len) {
        vala_symbol(p, name, finish_name);
    } else {
        size_t length = strlen(symbol);
        if (length >= 6 && !strcmp(symbol + length - 6, "_async")) length -= 6;
        int written = snprintf(name, sizeof(name), "%.*s_finish", (int)length, symbol);
        if (written < 0 || (size_t)written >= sizeof(name))
            cf_die(vala_line(p), "Vala: async finish symbol is too long");
    }
    if (fn->external) {
        fn->core = (uint16_t)vala_extern(p, symbol, void_type, begin, input, false);
        fn->async_finish = (uint16_t)vala_extern(p, name, vala_abi_type(fn->result), finish, outputs, false);
    } else {
        bool private = g_cf.cores[fn->core].is_static;
        core_signature(fn->core, symbol, void_type, begin, input, private);
        fn->async_finish = vala_native_core(p, "async_finish", 0);
        core_signature(fn->async_finish, name, vala_abi_type(fn->result), finish, outputs, private);
        g_cf.cores[fn->async_finish].is_defined = !fn->abstract;
        fn->async_resume = fn->abstract ? V_NONE : vala_native_core(p, "async_resume", 3);
        fn->async_continue = V_NONE;
    }
}

VExpr vala_async_local(VParser *p, VType type) {
    uint32_t align = vala_align(p, type), size = vala_field_size(p, type);
    uint32_t offset = (p->async->size + align - 1) & ~(align - 1);
    if (offset > INT32_MAX - size) cf_die(vala_line(p), "Vala: async frame is too large");
    p->async->size = offset + size;
    return frame_value(type, p->async->frame, offset);
}

VExpr vala_async_box(VParser *p, VType type) {
    VExpr slot = vala_async_local(p, VP(TY_VOID));
    VExpr box = vala_box(p, type);
    vala_store_pointer(p, slot.wire, slot.offset, box.wire);
    box.wire = slot.wire;
    box.box_frame_offset = slot.offset;
    return box;
}

VExpr vala_async_parameter(VParser *p, VType type) {
    return vala_async_local(p, type);
}

static VExpr task_frame(VParser *p, uint16_t task) {
    return native(p, "g_task_get_task_data", VP(TY_VOID), (VExpr[]){pointer(task)}, 1);
}

static VExpr finish_value(VParser *p, uint16_t address) {
    return frame_value(p->function->result, address, ASYNC_VALUE);
}

void vala_async_enter(VParser *p, VAsyncState *state) {
    p->async = state;
    state->source = vala_read_parameter(p, VP(TY_VOID));
    state->result = vala_read_parameter(p, VP(TY_VOID));
    state->task = vala_read_parameter(p, VP(TY_VOID));
    state->frame = task_frame(p, state->task).wire;
    state->size = async_parameters_offset();
    p->self = V_NONE;
    p->result = V_NONE;
    p->error_out = V_NONE;
    if (p->function->receiver) {
        if (!p->unit->records[p->function->record].gobject)
            cf_die(vala_line(p), "Vala: async instance methods require a GObject receiver");
        p->self = native(p, "g_task_get_source_object", VP(TY_VOID),
                         (VExpr[]){pointer(state->task)}, 1).wire;
    }
    if (p->function->error_count)
        p->error_out = vala_node(p, OP_ADD_IMM, FLAG_PURE, 0, state->frame, V_NONE, V_NONE, ASYNC_ERROR);
    state->first = cf_new_label(vala_line(p));
    /* Keep the source control flow until definite assignment has run. */
    state->body_start = g_cf.node_count;
    vala_branch(p, OP_LABEL, V_NONE, state->first);
}

static void async_output_storage(VParser *p, const VFunction *fn, uint16_t frame, VExpr *outputs) {
    if (!fn->async_outputs) return;
    uint16_t saved_frame = p->async->frame;
    uint32_t saved_size = p->async->size;
    p->async->frame = frame;
    p->async->size = async_parameters_offset();
    uint8_t output = 0;
    for (uint8_t i = 0; i < fn->count; i++) {
        const VParam *param = &p->unit->params[fn->params + i];
        VType type = param->type;
        if (param->mode == V_OUT) {
            type.stars--;
            outputs[output++] = vala_async_parameter(p, type);
        } else {
            (void)vala_async_parameter(p, type);
        }
    }
    p->async->frame = saved_frame;
    p->async->size = saved_size;
}

static void emit_begin(VParser *p, const VFunction *fn, uint32_t size) {
    IPCore *core = p->core = &g_cf.cores[fn->core];
    core->start_node = g_cf.node_count;
    uint16_t self = fn->receiver ? vala_read_parameter(p, VP(TY_VOID)) : V_NONE;
    VExpr args[MAX_CALL_ARGS];
    uint8_t inputs = fn->count - fn->async_outputs;
    for (uint8_t i = 0; i < inputs; i++) {
        const VParam *param = &p->unit->params[fn->params + i];
        VType type = param->type;
        args[i] = vala_value(type, vala_read_parameter(p, type));
        args[i].owned_reference = param->owned_value || param->owned_array;
        for (unsigned j = 0; j < type.array; j++) args[i].lengths[j] = vala_read_parameter(p, VT(TY_I32));
        if (vala_delegate_has_target(p, type)) args[i].length = vala_read_parameter(p, VP(TY_VOID));
    }
    uint16_t callback = vala_read_parameter(p, VP(TY_VOID));
    uint16_t data = vala_read_parameter(p, VP(TY_VOID));
    VExpr nil = pointer(vala_int(p, 0));
    VExpr source = self == V_NONE ? nil : pointer(self);
    VExpr task = native(p, "g_task_new", VP(TY_VOID),
                        (VExpr[]){source, nil, pointer(callback), pointer(data)}, 4);
    VExpr tag = pointer(vala_core_pointer(p, fn->core));
    native(p, "g_task_set_source_tag", VT(TY_VOID), (VExpr[]){task, tag}, 2);

    VAsyncState *state = p->async;
    state->frame = vala_allocate(p, size);
    state->size = async_parameters_offset();
    for (uint8_t i = 0; i < inputs; i++) {
        VExpr target = vala_async_parameter(p, args[i].type);
        vala_assign(p, target, args[i], true);
    }
    uint16_t destroy = vala_native_core(p, "async_frame_destroy", 1);
    native(p, "g_task_set_task_data", VT(TY_VOID),
           (VExpr[]){task, pointer(state->frame), pointer(vala_core_pointer(p, destroy))}, 3);
    bool checked = checked_async();
    VExpr context;
    if (checked) {
        context = native(p, "g_task_get_context", VP(TY_VOID), &task, 1);
        native(p, "g_main_context_ref", VP(TY_VOID), &context, 1);
        VExpr acquired = native(p, "g_main_context_acquire", VT(TY_BOOL), &context, 1);
        vala_abort_unless(p, acquired.wire);
        VExpr thread = native(p, "g_thread_self", VP(TY_VOID), NULL, 0);
        VExpr owner = native(p, "g_thread_ref", VP(TY_VOID), &thread, 1);
        vala_store_pointer(p, state->frame, ASYNC_PARAMS, owner.wire);
    }
    vala_call_abi(p, OP_CORE_CALL, fn->async_resume, VT(TY_VOID), (VExpr[]){source, nil, task}, 3, 3);
    if (checked) {
        native(p, "g_main_context_release", VT(TY_VOID), &context, 1);
        native(p, "g_main_context_unref", VT(TY_VOID), &context, 1);
    }
    vala_node(p, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
    core->end_node = g_cf.node_count;

    core = p->core = &g_cf.cores[destroy];
    core->start_node = g_cf.node_count;
    uint16_t frame = vala_read_parameter(p, VP(TY_VOID));
    if (checked) check_async_thread(p, frame);
    if (async_owns(p, fn->result)) {
        VExpr result = finish_value(p, frame);
        result.owned_reference = true;
        vala_discard(p, result);
    }
    VExpr outputs[MAX_CALL_ARGS];
    async_output_storage(p, fn, frame, outputs);
    for (uint8_t i = 0; i < fn->async_outputs; i++) {
        outputs[i].owned_reference = async_owns(p, outputs[i].type);
        vala_discard(p, outputs[i]);
    }
    if (checked) {
        VExpr owner = pointer(vala_load_pointer(p, frame, ASYNC_PARAMS));
        native(p, "g_thread_unref", VT(TY_VOID), &owner, 1);
    }
    vala_free(p, frame);
    vala_node(p, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
    core->end_node = g_cf.node_count;
}

static void emit_finish(VParser *p, const VFunction *fn) {
    IPCore *core = p->core = &g_cf.cores[fn->async_finish];
    core->start_node = g_cf.node_count;
    VExpr source = pointer(fn->receiver ? vala_read_parameter(p, VP(TY_VOID)) : vala_int(p, 0));
    VExpr task = pointer(vala_read_parameter(p, VP(TY_VOID)));
    uint16_t addresses[MAX_CALL_ARGS], lengths[V_MAX_ARRAY_RANK];
    for (uint8_t i = 0; i < fn->async_outputs; i++) addresses[i] = vala_read_parameter(p, VP(TY_VOID));
    for (unsigned i = 0; i < fn->result.array; i++) lengths[i] = vala_read_parameter(p, VP(TY_I32));
    VType error_type = {.base = TY_VOID, .stars = 2};
    VExpr error = vala_value(error_type, fn->error_count ? vala_read_parameter(p, error_type) : vala_int(p, 0));
    VExpr valid = native(p, "g_task_is_valid", VT(TY_I32), (VExpr[]){task, source}, 2);
    vala_abort_unless(p, valid.wire);
    VExpr tag = pointer(vala_core_pointer(p, fn->core));
    VExpr tagged = native(p, "g_async_result_is_tagged", VT(TY_I32), (VExpr[]){task, tag}, 2);
    vala_abort_unless(p, tagged.wire);
    VExpr ok = native(p, "g_task_propagate_boolean", VT(TY_I32), (VExpr[]){task, error}, 2);
    VType type = fn->result;
    uint8_t flags = vala_flags(type);
    bool returns = !vala_types_equal(type, VT(TY_VOID));
    if (returns || fn->async_outputs) {
        uint32_t success = cf_new_label(vala_line(p));
        vala_branch(p, OP_BRNZ, ok.wire, success);
        uint16_t zero = flags ? vala_convert(p, vala_value(VT(TY_I32), vala_int(p, 0)), type, true).wire :
                                vala_int(p, 0);
        if (type.array) {
            VExpr empty = vala_convert(p, vala_value(VT(V_NULL), zero), type, false);
            vala_write_array_lengths(p, empty, lengths);
        }
        vala_node(p, OP_RET, flags, 0, returns ? zero : V_NONE, V_NONE, V_NONE, 0);
        vala_branch(p, OP_LABEL, V_NONE, success);
        uint16_t frame = task_frame(p, task.wire).wire;
        VExpr outputs[MAX_CALL_ARGS];
        async_output_storage(p, fn, frame, outputs);
        for (uint8_t i = 0; i < fn->async_outputs; i++) {
            uint32_t skip = cf_new_label(vala_line(p));
            vala_branch(p, OP_BRZ, addresses[i], skip);
            VExpr output = outputs[i];
            VExpr target = frame_value(output.type, addresses[i], 0);
            VExpr value = async_owns(p, output.type) ? vala_move(p, output) : vala_rvalue(p, output);
            vala_assign(p, target, value, true);
            vala_branch(p, OP_LABEL, V_NONE, skip);
        }
        if (returns) {
            VExpr storage = finish_value(p, frame);
            VExpr value = vala_rvalue(p, storage);
            if (async_owns(p, type)) vala_assign(p, storage, vala_value(VT(V_NULL), vala_int(p, 0)), true);
            if (type.array) vala_write_array_lengths(p, value, lengths);
            vala_node(p, OP_RET, flags, 0, value.wire, V_NONE, V_NONE, 0);
        }
    }
    if (!returns) vala_node(p, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
    core->end_node = g_cf.node_count;
}

static void emit_main(VParser *p, const VFunction *fn) {
    uint16_t ready = vala_native_core(p, "async_main_ready", 3);
    unsigned word = cf_ptr_size();
    VType integer = VT(TY_I32);
    IPCore *core = p->core = &g_cf.cores[g_cf.main_core_id];
    core->start_node = g_cf.node_count;
    VExpr begin[4];
    uint8_t count = 0;
    if (fn->count) {
        uint16_t argc = vala_read_parameter(p, integer);
        begin[count++] = pointer(vala_read_parameter(p, VP(TY_VOID)));
        begin[count++] = vala_value(integer, argc);
    }
    VExpr context = native(p, "g_main_context_get_thread_default", VP(TY_VOID), NULL, 0);
    VExpr loop = native(p, "g_main_loop_new", VP(TY_VOID),
                        (VExpr[]){context, vala_value(integer, vala_int(p, 0))}, 2);
    uint16_t state = vala_stack(p, word + 8, word);
    vala_copy(p, state, V_NONE, word + 8, word);
    vala_store_pointer(p, state, 0, loop.wire);
    begin[count++] = pointer(vala_core_pointer(p, ready));
    begin[count++] = pointer(state);
    vala_call_abi(p, OP_CORE_CALL, fn->core, VT(TY_VOID), begin, count, count);
    uint32_t done = cf_new_label(vala_line(p));
    VExpr completed = frame_value(integer, state, word + 4);
    vala_branch(p, OP_BRNZ, vala_rvalue(p, completed).wire, done);
    native(p, "g_main_loop_run", VT(TY_VOID), &loop, 1);
    vala_branch(p, OP_LABEL, V_NONE, done);
    native(p, "g_main_loop_unref", VT(TY_VOID), &loop, 1);
    uint16_t result = vala_rvalue(p, frame_value(integer, state, word)).wire;
    vala_node(p, OP_RET, 0, 0, result, V_NONE, V_NONE, 0);
    core->end_node = g_cf.node_count;

    core = p->core = &g_cf.cores[ready];
    core->start_node = g_cf.node_count;
    (void)vala_slot(p, VP(TY_VOID));
    VExpr task = pointer(vala_read_parameter(p, VP(TY_VOID)));
    state = vala_read_parameter(p, VP(TY_VOID));
    result = vala_call_abi(p, OP_CORE_CALL, fn->async_finish, fn->result, &task, 1, 1);
    if (!vala_types_equal(fn->result, VT(TY_VOID)))
        vala_assign(p, frame_value(integer, state, word), vala_value(integer, result), true);
    vala_assign(p, frame_value(integer, state, word + 4), vala_value(integer, vala_int(p, 1)), true);
    loop = pointer(vala_load_pointer(p, state, 0));
    native(p, "g_main_loop_quit", VT(TY_VOID), &loop, 1);
    vala_node(p, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
    core->end_node = g_cf.node_count;
}

static void emit_source_callback(VParser *p, const VFunction *fn) {
    IPCore *core = p->core = &g_cf.cores[fn->async_continue];
    core->start_node = g_cf.node_count;
    uint16_t data = vala_read_parameter(p, VP(TY_VOID));
    VExpr task = pointer(vala_load_pointer(p, data, V_CLOSURE_PAYLOAD));
    VType ticket_type = VT(TY_U32);
    uint16_t ticket = vala_rvalue(p, frame_value(ticket_type, data, V_CLOSURE_PAYLOAD + cf_ptr_size())).wire;
    uint16_t frame = task_frame(p, task.wire).wire;
    if (checked_async()) check_async_thread(p, frame);
    VExpr waiting = frame_value(ticket_type, frame, ASYNC_WAITING);
    uint16_t match = vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ticket,
                               vala_rvalue(p, waiting).wire, V_NONE, 0);
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, match, done);
    vala_assign(p, waiting, vala_value(ticket_type, vala_int(p, 0)), true);
    VExpr nil = pointer(vala_int(p, 0));
    vala_call_abi(p, OP_CORE_CALL, fn->async_resume, VT(TY_VOID), (VExpr[]){nil, nil, task}, 3, 3);
    vala_branch(p, OP_LABEL, V_NONE, done);
    vala_node(p, OP_RET, 0, 0, vala_int(p, 0), V_NONE, V_NONE, 0);
    core->end_node = g_cf.node_count;
}

void vala_emit_async_dispatcher(VParser *p) {
    VAsyncState *state = p->async;
    if (checked_async()) check_async_thread(p, state->frame);
    VExpr current = vala_rvalue(p, frame_value(VT(TY_U32), state->frame, ASYNC_STATE));
    vala_branch(p, OP_BRZ, current.wire, state->first);
    for (size_t i = 0; i < state->count; i++) {
        uint16_t equal = vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, current.wire,
                                   vala_int(p, (int64_t)i + 1), V_NONE, 0);
        vala_branch(p, OP_BRNZ, equal, state->points[i].label);
    }
    vala_abort_unless(p, vala_int(p, 0));
    vala_node(p, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
}

void vala_async_leave(VParser *p) {
    VAsyncState *state = p->async;
    IPCore *core = p->core;
    vala_preserve_async_values(p);
    for (size_t i = 0; i < state->count; i++)
        g_cf.nodes[state->points[i].suspend].op = OP_RET;
    core->end_node = g_cf.node_count;
    free(state->points);
    emit_begin(p, p->function, state->size);
    emit_finish(p, p->function);
    if (p->function->async_continue != V_NONE) emit_source_callback(p, p->function);
    if (p->function->entry) emit_main(p, p->function);
    p->async = NULL;
}

void vala_async_complete(VParser *p, VExpr value) {
    VAsyncState *state = p->async;
    VExpr task = pointer(state->task);
    uint32_t ok = cf_new_label(vala_line(p)), done = cf_new_label(vala_line(p));
    if (p->function->error_count) {
        uint16_t error = vala_load_pointer(p, state->frame, ASYNC_ERROR);
        vala_branch(p, OP_BRZ, error, ok);
        vala_store_pointer(p, state->frame, ASYNC_ERROR, vala_int(p, 0));
        native(p, "g_task_return_error", VT(TY_VOID), (VExpr[]){task, pointer(error)}, 2);
        vala_branch(p, OP_JMP, V_NONE, done);
        vala_branch(p, OP_LABEL, V_NONE, ok);
    }
    if (!vala_types_equal(value.type, VT(TY_VOID)))
        vala_assign(p, finish_value(p, state->frame), value, true);
    native(p, "g_task_return_boolean", VT(TY_VOID),
           (VExpr[]){task, vala_value(VT(TY_I32), vala_int(p, 1))}, 2);
    vala_branch(p, OP_LABEL, V_NONE, done);
    native(p, "g_object_unref", VT(TY_VOID), &task, 1);
    vala_node(p, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
}

VType vala_async_callback_type(VParser *p) {
    VUnit *u = p->unit;
    if (u->async_delegate != V_NONE) return VT(V_DELEGATE_BASE + u->async_delegate);
    if (u->delegate_count == MAX_STRUCTS) cf_die(vala_line(p), "Vala: too many delegate types");
    u->async_delegate = u->delegate_count++;
    u->delegates[u->async_delegate] = (VDelegate){.name = CF_STR_LIT("<async callback>"), .result = VT(TY_VOID),
                                               .params = (uint32_t)u->param_count, .count = 2};
    u->params = vala_grow(u->params, &u->param_capacity, sizeof(*u->params), u->param_count + 2);
    const CfStr names[] = {CF_STR_LIT("Object"), CF_STR_LIT("AsyncResult")};
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++) {
        int record = vala_find_record(p, CF_STR_LIT("GLib"), names[i]);
        VType type = record < 0 ? VP(TY_VOID) : VT(TY_STRUCT_BASE + record);
        type.unowned = true;
        u->params[u->param_count++] = (VParam){.type = type};
    }
    return VT(V_DELEGATE_BASE + u->async_delegate);
}

static uint16_t callback_data(VParser *p, VExpr callback) {
    if (p->unit->async_callback == V_NONE) p->unit->async_callback = vala_native_core(p, "async_ready", 3);
    uint16_t context = vala_allocate(p, 2 * cf_ptr_size());
    callback = vala_own(p, callback);
    vala_store_pointer(p, context, 0, callback.wire);
    vala_store_pointer(p, context, cf_ptr_size(), callback.length == V_NONE ? vala_int(p, 0) : callback.length);
    return context;
}

void vala_emit_async_callback(VParser *p) {
    if (p->unit->async_source_destroy != V_NONE) {
        IPCore *core = p->core = &g_cf.cores[p->unit->async_source_destroy];
        core->start_node = g_cf.node_count;
        uint16_t data = vala_read_parameter(p, VP(TY_VOID));
        VExpr task = pointer(vala_load_pointer(p, data, V_CLOSURE_PAYLOAD));
        native(p, "g_object_unref", VT(TY_VOID), &task, 1);
        vala_node(p, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
        core->end_node = g_cf.node_count;
    }
    uint16_t id = p->unit->async_callback;
    if (id == V_NONE) return;
    IPCore *core = p->core = &g_cf.cores[id];
    core->start_node = g_cf.node_count;
    VExpr args[] = {pointer(vala_read_parameter(p, VP(TY_VOID))), pointer(vala_read_parameter(p, VP(TY_VOID)))};
    uint16_t context = vala_read_parameter(p, VP(TY_VOID));
    VExpr callback = vala_value(vala_async_callback_type(p), vala_load_pointer(p, context, 0));
    callback.length = vala_load_pointer(p, context, cf_ptr_size());
    callback.owned_reference = true;
    const VDelegate *delegate = &p->unit->delegates[callback.type.base - V_DELEGATE_BASE];
    for (uint8_t i = 0; i < 2; i++) args[i].type = p->unit->params[delegate->params + i].type;
    vala_call_delegate(p, callback, args, 2);
    vala_free(p, context);
    vala_node(p, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
    core->end_node = g_cf.node_count;
}

VExpr vala_async_end(VParser *p, const VFunction *fn, VExpr receiver, VExpr result,
                    const VExpr *outputs, uint8_t count) {
    if (count > fn->async_outputs) cf_die(vala_line(p), "Vala: wrong number of async output arguments");
    VFunction finish = *fn;
    finish.async = false;
    finish.abi_count = 0;
    finish.count = 1 + fn->async_outputs;
    finish.core = fn->async_finish;
    finish.dispatch_origin = 0;
    if (finish.virtual_slot) finish.virtual_slot++;
    finish.params = (uint32_t)p->unit->param_count;
    VType type = VP(TY_VOID);
    p->unit->params = vala_grow(p->unit->params, &p->unit->param_capacity,
                                sizeof(*p->unit->params), finish.params + finish.count);
    p->unit->params[p->unit->param_count++] = (VParam){.type = type};
    if (fn->async_outputs) {
        memcpy(p->unit->params + p->unit->param_count,
               p->unit->params + fn->params + fn->count - fn->async_outputs,
               fn->async_outputs * sizeof(*p->unit->params));
        p->unit->param_count += fn->async_outputs;
    }
    result = vala_rvalue(p, result);
    if (!vala_is_pointer(result.type) || result.argument_mode != V_IN)
        cf_die(vala_line(p), "Vala: async finish requires a result object");
    VExpr arguments[MAX_CALL_ARGS] = {pointer(result.wire)};
    if (count) memcpy(arguments + 1, outputs, count * sizeof(*outputs));
    VTemporary temporary = {p->temporaries, &result};
    if (result.owned_reference) p->temporaries = &temporary;
    VExpr value = vala_call_function(p, &finish, receiver, arguments, count + 1);
    if (fn->external && vala_owns_string(value.type)) value.owned_reference = true;
    p->temporaries = temporary.parent;
    vala_discard(p, result);
    return value;
}

static void set_resume_state(VParser *p) {
    VAsyncState *state = p->async;
    vala_assign(p, frame_value(VT(TY_U32), state->frame, ASYNC_STATE),
                vala_value(VT(TY_U32), vala_int(p, (int64_t)state->count + 1)), true);
}

static void emit_suspend(VParser *p) {
    VAsyncState *state = p->async;
    state->points = vala_grow(state->points, &state->capacity, sizeof(*state->points), state->count + 1);
    uint32_t resume = cf_new_label(vala_line(p));
    uint16_t suspend = vala_node(p, OP_NOP, 0, 0, V_NONE, V_NONE, V_NONE, 0);
    state->points[state->count++] = (VResumePoint){.label = resume, .suspend = suspend};
    vala_branch(p, OP_LABEL, V_NONE, resume);
}

static VExpr next_source_ticket(VParser *p) {
    VType type = VT(TY_U32);
    VExpr current = frame_value(type, p->async->frame, ASYNC_TICKET);
    uint16_t next = vala_op(p, OP_ADD, vala_rvalue(p, current).wire, vala_int(p, 1));
    VExpr ticket = vala_convert(p, vala_value(VT(TY_U64), next), type, false);
    vala_abort_unless(p, ticket.wire);
    return ticket;
}

static uint16_t async_source_context(VParser *p) {
    VFunction *fn = p->function;
    if (fn->async_continue == V_NONE) {
        fn->async_continue = vala_native_core(p, "async_continue", 1);
        g_cf.cores[fn->async_continue].ret_type = vala_abi_type(VT(TY_I32));
    }
    VUnit *u = p->unit;
    if (u->async_source_destroy == V_NONE)
        u->async_source_destroy = vala_native_core(p, "async_source_destroy", 1);
    VExpr task = native(p, "g_object_ref", VP(TY_VOID), (VExpr[]){pointer(p->async->task)}, 1);
    uint16_t entry = vala_core_pointer(p, fn->async_continue);
    uint16_t data = vala_closure_context(p, cf_ptr_size() + 4, u->async_source_destroy, entry);
    vala_store_pointer(p, data, V_CLOSURE_PAYLOAD, task.wire);
    vala_assign(p, frame_value(VT(TY_U32), data, V_CLOSURE_PAYLOAD + cf_ptr_size()), next_source_ticket(p), true);
    return data;
}

VExpr vala_async_resume_value(VParser *p) {
    VUnit *u = p->unit;
    uint16_t id = 0;
    for (; id < u->delegate_count; id++) {
        const VDelegate *delegate = &u->delegates[id];
        if (cf_str_eq(delegate->space, CF_STR_LIT("GLib")) && cf_str_eq(delegate->name, CF_STR_LIT("SourceFunc")))
            break;
    }
    if (id == u->delegate_count) {
        if (id == MAX_STRUCTS) cf_die(vala_line(p), "Vala: too many delegate types");
        u->delegate_count++;
        u->delegates[id] = (VDelegate){.name = CF_STR_LIT("SourceFunc"), .space = CF_STR_LIT("GLib"),
                                      .enclosing = V_NO_RECORD, .access = V_ACCESS_PUBLIC, .result = VT(TY_BOOL)};
    }
    uint16_t context = async_source_context(p);
    VExpr value = vala_value(VT(V_DELEGATE_BASE + id), vala_core_pointer(p, p->function->async_continue));
    value.length = context;
    value.owned_reference = true;
    return value;
}

VExpr vala_async_source(VParser *p, bool timeout, VExpr interval, VExpr priority) {
    uint16_t data = async_source_context(p);
    VExpr args[5] = {priority};
    uint8_t count = 1;
    if (timeout) args[count++] = interval;
    args[count++] = pointer(vala_core_pointer(p, p->function->async_continue));
    args[count++] = pointer(data);
    args[count++] = pointer(vala_core_pointer(p, vala_context_destroy(p)));
    return native(p, timeout ? "g_timeout_add_full" : "g_idle_add_full", VT(TY_U32), args, count);
}

bool vala_take_checked_idle(VParser *p, const VFunction *fn) {
    if (!fn || !fn->async || !vala_at_word(p, CF_STR_LIT("GLib"))) return false;
    uint32_t saved = p->pos;
    p->pos++;
    if (vala_take(p, '.') && vala_take_word(p, CF_STR_LIT("Idle")) && vala_take(p, '.') &&
        vala_take_word(p, CF_STR_LIT("add")) && vala_take(p, '(') && vala_take_word(p, fn->name) &&
        vala_take(p, '.') && vala_take_word(p, CF_STR_LIT("callback")) && vala_take(p, ')') &&
        vala_take(p, ';') && vala_take_word(p, CF_STR_LIT("yield")) && vala_take(p, ';')) return true;
    p->pos = saved;
    return false;
}

static void mark_idle_pending(VParser *p) {
    set_resume_state(p);
    VType type = VT(TY_U32);
    VExpr ticket = next_source_ticket(p);
    vala_assign(p, frame_value(type, p->async->frame, ASYNC_TICKET), ticket, true);
    vala_assign(p, frame_value(type, p->async->frame, ASYNC_WAITING), ticket, true);
}

void vala_async_checked_idle(VParser *p) {
    /* Make the callback's ticket before publishing the pending state.
     * The GTask context remains acquired until this invocation returns. */
    uint16_t data = async_source_context(p);
    mark_idle_pending(p);
    VExpr source = native(p, "g_idle_source_new", VP(TY_VOID), NULL, 0);
    VExpr callback = pointer(vala_core_pointer(p, p->function->async_continue));
    VExpr destroy = pointer(vala_core_pointer(p, vala_context_destroy(p)));
    native(p, "g_source_set_callback", VT(TY_VOID), (VExpr[]){source, callback, pointer(data), destroy}, 4);
    VExpr task = pointer(p->async->task);
    VExpr context = native(p, "g_task_get_context", VP(TY_VOID), &task, 1);
    native(p, "g_source_attach", VT(TY_U32), (VExpr[]){source, context}, 2);
    native(p, "g_source_unref", VT(TY_VOID), &source, 1);
    emit_suspend(p);
}

void vala_async_pause(VParser *p) {
    if (!p->async) cf_die(vala_line(p), "Vala: yield requires an async function");
    mark_idle_pending(p);
    emit_suspend(p);
}

VExpr vala_async_call(VParser *p, const VFunction *fn, VExpr receiver, VExpr *args, uint8_t count,
                      VExpr callback, bool wait) {
    uint8_t inputs = fn->count - fn->async_outputs;
    uint8_t expected = wait ? fn->count : inputs;
    for (; count < inputs; count++) {
        const VParam *param = &p->unit->params[fn->params + count];
        if (param->default_null) {
            args[count] = vala_value(VT(V_NULL), vala_int(p, 0));
            continue;
        }
        if (!param->initializer) break;
        VExpr previous[MAX_CALL_ARGS];
        for (uint8_t i = 0; i < count; i++) {
            previous[i] = args[i];
            previous[i].owned_reference = false;
        }
        args[count] = vala_call_function(p, &p->unit->functions[param->default_function],
                                         vala_value(VT(TY_VOID), V_NONE), previous, count);
    }
    while (count >= inputs && count < expected && p->unit->params[fn->params + count].default_null) {
        args[count++] = vala_value(VT(V_NULL), vala_int(p, 0));
    }
    if (count != expected)
        cf_die(vala_line(p), "Vala: wrong number of async arguments to '%.*s'", CF_STR_FMT(fn->name));
    VExpr lowered[MAX_CALL_ARGS], converted[MAX_CALL_ARGS], terminated[MAX_CALL_ARGS];
    bool keep_argument[MAX_CALL_ARGS] = {0};
    uint16_t callbacks[MAX_CALL_ARGS];
    uint8_t used = 0, callback_count = 0, terminated_count = 0;
    receiver = vala_rvalue(p, receiver);
    if (fn->receiver) lowered[used++] = pointer(receiver.wire);
    for (uint8_t i = 0; i < inputs; i++) {
        const VParam *param = &p->unit->params[fn->params + i];
        if (args[i].argument_mode != V_IN) cf_die(vala_line(p), "Vala: expected an async input value");
        bool transfer = param->owned_value || param->owned_array;
        VExpr value = args[i];
        if (!transfer) value.owned_reference = false;
        VType type = param->type;
        bool borrowed_compact = !fn->external && type.unowned && vala_is_compact(p, type);
        if (borrowed_compact && args[i].owned_reference && !wait)
            cf_die(vala_line(p), "Vala: bind the borrowed async argument before calling begin");
        keep_argument[i] = wait && ((fn->external && type.array) || borrowed_compact);
        if (type.boxed_value && !value.type.boxed_value) type.unowned = false;
        value = vala_convert(p, value, type, false);
        if (transfer) {
            value = vala_own(p, value);
            value.owned_reference = false;
            args[i].owned_reference = false;
        }
        converted[i] = value;
        if (param->native_terminated_array) {
            if (!wait) cf_die(vala_line(p), "Vala: yield the native async call to keep its terminated array alive");
            terminated[terminated_count] = vala_own(p, value);
            value.wire = terminated[terminated_count++].wire;
        }
        if (fn->external && type.array && !wait && args[i].owned_reference)
            cf_die(vala_line(p), "Vala: bind the async array argument before calling begin");
        VExpr lengths[V_MAX_ARRAY_RANK];
        VType length_type = VT(param->native_length_base ? param->native_length_base : TY_I32);
        unsigned dimensions = param->no_length ? 0 : type.array;
        for (unsigned j = 0; j < dimensions; j++)
            lengths[j] = vala_convert(p, vala_value(VT(TY_I32), value.lengths[j]), length_type, false);
        if (param->length_first)
            for (unsigned j = 0; j < dimensions; j++) lowered[used++] = lengths[j];
        if (fn->external && vala_delegate_has_target(p, type)) {
            if (args[i].type.base == V_NULL) {
                for (uint8_t j = 0; j < 2 + (param->callback_scope == V_CALLBACK_NOTIFIED); j++)
                    lowered[used++] = pointer(vala_int(p, 0));
            } else {
                if (!wait && param->callback_scope == V_CALLBACK_CALL)
                    cf_die(vala_line(p), "Vala: yield the native async call to keep its borrowed callback alive");
                uint16_t release = vala_native_callback(p, value, param->callback_scope, lowered + used);
                if (release != V_NONE) callbacks[callback_count++] = release;
                used += 2 + (param->callback_scope == V_CALLBACK_NOTIFIED);
            }
        } else {
            lowered[used++] = value;
            if (vala_delegate_has_target(p, type))
                lowered[used++] = pointer(value.length == V_NONE ? vala_int(p, 0) : value.length);
        }
        if (!param->length_first)
            for (unsigned j = 0; j < dimensions; j++) lowered[used++] = lengths[j];
    }

    VExpr output_addresses[MAX_CALL_ARGS];
    for (uint8_t i = inputs; i < count; i++) {
        if (args[i].type.base == V_NULL) continue;
        if (args[i].argument_mode != V_OUT) cf_die(vala_line(p), "Vala: expected an async output argument");
        VType pointer_type = VP(TY_VOID);
        output_addresses[i - inputs] = vala_async_local(p, pointer_type);
        vala_assign(p, output_addresses[i - inputs], pointer(args[i].wire), true);
    }
    VAsyncState *state = p->async;
    uint16_t ready = vala_int(p, 0), data = ready;
    if (wait) {
        set_resume_state(p);
        ready = vala_core_pointer(p, p->function->async_resume);
        data = state->task;
    } else if (callback.type.base != V_NULL) {
        data = callback_data(p, callback);
        ready = vala_core_pointer(p, p->unit->async_callback);
    }
    if (fn->external && used) {
        VExpr original[MAX_CALL_ARGS];
        memcpy(original, lowered, used * sizeof(*lowered));
        for (uint8_t i = 0; i < used; i++) lowered[i] = original[fn->abi_order[i]];
    }
    lowered[used++] = pointer(ready);
    lowered[used++] = pointer(data);
    uint8_t op = fn->external ? OP_EXTERN_CALL : OP_CORE_CALL;
    uint16_t target = fn->core;
    if (fn->virtual_slot && !receiver.base_receiver) {
        op = OP_CALL_IND;
        target = vala_virtual_target(p, fn, receiver.wire);
    } else if (fn->abstract) {
        cf_die(vala_line(p), "Vala: cannot call an abstract base method");
    }
    vala_call_abi(p, op, target, VT(TY_VOID), lowered, used, used);
    for (uint8_t i = 0; i < inputs; i++) {
        vala_discard(p, converted[i]);
        if (!keep_argument[i]) vala_discard(p, args[i]);
    }
    if (fn->receiver) vala_discard(p, receiver);
    if (!wait) return vala_value(VT(TY_VOID), V_NONE);

    emit_suspend(p);
    for (uint8_t i = 0; i < callback_count; i++) vala_box_release(p, callbacks[i]);
    for (uint8_t i = 0; i < terminated_count; i++) vala_discard(p, terminated[i]);
    for (uint8_t i = 0; i < inputs; i++)
        if (keep_argument[i]) vala_discard(p, args[i]);
    VExpr source = fn->receiver ? vala_value(VT(TY_STRUCT_BASE + fn->record), state->source) :
                                 vala_value(VT(TY_VOID), V_NONE);
    source.base_receiver = receiver.base_receiver;
    for (uint8_t i = inputs; i < count; i++) {
        if (args[i].type.base != V_NULL) args[i].wire = vala_rvalue(p, output_addresses[i - inputs]).wire;
    }
    return vala_async_end(p, fn, source, pointer(state->result), args + inputs, count - inputs);
}
