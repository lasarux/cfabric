#include "vala.h"
#include <dlfcn.h>
#include <float.h>
#include <stdlib.h>

static VExpr expression(VParser *p, int minimum);
static VExpr literal_string(VParser *p, const char *text);
static VExpr compare(VParser *p, uint16_t a, uint16_t b, uint8_t cc, uint8_t flags);
static bool assignment_operator(int kind);

static VExpr address_of(VParser *p, VExpr value, bool by_reference) {
    if (value.property) cf_die(vala_line(p), "Vala: cannot take the address of a property");
    if (value.read_only) cf_die(vala_line(p), "Vala: cannot take the address of a read-only value");
    if (value.place != V_MEMORY && (by_reference || !vala_is_struct(p, value.type)))
        cf_die(vala_line(p), "Vala: address requires a memory-backed value");
    if (!by_reference && (value.type.array || vala_is_class(p, value.type) ||
                          vala_delegate_has_target(p, value.type)))
        cf_die(vala_line(p), "Vala: cannot take the address of a managed reference");
    value = vala_resolve_box(p, value);
    VExpr storage = value;
    if (value.offset)
        value.wire = vala_node(p, OP_ADD_IMM, FLAG_PURE, 0,
                               value.wire, V_NONE, V_NONE, value.offset);
    value.type.stars++;
    VExpr address = vala_value(value.type, value.wire);
    for (unsigned i = 0; i < storage.type.array; i++)
        address.lengths[i] = vala_array_length_address(p, storage, i);
    return address;
}

static VExpr hold_reference(VParser *p, VExpr value) {
    value = vala_rvalue(p, value);
    if (value.managed_string || vala_owns_value_box(value.type) || vala_owns_parameter(value.type) ||
        (vala_owns_class(p, value.type) && vala_can_retain_class(p, value.type)) ||
        (vala_delegate_has_target(p, value.type) && !value.type.unowned))
        value = vala_own(p, value);
    return value;
}

static void track_temporary(VParser *p, VTemporary *temporary, const VExpr *value) {
    *temporary = (VTemporary){p->temporaries, value};
    if (value->owned_reference) p->temporaries = temporary;
}

static uint8_t typed_arguments(VParser *p, VExpr *args, uint8_t count, uint32_t params, uint8_t expected,
                               VType receiver) {
    vala_expect(p, '(', "'('");
    if (vala_take(p, ')')) return count;
    const VTemporary *outer = p->temporaries;
    VTemporary temporaries[MAX_CALL_ARGS];
    for (uint8_t i = 0; i < count; i++) track_temporary(p, &temporaries[i], &args[i]);
    do {
        if (count == MAX_CALL_ARGS) cf_die(vala_line(p), "Vala: too many call arguments");
        enum VParamMode mode = vala_arg_mode(p);
        VType type = count < expected ? p->unit->params[params + count].type : VT(TY_VOID);
        VExpr value = vala_expected_expr(p, vala_generic_view(p, type, receiver));
        if (mode == V_REF) vala_note_assignment(p, value, V_ASSIGN_READ);
        args[count] = mode == V_IN ? hold_reference(p, value) : address_of(p, value, true);
        if (mode == V_OUT) args[count].assignment_local = value.assignment_local;
        args[count].argument_mode = mode;
        track_temporary(p, &temporaries[count], &args[count]);
        count++;
    } while (vala_take(p, ','));
    p->temporaries = outer;
    vala_expect(p, ')', "')'");
    return count;
}

static uint8_t arguments(VParser *p, VExpr *args, uint8_t count) {
    return typed_arguments(p, args, count, 0, 0, VT(TY_VOID));
}

bool vala_lambda_start(const VParser *p) {
    const VToken *token = &p->unit->tokens[p->pos];
    if (token->kind == V_ID) return token[1].kind == V_LAMBDA;
    if (token->kind != '(') return false;
    do { token++; } while (token->kind == V_ID || token->kind == ',');
    return token->kind == ')' && token[1].kind == V_LAMBDA;
}

static bool wants_signal_method(const VParser *p) {
    if (!p->signal_reference || vala_is_delegate(p->expected)) return false;
    uint32_t pos = p->pos;
    uint32_t end = p->signal_reference->end;
    while (pos < end && p->unit->tokens[pos].kind == ')') pos++;
    return pos == end;
}

static VExpr function_reference(VParser *p, VFunction *fn, VExpr receiver) {
    if (!wants_signal_method(p)) return vala_delegate_function(p, fn, p->expected, receiver);
    if (!vala_can_call(p, fn))
        cf_die(vala_line(p), "Vala: method '%.*s' is inaccessible", CF_STR_FMT(fn->name));
    p->signal_reference->method = fn;
    p->signal_reference->receiver = fn->receiver ? vala_rvalue(p, receiver) :
                                                   vala_value(VT(TY_VOID), V_NONE);
    return vala_value(VT(TY_VOID), V_NONE);
}

static VExpr invoke_async(VParser *p, VFunction *fn, VExpr receiver, CfStr operation) {
    bool wait = !operation.len;
    if (wait && !p->yielding)
        cf_die(vala_line(p), "Vala: async calls require yield, .begin, or .end");
    if (!wait && p->yielding)
        cf_die(vala_line(p), "Vala: yield expects the async function name without .begin or .end");
    if (!vala_can_call(p, fn))
        cf_die(vala_line(p), "Vala: method '%.*s' is inaccessible", CF_STR_FMT(fn->name));
    if (fn->receiver && receiver.wire == V_NONE)
        cf_die(vala_line(p), "Vala: async method requires an instance");
    p->yielding = false;
    if (fn->receiver) {
        bool base_call = receiver.base_receiver;
        receiver = hold_reference(p, receiver);
        receiver.base_receiver = base_call;
    }
    VTemporary temporary;
    track_temporary(p, &temporary, &receiver);
    VExpr args[MAX_CALL_ARGS];
    if (cf_str_eq(operation, CF_STR_LIT("end"))) {
        uint8_t count = arguments(p, args, 0);
        if (!count) cf_die(vala_line(p), "Vala: async finish requires a result object");
        p->temporaries = temporary.parent;
        return vala_async_end(p, fn, receiver, args[0], args + 1, count - 1);
    }

    VExpr callback = vala_value(VT(V_NULL), V_NONE);
    uint8_t count = 0;
    uint8_t expected = wait ? fn->count : fn->count - fn->async_outputs;
    VTemporary temporaries[MAX_CALL_ARGS];
    vala_expect(p, '(', "'(' after async function");
    if (!vala_take(p, ')')) {
        do {
            if (!wait && (count == expected || vala_lambda_start(p))) {
                callback = vala_expected_expr(p, vala_async_callback_type(p));
                if (callback.type.base != V_NULL && !vala_types_equal(callback.type, vala_async_callback_type(p)))
                    cf_die(vala_line(p), "Vala: expected an async ready callback");
                break;
            }
            if (count == expected) cf_die(vala_line(p), "Vala: too many async arguments");
            const VParam *param = &p->unit->params[fn->params + count];
            enum VParamMode mode = vala_arg_mode(p);
            bool omitted = param->mode == V_OUT && !param->type.array && mode == V_IN &&
                           vala_at_word(p, CF_STR_LIT("null"));
            if (mode != param->mode && !omitted) cf_die(vala_line(p), "Vala: incorrect async argument direction");
            VExpr value = vala_expected_expr(p, param->type);
            args[count] = mode == V_OUT ? address_of(p, value, true) : hold_reference(p, value);
            if (mode == V_OUT) args[count].assignment_local = value.assignment_local;
            args[count].argument_mode = mode;
            track_temporary(p, &temporaries[count], &args[count]);
            count++;
        } while (vala_take(p, ','));
        vala_expect(p, ')', "')' after async arguments");
    }
    p->temporaries = temporary.parent;
    return vala_async_call(p, fn, receiver, args, count, callback, wait);
}

static bool posix_mode_test(VParser *p, const VFunction *function, VExpr *args, uint8_t count, VExpr *result) {
    if (!function->external || function->receiver || count != 1 ||
        !cf_str_eq(function->space, CF_STR_LIT("Posix"))) return false;
    static const char *const types[] = {"BLK", "CHR", "DIR", "FIFO", "REG", "LNK", "SOCK"};
    const char *name = g_cf.externs[function->core].name;
    if (strncmp(name, "S_IS", 4)) return false;
    for (size_t i = 0; i < sizeof(types) / sizeof(*types); i++) {
        if (strcmp(name + 4, types[i])) continue;
        if (args[0].argument_mode != V_IN) cf_die(vala_line(p), "Vala: a file mode test expects a value");
        VType mode = p->unit->params[function->params].type;
        VExpr value = vala_convert(p, args[0], mode, false);
        char macro[16];
        snprintf(macro, sizeof(macro), "S_IF%s", types[i]);
        CfStr header = CF_STR_LIT("sys/stat.h");
        uint16_t mask = vala_int(p, vala_native_constant(p, header, CF_STR_LIT("S_IFMT")));
        uint16_t kind = vala_int(p, vala_native_constant(p, header, cf_str_cstr(macro)));
        *result = compare(p, vala_op(p, OP_AND, value.wire, mask), kind, CC_EQ, 0);
        return true;
    }
    return false;
}

static bool glib_log_macro(VParser *p, const VFunction *function, VExpr *args, uint8_t count, VExpr *result) {
    if (!function->external || function->receiver || !cf_str_eq(function->space, CF_STR_LIT("GLib")))
        return false;
    static const char *const names[] = {"g_critical", "g_warning", "g_message", "g_info", "g_debug"};
    const char *name = g_cf.externs[function->core].name;
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++) {
        if (strcmp(name, names[i])) continue;
        if (!count || count > MAX_CALL_ARGS - 2)
            cf_die(vala_line(p), "Vala: a logging call requires a format and optional values");
        VType text = VT(V_STRING), flags = VT(TY_U32);
        const VBinding log = {.path = name, .symbol = "g_log", .result = VT(TY_VOID),
                              .params = {text, flags, text}, .count = 3,
                              .variadic = true, .flags = V_BIND_GLIB};
        VExpr values[MAX_CALL_ARGS] = {vala_value(text, vala_int(p, 0)),
                                      vala_value(flags, vala_int(p, 1 << (i + 3)))};
        memcpy(values + 2, args, count * sizeof(*values));
        *result = vala_call_binding(p, &log, values, count + 2);
        return true;
    }
    return false;
}

static VExpr invoke(VParser *p, VFunction *function, VExpr receiver) {
    if (function->async) return invoke_async(p, function, receiver, (CfStr){0});
    if (p->yielding) cf_die(vala_line(p), "Vala: yield requires an async call");
    if (!vala_can_call(p, function))
        cf_die(vala_line(p), "Vala: method '%.*s' is inaccessible", CF_STR_FMT(function->name));
    bool moves_receiver = function->destroys_receiver && !vala_can_retain_class(p, receiver.type);
    if (function->receiver && !function->modifies_receiver && !moves_receiver &&
        !(receiver.place == V_VALUE && receiver.wire == p->self)) {
        receiver = vala_rvalue(p, receiver);
        bool temporary = receiver.owned_reference;
        receiver = hold_reference(p, receiver);
        receiver.temporary_receiver = temporary;
    }
    VExpr args[MAX_CALL_ARGS];
    VTemporary temporary;
    track_temporary(p, &temporary, &receiver);
    uint8_t count = typed_arguments(p, args, 0, function->params, function->count, receiver.type);
    p->temporaries = temporary.parent;
    if (function->external && !function->receiver && count == 1 &&
        cf_str_eq(function->space, CF_STR_LIT("GLib")) && cf_str_eq(function->name, CF_STR_LIT("N_")))
        return vala_convert(p, args[0], VT(V_STRING), false);
    if (function->external && !function->receiver && count == 1 &&
        cf_str_eq(function->space, CF_STR_LIT("GLib")) && cf_str_eq(function->name, CF_STR_LIT("_"))) {
        const VBinding translate = {.path = "_", .symbol = "g_dgettext",
                                    .result = {.base = V_STRING, .unowned = true},
                                    .params = {VT(V_STRING), VT(V_STRING)}, .count = 2,
                                    .flags = V_BIND_GLIB};
        return vala_call_binding(p, &translate, (VExpr[]){vala_value(VT(V_NULL), vala_int(p, 0)), args[0]}, 2);
    }
    VExpr intrinsic;
    if (posix_mode_test(p, function, args, count, &intrinsic) ||
        glib_log_macro(p, function, args, count, &intrinsic)) return intrinsic;
    return vala_call_function(p, function, receiver, args, count);
}

static VExpr object_data(VParser *p, VExpr receiver, CfStr name) {
    bool set = cf_str_eq(name, CF_STR_LIT("set_data"));
    bool steal = cf_str_eq(name, CF_STR_LIT("steal_data"));
    VType type = VT(TY_VOID);
    if (vala_take_type_open(p)) {
        type = vala_type(p, true);
        vala_type_close(p, "'>' after object data type");
    }
    bool temporary_receiver = receiver.owned_reference;
    receiver = hold_reference(p, receiver);
    VExpr args[MAX_CALL_ARGS];
    VTemporary temporary;
    track_temporary(p, &temporary, &receiver);
    uint8_t count = arguments(p, args, 0);
    p->temporaries = temporary.parent;
    if (count != (set ? 2 : 1)) cf_die(vala_line(p), "Vala: wrong number of object data arguments");
    if (type.base == TY_VOID) type = set ? args[1].type : p->expected;
    type.unowned = false;
    VType ptr = VP(TY_VOID);
    VType word = VT(cf_ptr_size() == 4 ? TY_I32 : TY_I64);
    bool reference = vala_owns_storage(p, type);
    bool integer = vala_types_equal(type, VT(TY_BOOL)) ||
        ((vala_is_numeric(type) || vala_is_enum(type)) && !vala_flags(type) &&
         vala_size(p, type) <= cf_ptr_size());
    if (type.array || vala_is_struct(p, type) || vala_is_delegate(type) ||
        !(reference || integer || type.stars))
        cf_die(vala_line(p), "Vala: unsupported or missing object data type");
    const char *symbol = set ? "g_object_set_data_full" : steal ? "g_object_steal_data" : "g_object_get_data";
    VBinding binding = {.path = symbol, .symbol = symbol, .result = set ? VT(TY_VOID) : ptr,
                       .params = {ptr, VT(V_STRING), ptr, ptr}, .count = set ? 4 : 2, .flags = V_BIND_GOBJECT};
    VExpr values[4] = {vala_value(ptr, receiver.wire), args[0]};
    if (set) {
        if (args[1].argument_mode != V_IN) cf_die(vala_line(p), "Vala: set_data expects a value");
        VExpr value = vala_convert(p, args[1], type, false);
        if (reference) value = vala_own(p, value);
        if (integer) value = vala_convert(p, value, word, true);
        values[2] = vala_value(ptr, value.wire);
        values[3] = reference ? vala_destroy_notify(p, type) : vala_value(ptr, vala_int(p, 0));
    }
    VExpr result = vala_call_binding(p, &binding, values, binding.count);
    if (!set) {
        if (integer) {
            result = vala_convert(p, vala_value(word, result.wire), type, true);
        } else {
            result = vala_value(type, result.wire);
            result.owned_reference = reference && steal;
            if (reference && !steal) {
                result.type.unowned = !temporary_receiver;
                if (temporary_receiver) result = vala_own(p, result);
            }
        }
    }
    vala_discard(p, receiver);
    return result;
}

static VExpr signal_access(VParser *p, VExpr receiver, VNativeSignal signal) {
    if (!vala_can_access(p, signal.record, signal.private, signal.protected))
        cf_die(vala_line(p), "Vala: signal '%.*s' is inaccessible", CF_STR_FMT(signal.name));
    VExpr sender = receiver;
    VExpr detail = vala_value(VT(TY_VOID), V_NONE);
    VTemporary object_temp, detail_temp;
    receiver = hold_reference(p, receiver);
    track_temporary(p, &object_temp, &receiver);
    if (vala_take(p, '[')) {
        if (!(signal.flags & V_SIGNAL_DETAILED))
            cf_die(vala_line(p), "Vala: signal '%.*s' does not support details", CF_STR_FMT(signal.name));
        detail = hold_reference(p, vala_convert(p, vala_expr(p), VT(V_STRING), false));
        vala_expect(p, ']', "']' after signal detail");
    }
    track_temporary(p, &detail_temp, &detail);
    if (vala_take(p, '.')) {
        VExpr result;
        if (vala_take_word(p, CF_STR_LIT("disconnect"))) {
            result = vala_disconnect_signal(p, receiver, signal, detail);
        } else {
            bool after = vala_take_word(p, CF_STR_LIT("connect_after"));
            if (!after && !vala_take_word(p, CF_STR_LIT("connect")))
                cf_die(vala_line(p), "Vala: expected connect, connect_after, or disconnect on signal '%.*s'",
                       CF_STR_FMT(signal.name));
            result = vala_connect_signal(p, receiver, sender, signal, detail, after);
        }
        p->temporaries = object_temp.parent;
        return result;
    }
    VExpr args[MAX_CALL_ARGS];
    uint8_t count = typed_arguments(p, args, 0, signal.params, signal.count, VT(TY_VOID));
    p->temporaries = object_temp.parent;
    return vala_emit_signal(p, receiver, signal, detail, args, count);
}

static VExpr initialize_struct(VParser *p, uint16_t record, VExpr value) {
    if (!vala_take(p, '{')) return value;
    uint32_t count = p->unit->records[record].field_count;
    bool initialized[count ? count : 1];
    memset(initialized, 0, sizeof(initialized));
    VTemporary temporary;
    track_temporary(p, &temporary, &value);
    while (vala_kind(p) != '}') {
        CfStr name = vala_name(p);
        const VField *field = vala_field(p, record, name);
        if (!field || field->static_member ||
            !vala_can_access(p, field->record, field->private, field->protected))
            cf_die(vala_line(p), "Vala: no accessible instance field '%.*s'", CF_STR_FMT(name));
        size_t index = (size_t)(field - p->unit->fields) - p->unit->records[record].first_field;
        if (initialized[index]) cf_die(vala_line(p), "Vala: duplicate initializer for '%.*s'", CF_STR_FMT(name));
        initialized[index] = true;
        VExpr target = vala_member(p, field, value.wire);
        vala_expect(p, '=', "'=' in field initializer");
        VExpr source = vala_expected_expr(p, target.type);
        vala_assign(p, target, source, false);
        if (!vala_take(p, ',')) break;
    }
    vala_expect(p, '}', "'}' after struct initializer");
    p->temporaries = temporary.parent;
    return value;
}

static VExpr construct_initialized_class(VParser *p, VType object_type, VFunction *ctor,
                                          VExpr *args, uint8_t count) {
    uint16_t record = object_type.base - TY_STRUCT_BASE;
    /* Nested initializers use the same buffer and restore its length. */
    VMemberInitializers *initializers = &p->unit->member_initializers;
    size_t start = initializers->count;
    const VTemporary *outer = p->temporaries;
    VTemporary arguments[MAX_CALL_ARGS];
    for (uint8_t i = 0; i < count; i++) track_temporary(p, &arguments[i], &args[i]);
    VInitializerTemporaries members = {.temporary.parent = p->temporaries, .start = start, .end = start};
    p->temporaries = &members.temporary;
    while (vala_kind(p) != '}') {
        CfStr name = vala_name(p);
        const VField *field = vala_field(p, record, name);
        if (!field || field->static_member || field->class_member ||
            (!field->property && !vala_can_access(p, field->record, field->private, field->protected)))
            cf_die(vala_line(p), "Vala: no accessible instance member '%.*s'", CF_STR_FMT(name));
        uint32_t index = (uint32_t)(field - p->unit->fields);
        VType type = vala_generic_view(p, field->type, object_type);
        vala_expect(p, '=', "'=' in member initializer");
        VExpr source = vala_convert(p, vala_expected_expr(p, type), type, false);
        if (vala_owns_field(p, type) || vala_is_struct(p, type))
            source = vala_own(p, source);
        if (members.end == initializers->capacity) {
            VMemberInitializer *data = cf_vec_reserve(initializers->data, &initializers->capacity,
                                                       members.end + 1, sizeof(*data));
            if (!data) cf_die(vala_line(p), "Vala: cannot grow member initializers");
            initializers->data = data;
        }
        initializers->data[members.end++] = (VMemberInitializer){index, source};
        initializers->count = members.end;
        if (!vala_take(p, ',')) break;
    }
    vala_expect(p, '}', "'}' after member initializer");
    /* The constructor call handles its own argument cleanup. */
    members.temporary.parent = outer;
    VExpr object = vala_construct_typed(p, object_type, ctor, args, count, NULL);
    p->temporaries = outer;
    for (size_t i = start; i < members.end; i++) {
        VMemberInitializer entry = initializers->data[i];
        VExpr target = vala_project_member(p, &p->unit->fields[entry.field], object);
        vala_assign(p, target, entry.value, false);
    }
    initializers->count = start;
    return object;
}

static VExpr construct(VParser *p, VType type, CfStr name) {
    uint16_t record_id = type.base - TY_STRUCT_BASE;
    const VRecord *record = &p->unit->records[record_id];
    if (record->thread_pool ||
        (record->binding_source && cf_str_eq(record->name, CF_STR_LIT("Thread")) &&
         cf_str_eq(record->space, CF_STR_LIT("GLib")))) {
        g_cf.required_libraries |= CF_RUNTIME_GLIB;
        if (!cf_link_active()) cf_load_runtime_libraries(CF_RUNTIME_GLIB, vala_line(p));
    }
    if (record->collection) {
        VExpr args[MAX_CALL_ARGS];
        uint8_t count = arguments(p, args, 0);
        return vala_collection_construct(p, VT(TY_STRUCT_BASE + record_id), name, args, count);
    }
    VFunction *ctor = vala_function(p, record_id, (CfStr){0}, name, true);
    if (!ctor && name.len)
        cf_die(vala_line(p), "Vala: unknown constructor '%.*s'", CF_STR_FMT(name));
    if (ctor && (ctor->private || ctor->protected) && !vala_can_access(p, record_id, true, false))
        cf_die(vala_line(p), "Vala: constructor is inaccessible");
    VExpr args[MAX_CALL_ARGS];
    uint8_t count = ctor ? typed_arguments(p, args, 0, ctor->params, ctor->count, type) : arguments(p, args, 0);
    if (record->thread_pool && ctor) {
        if (count != 3 || args[0].argument_mode != V_IN)
            cf_die(vala_line(p), "Vala: ThreadPool.with_owned_data expects a worker, size and exclusive flag");
        VType callback = p->unit->params[ctor->params].type;
        VExpr worker = vala_convert(p, args[0], callback, false);
        args[count++] = vala_value(VP(TY_VOID), worker.wire);
        args[0] = vala_thread_pool_worker(p, callback);
    }
    if (record->is_class && vala_take(p, '{'))
        return construct_initialized_class(p, type, ctor, args, count);
    VExpr value = vala_construct_typed(p, type, ctor, args, count, NULL);
    return vala_is_struct(p, value.type) ? initialize_struct(p, record_id, value) : value;
}

