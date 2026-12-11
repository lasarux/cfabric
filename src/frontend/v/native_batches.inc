typedef struct {
    Node *nodes;
    uint32_t count;
} VNativeBatch;

typedef struct {
    uint32_t batch, start, end;
} VNativeBody;

static CF_VEC(VNativeBatch) native_batches;
static VNativeBody native_bodies[MAX_CORES];
static size_t next_native_batch;

static void reset_native_batches(void) {
    for (size_t i = 0; i < native_batches.count; i++) free(native_batches.data[i].nodes);
    native_batches.count = 0;
    next_native_batch = 0;
    memset(referenced_foreign_calls, 0, sizeof(referenced_foreign_calls));
}

static void save_native_batch(VParser *p, bool final) {
    /* Each function has to fit in the remaining wire space before the next flush. */
    if (!g_cf.node_count || (!final && g_cf.node_count < MAX_NODES / 8)) return;
    if ((g_cf.cli_flags & CLI_GC_FUNCTIONS) && !(g_cf.cli_flags & CLI_HOSTED_OBJ)) return;
    size_t index = native_batches.count;
    VNativeBatch *data = cf_vec_reserve(native_batches.data, &native_batches.capacity, index + 1, sizeof(*data));
    if (!data) cf_die(line(p), "V: cannot reserve native code batches");
    native_batches.data = data;
    Node *nodes = malloc(g_cf.node_count * sizeof(*nodes));
    if (!nodes) cf_die(line(p), "V: cannot store native code batch");
    memcpy(nodes, g_cf.nodes, g_cf.node_count * sizeof(*nodes));
    mark_referenced_foreign_calls();
    data[index] = (VNativeBatch){nodes, g_cf.node_count};
    native_batches.count++;
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        IPCore *core = &g_cf.cores[i];
        if (!cf_core_has_body(core)) continue;
        native_bodies[i] = (VNativeBody){(uint32_t)index, core->start_node, core->end_node};
        core->start_node = core->end_node = 0;
    }
    g_cf.node_count = 0;
}

static bool load_native_batch(void *context) {
    (void)context;
    if (next_native_batch == native_batches.count) return false;
    size_t index = next_native_batch++;
    VNativeBatch *batch = &native_batches.data[index];
    g_cf.node_count = batch->count;
    g_cf.partial_object_ir = native_batches.count > 1;
    memcpy(g_cf.nodes, batch->nodes, batch->count * sizeof(*g_cf.nodes));
    free(batch->nodes);
    batch->nodes = NULL;
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const VNativeBody *body = &native_bodies[i];
        IPCore *core = &g_cf.cores[i];
        core->start_node = body->batch == index ? body->start : 0;
        core->end_node = body->batch == index ? body->end : 0;
    }
    return true;
}
