typedef struct {
    uint16_t address;
    uint32_t left, right;
} VOptionPresence;

static CF_VEC(VOptionPresence) option_presence;

static uint32_t save_option_presence(VOptionPresence presence, int at) {
    VOptionPresence *data = cf_vec_reserve(option_presence.data, &option_presence.capacity,
                                           option_presence.count + 1, sizeof(*data));
    if (!data) cf_die(at, "V: cannot record option checks");
    option_presence.data = data;
    data[option_presence.count++] = presence;
    return (uint32_t)option_presence.count;
}

static uint32_t join_option_presence(uint32_t left, uint32_t right, int at) {
    if (!left) return right;
    if (!right || left == right) return left;
    return save_option_presence((VOptionPresence){.left = left, .right = right}, at);
}

/* Re-reading a local or a field can produce fresh wires for the same storage. */
static bool same_option_address(uint16_t first, uint16_t second, unsigned depth) {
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
        return a->imm == b->imm && same_option_address(a->in0, b->in0, depth + 1) &&
               same_option_address(a->in1, b->in1, depth + 1);
    case OP_ADD:
        return same_option_address(a->in0, b->in0, depth + 1) &&
               same_option_address(a->in1, b->in1, depth + 1);
    default:
        return false;
    }
}

static bool has_option_presence(uint32_t id, uint16_t address) {
    if (!id) return false;
    const VOptionPresence *presence = &option_presence.data[id - 1];
    if (!presence->left) return same_option_address(presence->address, address, 0);
    return has_option_presence(presence->left, address) || has_option_presence(presence->right, address);
}

static VValue narrow_option_member(VParser *p, VValue value) {
    if (!option_type(value.type) || !has_option_presence(p->present_options, value.wire)) return value;
    /* A call in the guarded path may have modified an aliased field. */
    guard_or_panic(p, load_field(p, value, &sum_tag_field).wire, "option member accessed after its value was cleared");
    return load_field(p, value, &record_of(value.type)->fields[0]);
}