void vala_chain_constructor(VParser *p) {
    VType self_type = vala_self_type(p);
    VType target_type = vala_parent_type(p, self_type);
    uint16_t target = p->unit->records[p->record].parent;
    int next = p->unit->tokens[p->pos + 1].kind;
    bool gobject = p->unit->records[p->record].gobject;
    VType type = vala_record_type(p, p->record);
    uint16_t receiver = p->self;
    p->self = V_NONE;
    if (gobject && next == '(' && vala_take_word(p, CF_STR_LIT("Object"))) {
        VObjectArgument properties[MAX_CALL_ARGS];
        VTemporary temporaries[MAX_CALL_ARGS];
        const VTemporary *outer = p->temporaries;
        uint8_t count = 0;
        vala_expect(p, '(', "'('");
        if (!vala_take(p, ')')) {
            do {
                if (count == MAX_CALL_ARGS) cf_die(vala_line(p), "Vala: too many construction properties");
                CfStr name = vala_name(p);
                for (uint8_t i = 0; i < count; i++)
                    if (cf_str_eq(properties[i].name, name))
                        cf_die(vala_line(p), "Vala: duplicate construction property '%.*s'", CF_STR_FMT(name));
                vala_expect(p, ':', "':' after construction property");
                properties[count] = (VObjectArgument){name, hold_reference(p, vala_expr(p))};
                track_temporary(p, &temporaries[count], &properties[count].value);
                count++;
            } while (vala_take(p, ','));
            vala_expect(p, ')', "')' after construction properties");
        }
        p->temporaries = outer;
        vala_expect(p, ';', "';' after Object construction");
        p->self = vala_new_gobject_metadata(p, type, receiver, properties, count,
                                            p->constructor_generics).wire;
        return;
    }
    bool explicit = false;
    bool this_call = vala_at_word(p, CF_STR_LIT("this"));
    if (this_call || vala_at_word(p, CF_STR_LIT("base"))) {
        uint16_t owner = this_call ? p->record : target;
        explicit = next == '(';
        if (next == '.' && owner != V_NO_RECORD && p->unit->tokens[p->pos + 2].kind == V_ID)
            explicit = vala_function(p, owner, (CfStr){0}, p->unit->tokens[p->pos + 2].text, true) != NULL;
        if (explicit && this_call) {
            target = p->record;
            target_type = self_type;
        }
    }
    if (target == V_NO_RECORD && !explicit) {
        p->self = vala_allocate_class(p, type, receiver).wire;
        return;
    }
    if (target == V_NO_RECORD) cf_die(vala_line(p), "Vala: class has no base constructor");

    CfStr name = {0};
    VExpr args[MAX_CALL_ARGS];
    uint8_t count = 0;
    if (explicit) {
        p->pos++;
        if (vala_take(p, '.')) name = vala_name(p);
        VFunction *ctor = vala_function(p, target, (CfStr){0}, name, true);
        count = ctor ? typed_arguments(p, args, 0, ctor->params, ctor->count, target_type) : arguments(p, args, 0);
        vala_expect(p, ';', "';' after constructor chain");
    }
    for (uint16_t owner = target; owner != V_NO_RECORD; owner = p->unit->records[owner].parent) {
        const VFunction *ctor = vala_function(p, owner, (CfStr){0}, name, true);
        if (ctor) {
            if (ctor == p->function) cf_die(vala_line(p), "Vala: cyclic constructor chain");
            if (ctor->private && !ctor->external &&
                (!explicit || vala_peek(p).source != p->unit->tokens[ctor->body].source))
                cf_die(vala_line(p), "Vala: unable to chain to a private base constructor");
            if (!ctor->external) p->function->constructor_target = (uint16_t)(ctor - p->unit->functions) + 1;
            break;
        }
        if (name.len || count) break;
    }
    p->self = vala_base_construct(p, target_type, receiver, name, args, count, type,
                                  p->constructor_generics).wire;
    uint32_t initialized = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRNZ, p->self, initialized);
    vala_failed_precondition(p);
    vala_branch(p, OP_LABEL, V_NONE, initialized);
}

static uint16_t string_relative_offset(VParser *p, uint16_t offset, uint16_t length, uint16_t zero) {
    uint16_t negative = compare(p, offset, zero, CC_LT, 0).wire;
    uint16_t relative = vala_op(p, OP_ADD, length, offset);
    return vala_node(p, OP_MUX, FLAG_PURE, 0, relative, offset, negative, 0);
}

static VExpr string_interval(VParser *p, VExpr value, VExpr start, VExpr end, bool slice) {
    VType text = VT(V_STRING), word = VT(cf_ptr_size() == 4 ? TY_U32 : TY_U64);
    VType offset_type = VT(vala_builtin_type(CF_STR_LIT("long"), (CfStr){0}));
    value = vala_rvalue(p, value);
    VExpr borrowed = value;
    borrowed.owned_reference = false;
    const VBinding *strlen_fn = vala_binding(CF_STR_LIT("Posix.strlen"), false);
    uint16_t length = vala_call_binding(p, strlen_fn, &borrowed, 1).wire;
    uint16_t zero = vala_int(p, 0);
    uint16_t offset = vala_convert(p, start, offset_type, false).wire;
    offset = string_relative_offset(p, offset, length, zero);
    uint16_t available = vala_op(p, OP_SUB, length, offset);
    uint16_t count = available;
    if (end.wire != V_NONE) {
        uint16_t bound = vala_convert(p, end, offset_type, false).wire;
        if (slice) {
            uint16_t stop = string_relative_offset(p, bound, length, zero);
            count = vala_op(p, OP_SUB, stop, offset);
        } else {
            uint16_t rest = compare(p, bound, zero, CC_LT, 0).wire;
            count = vala_node(p, OP_MUX, FLAG_PURE, 0, available, bound, rest, 0);
        }
    }

    VExpr output = {.type = text, .place = V_SLOT, .wire = vala_slot(p, text), .managed_string = true};
    uint32_t invalid = cf_new_label(vala_line(p)), done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, compare(p, offset, length, CC_LS, 0).wire, invalid);
    vala_branch(p, OP_BRZ, compare(p, count, available, CC_LS, 0).wire, invalid);
    const char *symbol = vala_posix_profile() ? "strndup" : "g_strndup";
    VBinding duplicate = {.path = symbol, .symbol = symbol, .result = text, .params = {text, word}, .count = 2,
                          .flags = V_BIND_OWNED_RESULT | (vala_posix_profile() ? 0 : V_BIND_GLIB)};
    VExpr args[] = {vala_value(text, vala_op(p, OP_ADD, value.wire, offset)), vala_value(word, count)};
    vala_assign(p, output, vala_call_binding(p, &duplicate, args, 2), true);
    vala_branch(p, OP_JMP, V_NONE, done);
    vala_branch(p, OP_LABEL, V_NONE, invalid);
    if (!vala_posix_profile()) {
        VBinding warning = {.path = "g_return_if_fail_warning", .symbol = "g_return_if_fail_warning",
                            .result = VT(TY_VOID), .params = {text, text, text}, .count = 3, .flags = V_BIND_GLIB};
        VExpr diagnostic[] = {vala_value(text, zero), literal_string(p, slice ? "string.slice" : "string.substring"),
                              literal_string(p, "requested range is inside the string")};
        vala_call_binding(p, &warning, diagnostic, 3);
    }
    vala_assign(p, output, vala_value(text, zero), true);
    vala_branch(p, OP_LABEL, V_NONE, done);
    vala_discard(p, value);
    VExpr result = vala_rvalue(p, output);
    result.owned_reference = true;
    return result;
}

static VExpr array_slice(VParser *p, VExpr value, VExpr start) {
    if (value.type.array != 1) cf_die(vala_line(p), "Vala: slice requires a one-dimensional array");
    value = vala_rvalue(p, value);
    VExpr stop = vala_kind(p) == ']' ? vala_value(VT(TY_I32), value.length) : vala_rvalue(p, vala_expr(p));
    vala_expect(p, ']', "']' after slice");
    if (!vala_is_numeric(start.type) || vala_flags(start.type) ||
        !vala_is_numeric(stop.type) || vala_flags(stop.type))
        cf_die(vala_line(p), "Vala: slice bounds must be integers");
    uint16_t ordered = vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LS,
                                 start.wire, stop.wire, V_NONE, 0);
    uint16_t in_range = vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LS,
                                  stop.wire, value.length, V_NONE, 0);
    vala_abort_unless(p, vala_op(p, OP_AND, ordered, in_range));
    VType element = vala_array_element(value.type);
    uint16_t offset = vala_op(p, OP_MUL, start.wire, vala_int(p, vala_size(p, element)));
    VExpr slice = vala_value(value.type, vala_op(p, OP_ADD, value.wire, offset));
    slice.type.unowned = true;
    slice.constant = value.constant;
    slice.read_only = value.read_only;
    slice.length = vala_op(p, OP_SUB, stop.wire, start.wire);
    if (value.owned_reference) {
        slice.type.unowned = false;
        slice = vala_own(p, slice);
        vala_discard(p, value);
    }
    return slice;
}

static VExpr custom_index(VParser *p, VExpr receiver) {
    const VToken *end = p->unit->tokens + p->pos;
    for (unsigned depth = 1; depth; end++) {
        if (end->kind == V_EOF) cf_die(vala_line(p), "Vala: expected ']' after indices");
        if (end->kind == '[') depth++;
        if (end->kind == ']') depth--;
    }
    bool setter = assignment_operator(end->kind);
    if (end->kind == V_INC || end->kind == V_DEC)
        cf_die(end->line, "Vala: increment and decrement require storage");
    CfStr name = setter ? CF_STR_LIT("set") : CF_STR_LIT("get");
    VFunction *method = vala_function(p, receiver.type.base - TY_STRUCT_BASE, (CfStr){0}, name, false);
    if (!method || !method->receiver || method->async || !vala_can_call(p, method) ||
        setter != vala_types_equal(method->result, VT(TY_VOID)))
        cf_die(vala_line(p), "Vala: indexing requires an accessible '%.*s' method", CF_STR_FMT(name));
    receiver = vala_rvalue(p, receiver);
    bool temporary = receiver.owned_reference;
    receiver = hold_reference(p, receiver);
    const VTemporary *outer = p->temporaries;
    VTemporary temporaries[MAX_CALL_ARGS + 1];
    VExpr args[MAX_CALL_ARGS];
    track_temporary(p, &temporaries[0], &receiver);
    unsigned count = 0;
    do {
        if (count + setter >= method->count) cf_die(vala_line(p), "Vala: too many indices");
        const VParam *param = &p->unit->params[method->params + count];
        args[count] = hold_reference(p, vala_expected_expr(p, vala_generic_view(p, param->type, receiver.type)));
        track_temporary(p, &temporaries[count + 1], &args[count]);
        count++;
    } while (vala_take(p, ','));
    vala_expect(p, ']', "']' after indices");
    if (setter) {
        /* valac lowers both assignment forms to set(indices, rhs). */
        p->pos++;
        const VParam *param = &p->unit->params[method->params + count];
        args[count++] = vala_expected_expr(p, vala_generic_view(p, param->type, receiver.type));
    }
    p->temporaries = outer;
    VType result_type = vala_generic_view(p, method->result, receiver.type);
    if (temporary && result_type.unowned) {
        result_type.unowned = false;
        if (vala_owns_storage(p, result_type)) {
            VExpr borrowed = receiver;
            borrowed.owned_reference = false;
            track_temporary(p, &temporaries[0], &receiver);
            VExpr result = vala_call_function(p, method, borrowed, args, count);
            p->temporaries = outer;
            result.type = result_type;
            result = vala_own(p, result);
            vala_discard(p, receiver);
            return result;
        }
    }
    return vala_call_function(p, method, receiver, args, count);
}

static VExpr indexed(VParser *p, VExpr value) {
    bool string_index = vala_types_equal(value.type, VT(V_STRING));
    bool collection = vala_is_class(p, value.type) &&
                      p->unit->records[value.type.base - TY_STRUCT_BASE].collection;
    if (!collection && (vala_is_class(p, value.type) || vala_is_struct(p, value.type)))
        return custom_index(p, value);
    bool temporary = value.owned_reference;
    if (string_index || collection) value = hold_reference(p, value);
    VTemporary retained;
    track_temporary(p, &retained, &value);
    VExpr index = vala_kind(p) == ':' ? vala_value(VT(TY_I32), vala_int(p, 0)) : vala_expr(p);
    index = collection ? hold_reference(p, index) : vala_rvalue(p, index);
    if (vala_take(p, ':')) {
        if (string_index) {
            VExpr end = vala_kind(p) == ']' ? vala_value(VT(TY_VOID), V_NONE) : vala_expr(p);
            vala_expect(p, ']', "']' after slice");
            p->temporaries = retained.parent;
            return string_interval(p, value, index, end, true);
        }
        VExpr slice = array_slice(p, value, index);
        p->temporaries = retained.parent;
        return slice;
    }
    VExpr indices[V_MAX_ARRAY_RANK] = {index};
    unsigned dimensions = 1;
    while (vala_take(p, ',')) {
        if (dimensions >= value.type.array)
            cf_die(vala_line(p), "Vala: too many array indices");
        indices[dimensions++] = vala_rvalue(p, vala_expr(p));
    }
    vala_expect(p, ']', "']'");
    p->temporaries = retained.parent;
    VExpr item;
    if (vala_collection_index(p, value, index, temporary, &item)) return item;
    for (unsigned i = 0; i < dimensions; i++) {
        if (indices[i].type.boxed_value)
            indices[i] = vala_convert(p, indices[i], vala_box_contents(indices[i].type), false);
        if (!vala_is_numeric(indices[i].type) || vala_flags(indices[i].type))
            cf_die(vala_line(p), "Vala: array index must be an integer");
    }
    index = indices[0];
    VType element = value.type;
    if (element.array) element.array = false;
    else if (element.stars) element.stars--;
    else if (string_index) element = (VType){.base = TY_I8, .byte_char = true};
    else cf_die(vala_line(p), "Vala: expected array, pointer, or string");
    if (vala_types_equal(element, VT(TY_VOID))) cf_die(vala_line(p), "Vala: cannot index void*");
    value = vala_rvalue(p, value);
    VExpr result;
    if (value.type.array) {
        if (dimensions != value.type.array)
            cf_die(vala_line(p), "Vala: array requires %u indices", value.type.array);
        bool checked = dimensions > 1 || (g_cf.cli_flags & CLI_CHECKED_VIEWS);
        uint16_t offset = index.wire, valid = V_NONE;
        for (unsigned i = 0; i < dimensions; i++) {
            if (checked) {
                uint16_t in_range = vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO,
                                              indices[i].wire, value.lengths[i], V_NONE, 0);
                uint64_t proven;
                if (!vala_contract_value(p, in_range, &proven) || !proven)
                    valid = valid == V_NONE ? in_range : vala_op(p, OP_AND, valid, in_range);
            }
            if (i) {
                offset = vala_op(p, OP_MUL, offset, value.lengths[i]);
                offset = vala_op(p, OP_ADD, offset, indices[i].wire);
            }
        }
        if (valid != V_NONE) vala_abort_unless(p, valid);
        result = vala_array_item(p, value, offset);
    } else {
        uint32_t size = vala_size(p, element);
        uint16_t off = size == 1 ? index.wire : vala_op(p, OP_MUL, index.wire, vala_int(p, size));
        result = (VExpr){.type = element, .place = V_MEMORY,
                         .wire = vala_op(p, OP_ADD, value.wire, off), .length = V_NONE};
    }
    if (string_index) {
        result = vala_rvalue(p, result);
        vala_discard(p, value);
    }
    if (value.type.array && value.owned_reference) {
        result = vala_rvalue(p, result);
        if (vala_is_struct(p, result.type) || vala_owns_storage(p, result.type))
            result = vala_own(p, result);
        vala_discard(p, value);
    }
    return result;
}

static bool string_trim(VParser *p, VExpr receiver, CfStr name, VExpr *result) {
    if (!vala_has_glib()) return false;
    bool strip = cf_str_eq(name, CF_STR_LIT("strip"));
    bool leading = strip || cf_str_eq(name, CF_STR_LIT("chug"));
    bool trailing = strip || cf_str_eq(name, CF_STR_LIT("chomp"));
    if (!leading && !trailing) return false;
    vala_expect(p, '(', "'('");
    vala_expect(p, ')', "')' after string trimming method");

    receiver = vala_rvalue(p, receiver);
    VExpr borrowed = receiver;
    borrowed.owned_reference = false;
    *result = vala_own(p, borrowed);
    vala_discard(p, receiver);
    borrowed = *result;
    borrowed.owned_reference = false;
    VBinding trim = {.path = "string.trim", .result = {.base = V_STRING, .unowned = true},
                     .params = {VT(V_STRING)}, .count = 1, .flags = V_BIND_GLIB};
    if (leading) {
        trim.symbol = "g_strchug";
        vala_call_binding(p, &trim, &borrowed, 1);
    }
    if (trailing) {
        trim.symbol = "g_strchomp";
        vala_call_binding(p, &trim, &borrowed, 1);
    }
    return true;
}

static VExpr string_contains(VParser *p, VExpr text, VExpr needle) {
    VExpr args[] = {text, needle};
    const VBinding search = {.path = "strstr", .symbol = "strstr", .result = VP(TY_VOID),
                             .params = {VT(V_STRING), VT(V_STRING)}, .count = 2};
    VExpr found = vala_call_binding(p, &search, args, 2);
    return compare(p, found.wire, vala_int(p, 0), CC_NE, 0);
}

static bool string_search(VParser *p, VExpr receiver, CfStr name, VExpr *result) {
    bool contains = cf_str_eq(name, CF_STR_LIT("contains"));
    bool first = cf_str_eq(name, CF_STR_LIT("index_of"));
    bool last = cf_str_eq(name, CF_STR_LIT("last_index_of"));
    bool first_char = cf_str_eq(name, CF_STR_LIT("index_of_char"));
    bool last_char = cf_str_eq(name, CF_STR_LIT("last_index_of_char"));
    if (!contains && !first && !last && !first_char && !last_char) return false;

    VExpr args[MAX_CALL_ARGS] = {hold_reference(p, receiver)};
    uint8_t count = arguments(p, args, 1);
    if (count < 2 || count > (contains ? 2 : 3))
        cf_die(vala_line(p), "Vala: wrong number of '%.*s' arguments", CF_STR_FMT(name));
    if (contains) {
        *result = string_contains(p, args[0], args[1]);
        return true;
    }
    VType integer = VT(TY_I32), pointer = VP(TY_VOID);
    VType word = VT(cf_ptr_size() == 4 ? TY_U32 : TY_U64);
    uint16_t base = args[0].wire, start = base;
    uint16_t missing = vala_int(p, -1);
    VExpr offset = {.type = integer, .place = V_SLOT, .wire = vala_slot(p, integer)};
    uint32_t done = cf_new_label(vala_line(p));
    vala_assign(p, offset, vala_value(integer, missing), true);
    if (count == 3) {
        VExpr index = vala_convert(p, args[2], integer, false);
        VExpr borrowed = args[0];
        borrowed.owned_reference = false;
        const VBinding *length = vala_binding(CF_STR_LIT("Posix.strlen"), false);
        VExpr size = vala_call_binding(p, length, &borrowed, 1);
        uint16_t in_range = compare(p, index.wire, size.wire, CC_LS, 0).wire;
        vala_branch(p, OP_BRZ, in_range, done);
        start = vala_op(p, OP_ADD, base, index.wire);
    }

    bool character = first_char || last_char;
    const char *symbol = first_char ? "g_utf8_strchr" : last_char ? "g_utf8_strrchr" : last ? "g_strrstr" : "strstr";
    VBinding search = {.path = symbol, .symbol = symbol, .result = pointer,
                       .params = {pointer, VT(V_STRING)}, .count = 2,
                       .flags = character || last ? V_BIND_GLIB : 0};
    VExpr needle = args[1];
    needle.owned_reference = false;
    VExpr inputs[] = {vala_value(pointer, start), needle, {0}};
    if (character) {
        search.params[1] = VT(cf_ptr_size() == 4 ? TY_I32 : TY_I64);
        search.params[2] = VT(TY_U32);
        search.count = 3;
        inputs[1] = vala_value(search.params[1], missing);
        inputs[2] = needle;
    }
    VExpr found = vala_call_binding(p, &search, inputs, search.count);
    vala_branch(p, OP_BRZ, found.wire, done);
    uint16_t delta = vala_op(p, OP_SUB, found.wire, base);
    vala_assign(p, offset, vala_convert(p, vala_value(word, delta), integer, true), true);
    vala_branch(p, OP_LABEL, V_NONE, done);
    *result = vala_rvalue(p, offset);
    for (uint8_t i = 0; i < count; i++) vala_discard(p, args[i]);
    return true;
}

static VExpr decode_utf8_char(VParser *p, VType unicode, uint16_t start) {
    VType pointer = VP(TY_VOID);
    const VBinding decode = {.path = "g_utf8_get_char", .symbol = "g_utf8_get_char",
                              .result = unicode, .params = {pointer}, .count = 1, .flags = V_BIND_GLIB};
    return vala_call_binding(p, &decode, (VExpr[]){vala_value(pointer, start)}, 1);
}

enum StringCharOperation { STRING_CHAR_AT, STRING_CHAR_NEXT, STRING_CHAR_PREVIOUS };

