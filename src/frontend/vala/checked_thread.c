#include "vala.h"

const VFunction *vala_checked_worker(VParser *p, int line) {
    CfStr name = vala_name(p);
    const VFunction *worker = vala_function(p, V_NO_RECORD, (CfStr){0}, name, false);
    if (!vala_has_glib() || vala_posix_profile())
        cf_die(line, "Vala: __checked_thread requires the GObject profile");
    if (!worker || worker->external || worker->entry || worker->async || worker->error_count ||
        worker->count != 1 || !vala_types_equal(worker->result, VT(TY_I32)))
        cf_die(line, "Vala: checked worker requires a synchronous checked int worker (int[] array)");
    const VParam *arg = &p->unit->params[worker->params];
    if (arg->mode != V_IN || arg->owned_array || arg->type.base != TY_I32 || arg->type.array != 1 ||
        arg->type.stars || arg->type.nullable)
        cf_die(line, "Vala: checked worker requires a synchronous checked int worker (int[] array)");
    return worker;
}

static VExpr pointer(uint16_t value) {
    return vala_value(VP(TY_VOID), value);
}

static VExpr call_glib(VParser *p, const char *name, VExpr *args, uint8_t count) {
    VBinding binding = {.path = name, .symbol = name, .result = VP(TY_VOID), .count = count,
                        .flags = V_BIND_GOBJECT};
    for (unsigned i = 0; i < count; i++) binding.params[i] = VP(TY_VOID);
    return vala_call_binding(p, &binding, args, count);
}

VExpr vala_checked_thread(VParser *p, int line) {
    vala_expect(p, '(', "'(' after __checked_thread");
    const VFunction *worker = vala_checked_worker(p, line);
    uint16_t entry = worker->core;
    vala_expect(p, ',', "',' before the checked thread array");
    VExpr value = vala_rvalue(p, vala_expr(p));
    vala_expect(p, ')', "')' after checked thread arguments");

    unsigned ptr = cf_ptr_size();
    uint16_t record = vala_stack(p, 2 * ptr + 8, ptr);
    vala_store_pointer(p, record, 0, vala_core_pointer(p, entry));
    vala_store_pointer(p, record, ptr, value.wire);
    vala_node(p, OP_MEM_ST, 0, MEM_I32, record, V_NONE, value.lengths[0], 2 * ptr);

    if (p->unit->checked_worker == V_NONE) {
        p->unit->checked_worker = vala_native_core(p, "checked_worker", 1);
        g_cf.cores[p->unit->checked_worker].ret_type = vala_abi_type(VP(TY_VOID));
    }
    uint16_t thunk = p->unit->checked_worker;
    VExpr nil = pointer(vala_int(p, 0));
    VExpr inputs[] = {nil, pointer(vala_core_pointer(p, thunk)), pointer(record), nil};
    VExpr thread = call_glib(p, "g_thread_try_new", inputs, 4);
    uint32_t fallback = cf_new_label(line), done = cf_new_label(line);
    vala_branch(p, OP_BRZ, thread.wire, fallback);
    call_glib(p, "g_thread_join", &thread, 1);
    vala_branch(p, OP_JMP, V_NONE, done);
    vala_branch(p, OP_LABEL, V_NONE, fallback);
    vala_call_abi(p, OP_CORE_CALL, thunk, VP(TY_VOID), inputs + 2, 1, 1);
    vala_branch(p, OP_LABEL, V_NONE, done);
    uint16_t result = vala_node(p, OP_MEM_LD, FLAG_PURE, MEM_I32, record, V_NONE, V_NONE, 2 * ptr + 4);
    return vala_value(VT(TY_I32), result);
}

void vala_emit_checked_worker(VParser *p) {
    if (p->unit->checked_worker == V_NONE) return;
    IPCore *core = p->core = &g_cf.cores[p->unit->checked_worker];
    core->start_node = g_cf.node_count;
    core->has_checked_memory = true;
    unsigned ptr = cf_ptr_size();
    uint16_t record = vala_read_parameter(p, VP(TY_VOID));
    uint16_t worker = vala_load_pointer(p, record, 0);
    uint16_t data = vala_load_pointer(p, record, ptr);
    uint16_t length = vala_node(p, OP_MEM_LD, FLAG_PURE, MEM_I32, record, V_NONE, V_NONE, 2 * ptr);
    VExpr inputs[] = {pointer(data), vala_value(VT(TY_I32), length)};
    uint16_t result = vala_call_abi(p, OP_CALL_IND, worker, VT(TY_I32), inputs, 2, 2);
    vala_node(p, OP_MEM_ST, 0, MEM_I32, record, V_NONE, result, 2 * ptr + 4);
    vala_node(p, OP_RET, 0, 0, vala_int(p, 0), V_NONE, V_NONE, 0);
    core->end_node = g_cf.node_count;
}
