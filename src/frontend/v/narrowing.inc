typedef struct {
    uint16_t address;
    VType target;
    uint32_t left, right;
} VNarrowing;

static CF_VEC(VNarrowing) narrowing;

static uint32_t save_narrowing(VNarrowing fact, int at) {
    VNarrowing *data = cf_vec_reserve(narrowing.data, &narrowing.capacity,
                                     narrowing.count + 1, sizeof(*data));
    if (!data) cf_die(at, "V: cannot record checked types");
    narrowing.data = data;
    data[narrowing.count++] = fact;
    return (uint32_t)narrowing.count;
}

static uint32_t join_narrowing(uint32_t left, uint32_t right, int at) {
    if (!left) return right;
    if (!right || left == right) return left;
    return save_narrowing((VNarrowing){.left = left, .right = right}, at);
}

/* Re-reading a local or a field can produce fresh wires for the same storage. */
static bool same_value_address(uint16_t first, uint16_t second, unsigned depth) {
    if (first == second) return true;
    if (depth == V_MAX_DEPTH || first == WIRE_NONE || second == WIRE_NONE) return false;
    const Node *a = &g_cf.nodes[first], *b = &g_cf.nodes[second];
    if (a->op != b->op || a->aux != b->aux) return false;
    switch (a->op) {
    case OP_FFLOP_RD: case OP_STACK_ADDR: case OP_GLOB_ADDR:
        return a->imm == b->imm;
    case OP_CONST:
        return g_cf.consts[a->imm] == g_cf.consts[b->imm];
    case OP_MEM_LD:
        return a->imm == b->imm && same_value_address(a->in0, b->in0, depth + 1) &&
               same_value_address(a->in1, b->in1, depth + 1);
    case OP_ADD:
        return same_value_address(a->in0, b->in0, depth + 1) &&
               same_value_address(a->in1, b->in1, depth + 1);
    default:
        return false;
    }
}

static const VNarrowing *find_narrowing(uint32_t id, uint16_t address, bool typed) {
    if (!id) return NULL;
    const VNarrowing *fact = &narrowing.data[id - 1];
    if (!fact->left) {
        return (fact->target != VT_VOID) == typed && same_value_address(fact->address, address, 0) ? fact : NULL;
    }
    const VNarrowing *left = find_narrowing(fact->left, address, typed);
    return left ? left : find_narrowing(fact->right, address, typed);
}

static VValue narrow_option_member(VParser *p, VValue value) {
    if (!option_type(value.type) || !find_narrowing(p->narrowing, value.wire, false)) return value;
    /* A call in the guarded path may have modified an aliased field. */
    guard_or_panic(p, load_field(p, value, &sum_tag_field).wire, "option member accessed after its value was cleared");
    return load_field(p, value, &record_of(value.type)->fields[0]);
}

static VValue narrow_variant_value(VParser *p, VValue value, int at) {
    bool sum = sum_type(value.type);
    if (!sum && !interface_type(value.type) && underlying(value.type) != VT_ERROR) return value;
    const VNarrowing *fact = find_narrowing(p->narrowing, value.wire, true);
    if (!fact) return value;
    VType type = fact->target;
    VToken test = {.text = CF_STR_LIT("is"), .kind = V_IS, .line = at};
    VValue matches = variant_test(p, value, type, test);
    if (sum) {
        guard_or_panic(p, matches.wire, "sum value changed after a type check");
        return load_field(p, value, &record_of(value.type)->fields[sum_type_index(value.type, type, at)]);
    }
    guard_or_panic(p, matches.wire, "interface value changed after a type check");
    /* A boxed struct's interface payload is a reference to the concrete value. */
    if (record_type(type)) type = typed_pointer_tag(type, 1, at);
    return interface_payload(p, value, type, at);
}
