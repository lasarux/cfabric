typedef struct {
    uint16_t original, external;
    uint16_t callbacks[MAX_CALL_ARGS]; /* External IDs plus one. */
} VBoundHeaderCall;

static CF_VEC(VBoundHeaderCall) bound_header_calls;

static const VForeign *foreign_by_id(uint16_t external) {
    for (unsigned i = 0; i < foreign_count; i++)
        if (foreign_functions[i].id == external) return &foreign_functions[i];
    return NULL;
}

/* Preserve the header's C types when both functions are already visible
 * in the same translation unit. Dynamic callbacks still cross the V ABI. */
static uint16_t bind_header_callbacks(VParser *p, const VForeign *function, VValue *args, int at) {
    if (!function->header_file) return function->id;
    VBoundHeaderCall binding = {.original = function->id};
    bool bound = false;
    for (uint8_t i = 0; i < function->count; i++) {
        if (!callback_type(args[i].type)) continue;
        const Node *value = &g_cf.nodes[args[i].wire];
        if (value->op != OP_CORE_ADDR || !value->aux) continue;
        const VForeign *callback = foreign_by_id((uint16_t)value->imm);
        if (!callback || callback->header_file != function->header_file) continue;
        binding.callbacks[i] = callback->id + 1;
        args[i].wire = constant(p, VT_POINTER, 0).wire;
        bound = true;
    }
    if (!bound) return function->id;
    for (size_t i = 0; i < bound_header_calls.count; i++) {
        const VBoundHeaderCall *existing = &bound_header_calls.data[i];
        if (existing->original == binding.original &&
            !memcmp(existing->callbacks, binding.callbacks, sizeof(binding.callbacks)))
            return existing->external;
    }
    char name[CF_IDENT_SIZE];
    int size = snprintf(name, sizeof(name), "%s_bound_%zu", g_cf.externs[function->id].name, bound_header_calls.count);
    if (size < 0 || (size_t)size >= sizeof(name)) cf_die(at, "V: C callback bridge name is too long");
    const VType *params = foreign_params.data + function->param_offset;
    binding.external = declare_external(p, cf_str_cstr(name), function->result, params, function->count, false);
    VBoundHeaderCall *data = cf_vec_reserve(bound_header_calls.data, &bound_header_calls.capacity,
                                            bound_header_calls.count + 1, sizeof(*data));
    if (!data) cf_die(at, "V: cannot collect C callback bridges");
    bound_header_calls.data = data;
    data[bound_header_calls.count++] = binding;
    return binding.external;
}