static VExpr string_unicode_char(VParser *p, VExpr receiver, enum StringCharOperation operation) {
    VExpr args[MAX_CALL_ARGS] = {hold_reference(p, receiver)};
    uint8_t count = arguments(p, args, 1);
    VType integer = VT(TY_I32), unicode = {.base = TY_U32, .unicode_char = true};
    VType pointer = VP(TY_VOID);
    VExpr index = vala_value(integer, vala_int(p, 0));
    VExpr offset = {.type = integer, .place = V_MEMORY};
    bool step = operation != STRING_CHAR_AT;
    if (step) {
        if (count != 3 || args[1].argument_mode != V_REF || args[2].argument_mode != V_OUT ||
            !vala_types_equal(args[1].type, VP(TY_I32)) || !vala_types_equal(args[2].type, VP(TY_U32)))
            cf_die(vala_line(p), "Vala: '%s' requires ref int and out unichar",
                   operation == STRING_CHAR_NEXT ? "get_next_char" : "get_prev_char");
        offset.wire = args[1].wire;
        index = vala_rvalue(p, offset);
    } else {
        if (count > 2 || (count == 2 && args[1].argument_mode != V_IN))
            cf_die(vala_line(p), "Vala: get_char accepts one optional byte offset");
        if (count == 2) index = vala_convert(p, args[1], VT(cf_long_size() == 4 ? TY_I32 : TY_I64), false);
    }
    uint16_t start = vala_op(p, OP_ADD, args[0].wire, index.wire);
    VExpr target = {.type = unicode, .place = V_MEMORY};
    if (step) {
        target.wire = args[2].wire;
        target.assignment_local = args[2].assignment_local;
    }
    if (operation == STRING_CHAR_PREVIOUS) {
        const VBinding previous = {.path = "g_utf8_find_prev_char", .symbol = "g_utf8_find_prev_char",
                                    .result = pointer, .params = {pointer, pointer},
                                    .count = 2, .flags = V_BIND_GLIB};
        VExpr base = vala_value(pointer, args[0].wire);
        VExpr prior = vala_call_binding(p, &previous, (VExpr[]){base, vala_value(pointer, start)}, 2);
        VExpr character = {.type = unicode, .place = V_SLOT, .wire = vala_slot(p, unicode)};
        vala_assign(p, character, vala_value(unicode, vala_int(p, 0)), true);
        uint32_t done = cf_new_label(vala_line(p));
        vala_branch(p, OP_BRZ, prior.wire, done);
        uint16_t delta = vala_op(p, OP_SUB, prior.wire, base.wire);
        VType word = VT(cf_ptr_size() == 4 ? TY_I32 : TY_I64);
        vala_assign(p, offset, vala_convert(p, vala_value(word, delta), integer, true), false);
        vala_assign(p, character, decode_utf8_char(p, unicode, prior.wire), false);
        vala_branch(p, OP_LABEL, V_NONE, done);
        vala_assign(p, target, character, true);
        vala_discard(p, args[0]);
        return compare(p, prior.wire, vala_int(p, 0), CC_NE, 0);
    }
    VExpr value = decode_utf8_char(p, unicode, start);
    if (step) {
        vala_assign(p, target, value, true);
        uint32_t done = cf_new_label(vala_line(p));
        vala_branch(p, OP_BRZ, value.wire, done);
        const VBinding skip_table = {.path = "g_utf8_skip", .symbol = "g_utf8_skip",
                                     .result = pointer, .flags = V_BIND_GLIB};
        uint16_t table = vala_load_pointer(p, vala_binding_address(p, &skip_table).wire, 0);
        uint16_t byte = vala_node(p, OP_MEM_LD, FLAG_PURE, MEM_U8, start, V_NONE, V_NONE, 0);
        uint16_t entry = vala_op(p, OP_ADD, table, byte);
        uint16_t width = vala_node(p, OP_MEM_LD, FLAG_PURE, MEM_U8, entry, V_NONE, V_NONE, 0);
        vala_assign(p, offset, vala_value(integer, vala_op(p, OP_ADD, index.wire, width)), false);
        vala_branch(p, OP_LABEL, V_NONE, done);
    }
    vala_discard(p, args[0]);
    return step ? compare(p, value.wire, vala_int(p, 0), CC_NE, 0) : value;
}

static VExpr string_character_offset(VParser *p, VExpr receiver) {
    VExpr args[MAX_CALL_ARGS] = {hold_reference(p, receiver)};
    if (arguments(p, args, 1) != 2)
        cf_die(vala_line(p), "Vala: index_of_nth_char requires a character index");
    VType index_type = VT(cf_long_size() == 4 ? TY_I32 : TY_I64);
    const VBinding locate = {.path = "string.index_of_nth_char", .symbol = "g_utf8_offset_to_pointer",
                             .result = VP(TY_VOID), .params = {VT(V_STRING), index_type},
                             .count = 2, .flags = V_BIND_GLIB};
    VExpr text = args[0];
    text.owned_reference = false;
    VExpr position = vala_call_binding(p, &locate, (VExpr[]){text, args[1]}, 2);
    uint16_t delta = vala_op(p, OP_SUB, position.wire, text.wire);
    vala_discard(p, args[0]);
    VType word = VT(cf_ptr_size() == 4 ? TY_I32 : TY_I64);
    return vala_convert(p, vala_value(word, delta), VT(TY_I32), true);
}

static VExpr string_replace(VParser *p, VExpr receiver) {
    VExpr args[MAX_CALL_ARGS] = {hold_reference(p, receiver)};
    if (arguments(p, args, 1) != 3)
        cf_die(vala_line(p), "Vala: string.replace expects a search string and a replacement");
    VType text = VT(V_STRING), integer = VT(TY_I32), pointer = VP(TY_VOID);
    VType ssize = VT(cf_ptr_size() == 4 ? TY_I32 : TY_I64);
    VType error = {.base = TY_VOID, .stars = 2};
    VExpr source = vala_convert(p, args[0], text, false);
    VExpr pattern = vala_convert(p, args[1], text, false);
    VExpr replacement = vala_convert(p, args[2], text, false);
    source.owned_reference = pattern.owned_reference = replacement.owned_reference = false;
    VExpr output = {.type = text, .place = V_SLOT, .wire = vala_slot(p, text), .managed_string = true};
    uint16_t zero = vala_int(p, 0);
    uint32_t original = cf_new_label(vala_line(p)), done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, vala_node(p, OP_MEM_LD, FLAG_PURE, MEM_U8, source.wire, V_NONE, V_NONE, 0), original);
    vala_branch(p, OP_BRZ, vala_node(p, OP_MEM_LD, FLAG_PURE, MEM_U8, pattern.wire, V_NONE, V_NONE, 0), original);
    vala_branch(p, OP_BRNZ, vala_equal(p, pattern, replacement), original);

    VBinding escape = {.path = "string.replace", .symbol = "g_regex_escape_string", .result = text,
                       .params = {text, integer}, .count = 2, .flags = V_BIND_GLIB | V_BIND_OWNED_RESULT};
    VExpr escaped = vala_call_binding(p, &escape, (VExpr[]){pattern, vala_value(integer, vala_int(p, -1))}, 2);
    VType flags = VT(TY_U32);
    VExpr no_flags = vala_value(flags, zero), no_error = vala_value(error, zero);
    VBinding create = {.path = "string.replace", .symbol = "g_regex_new", .result = pointer,
                       .params = {text, flags, flags, error}, .count = 4, .flags = V_BIND_GLIB};
    VExpr regex = vala_call_binding(p, &create, (VExpr[]){escaped, no_flags, no_flags, no_error}, 4);
    vala_abort_unless(p, regex.wire);
    VBinding replace = {.path = "string.replace", .symbol = "g_regex_replace_literal", .result = text,
                        .params = {pointer, text, ssize, integer, text, flags, error},
                        .count = 7, .flags = V_BIND_GLIB | V_BIND_OWNED_RESULT};
    VExpr params[] = {regex, source, vala_value(ssize, vala_int(p, -1)), vala_value(integer, zero),
                      replacement, no_flags, no_error};
    VExpr result = vala_call_binding(p, &replace, params, 7);
    VBinding release = {.path = "string.replace", .symbol = "g_regex_unref", .result = VT(TY_VOID),
                        .params = {pointer}, .count = 1, .flags = V_BIND_GLIB};
    vala_call_binding(p, &release, &regex, 1);
    vala_abort_unless(p, result.wire);
    vala_assign(p, output, result, true);
    vala_branch(p, OP_JMP, V_NONE, done);
    vala_branch(p, OP_LABEL, V_NONE, original);
    vala_assign(p, output, source, true);
    vala_branch(p, OP_LABEL, V_NONE, done);
    for (uint8_t i = 0; i < 3; i++) vala_discard(p, args[i]);
    result = vala_rvalue(p, output);
    result.owned_reference = true;
    return result;
}

static VExpr literal_string(VParser *p, const char *text) {
    return vala_constant(p, (VConstant){.type = VT(V_STRING), .string_literal = true,
                                       .bits = cf_store_literal(text, strlen(text) + 1)});
}

static VExpr string_joinv(VParser *p) {
    VExpr args[MAX_CALL_ARGS];
    if (arguments(p, args, 0) != 2 || args[0].argument_mode != V_IN || args[1].argument_mode != V_IN)
        cf_die(vala_line(p), "Vala: string.joinv expects a separator and an array of strings");
    VType text = VT(V_STRING), strings = {.base = V_STRING, .array = 1};
    VType integer = VT(TY_I32), pointer = VP(TY_VOID);
    VExpr separator = vala_convert(p, args[0], text, false);
    VExpr source = vala_convert(p, args[1], strings, false);
    VExpr empty = literal_string(p, "");
    VExpr output = {.type = text, .place = V_SLOT, .wire = vala_slot(p, text), .managed_string = true};
    VExpr vector = {.type = pointer, .place = V_SLOT, .wire = vala_slot(p, pointer)};
    VExpr allocation = vector;
    allocation.wire = vala_slot(p, pointer);
    uint16_t zero = vala_int(p, 0);
    vala_assign(p, allocation, vala_value(pointer, zero), true);
    vala_assign(p, vector, vala_value(pointer, source.wire), true);
    uint32_t use_empty = cf_new_label(vala_line(p)), join = cf_new_label(vala_line(p));
    uint32_t loop = cf_new_label(vala_line(p)), done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, source.wire, use_empty);
    vala_branch(p, OP_BRNZ, compare(p, source.length, vala_int(p, -1), CC_EQ, 0).wire, join);

    /* A slice need not end in a null pointer. Build a terminated vector
     * and map null entries within a sized array to empty strings. */
    VExpr terminated = vala_new_array(p, source);
    vala_assign(p, allocation, vala_value(pointer, terminated.wire), true);
    vala_assign(p, vector, vala_value(pointer, terminated.wire), true);
    VExpr cursor = {.type = integer, .place = V_SLOT, .wire = vala_slot(p, integer)};
    vala_assign(p, cursor, vala_value(integer, zero), true);
    vala_branch(p, OP_LABEL, V_NONE, loop);
    uint16_t index = vala_rvalue(p, cursor).wire;
    vala_branch(p, OP_BRNZ, compare(p, index, source.length, CC_GE, 0).wire, join);
    VExpr item = vala_rvalue(p, vala_array_item(p, source, index));
    uint16_t present = compare(p, item.wire, zero, CC_NE, 0).wire;
    uint16_t entry = vala_node(p, OP_MUX, FLAG_PURE, 0, item.wire, empty.wire, present, 0);
    uint16_t offset = vala_op(p, OP_MUL, index, vala_int(p, cf_ptr_size()));
    vala_store_pointer(p, vala_op(p, OP_ADD, terminated.wire, offset), 0, entry);
    vala_assign(p, cursor, vala_value(integer, vala_op(p, OP_ADD, index, vala_int(p, 1))), false);
    vala_branch(p, OP_JMP, V_NONE, loop);

    vala_branch(p, OP_LABEL, V_NONE, join);
    separator.owned_reference = false;
    VBinding binding = {.path = "string.joinv", .symbol = "g_strjoinv", .result = text,
                        .params = {text, pointer}, .count = 2, .flags = V_BIND_GLIB | V_BIND_OWNED_RESULT};
    VExpr joined = vala_call_binding(p, &binding, (VExpr[]){separator, vala_rvalue(p, vector)}, 2);
    vala_assign(p, output, joined, true);
    vala_branch(p, OP_JMP, V_NONE, done);
    vala_branch(p, OP_LABEL, V_NONE, use_empty);
    vala_assign(p, output, empty, true);
    vala_branch(p, OP_LABEL, V_NONE, done);
    vala_free(p, vala_rvalue(p, allocation).wire);
    vala_discard(p, args[0]);
    vala_discard(p, args[1]);
    VExpr result = vala_rvalue(p, output);
    result.owned_reference = true;
    return result;
}

static bool character_method(VParser *p, VExpr receiver, CfStr name, VExpr *out) {
    VType type = receiver.type;
    if (type.stars || type.array || type.boxed_value || !(type.byte_char || type.unicode_char) ||
        !vala_has_glib()) return false;
    static const char *const ascii_predicates[] = {
        "isalnum", "isalpha", "iscntrl", "isdigit", "isgraph", "islower",
        "isprint", "ispunct", "isspace", "isupper", "isxdigit",
    };
    static const char *const unicode_predicates[] = {
        "validate", "ismark", "istitle", "isdefined", "iswide", "iswide_cjk", "iszerowidth",
    };
    uint16_t ascii_mask = 0;
    for (size_t i = 0; i < sizeof(ascii_predicates) / sizeof(*ascii_predicates); i++)
        if (cf_str_eq(name, cf_str_cstr(ascii_predicates[i]))) ascii_mask = 1u << i;
    bool predicate = ascii_mask != 0;
    if (type.unicode_char)
        for (size_t i = 0; i < sizeof(unicode_predicates) / sizeof(*unicode_predicates); i++)
            predicate |= cf_str_eq(name, cf_str_cstr(unicode_predicates[i]));
    bool digit = cf_str_eq(name, CF_STR_LIT("digit_value")) || cf_str_eq(name, CF_STR_LIT("xdigit_value"));
    bool letter = cf_str_eq(name, CF_STR_LIT("tolower")) || cf_str_eq(name, CF_STR_LIT("toupper")) ||
                  (type.unicode_char && cf_str_eq(name, CF_STR_LIT("totitle")));
    if (!predicate && !digit && !letter) return false;
    receiver = vala_rvalue(p, receiver);
    vala_expect(p, '(', "'('");
    vala_expect(p, ')', "')' after character method");
    if (type.byte_char && predicate) {
        /* GLib's locale-independent ASCII predicates index its exported table. */
        const VBinding table = {.path = "g_ascii_table", .symbol = "g_ascii_table",
                                .result = VP(TY_VOID), .flags = V_BIND_GLIB};
        uint16_t address = vala_load_pointer(p, vala_binding_address(p, &table).wire, 0);
        uint16_t index = vala_convert(p, receiver, VT(TY_U8), true).wire;
        uint16_t entry = vala_op(p, OP_ADD, address, vala_op(p, OP_ADD, index, index));
        uint16_t flags = vala_node(p, OP_MEM_LD, FLAG_PURE, MEM_U16, entry, V_NONE, V_NONE, 0);
        uint16_t matched = vala_op(p, OP_AND, flags, vala_int(p, ascii_mask));
        *out = compare(p, matched, vala_int(p, 0), CC_NE, 0);
    } else {
        char symbol[CF_IDENT_SIZE];
        snprintf(symbol, sizeof(symbol), "%s%.*s", type.byte_char ? "g_ascii_" : "g_unichar_", CF_STR_FMT(name));
        const VBinding bind = {.path = symbol, .symbol = symbol, .flags = V_BIND_GLIB, .params = {type},
                               .count = 1, .result = predicate ? VT(TY_BOOL) : digit ? VT(TY_I32) : type};
        *out = vala_call_binding(p, &bind, &receiver, 1);
    }
    return true;
}

static bool scalar_to_string(VParser *p, VExpr receiver, CfStr name, VExpr *result) {
    VType type = receiver.type;
    bool boolean = vala_types_equal(type, VT(TY_BOOL));
    if (!cf_str_eq(name, CF_STR_LIT("to_string")) || (!boolean && !vala_is_numeric(type)))
        return false;
    receiver = vala_rvalue(p, receiver);
    bool utf8 = type.unicode_char;
    bool ascii_double = type.base == TY_F64;
    if ((utf8 || ascii_double) && !vala_has_glib()) return false;
    VExpr args[MAX_CALL_ARGS];
    uint8_t count = arguments(p, args, 0);
    if (count > (boolean || utf8 || ascii_double ? 0 : 1))
        cf_die(vala_line(p), "Vala: wrong number of to_string arguments");
    if (boolean) {
        uint16_t yes = literal_string(p, "true").wire;
        uint16_t no = literal_string(p, "false").wire;
        uint16_t text = vala_node(p, OP_MUX, FLAG_PURE, 0, yes, no, receiver.wire, 0);
        *result = vala_own(p, vala_value(VT(V_STRING), text));
    } else if (utf8) {
        VType pointer = VP(TY_VOID);
        VBinding convert = {.path = "unichar.to_string", .symbol = "g_unichar_to_utf8", .result = VT(TY_I32),
                            .params = {VT(TY_U32), pointer}, .count = 2, .flags = V_BIND_GLIB};
        uint16_t buffer = vala_stack(p, 7, 1);
        VExpr len = vala_call_binding(p, &convert, (VExpr[]){receiver, vala_value(pointer, buffer)}, 2);
        VExpr end = {.type = VT(TY_U8), .place = V_MEMORY, .wire = vala_op(p, OP_ADD, buffer, len.wire)};
        vala_assign(p, end, vala_value(end.type, vala_int(p, 0)), true);
        *result = vala_own(p, vala_value(VT(V_STRING), buffer));
    } else if (ascii_double) {
        enum { DTOSTR_BUFFER_SIZE = 39 };
        VType pointer = VP(TY_VOID), integer = VT(TY_I32);
        VBinding convert = {.path = "double.to_string", .symbol = "g_ascii_dtostr",
                            .result = {.base = V_STRING, .unowned = true},
                            .params = {pointer, integer, VT(TY_F64)}, .count = 3, .flags = V_BIND_GLIB};
        VExpr output[] = {vala_value(pointer, vala_stack(p, DTOSTR_BUFFER_SIZE, 1)),
                          vala_value(integer, vala_int(p, DTOSTR_BUFFER_SIZE)), receiver};
        *result = vala_own(p, vala_call_binding(p, &convert, output, 3));
    } else {
        static const char *formats[] = {
            [TY_I8] = "%hhi", [TY_U8] = "%hhu", [TY_I16] = "%hi", [TY_U16] = "%hu",
            [TY_I32] = "%i", [TY_U32] = "%u", [TY_I64] = "%lli", [TY_U64] = "%llu", [TY_F32] = "%g",
        };
        VExpr format = count ? args[0] : literal_string(p, type.byte_char ? "%c" : formats[type.base]);
        const VBinding *printf_fn = vala_method_binding(VT(V_STRING), CF_STR_LIT("printf"));
        *result = vala_call_binding(p, printf_fn, (VExpr[]){format, receiver}, 2);
    }
    return true;
}

static VExpr numeric_choice(VParser *p, VExpr a, VExpr b, VExpr when_true, VExpr when_false, bool greater) {
    VType type = a.type;
    bool uns = ty_is_unsigned(vala_abi_type(type));
    uint8_t comparison = greater ? (uns ? CC_HI : CC_GT) : (uns ? CC_LO : CC_LT);
    uint8_t flags = vala_flags(type);
    VExpr test = compare(p, a.wire, b.wire, comparison, flags);
    if (!flags) {
        uint16_t wire = vala_node(p, OP_MUX, FLAG_PURE, 0, when_true.wire, when_false.wire, test.wire, 0);
        return vala_value(type, wire);
    }
    VExpr value = {.type = type, .place = V_SLOT, .wire = vala_slot(p, type)};
    vala_assign(p, value, when_false, true);
    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, test.wire, done);
    vala_assign(p, value, when_true, true);
    vala_branch(p, OP_LABEL, V_NONE, done);
    return vala_rvalue(p, value);
}

static VExpr numeric_ordering(VParser *p, VType type, VExpr receiver, CfStr name) {
    bool clamp = receiver.wire != V_NONE;
    if (clamp) receiver = vala_rvalue(p, receiver);
    VExpr args[MAX_CALL_ARGS];
    if (arguments(p, args, 0) != 2)
        cf_die(vala_line(p), "Vala: '%.*s' expects two arguments", CF_STR_FMT(name));
    VExpr a = vala_convert(p, args[0], type, false);
    VExpr b = vala_convert(p, args[1], type, false);
    if (!clamp) return numeric_choice(p, a, b, a, b, cf_str_eq(name, CF_STR_LIT("max")));
    VExpr bounded = numeric_choice(p, receiver, a, a, receiver, false);
    return numeric_choice(p, receiver, b, b, bounded, true);
}

static VExpr string_bytes(VParser *p, VExpr receiver, bool copy) {
    receiver = vala_rvalue(p, receiver);
    VExpr borrowed = receiver;
    borrowed.owned_reference = false;
    const VBinding *length = vala_binding(CF_STR_LIT("Posix.strlen"), false);
    VExpr size = vala_convert(p, vala_call_binding(p, length, &borrowed, 1), VT(TY_I32), true);
    VType bytes = {.base = copy ? TY_I8 : TY_U8, .byte_char = copy, .array = 1, .unowned = true};
    VExpr view = vala_value(bytes, receiver.wire);
    view.length = size.wire;
    if (copy || receiver.owned_reference) view = vala_own(p, view);
    else view.read_only = true;
    vala_discard(p, receiver);
    return view;
}

