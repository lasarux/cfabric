enum { V_MAX_SELECT_ARMS = 32 };

typedef struct {
    VValue channel, item;
    VToken binding;
    VLexer body;
    uint32_t entry, closed;
    int line;
} VSelectArm;

static VSelectArm read_select_arm(VParser *p) {
    VSelectArm arm = {.line = line(p)};
    if (kind(p) == V_NAME && peek(p) == V_DECLARE) {
        arm.binding = expect(p, V_NAME, "a channel receive binding");
        expect(p, V_DECLARE, "':=' after channel receive binding");
    }
    bool receive = arm.binding.kind || kind(p) == V_ARROW;
    if (receive) expect(p, V_ARROW, "'<-' for a select receive");
    arm.channel = expression(p, 2);
    if (!channel_type(arm.channel.type)) cf_die(arm.line, "V: select requires a channel");
    if (!receive) {
        expect(p, V_ARROW, "'<-' for a select send");
        VType element = channel_of(arm.channel.type)->element;
        arm.item = coerce(p, element, typed_expression(p, 1, element), arm.line, false);
    }
    if (kind(p) != '{') cf_die(line(p), "V: expected a select arm body");
    arm.body = p->lex;
    skip_block(&p->lex);
    arm.entry = label(p);
    return arm;
}

static bool lower_select_arm(VParser *p, const VSelectArm *arm, uint32_t next, uint32_t done,
                             uint16_t closed_count, uint16_t closed_receive, unsigned index) {
    bool receive = !arm->item.type, blocking = closed_count != WIRE_NONE;
    mark(p, arm->entry);
    VJoin received = {.slot = WIRE_NONE};
    VValue status = try_channel_operation(p, arm->channel, arm->item, receive ? &received : NULL, !blocking, arm->line);
    uint32_t ready = label(p);
    branch(p, OP_BRZ, status.wire, ready);
    if (blocking) {
        VValue closed = compare(p, CC_EQ, status, constant(p, channel_state_type, V_CHANNEL_CLOSED));
        branch(p, OP_BRZ, closed.wire, next);
        VValue count = read_slot(p, VT_INT, closed_count);
        write_slot(p, closed_count, int_op(p, OP_ADD, count, constant(p, VT_INT, 1)));
        if (receive) {
            branch(p, OP_BRNZ, read_slot(p, VT_INT, closed_receive).wire, next);
            write_slot(p, closed_receive, constant(p, VT_INT, index + 1));
        }
    }
    jump(p, next);
    if (blocking && receive) {
        mark(p, arm->closed);
        VValue empty = default_value(p, channel_of(arm->channel.type)->element);
        store_join_value(p, &received, empty, arm->line);
    }
    mark(p, ready);
    int locals = p->local;
    if (arm->binding.kind) store_local(p, arm->binding, false, join_value(p, received));
    p->lex = arm->body;
    bool terminates = block(p, NULL);
    p->local = locals;
    if (!terminates) jump(p, done);
    return terminates;
}

static bool select_statement(VParser *p) {
    int at = line(p);
    v_advance(&p->lex);
    expect(p, '{', "'{' after select");
    VSelectArm arms[V_MAX_SELECT_ARMS];
    unsigned count = 0;
    while (kind(p) != V_ELSE && kind(p) != '}') {
        if (count == V_MAX_SELECT_ARMS) cf_die(at, "V: too many select arms");
        arms[count++] = read_select_arm(p);
        take(p, ';');
    }
    if (!count) cf_die(at, "V: select needs a channel arm");
    bool blocking = !take(p, V_ELSE);
    VLexer fallback = p->lex;
    if (!blocking) {
        if (kind(p) != '{') cf_die(line(p), "V: expected a select else body");
        skip_block(&p->lex);
    }
    expect(p, '}', "'}' after select");
    VLexer after = p->lex;
    VValue zero = constant(p, VT_INT, 0), one = constant(p, VT_INT, 1);
    VValue limit = constant(p, VT_INT, count);
    uint16_t closed_count = WIRE_NONE, closed_receive = WIRE_NONE;
    if (blocking) {
        closed_count = typed_slot(p, VT_INT);
        closed_receive = typed_slot(p, VT_INT);
        for (unsigned i = 0; i < count; i++) {
            VValue cap = load_field(p, arms[i].channel, &channel_cap);
            guard_or_panic(p, cap.wire, "V: blocking select requires buffered channels");
            if (!arms[i].item.type) arms[i].closed = label(p);
        }
    }
    uint16_t remaining = typed_slot(p, VT_INT), cursor = typed_slot(p, VT_INT);
    if (count > 1) {
        uint32_t offset = reserve_global_storage(VT_RUNE, 4, at);
        uint16_t seed = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, offset);
        uint16_t turn = emit(p, OP_ATOMIC_RMW, 0, MEM_U32, seed, one.wire, WIRE_NONE,
                             ATOMIC_RELAXED | (ATOMIC_RMW_ADD << ATOMIC_ORDER_BITS));
        write_slot(p, cursor, (VValue){.type = VT_INT, .wire = op(p, OP_UMOD, turn, limit.wire)});
    } else {
        write_slot(p, cursor, zero);
    }
    uint32_t scan = label(p), dispatch = label(p), next = label(p), done = label(p);
    mark(p, scan);
    write_slot(p, remaining, limit);
    if (blocking) {
        write_slot(p, closed_count, zero);
        write_slot(p, closed_receive, zero);
    }
    mark(p, dispatch);
    VValue current = read_slot(p, VT_INT, cursor);
    for (unsigned i = 0; i + 1 < count; i++) {
        VValue selected = compare(p, CC_EQ, current, constant(p, VT_INT, i));
        branch(p, OP_BRNZ, selected.wire, arms[i].entry);
    }
    jump(p, arms[count - 1].entry);
    bool terminates = true;
    for (unsigned i = 0; i < count; i++)
        terminates &= lower_select_arm(p, &arms[i], next, done, closed_count, closed_receive, i);
    mark(p, next);
    VValue offset = int_op(p, OP_ADD, read_slot(p, VT_INT, cursor), one);
    write_slot(p, cursor, int_op(p, OP_SMOD, offset, limit));
    VValue left = int_op(p, OP_SUB, read_slot(p, VT_INT, remaining), one);
    write_slot(p, remaining, left);
    branch(p, OP_BRNZ, left.wire, dispatch);
    if (blocking) {
        VValue choice = read_slot(p, VT_INT, closed_receive);
        for (unsigned i = 0; i < count; i++) {
            if (arms[i].item.type) continue;
            VValue selected = compare(p, CC_EQ, choice, constant(p, VT_INT, i + 1));
            branch(p, OP_BRNZ, selected.wire, arms[i].closed);
        }
        VValue all_closed = compare(p, CC_EQ, read_slot(p, VT_INT, closed_count), limit);
        branch(p, OP_BRNZ, all_closed.wire, done);
        channel_pause(p);
        jump(p, scan);
        terminates = false;
    } else {
        p->lex = fallback;
        terminates &= block(p, NULL);
    }
    p->lex = after;
    mark(p, done);
    return terminates;
}
