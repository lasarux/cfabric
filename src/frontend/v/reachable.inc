typedef struct {
    uint16_t ids[MAX_CORES];
    bool scheduled[MAX_CORES];
    uint32_t count;
} VBodyQueue;

static void queue_body(VBodyQueue *queue, uint32_t id) {
    if (id >= g_cf.core_count || queue->scheduled[id] || !functions[id].body.token.kind) return;
    queue->scheduled[id] = true;
    queue->ids[queue->count++] = (uint16_t)id;
}

static void queue_called_bodies(VBodyQueue *queue, const IPCore *core) {
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *node = &g_cf.nodes[i];
        if (node->op == OP_CORE_CALL || node->op == OP_CORE_TAIL ||
            (node->op == OP_CORE_ADDR && !node->aux))
            queue_body(queue, (uint32_t)node->imm);
    }
}

static void lower_reachable_bodies(VParser *p, uint32_t definitions) {
    VBodyQueue queue = {0};
    for (uint32_t id = 0; id < definitions; id++) {
        const VFunction *function = &functions[id];
        const IPCore *core = &g_cf.cores[id];
        bool initializer = !function->receiver && !function->owner.len &&
                           cf_str_eq(function->name, CF_STR_LIT("init"));
        if (p->program->files[function->file].module == 0 || !core->is_static ||
            function->markused || initializer || cf_function_gc_is_explicit_root(core->name))
            queue_body(&queue, id);
    }
    if (p->startup_core >= 0) {
        for (size_t i = 0; i < globals.count; i++)
            if (globals.data[i].initializer.kind) queue_body(&queue, globals.data[i].initializer_id);
    }
    for (size_t i = 0; i < constants.count; i++) {
        const VConstant *value = &constants.data[i];
        if (!runtime_constant(value)) continue;
        lower_constant_getter(p, value);
        queue_called_bodies(&queue, &g_cf.cores[value->getter]);
        save_native_batch(p, false);
    }
    size_t workers = 0;
    for (uint32_t i = 0; i < queue.count; i++) {
        uint16_t id = queue.ids[i];
        lower_function(p, id);
        queue_called_bodies(&queue, &g_cf.cores[id]);
        save_native_batch(p, false);
        while (workers < spawn_entries.count) {
            VSpawnEntry worker = spawn_entries.data[workers++];
            lower_spawn_entry(p, worker);
            queue_called_bodies(&queue, &g_cf.cores[worker.thunk]);
            save_native_batch(p, false);
        }
    }
}