static VExpr member(VParser *p, VExpr receiver, bool arrow) {
    CfStr name = vala_name(p);
    if (!arrow && vala_types_equal(receiver.type, VT(V_VA_LIST)) && cf_str_eq(name, CF_STR_LIT("arg"))) {
        VType type = p->expected;
        if (vala_kind(p) != '(') {
            vala_expect_type_open(p, "'<' after va_list.arg");
            type = vala_type(p, true);
            vala_type_close(p, "'>' after va_list.arg type");
        } else if (type.base == TY_VOID || type.base == UINT16_MAX) {
            cf_die(vala_line(p), "Vala: va_list.arg requires a type argument or an expected type");
        }
        vala_expect(p, '(', "'(' after va_list.arg");
        vala_expect(p, ')', "')' after va_list.arg");
        return vala_va_arg(p, receiver, type);
    }
    VExpr property;
    if (!arrow && vala_kind(p) != '(' && vala_collection_property(p, receiver, name, &property))
        return property;
    if (!arrow && cf_str_eq(name, CF_STR_LIT("data")) && vala_types_equal(receiver.type, VT(V_STRING)))
        return string_bytes(p, receiver, false);
    if (cf_str_eq(name, CF_STR_LIT("length")) && !arrow) {
        if (receiver.type.array) {
            receiver = vala_rvalue(p, receiver);
            unsigned dimension = 0;
            if (receiver.type.array > 1) {
                vala_expect(p, '[', "'[' after multidimensional array length");
                VExpr axis = vala_rvalue(p, vala_expr(p));
                vala_expect(p, ']', "']' after array dimension");
                if (!vala_is_numeric(axis.type) || vala_flags(axis.type))
                    cf_die(vala_line(p), "Vala: array length requires an integer dimension");
                const Node *node = &g_cf.nodes[axis.wire];
                if (node->op != OP_CONST || (uint64_t)g_cf.consts[node->imm] >= receiver.type.array)
                    cf_die(vala_line(p), "Vala: array length requires a constant dimension in range");
                dimension = (unsigned)g_cf.consts[node->imm];
            }
            vala_discard(p, receiver);
            return vala_value(VT(TY_I32), receiver.lengths[dimension]);
        }
        if (vala_types_equal(receiver.type, VT(V_STRING))) {
            const VBinding *fn = vala_binding(CF_STR_LIT("Posix.strlen"), false);
            return vala_convert(p, vala_call_binding(p, fn, &receiver, 1), VT(TY_I32), true);
        }
    }
    if (!arrow && vala_kind(p) == '(') {
        if (receiver.type.array && cf_str_eq(name, CF_STR_LIT("copy"))) {
            vala_expect(p, '(', "'(' after array copy");
            vala_expect(p, ')', "')' after array copy");
            receiver = vala_rvalue(p, receiver);
            VExpr borrowed = receiver;
            borrowed.owned_reference = false;
            VExpr copy = vala_own(p, borrowed);
            vala_discard(p, receiver);
            return copy;
        }
        if (vala_is_numeric(receiver.type) && cf_str_eq(name, CF_STR_LIT("clamp")))
            return numeric_ordering(p, receiver.type, receiver, name);
        VExpr text;
        if (scalar_to_string(p, receiver, name, &text) || character_method(p, receiver, name, &text))
            return text;
        const VBinding *binding = vala_method_binding(receiver.type, name);
        if (binding) {
            VExpr args[MAX_CALL_ARGS] = {hold_reference(p, receiver)};
            uint8_t count = arguments(p, args, 1);
            return vala_call_binding(p, binding, args, count);
        }
        if (vala_types_equal(receiver.type, VT(V_STRING))) {
            if (cf_str_eq(name, CF_STR_LIT("to_utf8"))) {
                vala_expect(p, '(', "'('");
                vala_expect(p, ')', "')' after to_utf8");
                return string_bytes(p, receiver, true);
            }
            bool substring = cf_str_eq(name, CF_STR_LIT("substring")), slice = cf_str_eq(name, CF_STR_LIT("slice"));
            if (substring || slice) {
                VExpr args[MAX_CALL_ARGS] = {hold_reference(p, receiver)};
                uint8_t count = arguments(p, args, 1);
                if (count < (slice ? 3 : 2) || count > 3)
                    cf_die(vala_line(p), "Vala: wrong number of '%.*s' arguments", CF_STR_FMT(name));
                VExpr end = count == 3 ? args[2] : vala_value(VT(TY_VOID), V_NONE);
                return string_interval(p, args[0], args[1], end, slice);
            }
            VExpr value;
            if (string_trim(p, receiver, name, &value)) return value;
            if (vala_has_glib()) {
                if (cf_str_eq(name, CF_STR_LIT("get_char")))
                    return string_unicode_char(p, receiver, STRING_CHAR_AT);
                if (cf_str_eq(name, CF_STR_LIT("get_next_char")))
                    return string_unicode_char(p, receiver, STRING_CHAR_NEXT);
                if (cf_str_eq(name, CF_STR_LIT("get_prev_char")))
                    return string_unicode_char(p, receiver, STRING_CHAR_PREVIOUS);
                if (cf_str_eq(name, CF_STR_LIT("index_of_nth_char"))) return string_character_offset(p, receiver);
            }
            if (vala_has_glib() && string_search(p, receiver, name, &value)) return value;
            if (vala_has_glib() && cf_str_eq(name, CF_STR_LIT("replace"))) return string_replace(p, receiver);
            int record = vala_find_record(p, (CfStr){0}, CF_STR_LIT("string"));
            if (record >= 0 && p->unit->records[record].binding_source) {
                VFunction *method = vala_function(p, (uint16_t)record, (CfStr){0}, name, false);
                if (method && method->receiver) return invoke(p, method, receiver);
            }
        }
    }
    VType type = receiver.type;
    if (arrow && type.stars) type.stars--;
    if (type.boxed_value && vala_is_struct(p, vala_box_contents(type))) {
        if (receiver.owned_reference)
            cf_die(vala_line(p), "Vala: bind a nullable struct before accessing its fields");
        VExpr storage = receiver;
        receiver = vala_convert(p, receiver, vala_box_contents(type), false);
        /* Accesses to a field use the payload address as writable storage. */
        receiver.read_only = storage.read_only;
        type = receiver.type;
    }
    if (!arrow && vala_is_enum(type)) {
        VFunction *method = vala_function(p, type.base - TY_STRUCT_BASE, (CfStr){0}, name, false);
        if (!method || !method->receiver || vala_kind(p) != '(')
            cf_die(vala_line(p), "Vala: unknown enum instance method '%.*s'", CF_STR_FMT(name));
        return invoke(p, method, receiver);
    }
    if (!vala_is_struct(p, type) && !vala_is_class(p, type))
        cf_die(vala_line(p), "Vala: member access requires a struct or class");
    uint16_t record = type.base - TY_STRUCT_BASE;
    const VRecord *decl = &p->unit->records[record];
    if (vala_kind(p) != '(' && decl->binding_source && cf_str_eq(decl->space, CF_STR_LIT("GLib")) &&
        cf_str_eq(decl->name, CF_STR_LIT("ByteArray")) &&
        (cf_str_eq(name, CF_STR_LIT("len")) || cf_str_eq(name, CF_STR_LIT("data")))) {
        receiver = vala_rvalue(p, receiver);
        VExpr field = {.type = VT(TY_U32), .place = V_MEMORY, .wire = receiver.wire,
                       .offset = (int32_t)cf_ptr_size()};
        VExpr value = vala_rvalue(p, field);
        if (cf_str_eq(name, CF_STR_LIT("data"))) {
            VType bytes = {.base = TY_U8, .array = 1, .unowned = true};
            VExpr view = vala_value(bytes, vala_load_pointer(p, receiver.wire, 0));
            view.length = vala_convert(p, value, VT(TY_I32), true).wire;
            value = receiver.owned_reference ? vala_own(p, view) : view;
        }
        vala_discard(p, receiver);
        return value;
    }
    if (vala_kind(p) != '(' && decl->foreign && cf_str_eq(decl->c_name, CF_STR_LIT("GString"))) {
        bool text = cf_str_eq(name, CF_STR_LIT("str"));
        bool length = cf_str_eq(name, CF_STR_LIT("len"));
        bool capacity = cf_str_eq(name, CF_STR_LIT("allocated_len"));
        if (text || length || capacity) {
            receiver = vala_rvalue(p, receiver);
            VExpr field = {.type = text ? VT(V_STRING) : VT(cf_ptr_size() == 4 ? TY_U32 : TY_U64),
                           .place = V_MEMORY, .wire = receiver.wire, .managed_string = text,
                           .offset = text ? 0 : (int32_t)cf_ptr_size() * (capacity ? 2 : 1)};
            VExpr value = vala_rvalue(p, field);
            if (text && receiver.owned_reference) value = vala_own(p, value);
            vala_discard(p, receiver);
            return value;
        }
    }
    VExpr native_field;
    if (vala_kind(p) != '(' && vala_param_spec_field(p, receiver, name, &native_field))
        return native_field;
    if (vala_is_error(p, type) && vala_kind(p) != '(')
        return vala_error_field(p, receiver, name);
    if (vala_is_error(p, type) && cf_str_eq(name, CF_STR_LIT("copy"))) {
        vala_expect(p, '(', "'('");
        vala_expect(p, ')', "')'");
        return vala_own(p, receiver);
    }
    if (vala_is_error(p, type) && cf_str_eq(name, CF_STR_LIT("matches"))) {
        VExpr error = hold_reference(p, receiver);
        VExpr args[MAX_CALL_ARGS] = {error};
        uint8_t count = arguments(p, args, 1);
        if (count != 3) cf_die(vala_line(p), "Vala: matches expects an error domain and code");
        const VBinding match = {.path = "error matches", .symbol = "g_error_matches", .result = VT(TY_BOOL),
                                .params = {VP(TY_VOID), VT(TY_U32), VT(TY_I32)}, .count = 3, .flags = V_BIND_GLIB};
        args[0] = vala_value(VP(TY_VOID), error.wire);
        VExpr result = vala_call_binding(p, &match, args, count);
        vala_discard(p, error);
        return result;
    }
    if (p->unit->records[record].collection && vala_kind(p) == '(') {
        VExpr storage = receiver;
        receiver = hold_reference(p, receiver);
        VExpr args[MAX_CALL_ARGS];
        VTemporary temporary;
        track_temporary(p, &temporary, &receiver);
        bool sort = cf_str_eq(name, CF_STR_LIT("sort"));
        if (p->unit->records[record].collection == V_COLLECTION_ARRAY &&
            (sort || cf_str_eq(name, CF_STR_LIT("sort_with_data")))) {
            vala_expect(p, '(', "'('");
            VExpr compare = vala_expected_expr(p, vala_collection_sort_type(p, receiver.type, sort));
            vala_expect(p, ')', "')' after comparator");
            p->temporaries = temporary.parent;
            vala_collection_sort(p, receiver, compare, sort);
            return vala_value(VT(TY_VOID), V_NONE);
        }
        bool remove = cf_str_eq(name, CF_STR_LIT("foreach_remove"));
        if (((decl->collection == V_COLLECTION_HASH || decl->collection == V_COLLECTION_SET) &&
             cf_str_eq(name, CF_STR_LIT("foreach"))) || (decl->collection == V_COLLECTION_HASH && remove)) {
            vala_expect(p, '(', "'(' before collection callback");
            VExpr callback = vala_expected_expr(p, vala_collection_foreach_type(p, receiver.type, remove));
            vala_expect(p, ')', "')' after collection callback");
            p->temporaries = temporary.parent;
            return vala_collection_foreach(p, receiver, callback, remove);
        }
        uint8_t count = arguments(p, args, 0);
        p->temporaries = temporary.parent;
        return vala_collection_method(p, storage, receiver, name, args, count);
    }
    if (vala_is_gobject(p, receiver.type) &&
        (vala_kind(p) == '<' || vala_kind(p) == '(') &&
        (cf_str_eq(name, CF_STR_LIT("set_data")) || cf_str_eq(name, CF_STR_LIT("get_data")) ||
         cf_str_eq(name, CF_STR_LIT("steal_data"))))
        return object_data(p, receiver, name);
    VNativeSignal signal = vala_find_signal(p, record, name);
    if (signal.name.len && !receiver.base_receiver) return signal_access(p, receiver, signal);
    VField *field = vala_field(p, record, name);
    if (vala_kind(p) == '(' && (!field || !vala_is_delegate(field->type))) {
        VFunction *fn = vala_function(p, record, (CfStr){0}, name, false);
        if (!fn)
            cf_die(vala_line(p), "Vala: unknown instance method '%.*s'", CF_STR_FMT(name));
        VExpr result = invoke(p, fn, fn->receiver ? receiver : vala_value(VT(TY_VOID), V_NONE));
        if (!fn->receiver) vala_discard(p, vala_rvalue(p, receiver));
        return result;
    }
    if (vala_kind(p) == '.') {
        VFunction *function = vala_function(p, record, (CfStr){0}, name, false);
        if (function && function->async) {
            p->pos++;
            CfStr operation = vala_name(p);
            if (!cf_str_eq(operation, CF_STR_LIT("begin")) && !cf_str_eq(operation, CF_STR_LIT("end")))
                cf_die(vala_line(p), "Vala: expected begin or end after async method");
            return invoke_async(p, function, receiver, operation);
        }
    }
    if (!field && (vala_is_delegate(p->expected) || wants_signal_method(p))) {
        VFunction *function = vala_function(p, record, (CfStr){0}, name, false);
        if (function) {
            VExpr result = function_reference(p, function, receiver);
            if (!function->receiver) vala_discard(p, receiver);
            return result;
        }
    }
    if (!field) cf_die(vala_line(p), "Vala: unknown field '%.*s'", CF_STR_FMT(name));
    if (!field->property && !vala_can_access(p, field->record, field->private, field->protected))
        cf_die(vala_line(p), "Vala: field '%.*s' is inaccessible", CF_STR_FMT(name));
    VExpr value = vala_project_member(p, field, receiver);
    value.persistent_field |= receiver.persistent_field && !receiver.type.unowned && !receiver.owned_reference;
    value.base_receiver = receiver.base_receiver;
    if (receiver.owned_reference) {
        if (vala_is_struct(p, value.type) && !vala_is_struct(p, type))
            cf_die(vala_line(p), "Vala: bind the instance before accessing this struct field");
        value = vala_rvalue(p, value);
        if (field->getter && (value.type.base == V_TYPE_PARAMETER ||
                             vala_types_equal(value.type, VT(V_STRING)) ||
                             (vala_is_class(p, value.type) && vala_can_retain_class(p, value.type))))
            value.type.unowned = false;
        if (value.type.array || vala_is_struct(p, value.type) || vala_owns_storage(p, value.type))
            value = vala_own(p, value);
        vala_discard(p, receiver);
    }
    return value;
}

static VExpr update(VParser *p, VExpr target, bool decrement, bool post);

static const VField *unqualified_global(VParser *p, CfStr name) {
    if (!p->unit->global_field_count) return NULL;
    for (CfStr space = p->space;; space = vala_parent_namespace(space)) {
        const VField *field = vala_global_field(p, space, name);
        if (field) return field;
        if (!space.len) break;
    }
    const VField *field = NULL;
    for (size_t i = 0; i < p->unit->import_count; i++) {
        const VImport *import = &p->unit->imports[i];
        if (!vala_import_visible(p, import)) continue;
        const VField *candidate = vala_global_field(p, import->name, name);
        if (!candidate) continue;
        if (field && field != candidate)
            cf_die(vala_line(p), "Vala: ambiguous namespace field '%.*s'", CF_STR_FMT(name));
        field = candidate;
    }
    return field;
}

static VConstantDecl *unqualified_constant(VParser *p, CfStr name) {
    if (!p->unit->constant_count) return NULL;
    VConstantDecl *decl = NULL;
    for (uint16_t owner = p->record; owner != V_NO_RECORD && !decl; owner = vala_enclosing_record(p, owner))
        for (uint16_t base = owner; base != V_NO_RECORD && !decl; base = p->unit->records[base].parent)
            decl = vala_find_constant(p, p->space, base, name);
    for (CfStr space = p->space; !decl; space = vala_parent_namespace(space)) {
        decl = vala_find_constant(p, space, V_NO_RECORD, name);
        if (!space.len) break;
    }
    if (decl) return decl;
    for (size_t i = 0; i < p->unit->import_count; i++) {
        if (!vala_import_visible(p, &p->unit->imports[i])) continue;
        VConstantDecl *candidate = vala_find_constant(p, p->unit->imports[i].name, V_NO_RECORD, name);
        if (!candidate) continue;
        if (decl && decl != candidate)
            cf_die(vala_line(p), "Vala: ambiguous constant '%.*s'", CF_STR_FMT(name));
        decl = candidate;
    }
    return decl;
}

static VConstantDecl *qualified_constant(VParser *p, CfStr prefix, CfStr owner, CfStr name) {
    if (!p->unit->constant_count || !prefix.len) return NULL;
    VConstantDecl *decl = vala_find_constant(p, vala_qualified_space(p, prefix), V_NO_RECORD, name);
    if (decl) return decl;
    int record = vala_find_record(p, vala_parent_namespace(prefix), owner);
    return record < 0 ? NULL : vala_find_constant(p, (CfStr){0}, (uint16_t)record, name);
}

static bool initializer_name(VParser *p, uint32_t *position, uint32_t end) {
    const VToken *tokens = p->unit->tokens;
    CfStr name = tokens[(*position)++].text;
    if (*position >= end || tokens[*position].kind != '.')
        return cf_str_eq(name, CF_STR_LIT("true")) || cf_str_eq(name, CF_STR_LIT("false")) ||
               unqualified_constant(p, name);
    char qualifiers[CF_IDENT_SIZE];
    size_t length = 0;
    CfStr owner = {0};
    while (*position + 1 < end && tokens[*position].kind == '.' && tokens[*position + 1].kind == V_ID) {
        if (length + name.len + 1 >= sizeof(qualifiers)) return false;
        if (length) qualifiers[length++] = '.';
        memcpy(qualifiers + length, name.ptr, name.len);
        length += name.len;
        owner = name;
        name = tokens[*position + 1].text;
        *position += 2;
    }
    return qualified_constant(p, cf_str(qualifiers, length), owner, name) != NULL;
}

bool vala_constant_initializer(VParser *p, uint32_t end) {
    for (uint32_t i = p->pos; i < end;) {
        int kind = p->unit->tokens[i].kind;
        if (kind == V_ID) {
            if (!initializer_name(p, &i, end)) return false;
            if (i < end && p->unit->tokens[i].kind == '(') return false;
        } else {
            switch (kind) {
            case V_INT: case V_REAL: case V_CHAR: case V_TEXT: case V_VERBATIM: case V_REGEX:
            case '(': case ')': case '+': case '-': case '*': case '/': case '%':
            case '&': case '|': case '^': case '~': case '!':
            case '<': case '>': case V_SHL: case V_SHR: case V_LE: case V_GE: case V_EQ: case V_NE:
                i++;
                break;
            default:
                return false;
            }
        }
    }
    return true;
}

static bool uses_async_source(VParser *p, bool timeout) {
    const VToken *token = &p->unit->tokens[p->pos + 1];
    if (timeout) {
        unsigned depth = 0;
        for (; token->kind != V_EOF; token++) {
            if (!depth && token->kind == ',') { token++; break; }
            if (!depth && token->kind == ')') return false;
            if (token->kind == '(' || token->kind == '[' || token->kind == '{') depth++;
            if (token->kind == ')' || token->kind == ']' || token->kind == '}') {
                if (!depth) return false;
                depth--;
            }
        }
    }
    if (vala_word(token[0], CF_STR_LIT("this")) && token[1].kind == '.') token += 2;
    return vala_word(token[0], p->function->name) && token[1].kind == '.' &&
           vala_word(token[2], CF_STR_LIT("callback"));
}

static VExpr async_source(VParser *p, bool timeout) {
    vala_expect(p, '(', "'(' after GLib source function");
    VExpr interval = {0};
    if (timeout) {
        interval = vala_convert(p, vala_expr(p), VT(TY_U32), false);
        vala_expect(p, ',', "',' after timeout interval");
    }
    if (vala_take_word(p, CF_STR_LIT("this"))) vala_expect(p, '.', "'.' after this");
    CfStr name = vala_name(p);
    vala_expect(p, '.', "'.' before async callback");
    if (!cf_str_eq(name, p->function->name) || !vala_take_word(p, CF_STR_LIT("callback")))
        cf_die(vala_line(p), "Vala: expected the current async function's callback");
    VExpr priority = vala_take(p, ',') ? vala_convert(p, vala_expr(p), VT(TY_I32), false) :
                     vala_value(VT(TY_I32), vala_int(p, timeout ? 0 : 200));
    vala_expect(p, ')', "')' after GLib source callback");
    return vala_async_source(p, timeout, interval, priority);
}

static VExpr assertion_text(VParser *p, CfStr text) {
    if (!text.len) text = CF_STR_LIT("");
    uint32_t offset = cf_store_literal(text.ptr, text.len);
    cf_store_literal("", 1);
    return vala_value(VT(V_STRING), vala_node(p, OP_STR_ADDR, FLAG_PURE, 0,
                                             V_NONE, V_NONE, V_NONE, offset));
}

static VExpr assertion(VParser *p, VToken token, bool posix, bool unreachable) {
    const char *expression = vala_peek(p).text.ptr + 1;
    vala_expect(p, '(', "'(' after assertion");
    uint16_t predicate = unreachable ? V_NONE : vala_bool(p, vala_expr(p));
    const char *end = vala_peek(p).text.ptr;
    vala_expect(p, ')', "')' after assertion");
    VExpr result = vala_value(VT(TY_VOID), V_NONE);
    uint32_t passed = 0;
    if (!unreachable) {
        uint64_t value;
        if (vala_contract_value(p, predicate, &value) && value) return result;
        passed = cf_new_label(token.line);
        vala_branch(p, OP_BRNZ, predicate, passed);
    }

    const char *path = vala_source_path(p->unit, token.source);
    VExpr file = assertion_text(p, cf_str_cstr(path ? path : "<vala>"));
    VExpr function = assertion_text(p, p->function ? p->function->name : CF_STR_LIT("<initializer>"));
    VExpr line = vala_value(VT(TY_I32), vala_int(p, token.line));
    VExpr null = vala_value(VT(V_STRING), vala_int(p, 0));
    VExpr text = unreachable ? null : assertion_text(p, cf_str(expression, (size_t)(end - expression)));
    if (!posix) {
        const VBinding report = {.path = "assertion", .symbol = "g_assertion_message_expr",
            .result = VT(TY_VOID), .params = {VT(V_STRING), VT(V_STRING), VT(TY_I32), VT(V_STRING), VT(V_STRING)},
            .count = 5, .flags = V_BIND_GLIB};
        vala_call_binding(p, &report, (VExpr[]){null, file, line, function, text}, 5);
    } else if (g_cf.target_os == CF_OS_DARWIN) {
        const VBinding report = {.path = "assertion", .symbol = "__assert_rtn",
            .result = VT(TY_VOID), .params = {VT(V_STRING), VT(V_STRING), VT(TY_I32), VT(V_STRING)}, .count = 4};
        vala_call_binding(p, &report, (VExpr[]){function, file, line, text}, 4);
    } else if (cf_target_windows()) {
        const VBinding report = {.path = "assertion", .symbol = "_assert",
            .result = VT(TY_VOID), .params = {VT(V_STRING), VT(V_STRING), VT(TY_U32)}, .count = 3};
        vala_call_binding(p, &report, (VExpr[]){text, file, line}, 3);
    } else {
        const VBinding report = {.path = "assertion", .symbol = "__assert_fail",
            .result = VT(TY_VOID), .params = {VT(V_STRING), VT(V_STRING), VT(TY_U32), VT(V_STRING)}, .count = 4};
        vala_call_binding(p, &report, (VExpr[]){text, file, line, function}, 4);
    }
    if (unreachable) {
        vala_node(p, OP_RET, 0, 0, V_NONE, V_NONE, V_NONE, 0);
        result.never_returns = true;
    } else {
        vala_branch(p, OP_LABEL, V_NONE, passed);
    }
    return result;
}

static VExpr stdio_read_line(VParser *p, VExpr stream) {
    VType pointer = VP(TY_VOID);
    VType size = VT(cf_ptr_size() == 4 ? TY_U32 : TY_U64);
    uint16_t buffer = vala_stack(p, cf_ptr_size(), cf_ptr_size());
    uint16_t capacity = vala_stack(p, cf_ptr_size(), cf_ptr_size());
    vala_store_pointer(p, buffer, 0, vala_int(p, 0));
    vala_store_pointer(p, capacity, 0, vala_int(p, 0));
    VBinding getline = {.path = "read_line", .symbol = "getline",
                        .result = VT(cf_ptr_size() == 4 ? TY_I32 : TY_I64),
                        .params = {VP(V_STRING), VP(size.base), pointer}, .count = 3};
    VExpr args[] = {vala_value(VP(V_STRING), buffer), vala_value(VP(size.base), capacity), stream};
    uint16_t size_wire = vala_call_binding(p, &getline, args, 3).wire;
    uint16_t address = vala_load_pointer(p, buffer, 0);
    uint16_t empty = vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE, size_wire,
                               vala_int(p, 0), V_NONE, 0);
    uint32_t eof = cf_new_label(vala_line(p)), done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRNZ, empty, eof);
    uint16_t last = vala_op(p, OP_ADD, address, vala_op(p, OP_SUB, size_wire, vala_int(p, 1)));
    uint16_t byte = vala_node(p, OP_MEM_LD, FLAG_PURE, MEM_U8, last, V_NONE, V_NONE, 0);
    uint16_t newline = vala_node(p, OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, byte,
                                 vala_int(p, '\n'), V_NONE, 0);
    vala_branch(p, OP_BRZ, newline, done);
    vala_node(p, OP_MEM_ST, 0, MEM_U8, last, V_NONE, vala_int(p, 0), 0);
    vala_branch(p, OP_JMP, V_NONE, done);
    vala_branch(p, OP_LABEL, V_NONE, eof);
    vala_free(p, address);
    vala_store_pointer(p, buffer, 0, vala_int(p, 0));
    vala_branch(p, OP_LABEL, V_NONE, done);
    VExpr result = vala_value((VType){.base = V_STRING, .nullable = true}, vala_load_pointer(p, buffer, 0));
    result.owned_reference = true;
    return result;
}

static bool stdio_call(VParser *p, const char *path, VExpr *result) {
    if (!strncmp(path, "GLib.", 5)) path += 5;
    else if (!strncmp(path, "Posix.", 6)) path += 6;
    static const char *const streams[] = {"stdin", "stdout", "stderr"};
    static const char *const darwin[] = {"__stdinp", "__stdoutp", "__stderrp"};
    size_t index = 0;
    for (; index < sizeof(streams) / sizeof(*streams); index++) {
        size_t length = strlen(streams[index]);
        if (!strncmp(path, streams[index], length) && path[length] == '.') {
            path += length + 1;
            break;
        }
    }
    if (index == sizeof(streams) / sizeof(*streams)) return false;
    if (g_cf.target_os == CF_OS_WINDOWS || (index == 1 && !strcmp(path, "printf"))) return false;

    VType pointer = VP(TY_VOID);
    VBinding binding = {.path = path, .result = VT(TY_I32), .params = {pointer}, .count = 1};
    bool read = !strcmp(path, "read_line"), puts = !strcmp(path, "puts");
    if (puts) {
        binding.symbol = "fputs";
        binding.params[0] = VT(V_STRING);
        binding.params[1] = pointer;
        binding.count = 2;
    } else if (!strcmp(path, "printf")) {
        binding.symbol = "fprintf";
        binding.params[1] = VT(V_STRING);
        binding.count = 2;
        binding.variadic = true;
    } else if (!strcmp(path, "flush")) binding.symbol = "fflush";
    else if (!strcmp(path, "fileno")) binding.symbol = "fileno";
    else if (!read) return false;

    const char *symbol = g_cf.target_os == CF_OS_DARWIN ? darwin[index] : streams[index];
    int id = vala_extern(p, symbol, vala_abi_type(pointer), NULL, 0, false);
    g_cf.externs[id].is_var = true;
    uint16_t address = vala_node(p, OP_CORE_ADDR, FLAG_PURE, 1, V_NONE, V_NONE, V_NONE, id);
    VExpr stream = vala_value(pointer, vala_load_pointer(p, address, 0));
    if (read) {
        vala_expect(p, '(', "'('");
        vala_expect(p, ')', "')'");
        *result = stdio_read_line(p, stream);
        return true;
    }
    VExpr args[MAX_CALL_ARGS] = {stream};
    uint8_t count = arguments(p, args, 1);
    if (puts && count == 2) {
        args[0] = args[1];
        args[1] = stream;
    }
    *result = vala_call_binding(p, &binding, args, count);
    return true;
}

static bool glib_constant(VParser *p, CfStr prefix, CfStr owner, CfStr name, VExpr *result) {
    CfStr space = vala_parent_namespace(prefix);
    if (!vala_has_glib() || (space.len ? !cf_str_eq(space, CF_STR_LIT("GLib")) : vala_posix_profile()))
        return false;
    if (cf_str_eq(owner, CF_STR_LIT("Source"))) {
        bool again = cf_str_eq(name, CF_STR_LIT("CONTINUE"));
        if (!again && !cf_str_eq(name, CF_STR_LIT("REMOVE"))) return false;
        *result = vala_constant(p, (VConstant){.type = VT(TY_BOOL), .bits = again});
        return true;
    }
    if (cf_str_eq(owner, CF_STR_LIT("TimeSpan"))) {
        static const struct { const char *name; int64_t microseconds; } durations[] = {
            {"DAY", INT64_C(86400000000)}, {"HOUR", INT64_C(3600000000)}, {"MINUTE", INT64_C(60000000)},
            {"SECOND", INT64_C(1000000)}, {"MILLISECOND", INT64_C(1000)},
        };
        for (size_t i = 0; i < sizeof(durations) / sizeof(*durations); i++) {
            if (!cf_str_eq(name, cf_str_cstr(durations[i].name))) continue;
            *result = vala_constant(p, (VConstant){.type = VT(TY_I64), .bits = durations[i].microseconds});
            return true;
        }
        return false;
    }
    if (!cf_str_eq(owner, CF_STR_LIT("Path"))) return false;
    bool directory = cf_str_eq(name, CF_STR_LIT("DIR_SEPARATOR")) ||
                     cf_str_eq(name, CF_STR_LIT("DIR_SEPARATOR_S"));
    bool search = cf_str_eq(name, CF_STR_LIT("SEARCHPATH_SEPARATOR")) ||
                  cf_str_eq(name, CF_STR_LIT("SEARCHPATH_SEPARATOR_S"));
    if (!directory && !search) return false;
    char separator = directory ? (cf_target_windows() ? '\\' : '/') : (cf_target_windows() ? ';' : ':');
    bool string = name.ptr[name.len - 1] == 'S';
    if (string) {
        char text[] = {separator, 0};
        *result = literal_string(p, text);
    } else {
        *result = vala_constant(p, (VConstant){.type = {.base = TY_I8, .byte_char = true}, .bits = separator});
    }
    return true;
}

static bool integer_format(VParser *p, CfStr prefix, CfStr owner, CfStr name, VExpr *result) {
    bool modifier_only = cf_str_eq(name, CF_STR_LIT("FORMAT_MODIFIER"));
    if (!modifier_only && !cf_str_eq(name, CF_STR_LIT("FORMAT"))) return false;
    CfStr space = vala_parent_namespace(prefix);
    if (space.len && !cf_str_eq(space, CF_STR_LIT("GLib"))) return false;
    bool size_type = cf_str_eq(owner, CF_STR_LIT("size_t")) || cf_str_eq(owner, CF_STR_LIT("ssize_t"));
    VType type = VT(vala_builtin_type(owner, space));
    if (type.base < TY_I16 || type.base > TY_U64) return false;
    const char *modifier = "";
    if (type.base == TY_I16 || type.base == TY_U16) modifier = "h";
    if (type.base == TY_I64 || type.base == TY_U64) {
        bool long_format = !cf_target_ilp32() && !cf_target_llp64() &&
                           (size_type || g_cf.target_os == CF_OS_LINUX);
        modifier = long_format ? "l" : "ll";
    }
    char text[4];
    snprintf(text, sizeof(text), "%s%s", modifier,
             modifier_only ? "" : ty_is_unsigned(vala_abi_type(type)) ? "u" : "i");
    *result = literal_string(p, text);
    return true;
}

static bool numeric_limit(VParser *p, CfStr prefix, CfStr owner, CfStr name, VExpr *result) {
    bool maximum = cf_str_eq(name, CF_STR_LIT("MAX"));
    if (!maximum && !cf_str_eq(name, CF_STR_LIT("MIN"))) return false;
    uint16_t base = vala_builtin_type(owner, vala_parent_namespace(prefix));
    static const struct { int64_t min, max; } limits[] = {
        [TY_I8] = {INT8_MIN, INT8_MAX}, [TY_U8] = {0, UINT8_MAX},
        [TY_I16] = {INT16_MIN, INT16_MAX}, [TY_U16] = {0, UINT16_MAX},
        [TY_I32] = {INT32_MIN, INT32_MAX}, [TY_U32] = {0, UINT32_MAX},
        [TY_I64] = {INT64_MIN, INT64_MAX}, [TY_U64] = {0, -1},
    };
    VConstant constant = {.type = VT(base)};
    if (base >= TY_I8 && base <= TY_U64) {
        constant.bits = maximum ? limits[base].max : limits[base].min;
    } else if (base == TY_F32) {
        float limit = maximum ? FLT_MAX : FLT_MIN;
        uint32_t bits;
        memcpy(&bits, &limit, sizeof(bits));
        constant.bits = bits;
    } else if (base == TY_F64) {
        double limit = maximum ? DBL_MAX : DBL_MIN;
        memcpy(&constant.bits, &limit, sizeof(limit));
    } else {
        return false;
    }
    *result = vala_constant(p, constant);
    return true;
}

static void write_parse_output(VParser *p, VExpr destination, VType type, VExpr value) {
    if (destination.type.base == V_NULL) return;
    VExpr storage = {.type = type, .place = V_MEMORY, .wire = destination.wire,
                     .assignment_local = destination.assignment_local};
    vala_assign(p, storage, value, true);
}

static VExpr integer_try_parse(VParser *p, const VBinding *parse, VType type) {
    VType pointer = VP(TY_VOID);
    VExpr zero = vala_value(VT(V_NULL), vala_int(p, 0));
    VExpr outputs[] = {zero, zero};
    VType output_types[] = {type, {.base = V_STRING, .unowned = true}};
    VExpr radix = vala_value(parse->params[2], zero.wire);
    vala_expect(p, '(', "'('");
    VExpr text = vala_convert(p, vala_expr(p), VT(V_STRING), false);
    VTemporary temporary;
    track_temporary(p, &temporary, &text);
    for (unsigned i = 0; i < 2 && vala_take(p, ','); i++) {
        if (vala_take_word(p, CF_STR_LIT("null"))) continue;
        if (!vala_take_word(p, CF_STR_LIT("out")))
            cf_die(vala_line(p), "Vala: expected out before an integer parsing output");
        VExpr target = vala_expr(p);
        if (!vala_types_equal(target.type, output_types[i]) || target.type.unowned != output_types[i].unowned)
            cf_die(vala_line(p), "Vala: incorrect integer parsing output type");
        outputs[i] = address_of(p, target, true);
        outputs[i].assignment_local = target.assignment_local;
    }
    if (vala_take(p, ',')) radix = vala_convert(p, vala_expr(p), parse->params[2], false);
    vala_expect(p, ')', "')' after integer parsing arguments");
    p->temporaries = temporary.parent;

    const char *errno_symbol = g_cf.target_os == CF_OS_DARWIN ? "__error" :
                               g_cf.target_os == CF_OS_WINDOWS ? "_errno" : "__errno_location";
    VBinding errno_function = {.path = "errno", .symbol = errno_symbol, .result = VP(TY_I32)};
    VExpr error = {.type = VT(TY_I32), .place = V_MEMORY,
                   .wire = vala_call_binding(p, &errno_function, NULL, 0).wire};
    vala_assign(p, error, vala_value(error.type, zero.wire), true);
    uint16_t end = vala_stack(p, cf_ptr_size(), cf_ptr_size());
    vala_store_pointer(p, end, 0, text.wire);
    VExpr borrowed = text;
    borrowed.owned_reference = false;
    VExpr parsed = vala_call_binding(p, parse,
                                    (VExpr[]){borrowed, vala_value(pointer, end), radix}, 3);
    VExpr ok = compare(p, vala_rvalue(p, error).wire, zero.wire, CC_EQ, 0);
    uint16_t tail = vala_load_pointer(p, end, 0);
    VExpr ch = {.type = VT(TY_U8), .place = V_MEMORY, .wire = tail};
    VExpr complete = compare(p, vala_rvalue(p, ch).wire, zero.wire, CC_EQ, 0);
    VExpr any_digits = compare(p, tail, text.wire, CC_NE, 0);
    ok.wire = vala_op(p, OP_AND, ok.wire, vala_op(p, OP_AND, complete.wire, any_digits.wire));

    VExpr value = vala_convert(p, parsed, type, true);
    if (!vala_types_equal(parsed.type, type)) {
        VExpr expanded = vala_convert(p, value, parsed.type, true);
        VExpr in_range = compare(p, parsed.wire, expanded.wire, CC_EQ, 0);
        uint16_t maximum = vala_int(p, type.base == TY_U32 ? UINT32_MAX : INT32_MAX);
        value.wire = vala_node(p, OP_MUX, FLAG_PURE, 0, value.wire, maximum, in_range.wire, 0);
        ok.wire = vala_op(p, OP_AND, ok.wire, in_range.wire);
    }
    if (outputs[1].type.base != V_NULL && text.owned_reference)
        cf_die(vala_line(p), "Vala: unparsed output requires a string with a stable lifetime");
    write_parse_output(p, outputs[0], type, value);
    write_parse_output(p, outputs[1], output_types[1], vala_value(output_types[1], tail));
    vala_discard(p, text);
    return ok;
}

static bool numeric_parsing(VParser *p, CfStr prefix, CfStr owner, CfStr name, VExpr *result) {
    bool checked = cf_str_eq(name, CF_STR_LIT("try_parse"));
    if (!checked && !cf_str_eq(name, CF_STR_LIT("parse"))) return false;
    uint16_t base;
    if (cf_str_eq(owner, CF_STR_LIT("int"))) base = TY_I32;
    else if (cf_str_eq(owner, CF_STR_LIT("uint"))) base = TY_U32;
    else if (cf_str_eq(owner, CF_STR_LIT("int64"))) base = TY_I64;
    else if (cf_str_eq(owner, CF_STR_LIT("uint64"))) base = TY_U64;
    else if (!checked && cf_str_eq(owner, CF_STR_LIT("float"))) base = TY_F32;
    else if (!checked && cf_str_eq(owner, CF_STR_LIT("double"))) base = TY_F64;
    else return false;
    CfStr space = vala_parent_namespace(prefix);
    if (space.len && !cf_str_eq(space, CF_STR_LIT("GLib"))) return false;

    VType type = VT(base);
    if (vala_flags(type)) {
        bool ascii = base == TY_F64 && !vala_posix_profile();
        const char *symbol = base == TY_F32 ? "strtof" : ascii ? "g_ascii_strtod" : "strtod";
        const VBinding parse = {.path = "floating-point parsing", .symbol = symbol, .result = type,
                                .params = {VT(V_STRING), VP(TY_VOID)}, .count = 2,
                                .flags = ascii ? V_BIND_GLIB : 0};
        VExpr args[MAX_CALL_ARGS];
        if (arguments(p, args, 0) != 1 || args[0].argument_mode != V_IN)
            cf_die(vala_line(p), "Vala: floating-point parsing expects one string");
        args[1] = vala_value(VP(TY_VOID), vala_int(p, 0));
        *result = vala_call_binding(p, &parse, args, 2);
        return true;
    }
    if (!checked && base == TY_I32) {
        static const VBinding atoi_fn = {.path = "int.parse", .symbol = "atoi", .result = VT(TY_I32),
                                         .params = {VT(V_STRING)}, .count = 1};
        VExpr args[MAX_CALL_ARGS];
        uint8_t count = arguments(p, args, 0);
        *result = vala_call_binding(p, &atoi_fn, args, count);
        return true;
    }

    bool wide = base == TY_I64 || base == TY_U64;
    bool use_glib = wide && !vala_posix_profile();
    bool uns = base == TY_U32 || base == TY_U64;
    const char *symbol = wide ? (use_glib ? (uns ? "g_ascii_strtoull" : "g_ascii_strtoll") :
                                          (uns ? "strtoull" : "strtoll")) :
                                 (uns ? "strtoul" : "strtol");
    VType native = wide ? type : VT(vala_builtin_type(uns ? CF_STR_LIT("ulong") : CF_STR_LIT("long"), (CfStr){0}));
    VBinding parse = {.path = "integer parsing", .symbol = symbol, .result = native, .flags = use_glib ? V_BIND_GLIB : 0,
                      .params = {VT(V_STRING), VP(TY_VOID), VT(use_glib ? TY_U32 : TY_I32)}, .count = 3};
    if (checked) {
        *result = integer_try_parse(p, &parse, type);
    } else {
        VExpr args[MAX_CALL_ARGS];
        uint8_t count = arguments(p, args, 0);
        if (!count || count > 2) cf_die(vala_line(p), "Vala: integer parsing expects a string and optional radix");
        VExpr nil = vala_value(VP(TY_VOID), vala_int(p, 0));
        VExpr radix = count == 2 ? args[1] : vala_value(parse.params[2], nil.wire);
        VExpr parsed = vala_call_binding(p, &parse, (VExpr[]){args[0], nil, radix}, 3);
        *result = vala_convert(p, parsed, type, true);
    }
    return true;
}

static VExpr posix_realpath(VParser *p) {
    VExpr args[MAX_CALL_ARGS];
    uint8_t count = arguments(p, args, 0);
    if (!count || count > 2 || (count == 2 && (args[1].type.base != V_NULL || args[1].argument_mode != V_IN)))
        cf_die(vala_line(p), "Vala: realpath expects a path and an optional null buffer");
    const VBinding resolve = {.path = "Posix.realpath", .symbol = "realpath",
                              .result = {.base = V_STRING, .nullable = true},
                              .params = {VT(V_STRING), VP(TY_VOID)}, .count = 2,
                              .flags = V_BIND_OWNED_RESULT};
    args[1] = vala_value(VP(TY_VOID), vala_int(p, 0));
    return vala_call_binding(p, &resolve, args, 2);
}

static VExpr signal_connect_object(VParser *p) {
    VExpr args[MAX_CALL_ARGS];
    if (arguments(p, args, 0) != 5)
        cf_die(vala_line(p), "Vala: Signal.connect_object expects five arguments");
    for (uint8_t i = 0; i < 5; i++)
        if (args[i].argument_mode != V_IN)
            cf_die(vala_line(p), "Vala: Signal.connect_object expects value arguments");
    if (!vala_raw_callback(p, args[2].type) ||
        (args[3].type.base != V_NULL && !vala_is_gobject(p, args[3].type)))
        cf_die(vala_line(p), "Vala: Signal.connect_object requires a GLib.Callback and a GObject target");
    VType pointer = VP(TY_VOID);
    VType flags = VT(TY_U32);
    const VBinding binding = {
        .path = "Signal.connect_object", .symbol = "g_signal_connect_object",
        .result = VT(cf_long_size() == 4 ? TY_U32 : TY_U64),
        .params = {pointer, VT(V_STRING), pointer, pointer, flags},
        .count = 5, .flags = V_BIND_GOBJECT,
    };
    args[4] = vala_convert(p, args[4], flags, true);
    return vala_call_binding(p, &binding, args, 5);
}

static VExpr builtin_name(VParser *p, CfStr first) {
    VToken token = p->unit->tokens[p->pos - 1];
    char name[CF_IDENT_SIZE];
    size_t length = 0;
    CfStr part = first, previous = {0};
    CfStr prefix = {0};
    do {
        if (part.len + length + 2 > sizeof(name))
            cf_die(vala_line(p), "Vala: qualified name is too long");
        prefix = cf_str(name, length);
        if (length) name[length++] = '.';
        memcpy(name + length, part.ptr, part.len);
        length += part.len;
        if (vala_kind(p) != '(') {
            VConstantDecl *decl = qualified_constant(p, prefix, previous, part);
            if (decl) return vala_constant_ref(p, decl);
        }
        if (prefix.len) {
            if (p->unit->global_field_count) {
                const VField *field = vala_global_field(p, vala_qualified_space(p, prefix), part);
                if (field) {
                    vala_require_runtime(p);
                    return vala_field_storage(p, field, V_NONE);
                }
            }
            int record = vala_find_record(p, vala_parent_namespace(prefix), previous);
            if (record >= 0) {
                VField *field = vala_qualified_field(p, (uint16_t)record, part);
                if (field) {
                    if (!field->property && !vala_can_access(p, field->record, field->private, field->protected))
                        cf_die(vala_line(p), "Vala: field '%.*s' is inaccessible", CF_STR_FMT(part));
                    vala_require_runtime(p);
                    return vala_member(p, field, V_NONE);
                }
            }
        }
        if (p->pos == p->member_limit || !vala_take(p, '.')) break;
        previous = part;
        part = vala_name(p);
    } while (true);
    name[length] = '\0';

    CfStr scope = prefix.len ? vala_qualified_space(p, prefix) : prefix;
    if (vala_kind(p) == '(') {
        bool copy = cf_str_eq(part, CF_STR_LIT("copy")) &&
            vala_builtin_type(previous, vala_parent_namespace(scope)) == V_VA_LIST;
        if (copy || vala_builtin_type(part, scope) == V_VA_LIST) {
            vala_require_runtime(p);
            int line = vala_line(p);
            VType type = VT(V_VA_LIST);
            vala_expect(p, '(', "'(' after va_list constructor");
            if (copy) {
                VExpr source = vala_convert(p, vala_expected_expr(p, type), type, false);
                vala_expect(p, ')', "')' after va_list.copy source");
                return vala_value(type, cf_ir_va_copy(p->core, V_NONE, source.wire, line));
            }
            vala_expect(p, ')', "')' after va_list");
            if (!p->core->is_variadic)
                cf_die(line, "Vala: va_list() requires a variadic method body");
            return vala_value(type, cf_ir_va_start(p->core, V_NONE, line));
        }
    }
    if (vala_kind(p) == '<' && (!strcmp(name, "Bus.get_proxy_sync") ||
                                !strcmp(name, "GLib.Bus.get_proxy_sync"))) {
        vala_expect_type_open(p, "'<' after D-Bus proxy");
        VType type = vala_type(p, true);
        vala_type_close(p, "'>' after D-Bus interface");
        VExpr args[MAX_CALL_ARGS];
        uint8_t count = arguments(p, args, 0);
        return vala_dbus_proxy(p, type, args, count);
    }
    if (vala_kind(p) == '<' && cf_str_eq(part, CF_STR_LIT("HashTableIter"))) {
        int record = vala_collection_type(p, scope, part);
        if (record >= 0) return construct(p, vala_record_type(p, record), (CfStr){0});
    }
    VFunction *special = vala_specialize(p, scope, part);
    if (special) return invoke(p, special, vala_value(VT(TY_VOID), V_NONE));

    if (prefix.len && vala_kind(p) != '(' && (vala_is_delegate(p->expected) || wants_signal_method(p))) {
        VFunction *fn = vala_function(p, V_NO_RECORD, scope, part, false);
        int record = vala_find_record(p, vala_parent_namespace(prefix), previous);
        if (!fn && record >= 0) fn = vala_function(p, (uint16_t)record, (CfStr){0}, part, false);
        if (fn) return function_reference(p, fn, vala_value(VT(TY_VOID), V_NONE));
    }

    if (vala_kind(p) == '(') {
        if (p->async) {
            if ((!strcmp(name, "GLib.Idle.add") || !strcmp(name, "Idle.add")) && uses_async_source(p, false))
                return async_source(p, false);
            if ((!strcmp(name, "GLib.Timeout.add") || !strcmp(name, "Timeout.add")) && uses_async_source(p, true))
                return async_source(p, true);
        }
        if (prefix.len && (cf_str_eq(part, CF_STR_LIT("begin")) || cf_str_eq(part, CF_STR_LIT("end")))) {
            CfStr owner = vala_parent_namespace(prefix);
            VFunction *fn = NULL;
            VExpr receiver = vala_value(VT(TY_VOID), V_NONE);
            if (owner.len) {
                fn = vala_function(p, V_NO_RECORD, vala_qualified_space(p, owner), previous, false);
                CfStr type_name = cf_str(owner.ptr + vala_parent_namespace(owner).len, owner.len - vala_parent_namespace(owner).len);
                if (type_name.ptr[0] == '.') { type_name.ptr++; type_name.len--; }
                int record = vala_find_record(p, vala_parent_namespace(owner), type_name);
                if (!fn && record >= 0) fn = vala_function(p, (uint16_t)record, (CfStr){0}, previous, false);
            } else {
                if (p->record != V_NO_RECORD) {
                    fn = vala_function(p, p->record, (CfStr){0}, previous, false);
                    if (fn && fn->receiver) receiver = vala_value(VT(TY_STRUCT_BASE + p->record), p->self);
                }
                for (CfStr space = p->space; !fn; space = vala_parent_namespace(space)) {
                    fn = vala_function(p, V_NO_RECORD, space, previous, false);
                    if (!space.len) break;
                }
            }
            if (fn && fn->async) return invoke_async(p, fn, receiver, part);
        }
        VFunction *function = prefix.len ? vala_function(p, V_NO_RECORD, scope, part, false) :
            vala_posix_profile() ? NULL : vala_function(p, V_NO_RECORD, CF_STR_LIT("GLib"), part, false);
        CfStr global = {0};
        if (!function && prefix.len) {
            int record = vala_find_record(p, vala_parent_namespace(prefix), previous);
            if (record >= 0) {
                const VRecord *type = &p->unit->records[record];
                if (type->error_type && type->binding_source && cf_str_eq(part, CF_STR_LIT("quark"))) {
                    vala_expect(p, '(', "'('");
                    vala_expect(p, ')', "')'");
                    return vala_error_quark(p, (uint16_t)record);
                }
                function = vala_function(p, (uint16_t)record, global, part, false);
                if (!function && !p->unit->records[record].is_class && !p->unit->records[record].enum_kind)
                    return construct(p, vala_record_type(p, record), part);
            }
        }
        if (!function) {
            int record = vala_find_record(p, prefix, part);
            if (record >= 0 && !p->unit->records[record].is_class && !p->unit->records[record].enum_kind)
                return construct(p, vala_record_type(p, record), global);
        }
        if (function) {
            if (function->receiver) cf_die(vala_line(p), "Vala: instance method requires a receiver");
            return invoke(p, function, vala_value(VT(TY_VOID), V_NONE));
        }

        if (!strcmp(name, "assert")) return assertion(p, token, vala_posix_profile(), false);
        if (!strcmp(name, "Posix.assert") &&
            (vala_posix_profile() || vala_is_imported(p, CF_STR_LIT("Posix")) || vala_binding_package("posix")))
            return assertion(p, token, true, false);
        if (vala_has_glib() && !strcmp(name, "GLib.assert")) return assertion(p, token, false, false);
        if (vala_has_glib() && (!strcmp(name, "GLib.assert_not_reached") ||
                               (!vala_posix_profile() && !strcmp(name, "assert_not_reached"))))
            return assertion(p, token, false, true);

        if (cf_str_eq(prefix, CF_STR_LIT("string")) && cf_str_eq(part, CF_STR_LIT("joinv")) && vala_has_glib())
            return string_joinv(p);
        VExpr builtin;
        if (prefix.len && (cf_str_eq(part, CF_STR_LIT("min")) || cf_str_eq(part, CF_STR_LIT("max")))) {
            VType type = VT(vala_builtin_type(previous, vala_parent_namespace(prefix)));
            if (vala_is_numeric(type))
                return numeric_ordering(p, type, vala_value(VT(TY_VOID), V_NONE), part);
        }
        if (prefix.len && numeric_parsing(p, prefix, previous, part, &builtin)) return builtin;
        if (stdio_call(p, name, &builtin)) return builtin;
        if (g_cf.target_arch == HOST_ARCH && g_cf.target_os == HOST_OS &&
            (!strcmp(name, "Posix.realpath") || (!strcmp(name, "realpath") &&
             (vala_posix_profile() || vala_is_imported(p, CF_STR_LIT("Posix"))))))
            return posix_realpath(p);
        if (vala_has_glib() && (!strcmp(name, "GLib.Signal.connect_object") ||
                                !strcmp(name, "Signal.connect_object")))
            return signal_connect_object(p);
        const VBinding *binding = vala_binding(cf_str(name, length), vala_is_imported(p, CF_STR_LIT("Posix")));
        if (!binding) cf_die(vala_line(p), "Vala: unknown function '%s'", name);
        VExpr args[MAX_CALL_ARGS];
        uint8_t count = arguments(p, args, 0);
        return vala_call_binding(p, binding, args, count);
    }

    VExpr native_constant;
    if (prefix.len && (glib_constant(p, prefix, previous, part, &native_constant) ||
                       numeric_limit(p, prefix, previous, part, &native_constant) ||
                       integer_format(p, prefix, previous, part, &native_constant))) return native_constant;
    if (vala_glib_callback(p, cf_str(name, length), &native_constant)) return native_constant;
    if (vala_gobject_constant(p, cf_str(name, length), &native_constant)) return native_constant;
    if (vala_has_glib() && (!strncmp(name, "GLib.Priority.", 14) ||
                            (!vala_posix_profile() && !strncmp(name, "Priority.", 9)))) {
        static const struct { const char *name; int value; } priorities[] = {
            {"HIGH", -100}, {"DEFAULT", 0}, {"HIGH_IDLE", 100}, {"DEFAULT_IDLE", 200}, {"LOW", 300},
        };
        for (size_t i = 0; i < sizeof(priorities) / sizeof(*priorities); i++)
            if (cf_str_eq(part, cf_str_cstr(priorities[i].name)))
                return vala_value(VT(TY_I32), vala_int(p, priorities[i].value));
    }
    CfStr constant = cf_str(name, length);
    if (!strncmp(name, "Posix.", 6)) constant = cf_str(name + 6, length - 6);
    bool posix = constant.ptr != name || vala_posix_profile() || vala_is_imported(p, CF_STR_LIT("Posix"));
    int64_t bits;
    if (posix && vala_posix_constant(constant, &bits))
        return vala_value(VT(TY_I32), vala_int(p, bits));
    bool glib_errno = vala_has_glib() && (!strcmp(name, "GLib.errno") || !strcmp(name, "errno"));
    if ((glib_errno || (posix && cf_str_eq(constant, CF_STR_LIT("errno")))) &&
        g_cf.target_arch == HOST_ARCH && g_cf.target_os == HOST_OS) {
        const VBinding binding = {
            .path = "errno", .result = VP(TY_I32),
            .symbol = HOST_OS == CF_OS_DARWIN ? "__error" :
                      HOST_OS == CF_OS_WINDOWS ? "_errno" : "__errno_location",
        };
        uint16_t address = vala_call_binding(p, &binding, NULL, 0).wire;
        return (VExpr){.type = VT(TY_I32), .place = V_MEMORY, .wire = address};
    }
    cf_die(vala_line(p), "Vala: unknown name '%s'", name);
}

static const char *template_format(VParser *p, VExpr *value) {
    VType type = value->type;
    if (vala_types_equal(type, VT(V_STRING))) return "%s";
    if (vala_types_equal(type, VT(TY_BOOL))) {
        uint16_t yes = vala_node(p, OP_STR_ADDR, FLAG_PURE, 0, V_NONE, V_NONE, V_NONE,
                                  (int32_t)cf_store_literal("true", 5));
        uint16_t no = vala_node(p, OP_STR_ADDR, FLAG_PURE, 0, V_NONE, V_NONE, V_NONE,
                                 (int32_t)cf_store_literal("false", 6));
        *value = vala_value(VT(V_STRING), vala_node(p, OP_MUX, FLAG_PURE, 0, yes, no, value->wire, 0));
        return "%s";
    }
    if (!vala_is_numeric(type)) cf_die(vala_line(p), "Vala: template requires a scalar or string value");
    if (vala_flags(type)) return "%g";
    if (type.base == TY_U64) return "%llu";
    if (type.base == TY_I64) return "%lld";
    return type.base == TY_U32 ? "%u" : "%d";
}

static VExpr string_template(VParser *p) {
    vala_require_runtime(p);
    char format[4096];
    size_t length = 0;
    VExpr args[MAX_CALL_ARGS];
    VTemporary temporaries[MAX_CALL_ARGS];
    const VTemporary *outer = p->temporaries;
    uint8_t count = 1;
    while (!vala_take(p, V_TEMPLATE_END)) {
        if (vala_kind(p) == V_TEXT) {
            VToken token = vala_peek(p);
            p->pos++;
            uint32_t offset = vala_string(token);
            const char *text = g_cf.str_pool + offset;
            while (*text) {
                if (length + 2 >= sizeof(format)) cf_die(token.line, "Vala: string template is too long");
                if (*text == '%') format[length++] = '%';
                format[length++] = *text++;
            }
        } else {
            vala_expect(p, V_TEMPLATE_VALUE, "a template value");
            if (count == MAX_CALL_ARGS) cf_die(vala_line(p), "Vala: too many template values");
            args[count] = hold_reference(p, vala_expr(p));
            const char *specifier = template_format(p, &args[count]);
            track_temporary(p, &temporaries[count], &args[count]);
            count++;
            size_t bytes = strlen(specifier);
            if (length + bytes >= sizeof(format)) cf_die(vala_line(p), "Vala: string template is too long");
            memcpy(format + length, specifier, bytes);
            length += bytes;
            vala_expect(p, V_TEMPLATE_BOUNDARY, "end of template expression");
        }
    }
    p->temporaries = outer;
    format[length] = '\0';
    args[0] = vala_value(VT(V_STRING), vala_node(p, OP_STR_ADDR, FLAG_PURE, 0,
                         V_NONE, V_NONE, V_NONE, (int32_t)cf_store_literal(format, length + 1)));
    return vala_call_binding(p, vala_method_binding(VT(V_STRING), CF_STR_LIT("printf")), args, count);
}

static VExpr new_array(VParser *p, VType element) {
    if (element.array || vala_types_equal(element, VT(TY_VOID)))
        cf_die(vala_line(p), "Vala: unsupported array element type");
    VType type = element;
    type.array = 0;
    type.element_nullable = element.nullable;
    type.element_boxed = element.boxed_value;
    type.nullable = type.boxed_value = false;
    VExpr shape = vala_value(type, V_NONE);
    uint32_t extents[V_MAX_ARRAY_RANK];
    bool constant = true, empty = false;
    do {
        int line = vala_line(p);
        if (shape.type.array == V_MAX_ARRAY_RANK)
            cf_die(line, "Vala: array rank exceeds %d", V_MAX_ARRAY_RANK);
        VExpr size = vala_rvalue(p, vala_expr(p));
        if (!vala_is_numeric(size.type) || vala_flags(size.type))
            cf_die(line, "Vala: invalid array size");
        unsigned dimension = shape.type.array++;
        shape.lengths[dimension] = size.wire;
        const Node *node = &g_cf.nodes[size.wire];
        if (node->op != OP_CONST) {
            constant = false;
            continue;
        }
        uint64_t count = g_cf.consts[node->imm];
        if (count > INT32_MAX) cf_die(line, "Vala: invalid array size");
        extents[dimension] = (uint32_t)count;
        empty |= count == 0;
    } while (vala_take(p, ','));
    vala_expect(p, ']', "']' after array sizes");
    if (vala_kind(p) == '{') return vala_array_initializer(p, shape.type, shape.lengths);
    if (constant) {
        uint64_t count = empty ? 0 : 1;
        for (unsigned i = 0; i < shape.type.array; i++) {
            count *= extents[i];
            if (count > INT32_MAX) cf_die(vala_line(p), "Vala: invalid array size");
        }
        uint64_t bytes = count * vala_size(p, element);
        if (shape.type.array == 1 && bytes > INT32_MAX)
            cf_die(vala_line(p), "Vala: invalid array size");
        if (!vala_owns_storage(p, element) && (shape.type.array == 1 || bytes <= V_STACK_ARRAY_LIMIT)) {
            uint32_t align = vala_align(p, element);
            shape.wire = vala_stack(p, bytes ? (uint32_t)bytes : align, align);
            vala_copy(p, shape.wire, V_NONE, (uint32_t)bytes, align);
            shape.stack_array = true;
            return shape;
        }
    }
    return vala_new_array(p, shape);
}

static VExpr regex_literal(VParser *p) {
    vala_require_runtime(p);
    VToken *token = &p->unit->tokens[p->pos];
    if (!vala_has_glib()) cf_die(token->line, "Vala: regex literals require GLib");
    int id = vala_find_record(p, CF_STR_LIT("GLib"), CF_STR_LIT("Regex"));
    if (id < 0 || !p->unit->records[id].foreign || !p->unit->records[id].compact)
        cf_die(token->line, "Vala: regex literals require the glib-2.0 VAPI");
    uint32_t pattern = vala_string(*token);

    if (!token->regex_cache) {
        /* Validate on the compiler host, including when emitting an object. */
        cf_load_host_runtime_libraries(CF_RUNTIME_GLIB, token->line);
        void *(*compile)(const char *, int, int, void **) = dlsym(RTLD_DEFAULT, "g_regex_new");
        void (*release)(void *) = dlsym(RTLD_DEFAULT, "g_regex_unref");
        if (!compile || !release) cf_die(token->line, "Vala: GLib regex functions are unavailable");
        void *regex = compile(g_cf.str_pool + pattern, (int)token->regex_flags, 0, NULL);
        if (!regex) cf_die(token->line, "Vala: invalid regular expression '%.*s'", CF_STR_FMT(token->text));
        release(regex);
        token->regex_cache = vala_global_storage(p, "regex", cf_ptr_size(), false) + 1;
    }

    /* The cache owns one reference for the lifetime of the program. */
    VType pointer = VP(TY_VOID);
    VType word = VT(cf_ptr_size() == 4 ? TY_U32 : TY_U64);
    VType error = {.base = TY_VOID, .stars = 2};
    VType type = VT(TY_STRUCT_BASE + id);
    uint16_t address = vala_global_address(p, token->regex_cache - 1);
    const VBinding enter = {.path = "g_once_init_enter", .symbol = "g_once_init_enter",
                            .result = VT(TY_BOOL), .params = {pointer}, .count = 1, .flags = V_BIND_GLIB};
    VExpr cache = vala_value(pointer, address);
    VExpr initialize = vala_call_binding(p, &enter, &cache, 1);
    uint32_t ready = cf_new_label(token->line);
    vala_branch(p, OP_BRZ, initialize.wire, ready);
    const VBinding create = {.path = "g_regex_new", .symbol = "g_regex_new", .result = type,
                             .params = {VT(V_STRING), VT(TY_U32), VT(TY_U32), error},
                             .count = 4, .flags = V_BIND_GLIB};
    VExpr regex = vala_call_binding(p, &create, (VExpr[]){
        vala_value(VT(V_STRING), vala_node(p, OP_STR_ADDR, FLAG_PURE, 0, V_NONE, V_NONE, V_NONE, pattern)),
        vala_value(VT(TY_U32), vala_int(p, token->regex_flags)),
        vala_value(VT(TY_U32), vala_int(p, 0)), vala_value(error, vala_int(p, 0)),
    }, 4);
    vala_abort_unless(p, regex.wire);
    const VBinding leave = {.path = "g_once_init_leave", .symbol = "g_once_init_leave",
                            .result = VT(TY_VOID), .params = {pointer, word}, .count = 2, .flags = V_BIND_GLIB};
    vala_call_binding(p, &leave, (VExpr[]){cache, vala_value(word, regex.wire)}, 2);
    vala_branch(p, OP_LABEL, V_NONE, ready);
    p->pos++;
    return vala_value(type, vala_load_pointer(p, address, 0));
}

static VExpr primary(VParser *p) {
    VToken token = vala_peek(p);
    if ((g_cf.cli_flags & CLI_CHECKED_VIEWS) && vala_take_word(p, CF_STR_LIT("__checked_thread")))
        return vala_checked_thread(p, token.line);
    if (token.kind == V_REGEX) return regex_literal(p);
    if (token.kind == V_INT || token.kind == V_REAL || token.kind == V_CHAR) {
        p->pos++;
        return vala_number(p, token);
    }
    if (vala_take(p, V_TEXT) || vala_take(p, V_VERBATIM))
        return vala_value(VT(V_STRING), vala_node(p, OP_STR_ADDR, FLAG_PURE, 0,
                                                  V_NONE, V_NONE, V_NONE, (int32_t)vala_string(token)));
    if (vala_take(p, V_TEMPLATE)) return string_template(p);
    if (vala_take(p, '(')) {
        VExpr value = vala_expr(p);
        vala_expect(p, ')', "')'");
        return value;
    }
    if (vala_take_word(p, CF_STR_LIT("true"))) return vala_value(VT(TY_BOOL), vala_int(p, 1));
    if (vala_take_word(p, CF_STR_LIT("false"))) return vala_value(VT(TY_BOOL), vala_int(p, 0));
    if (vala_take_word(p, CF_STR_LIT("null"))) return vala_value(VT(V_NULL), vala_int(p, 0));
    if (vala_take_word(p, CF_STR_LIT("new"))) {
        vala_require_runtime(p);
        VType type = vala_type(p, true);
        if (type.array && vala_kind(p) == '{') return vala_array_initializer(p, type, NULL);
        if (vala_take(p, '[')) return new_array(p, type);
        if (!vala_is_class(p, type) && !vala_is_struct(p, type))
            cf_die(token.line, "Vala: 'new' requires a class or struct type");
        if (vala_is_struct(p, type))
            cf_die(token.line, "Vala: call a struct constructor without 'new'");
        CfStr name = vala_take(p, '.') ? vala_name(p) : (CfStr){0};
        if (vala_is_error(p, type)) {
            VExpr args[MAX_CALL_ARGS];
            uint8_t count = arguments(p, args, 0);
            return vala_new_error(p, (VErrorSpec){.domain = type.base - TY_STRUCT_BASE}, name, args, count);
        }
        return construct(p, type, name);
    }
    if (vala_take_word(p, CF_STR_LIT("sizeof"))) {
        vala_expect(p, '(', "'('");
        VType type = vala_type(p, true);
        vala_expect(p, ')', "')'");
        return vala_value(VT(cf_ptr_size() == 4 ? TY_U32 : TY_U64), vala_int(p, vala_size(p, type)));
    }
    if (vala_take_word(p, CF_STR_LIT("typeof"))) {
        vala_expect(p, '(', "'(' after typeof");
        VType type = vala_type(p, true);
        vala_expect(p, ')', "')' after typeof");
        return vala_typeof(p, type);
    }

    CfStr name = vala_name(p);
    if (p->contract_result && cf_str_eq(name, CF_STR_LIT("result"))) return *p->contract_result;
    unsigned callback = vala_async_callback_tokens(&p->unit->tokens[p->pos - 1], vala_async_owner(p));
    if (callback) {
        p->pos += callback - 1;
        return p->async ? vala_async_resume_value(p) : vala_captured_async_callback(p);
    }
    if (cf_str_eq(name, CF_STR_LIT("this"))) {
        vala_require_runtime(p);
        if (p->self == V_NONE) cf_die(token.line, "Vala: 'this' used outside an instance method");
        return vala_value(vala_self_type(p), p->self);
    }
    if (cf_str_eq(name, CF_STR_LIT("base"))) {
        vala_require_runtime(p);
        if (p->self == V_NONE || p->unit->records[p->record].parent == V_NO_RECORD)
            cf_die(token.line, "Vala: 'base' requires an instance with a base class");
        VExpr base = vala_value(vala_parent_type(p, vala_self_type(p)), p->self);
        base.base_receiver = true;
        return base;
    }
    for (uint16_t i = p->local_count; i > 0; i--) {
        VLocal *local = &p->locals[i - 1];
        if (!cf_str_eq(local->name, name)) continue;
        if (local->constant.type.base) return vala_constant(p, local->constant);
        vala_require_runtime(p);
        return local->value;
    }
    for (uint16_t owner = p->record; owner != V_NO_RECORD; owner = vala_enclosing_record(p, owner)) {
        VField *field = vala_field(p, owner, name);
        bool class_access = field && field->class_member && p->class_context && owner == p->record;
        if (field && (field->static_member || class_access || (owner == p->record && p->self != V_NONE))) {
            if (!field->property && !vala_can_access(p, field->record, field->private, field->protected))
                cf_die(token.line, "Vala: field '%.*s' is inaccessible", CF_STR_FMT(name));
            vala_require_runtime(p);
            if (class_access)
                return field->property ? vala_class_property(field, p->class_self) :
                                         vala_class_storage(p, field, p->class_self);
            return vala_project_member(p, field, vala_value(vala_self_type(p), p->self));
        }
    }
    const VField *global = unqualified_global(p, name);
    if (global) {
        vala_require_runtime(p);
        return vala_field_storage(p, global, V_NONE);
    }
    if (p->self != V_NONE && (vala_kind(p) == '(' || vala_kind(p) == '[' || vala_kind(p) == '.')) {
        VNativeSignal signal = vala_find_signal(p, p->record, name);
        if (signal.name.len) return signal_access(p, vala_value(VT(TY_STRUCT_BASE + p->record), p->self), signal);
    }
    VFunction *special = vala_specialize(p, (CfStr){0}, name);
    if (special) return invoke(p, special, vala_value(VT(TY_VOID), V_NONE));
    if (vala_kind(p) == '(' || vala_is_delegate(p->expected) || wants_signal_method(p)) {
        VFunction *fn = NULL;
        for (uint16_t owner = p->record; owner != V_NO_RECORD && !fn; owner = vala_enclosing_record(p, owner)) {
            VFunction *candidate = vala_function(p, owner, (CfStr){0}, name, false);
            if (candidate && (owner == p->record || !candidate->receiver)) fn = candidate;
        }
        for (CfStr space = p->space; !fn; space = vala_parent_namespace(space)) {
            fn = vala_function(p, V_NO_RECORD, space, name, false);
            if (!space.len) break;
        }
        if (!fn) {
            for (size_t i = 0; i < p->unit->import_count; i++) {
                if (!vala_import_visible(p, &p->unit->imports[i])) continue;
                VFunction *candidate = vala_function(p, V_NO_RECORD, p->unit->imports[i].name, name, false);
                if (!candidate) continue;
                if (fn && fn != candidate)
                    cf_die(vala_line(p), "Vala: ambiguous function '%.*s'", CF_STR_FMT(name));
                fn = candidate;
            }
        }
        if (fn) {
            VExpr receiver = vala_value(vala_self_type(p), p->self);
            if (vala_kind(p) != '(')
                return function_reference(p, fn, receiver);
            if (fn->class_method && p->class_context) {
                receiver = vala_value(VP(TY_VOID), p->class_self);
                receiver.class_receiver = true;
            } else if (fn->receiver && p->self == V_NONE) {
                cf_die(token.line, "Vala: instance method requires a receiver");
            }
            return invoke(p, fn, receiver);
        }
    } else {
        VConstantDecl *decl = unqualified_constant(p, name);
        if (decl) return vala_constant_ref(p, decl);
    }
    return builtin_name(p, name);
}

static VExpr invoke_delegate(VParser *p, VExpr value) {
    value = hold_reference(p, value);
    const VDelegate *delegate = &p->unit->delegates[value.type.base - V_DELEGATE_BASE];
    VExpr args[MAX_CALL_ARGS];
    VTemporary temporary;
    track_temporary(p, &temporary, &value);
    uint8_t count = typed_arguments(p, args, 0, delegate->params, delegate->count, VT(TY_VOID));
    p->temporaries = temporary.parent;
    if (delegate->local_function)
        return vala_call_function(p, &p->unit->functions[delegate->local_function - 1], value, args, count);
    return vala_call_delegate(p, value, args, count);
}

static VExpr null_member(VParser *p, VExpr receiver) {
    vala_require_runtime(p);
    receiver = vala_rvalue(p, receiver);
    if (!vala_is_pointer(receiver.type) || vala_is_struct(p, receiver.type))
        cf_die(vala_line(p), "Vala: '?.' requires a nullable receiver");
    uint32_t missing = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, receiver.wire, missing);
    VTemporary temporary;
    track_temporary(p, &temporary, &receiver);
    VExpr borrowed = receiver;
    borrowed.owned_reference = false;
    VExpr value = member(p, borrowed, false);
    if (vala_kind(p) == '(' && vala_is_delegate(value.type)) value = invoke_delegate(p, value);
    value = vala_rvalue(p, value);
    p->temporaries = temporary.parent;
    if (vala_types_equal(value.type, VT(TY_VOID))) {
        vala_branch(p, OP_LABEL, V_NONE, missing);
        vala_discard(p, receiver);
        return value;
    }

    VType type = vala_nullable_type(p, value.type);
    bool string = vala_types_equal(type, VT(V_STRING));
    bool delegate = vala_delegate_has_target(p, type);
    bool class = vala_is_class(p, type);
    bool retainable = class && vala_can_retain_class(p, type);
    if ((value.owned_reference && !value.borrowed_delegate_ref) || type.boxed_value) type.unowned = false;
    else if (p->expected.unowned && !receiver.owned_reference) type.unowned = true;
    else if (retainable || (receiver.owned_reference && (string || type.array || delegate))) type.unowned = false;
    else if (class && type.unowned && receiver.owned_reference)
        cf_die(vala_line(p), "Vala: bind the receiver before borrowing this compact result");
    VExpr result = {.type = type, .place = V_SLOT, .wire = vala_slot(p, type),
                    .managed_string = string && !type.unowned, .managed_array = type.array && !type.unowned};
    for (unsigned i = 0; i < type.array; i++) result.lengths[i] = vala_slot(p, VT(TY_I32));
    if (delegate) result.length = vala_slot(p, VP(TY_VOID));
    vala_assign(p, result, value, true);

    uint32_t done = cf_new_label(vala_line(p));
    vala_branch(p, OP_JMP, V_NONE, done);
    vala_branch(p, OP_LABEL, V_NONE, missing);
    vala_assign(p, result, vala_value(VT(V_NULL), vala_int(p, 0)), true);
    vala_branch(p, OP_LABEL, V_NONE, done);
    vala_discard(p, receiver);
    result = vala_rvalue(p, result);
    result.owned_reference = result.managed_string || result.managed_array || vala_owns_class(p, type) ||
                             vala_owns_value_box(type) || delegate;
    result.persistent_field = value.persistent_field && !result.owned_reference;
    return result;
}

static VExpr unary(VParser *p) {
    int op = vala_kind(p);
    const VToken *token = &p->unit->tokens[p->pos];
    if (vala_at_word(p, CF_STR_LIT("yield"))) {
        if (!p->async) cf_die(token->line, "Vala: yield requires an async function");
        p->pos++;
        p->yielding = true;
        vala_enter(p);
        VExpr value = unary(p);
        p->depth--;
        if (p->yielding) cf_die(token->line, "Vala: yield requires an async call");
        return value;
    }
    if (op == V_ID && token[1].kind == V_LAMBDA) return vala_lambda(p, p->expected);
    if (op == '(') {
        const VToken *end = token + 1;
        while (end->kind == V_ID || end->kind == ',') end++;
        if (end->kind == ')' && end[1].kind == V_LAMBDA) return vala_lambda(p, p->expected);
        if (vala_word(token[1], CF_STR_LIT("owned")) && token[2].kind == ')') {
            vala_require_runtime(p);
            p->pos += 3;
            vala_enter(p);
            VExpr source = unary(p);
            p->depth--;
            bool manages = source.managed_string || source.managed_array || vala_owns_class(p, source.type) ||
                           vala_owns_value_box(source.type) ||
                           (vala_delegate_has_target(p, source.type) && !source.type.unowned);
            if (!manages || source.place == V_VALUE || source.read_only)
                cf_die(vala_line(p), "Vala: ownership transfer requires writable owning storage");
            return vala_move(p, source);
        }
        uint32_t start = p->pos++;
        VType cast = vala_type(p, false);
        if (cast.base != UINT16_MAX && vala_take(p, ')')) {
            VType saved = p->expected;
            if (vala_raw_callback(p, cast)) p->expected = cast;
            vala_enter(p);
            VExpr value = unary(p);
            p->depth--;
            p->expected = saved;
            return vala_convert(p, value, cast, true);
        }
        p->pos = start;
    }
    if (op == V_INC || op == V_DEC || op == '-' || op == '+' || op == '!' ||
        op == '~' || op == '*' || op == '&') {
        p->pos++;
        vala_enter(p);
        VExpr value = unary(p);
        p->depth--;
        if (op == V_INC || op == V_DEC) return update(p, value, op == V_DEC, false);
        if (op == '&') return address_of(p, value, false);
        if (op == '*') {
            value = vala_rvalue(p, value);
            if (!value.type.stars || value.type.array)
                cf_die(vala_line(p), "Vala: dereference requires a typed pointer");
            if (--value.type.stars == 0 && value.type.base == TY_VOID)
                cf_die(vala_line(p), "Vala: cannot dereference void*");
            value.place = V_MEMORY;
            return value;
        }
        if (op == '!') return vala_value(VT(TY_BOOL), vala_op(p, OP_LNOT, vala_bool(p, value), V_NONE));
        if (value.type.boxed_value) value = vala_convert(p, value, vala_box_contents(value.type), false);
        if (op == '~' && vala_is_enum(value.type) && value.type.enum_kind == 2) {
            VExpr bits = vala_rvalue(p, value);
            uint16_t wire = vala_op(p, OP_BITNOT, bits.wire, V_NONE);
            return vala_convert(p, vala_value(VT(TY_U64), wire), value.type, true);
        }
        if (!vala_is_numeric(value.type) || (op == '~' && vala_flags(value.type)))
            cf_die(vala_line(p), "Vala: invalid operand to unary '%c'", op);
        value = vala_rvalue(p, value);
        if (op == '+') return value;
        uint8_t flags = vala_flags(value.type);
        uint16_t wire = vala_node(p, op == '~' ? OP_BITNOT : flags ? OP_FNEG : OP_NEG,
                                  FLAG_PURE | flags, 0, value.wire, V_NONE, V_NONE, 0);
        if (flags) return vala_value(value.type, wire);
        return vala_convert(p, vala_value(VT(TY_I64), wire), value.type, true);
    }
    VExpr value = primary(p);
    for (;;) {
        if (vala_take(p, '[')) value = indexed(p, value);
        else if (p->pos != p->member_limit && vala_take(p, '.')) value = member(p, value, false);
        else if (vala_take(p, V_NULL_MEMBER)) value = null_member(p, value);
        else if (vala_take(p, V_ARROW)) value = member(p, value, true);
        else if (vala_kind(p) == '(' && vala_is_delegate(value.type)) value = invoke_delegate(p, value);
        else if (vala_take(p, V_INC)) return update(p, value, false, true);
        else if (vala_take(p, V_DEC)) return update(p, value, true, true);
        else return value;
    }
}

static VType common_numeric(VType left, VType right) {
    uint16_t a = left.base < TY_I32 ? TY_I32 : left.base;
    uint16_t b = right.base < TY_I32 ? TY_I32 : right.base;
    return VT(a > b ? a : b);
}

static VExpr compare(VParser *p, uint16_t a, uint16_t b, uint8_t cc, uint8_t flags) {
    return vala_value(VT(TY_BOOL), vala_node(p, flags ? OP_FCMP : OP_CMP,
                                             FLAG_PURE | FLAG_BOOL | (flags & FLAG_F32),
                                             cc, a, b, V_NONE, 0));
}

static VExpr compare_strings(VParser *p, VExpr left, VExpr right, bool unequal) {
    uint32_t end = cf_new_label(vala_line(p));
    uint16_t slot = vala_slot(p, VT(TY_BOOL));
    VExpr result = {.type = VT(TY_BOOL), .place = V_SLOT, .wire = slot};
    vala_assign(p, result, compare(p, left.wire, right.wire, unequal ? CC_NE : CC_EQ, 0), true);
    vala_branch(p, OP_BRZ, left.wire, end);
    vala_branch(p, OP_BRZ, right.wire, end);
    VExpr args[] = {vala_value(left.type, left.wire), vala_value(right.type, right.wire)};
    VExpr cmp = vala_call_binding(p, vala_binding(CF_STR_LIT("Posix.strcmp"), false), args, 2);
    vala_assign(p, result, compare(p, cmp.wire, vala_int(p, 0), unequal ? CC_NE : CC_EQ, 0), true);
    vala_branch(p, OP_LABEL, V_NONE, end);
    vala_discard(p, left);
    vala_discard(p, right);
    return vala_rvalue(p, result);
}

static VExpr concatenate_strings(VParser *p, VExpr left, VExpr right) {
    if (!vala_posix_profile()) {
        static const VBinding concat = {
            .path = "g_strconcat", .symbol = "g_strconcat", .result = {.base = V_STRING},
            .params = {{.base = V_STRING}}, .count = 1, .variadic = true,
            .flags = V_BIND_GLIB | V_BIND_OWNED_RESULT,
        };
        VExpr args[] = {left, right, vala_value(VP(TY_VOID), vala_int(p, 0))};
        return vala_call_binding(p, &concat, args, 3);
    }

    VExpr a = vala_value(VT(V_STRING), left.wire), b = vala_value(VT(V_STRING), right.wire);
    const VBinding *strlen_fn = vala_binding(CF_STR_LIT("Posix.strlen"), true);
    VExpr an = vala_call_binding(p, strlen_fn, &a, 1);
    VExpr bn = vala_call_binding(p, strlen_fn, &b, 1);
    bn.wire = vala_op(p, OP_ADD, bn.wire, vala_int(p, 1));
    VExpr length = vala_value(VT(TY_U64), vala_op(p, OP_ADD, an.wire, bn.wire));
    vala_abort_unless(p, compare(p, length.wire, bn.wire, CC_HS, 0).wire);
    const VBinding *malloc_fn = vala_binding(CF_STR_LIT("Posix.malloc"), true);
    VExpr dest = vala_call_binding(p, malloc_fn, &length, 1);
    vala_abort_unless(p, dest.wire);
    VType size_type = VT(cf_ptr_size() == 4 ? TY_U32 : TY_U64);
    const VBinding copy = {
        .path = "memcpy", .symbol = "memcpy", .result = {.base = TY_VOID, .stars = 1},
        .params = {{.base = TY_VOID, .stars = 1}, {.base = TY_VOID, .stars = 1}, size_type},
        .count = 3,
    };
    VExpr args[] = {dest, a, an};
    vala_call_binding(p, &copy, args, 3);
    args[0].wire = vala_op(p, OP_ADD, dest.wire, an.wire);
    args[1] = b;
    args[2] = bn;
    vala_call_binding(p, &copy, args, 3);
    VExpr result = vala_value(VT(V_STRING), dest.wire);
    result.owned_reference = true;
    vala_discard(p, left);
    vala_discard(p, right);
    return result;
}

static VExpr binary(VParser *p, int op, VExpr left, VExpr right);

static VExpr compare_value_boxes(VParser *p, VExpr left, VExpr right, bool unequal) {
    uint8_t comparison = unequal ? CC_NE : CC_EQ;
    bool left_boxed = left.type.boxed_value, right_boxed = right.type.boxed_value;
    if (left.type.base == V_NULL || right.type.base == V_NULL) {
        VExpr result = compare(p, left.wire, right.wire, comparison, 0);
        vala_discard(p, left);
        vala_discard(p, right);
        return result;
    }

    VExpr result = {.type = VT(TY_BOOL), .place = V_SLOT, .wire = vala_slot(p, VT(TY_BOOL))};
    VExpr null_result = left_boxed && right_boxed ? compare(p, left.wire, right.wire, comparison, 0) :
                       vala_value(VT(TY_BOOL), vala_int(p, unequal));
    vala_assign(p, result, null_result, true);
    uint32_t done = cf_new_label(vala_line(p));
    VExpr a = left, b = right;
    a.owned_reference = b.owned_reference = false;
    if (left_boxed) vala_branch(p, OP_BRZ, left.wire, done);
    if (right_boxed) vala_branch(p, OP_BRZ, right.wire, done);
    if (left_boxed) a = vala_convert(p, a, vala_box_contents(a.type), false);
    if (right_boxed) b = vala_convert(p, b, vala_box_contents(b.type), false);
    vala_assign(p, result, binary(p, unequal ? V_NE : V_EQ, a, b), true);
    vala_branch(p, OP_LABEL, V_NONE, done);
    vala_discard(p, left);
    vala_discard(p, right);
    return vala_rvalue(p, result);
}

static VExpr pointer_arithmetic(VParser *p, int op, VExpr pointer, VExpr offset) {
    VType element = pointer.type;
    element.stars--;
    if (vala_types_equal(element, VT(TY_VOID)))
        cf_die(vala_line(p), "Vala: pointer arithmetic is unsupported for void*");
    uint16_t stride = vala_int(p, vala_size(p, element));
    if (op == '-' && vala_types_equal(pointer.type, offset.type)) {
        uint16_t bytes = vala_op(p, OP_SUB, pointer.wire, offset.wire);
        VType size = VT(cf_ptr_size() == 4 ? TY_U32 : TY_U64);
        return vala_convert(p, vala_value(VT(TY_I64), vala_op(p, OP_SDIV, bytes, stride)), size, true);
    }
    if (!vala_is_numeric(offset.type) || vala_flags(offset.type))
        cf_die(vala_line(p), "Vala: pointer offset must be an integer");
    uint16_t bytes = vala_op(p, OP_MUL, offset.wire, stride);
    return vala_value(pointer.type, vala_op(p, op == '+' ? OP_ADD : OP_SUB, pointer.wire, bytes));
}

static VExpr binary(VParser *p, int op, VExpr left, VExpr right) {
    left = vala_rvalue(p, left);
    right = vala_rvalue(p, right);
    bool equality = op == V_EQ || op == V_NE;
    if (equality && ((left.type.array && right.type.base == V_NULL) ||
                     (right.type.array && left.type.base == V_NULL))) {
        VExpr result = compare(p, left.wire, right.wire, op == V_EQ ? CC_EQ : CC_NE, 0);
        vala_discard(p, left);
        vala_discard(p, right);
        return result;
    }
    if (left.type.boxed_value || right.type.boxed_value) {
        if (equality) return compare_value_boxes(p, left, right, op == V_NE);
        if (left.type.boxed_value) left = vala_convert(p, left, vala_box_contents(left.type), false);
        if (right.type.boxed_value) right = vala_convert(p, right, vala_box_contents(right.type), false);
    }
    if (left.type.stars && !left.type.array && (op == '+' || op == '-'))
        return pointer_arithmetic(p, op, left, right);
    bool left_enum = vala_is_enum(left.type), right_enum = vala_is_enum(right.type);
    if (left_enum || right_enum) {
        VType enumeration = left_enum ? left.type : right.type;
        bool flags = enumeration.enum_kind == 2 && (op == '&' || op == '|' || op == '^');
        bool comparison = equality || op == '<' || op == '>' || op == V_LE || op == V_GE;
        bool same_type = vala_types_equal(left.type, right.type);
        bool integer_left = left_enum ? left.type.enum_kind <= 2 :
                            vala_is_numeric(left.type) && !vala_flags(left.type);
        bool integer_right = right_enum ? right.type.enum_kind <= 2 :
                             vala_is_numeric(right.type) && !vala_flags(right.type);
        if (!(comparison && (same_type || (integer_left && integer_right))) && !(flags && same_type))
            cf_die(vala_line(p), "Vala: operator requires compatible enum operands");
        if (left_enum) left.type = vala_enum_integer(left.type);
        if (right_enum) right.type = vala_enum_integer(right.type);
        VExpr result = binary(p, op, left, right);
        if (flags) result.type = enumeration;
        return result;
    }
    if (p->constant_context && (equality || op == '+') &&
        vala_types_equal(left.type, VT(V_STRING)) && vala_types_equal(right.type, VT(V_STRING)))
        return vala_fold_string(p, op, left, right);
    if (op == '+' && vala_types_equal(left.type, VT(V_STRING)) && vala_types_equal(right.type, VT(V_STRING)))
        return concatenate_strings(p, left, right);
    if (equality && vala_types_equal(left.type, VT(V_STRING)) && vala_types_equal(right.type, VT(V_STRING)))
        return compare_strings(p, left, right, op == V_NE);
    if (equality && (vala_types_equal(left.type, VT(TY_BOOL)) || vala_is_pointer(left.type)) &&
        !left.type.array && !right.type.array &&
        !vala_is_struct(p, left.type) && !vala_is_struct(p, right.type) &&
        (vala_types_equal(left.type, right.type) ||
         (vala_is_pointer(left.type) && vala_is_pointer(right.type) &&
          (left.type.base == V_NULL || right.type.base == V_NULL ||
           vala_is_subtype(p, left.type, right.type) || vala_is_subtype(p, right.type, left.type))))) {
        VExpr result = compare(p, left.wire, right.wire, op == V_EQ ? CC_EQ : CC_NE, 0);
        if (vala_delegate_has_target(p, left.type) || vala_delegate_has_target(p, right.type)) {
            uint16_t left_target = left.length == V_NONE ? vala_int(p, 0) : left.length;
            uint16_t right_target = right.length == V_NONE ? vala_int(p, 0) : right.length;
            VExpr targets = compare(p, left_target, right_target, op == V_EQ ? CC_EQ : CC_NE, 0);
            result.wire = vala_op(p, op == V_EQ ? OP_AND : OP_OR, result.wire, targets.wire);
        }
        vala_discard(p, left);
        vala_discard(p, right);
        return result;
    }
    if (!vala_is_numeric(left.type) || !vala_is_numeric(right.type))
        cf_die(vala_line(p), "Vala: operator requires numeric operands");
    VType type = common_numeric(left.type, right.type);
    if (op == V_SHL || op == V_SHR)
        type = VT(left.type.base < TY_I32 ? TY_I32 : left.type.base);
    left = vala_convert(p, left, type, false);
    right = vala_convert(p, right, type, false);
    uint8_t flags = vala_flags(type);
    bool uns = ty_is_unsigned(vala_abi_type(type));
    uint8_t code;
    switch (op) {
    case V_EQ: return compare(p, left.wire, right.wire, CC_EQ, flags);
    case V_NE: return compare(p, left.wire, right.wire, CC_NE, flags);
    case '<': return compare(p, left.wire, right.wire, uns ? CC_LO : CC_LT, flags);
    case V_LE: return compare(p, left.wire, right.wire, uns ? CC_LS : CC_LE, flags);
    case '>': return compare(p, left.wire, right.wire, uns ? CC_HI : CC_GT, flags);
    case V_GE: return compare(p, left.wire, right.wire, uns ? CC_HS : CC_GE, flags);
    case '+': code = flags ? OP_FADD : OP_ADD; break;
    case '-': code = flags ? OP_FSUB : OP_SUB; break;
    case '*': code = flags ? OP_FMUL : OP_MUL; break;
    case '/': code = flags ? OP_FDIV : uns ? OP_UDIV : OP_SDIV; break;
    default:
        if (flags) cf_die(vala_line(p), "Vala: operator requires integer operands");
        switch (op) {
        case '%': code = uns ? OP_UMOD : OP_SMOD; break;
        case '&': code = OP_AND; break;
        case '|': code = OP_OR; break;
        case '^': code = OP_XOR; break;
        case V_SHL: code = OP_SHL; break;
        case V_SHR: code = uns ? OP_LSR : OP_ASR; break;
        default: cf_die(vala_line(p), "Vala: unknown operator");
        }
    }
    uint16_t wire = vala_node(p, code, FLAG_PURE | flags, 0, left.wire, right.wire, V_NONE, 0);
    if (flags) return vala_value(type, wire);
    return vala_convert(p, vala_value(VT(TY_I64), wire), type, true);
}

static uint16_t membership_equal(VParser *p, VExpr needle, VExpr item) {
    needle = vala_rvalue(p, needle);
    item = vala_rvalue(p, item);
    if (item.type.array) return compare(p, needle.wire, item.wire, CC_EQ, 0).wire;
    VType type = vala_box_contents(item.type);
    if (!vala_is_struct(p, type)) {
        if (needle.type.base == V_NULL && vala_is_pointer(item.type))
            needle = vala_convert(p, needle, item.type, false);
        return vala_equal(p, needle, item);
    }

    VExpr equal = {.type = VT(TY_BOOL), .place = V_SLOT, .wire = vala_slot(p, VT(TY_BOOL))};
    VExpr same = compare(p, needle.wire, item.wire, CC_EQ, 0);
    if (needle.type.base == V_NULL && item.type.boxed_value) return same.wire;
    if (!vala_types_equal(vala_box_contents(needle.type), type))
        cf_die(vala_line(p), "Vala: incompatible array membership operands");
    uint32_t done = cf_new_label(vala_line(p));
    vala_assign(p, equal, same, true);
    vala_branch(p, OP_BRNZ, same.wire, done);
    if (needle.type.boxed_value) vala_branch(p, OP_BRZ, needle.wire, done);
    if (item.type.boxed_value) vala_branch(p, OP_BRZ, item.wire, done);
    const VRecord *record = &p->unit->records[type.base - TY_STRUCT_BASE];
    for (uint32_t i = 0; i < record->field_count; i++) {
        const VField *field = &p->unit->fields[record->first_field + i];
        if (!field->storage || field->static_member || field->class_member) continue;
        VExpr a = vala_field_place(field, needle.wire);
        VExpr b = vala_field_place(field, item.wire);
        vala_branch(p, OP_BRZ, membership_equal(p, a, b), done);
    }
    vala_assign(p, equal, vala_value(VT(TY_BOOL), vala_int(p, 1)), false);
    vala_branch(p, OP_LABEL, V_NONE, done);
    return vala_rvalue(p, equal).wire;
}

static VExpr membership(VParser *p, VExpr needle, VExpr container) {
    if (vala_is_class(p, container.type) || vala_is_struct(p, container.type)) {
        uint16_t record = container.type.base - TY_STRUCT_BASE;
        if (p->unit->records[record].collection) {
            VExpr storage = container;
            storage.owned_reference = false;
            return vala_collection_method(p, storage, container, CF_STR_LIT("contains"), &needle, 1);
        }
        VFunction *fn = vala_function(p, record, (CfStr){0}, CF_STR_LIT("contains"), false);
        if (!fn || !fn->receiver || fn->async || !vala_can_call(p, fn) ||
            !vala_types_equal(vala_generic_view(p, fn->result, container.type), VT(TY_BOOL)))
            cf_die(vala_line(p), "Vala: membership requires an accessible boolean 'contains' method");
        return vala_call_function(p, fn, container, &needle, 1);
    }
    if (vala_types_equal(container.type, VT(V_STRING))) return string_contains(p, container, needle);
    if (vala_is_enum(container.type) && container.type.enum_kind == 2) {
        if (!vala_types_equal(needle.type, container.type))
            cf_die(vala_line(p), "Vala: flags membership requires operands of the same enum");
        uint16_t flags = vala_rvalue(p, container).wire;
        return compare(p, vala_op(p, OP_AND, flags, needle.wire), needle.wire, CC_EQ, 0);
    }
    if (!container.type.array || needle.type.array)
        cf_die(vala_line(p), "Vala: membership requires an array, string, or flags enum on the right");
    VExpr array = vala_rvalue(p, container);
    VType integer = VT(TY_I32), pointer = VP(TY_VOID);
    VExpr index = {.type = integer, .place = V_SLOT, .wire = vala_slot(p, integer)};
    VExpr count = {.type = integer, .place = V_SLOT, .wire = vala_slot(p, integer)};
    VExpr data = {.type = pointer, .place = V_SLOT, .wire = vala_slot(p, pointer)};
    VExpr found = {.type = VT(TY_BOOL), .place = V_SLOT, .wire = vala_slot(p, VT(TY_BOOL))};
    VExpr saved = {.type = needle.type, .place = V_SLOT, .wire = vala_slot(p, needle.type)};
    vala_assign(p, index, vala_value(integer, vala_int(p, 0)), true);
    vala_assign(p, count, vala_value(integer, vala_array_count(p, array)), true);
    vala_assign(p, data, vala_value(pointer, array.wire), true);
    vala_assign(p, found, vala_value(VT(TY_BOOL), vala_int(p, 0)), true);
    /* The original value keeps ownership while the search borrows the snapshot. */
    vala_node(p, OP_FFLOP_WR, vala_flags(needle.type), 0, needle.wire, V_NONE, V_NONE, saved.wire);
    if (vala_delegate_has_target(p, needle.type)) {
        saved.length = vala_slot(p, pointer);
        uint16_t target = needle.length == V_NONE ? vala_int(p, 0) : needle.length;
        vala_node(p, OP_FFLOP_WR, 0, 0, target, V_NONE, V_NONE, saved.length);
    }

    uint32_t loop = cf_new_label(vala_line(p)), done = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, array.wire, done);
    vala_branch(p, OP_LABEL, V_NONE, loop);
    uint16_t cursor = vala_rvalue(p, index).wire;
    vala_branch(p, OP_BRNZ, compare(p, cursor, vala_rvalue(p, count).wire, CC_GE, 0).wire, done);
    VExpr elements = vala_value(array.type, vala_rvalue(p, data).wire);
    uint16_t match = membership_equal(p, saved, vala_array_item(p, elements, cursor));
    vala_assign(p, found, vala_value(VT(TY_BOOL), match), false);
    vala_branch(p, OP_BRNZ, match, done);
    cursor = vala_rvalue(p, index).wire;
    vala_assign(p, index, vala_value(integer, vala_op(p, OP_ADD, cursor, vala_int(p, 1))), false);
    vala_branch(p, OP_JMP, V_NONE, loop);
    vala_branch(p, OP_LABEL, V_NONE, done);
    vala_discard(p, array);
    vala_discard(p, needle);
    return vala_rvalue(p, found);
}

static VExpr update(VParser *p, VExpr target, bool decrement, bool post) {
    VExpr old = vala_rvalue(p, target);
    if (old.type.boxed_value) old = vala_convert(p, old, vala_box_contents(old.type), false);
    VExpr step = vala_value(VT(TY_I32), vala_int(p, 1));
    VExpr value = binary(p, decrement ? '-' : '+', old, step);
    vala_assign(p, target, value, false);
    return post ? old : vala_rvalue(p, target);
}

static const struct { uint8_t precedence; int compound; } operators[V_MEMBERSHIP + 1] = {
    ['='] = {1, 0}, [V_ADD_EQ] = {1, '+'}, [V_SUB_EQ] = {1, '-'},
    [V_MUL_EQ] = {1, '*'}, [V_DIV_EQ] = {1, '/'}, [V_MOD_EQ] = {1, '%'},
    [V_AND_EQ] = {1, '&'}, [V_OR_EQ] = {1, '|'}, [V_XOR_EQ] = {1, '^'},
    [V_SHL_EQ] = {1, V_SHL}, [V_SHR_EQ] = {1, V_SHR},
    [V_OR] = {2, 0}, [V_AND] = {3, 0}, [V_MEMBERSHIP] = {4, 0},
    ['|'] = {5, 0}, ['^'] = {6, 0}, ['&'] = {7, 0},
    [V_EQ] = {8, 0}, [V_NE] = {8, 0},
    ['<'] = {9, 0}, ['>'] = {9, 0}, [V_LE] = {9, 0}, [V_GE] = {9, 0},
    [V_SHL] = {10, 0}, [V_SHR] = {10, 0}, ['+'] = {11, 0}, ['-'] = {11, 0},
    ['*'] = {12, 0}, ['/'] = {12, 0}, ['%'] = {12, 0},
};

static bool assignment_operator(int kind) {
    return kind <= V_MEMBERSHIP && operators[kind].precedence == 1;
}

/* Find a membership operator before any operator that would split off its left operand. */
static uint32_t first_membership(const VParser *p) {
    unsigned depth = 0;
    for (uint32_t i = p->pos;; i++) {
        VToken token = p->unit->tokens[i];
        if (token.kind == V_EOF) return 0;
        if (!depth) {
            if (vala_word(token, CF_STR_LIT("in"))) return i;
            if (token.kind == ')' || token.kind == ']' || token.kind == '}' || token.kind == ',' ||
                token.kind == ';' || token.kind == ':' || token.kind == '?' || token.kind == V_COALESCE ||
                token.kind == V_LAMBDA || token.kind == V_TEMPLATE_END || token.kind == V_OR || token.kind == V_AND ||
                assignment_operator(token.kind)) return 0;
        }
        if (token.kind == '(' || token.kind == '[' || token.kind == '{' || token.kind == V_TEMPLATE) depth++;
        if (token.kind == ')' || token.kind == ']' || token.kind == '}' || token.kind == V_TEMPLATE_END) depth--;
    }
}

static void assign_conditional_arm(VParser *p, VExpr slot, VType type, bool aggregate, VExpr arm) {
    if (aggregate) {
        arm = vala_own(p, vala_convert(p, arm, type, false));
        arm = vala_value(slot.type, arm.wire);
    }
    vala_assign(p, slot, arm, true);
}

static void merge_string_lifetime(VExpr *result, VExpr left, VExpr right) {
    if (!vala_types_equal(result->type, VT(V_STRING))) return;
    result->managed_string = left.managed_string || right.managed_string;
    result->persistent_field = (!left.managed_string || left.persistent_field) &&
                               (!right.managed_string || right.persistent_field);
}

static VExpr conditional(VParser *p, VExpr condition) {
    vala_require_runtime(p);
    uint32_t otherwise = cf_new_label(vala_line(p)), use_yes = cf_new_label(vala_line(p));
    uint32_t end = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRZ, vala_bool(p, condition), otherwise);
    VExpr yes = vala_rvalue(p, expression(p, 1));
    vala_expect(p, ':', "':' in conditional expression");
    vala_branch(p, OP_JMP, V_NONE, use_yes);
    vala_branch(p, OP_LABEL, V_NONE, otherwise);
    VExpr no = vala_rvalue(p, expression(p, 2));
    VType type = yes.type;
    if (vala_is_numeric(type) && vala_is_numeric(no.type)) type = common_numeric(type, no.type);
    else if (type.base == V_NULL) type = no.type;
    else if (no.type.boxed_value && vala_types_equal(type, vala_box_contents(no.type))) type = no.type;
    if (vala_types_equal(type, VT(TY_VOID)))
        cf_die(vala_line(p), "Vala: conditional expression requires a value");
    bool aggregate = vala_is_struct(p, type);
    if (aggregate) type.unowned = false;
    bool string_result = vala_types_equal(type, VT(V_STRING));
    bool owns_string = string_result && (yes.owned_reference || no.owned_reference);
    if (type.array) {
        bool stable = !yes.owned_reference && !no.owned_reference && !yes.stack_array && !no.stack_array;
        type.unowned = stable && (p->expected.unowned || (yes.type.unowned && no.type.unowned));
    }
    VType storage = aggregate ? VP(TY_VOID) : type;
    VExpr slot = {.type = storage, .place = V_SLOT, .wire = vala_slot(p, storage),
                  .managed_string = owns_string, .managed_array = type.array && !type.unowned};
    for (unsigned i = 0; i < type.array; i++) slot.lengths[i] = vala_slot(p, VT(TY_I32));
    bool delegate = vala_delegate_has_target(p, type);
    if (delegate) slot.length = vala_slot(p, VP(TY_VOID));
    assign_conditional_arm(p, slot, type, aggregate, no);
    vala_branch(p, OP_JMP, V_NONE, end);
    vala_branch(p, OP_LABEL, V_NONE, use_yes);
    assign_conditional_arm(p, slot, type, aggregate, yes);
    vala_branch(p, OP_LABEL, V_NONE, end);
    VExpr value = vala_rvalue(p, slot);
    value.type = type;
    value.temporary_record = aggregate;
    value.owned_reference = aggregate || owns_string || slot.managed_array || vala_owns_class(p, type) ||
                            vala_owns_value_box(type) || delegate;
    merge_string_lifetime(&value, yes, no);
    return value;
}

static VExpr coalesce(VParser *p, VExpr left) {
    vala_require_runtime(p);
    left = vala_rvalue(p, left);
    if (!vala_is_pointer(left.type) || left.type.array || vala_is_struct(p, left.type))
        cf_die(vala_line(p), "Vala: left operand of ?? must be a nullable reference");
    uint32_t use_left = cf_new_label(vala_line(p)), end = cf_new_label(vala_line(p));
    vala_branch(p, OP_BRNZ, left.wire, use_left);
    VExpr right = vala_rvalue(p, expression(p, 3));
    VType type = left.type.base == V_NULL ? right.type : left.type;
    if (!vala_is_pointer(type) || type.array || vala_is_struct(p, type))
        cf_die(vala_line(p), "Vala: fallback of ?? must be a compatible reference");
    bool string = vala_types_equal(type, VT(V_STRING)) && (left.owned_reference || right.owned_reference);
    bool delegate = vala_delegate_has_target(p, type);
    VExpr result = {.type = type, .place = V_SLOT, .wire = vala_slot(p, type), .managed_string = string};
    if (delegate) result.length = vala_slot(p, VP(TY_VOID));
    vala_assign(p, result, right, true);
    vala_branch(p, OP_JMP, V_NONE, end);
    vala_branch(p, OP_LABEL, V_NONE, use_left);
    vala_assign(p, result, left, true);
    vala_branch(p, OP_LABEL, V_NONE, end);
    result = vala_rvalue(p, result);
    result.owned_reference = string || vala_owns_class(p, type) || vala_owns_value_box(type) || delegate;
    merge_string_lifetime(&result, left, right);
    return result;
}

static VExpr expression(VParser *p, int minimum) {
    vala_enter(p);
    int membership_priority = operators[V_MEMBERSHIP].precedence + 2;
    uint32_t in = minimum <= membership_priority ? first_membership(p) : 0;
    VExpr left;
    if (in) {
        vala_require_runtime(p);
        uint32_t needle_start = p->pos;
        p->pos = in + 1;
        VExpr receiver = hold_reference(p, expression(p, membership_priority + 1));
        uint32_t end = p->pos;
        VTemporary temporary;
        track_temporary(p, &temporary, &receiver);
        p->pos = needle_start;
        left = hold_reference(p, expression(p, membership_priority + 1));
        if (vala_is_struct(p, left.type)) left = vala_own(p, left);
        p->temporaries = temporary.parent;
        p->pos = end;
        left = membership(p, left, receiver);
    } else {
        left = unary(p);
    }
    while (vala_kind(p) <= V_DOTS) {
        int op = vala_at_word(p, CF_STR_LIT("in")) ? V_MEMBERSHIP : vala_kind(p);
        bool is = vala_at_word(p, CF_STR_LIT("is"));
        bool as = vala_at_word(p, CF_STR_LIT("as"));
        if ((is || as) && minimum <= operators['<'].precedence + 2) {
            p->pos++;
            VType target = vala_type(p, true);
            if (is && vala_is_error(p, left.type) && vala_is_error(p, target)) {
                VErrorSpec spec = {.domain = target.base - TY_STRUCT_BASE};
                if (vala_take(p, '.')) spec.code = vala_name(p);
                left = vala_rvalue(p, left);
                uint16_t match = vala_error_matches(p, left, spec);
                vala_discard(p, left);
                left = vala_value(VT(TY_BOOL), match);
            } else if (as) left = vala_safe_cast(p, left, target);
            else {
                uint16_t match = vala_type_test(p, left, target);
                vala_discard(p, left);
                left = vala_value(VT(TY_BOOL), match);
            }
            continue;
        }
        if (op == '?' && minimum <= 2) {
            p->pos++;
            left = conditional(p, left);
            continue;
        }
        if (op == V_COALESCE && minimum <= 3) {
            p->pos++;
            left = coalesce(p, left);
            continue;
        }
        uint8_t priority = operators[op].precedence;
        if (priority >= 2) priority += 2;
        if (priority < minimum) break;
        p->pos++;
        if (priority == 1) {
            int compound = operators[op].compound;
            bool append = op == V_ADD_EQ && left.type.array;
            VExpr old = compound && !append ? vala_rvalue(p, left) : left;
            VType saved = p->expected;
            p->expected = left.type;
            VExpr right = op == '=' && left.type.array && vala_kind(p) == '{' ?
                          vala_array_initializer(p, left.type, NULL) : expression(p, priority);
            p->expected = saved;
            if (compound && !append) right = binary(p, compound, old, right);
            if (append) {
                left = vala_append_array(p, left, right);
            } else if (left.place == V_SUBSCRIPT) {
                left = vala_collection_set(p, left, right);
            } else if (left.property) {
                right = vala_convert(p, right, left.type, false);
                VExpr borrowed = right;
                borrowed.owned_reference = false;
                vala_assign(p, left, borrowed, false);
                left = right;
            } else {
                vala_assign(p, left, right, false);
                left = vala_rvalue(p, left);
            }
        } else if (op == V_AND || op == V_OR) {
            vala_require_runtime(p);
            uint32_t end = cf_new_label(vala_line(p));
            VExpr slot = {.type = VT(TY_BOOL), .place = V_SLOT, .wire = vala_slot(p, VT(TY_BOOL))};
            uint16_t condition = vala_bool(p, left);
            vala_assign(p, slot, vala_value(VT(TY_BOOL), condition), true);
            vala_branch(p, op == V_AND ? OP_BRZ : OP_BRNZ, condition, end);
            VExpr right = expression(p, priority + 1);
            vala_assign(p, slot, vala_value(VT(TY_BOOL), vala_bool(p, right)), true);
            vala_branch(p, OP_LABEL, V_NONE, end);
            left = vala_rvalue(p, slot);
        } else {
            if (op == V_MEMBERSHIP) {
                vala_require_runtime(p);
                left = hold_reference(p, left);
                if (vala_is_struct(p, left.type)) left = vala_own(p, left);
            } else {
                left = !p->constant_context && (vala_types_equal(left.type, VT(V_STRING)) || left.type.boxed_value) ?
                       hold_reference(p, left) : vala_rvalue(p, left);
            }
            VTemporary temporary;
            track_temporary(p, &temporary, &left);
            VExpr right = expression(p, priority + 1);
            p->temporaries = temporary.parent;
            left = op == V_MEMBERSHIP ? membership(p, left, right) : binary(p, op, left, right);
        }
    }
    p->depth--;
    return left;
}

VExpr vala_expr(VParser *p) { return expression(p, 1); }

uint16_t vala_equal(VParser *p, VExpr a, VExpr b) {
    return binary(p, V_EQ, a, b).wire;
}

static VExpr positional_struct(VParser *p, VType type) {
    uint16_t id = type.base - TY_STRUCT_BASE;
    const VRecord *record = &p->unit->records[id];
    VExpr value = vala_construct(p, id, NULL, NULL, 0);
    VTemporary temporary;
    track_temporary(p, &temporary, &value);
    vala_expect(p, '{', "'{' in struct initializer");
    for (uint32_t i = 0; i < record->field_count && vala_kind(p) != '}'; i++) {
        const VField *field = &p->unit->fields[record->first_field + i];
        if (!field->storage || field->static_member) continue;
        VExpr target = vala_member(p, field, value.wire);
        vala_assign(p, target, vala_expected_expr(p, field->type), false);
        if (!vala_take(p, ',')) break;
    }
    vala_expect(p, '}', "'}' after struct initializer");
    p->temporaries = temporary.parent;
    return value;
}

VExpr vala_expected_expr(VParser *p, VType type) {
    if (vala_kind(p) == '{') {
        if (type.array) return vala_array_initializer(p, type, NULL);
        VType value = type.boxed_value ? vala_box_contents(type) : type;
        if (vala_is_struct(p, value)) return positional_struct(p, value);
    }
    VType saved = p->expected;
    p->expected = type;
    VExpr value = vala_expr(p);
    p->expected = saved;
    return value;
}
