static VValue copy_string_part(VParser *p, VValue target, VValue text, VValue size) {
    target.type = text.type = VT_POINTER;
    size.type = VT_USIZE;
    VValue args[] = {target, text, size};
    native_call(p, "memcpy", VT_POINTER, args, 3, 3);
    return (VValue){.type = VT_STRING, .wire = op(p, OP_ADD, target.wire, size.wire)};
}

static VValue copy_string(VParser *p, VValue text, VValue length, int at) {
    length.type = VT_USIZE;
    VValue buffer = allocate_string(p, int_op(p, OP_ADD, length, constant(p, VT_USIZE, 1)), at);
    VValue terminator = copy_string_part(p, buffer, text, length);
    emit(p, OP_MEM_ST, 0, MEM_U8, terminator.wire, WIRE_NONE, constant(p, VT_BYTE, 0).wire, 0);
    return buffer;
}

static VValue concatenate_strings(VParser *p, VValue left, VValue right, int at) {
    VValue left_size = collection_length(p, left, at), right_size = collection_length(p, right, at);
    left_size.type = right_size.type = VT_USIZE;
    VValue length = int_op(p, OP_ADD, left_size, right_size);
    guard_or_panic(p, compare(p, CC_LE, length, constant(p, VT_USIZE, INT32_MAX)).wire, "V string is too long");
    VValue buffer = allocate_string(p, int_op(p, OP_ADD, length, constant(p, VT_USIZE, 1)), at);
    VValue tail = copy_string_part(p, buffer, left, left_size);
    VValue terminator = copy_string_part(p, tail, right, right_size);
    emit(p, OP_MEM_ST, 0, MEM_U8, terminator.wire, WIRE_NONE, constant(p, VT_BYTE, 0).wire, 0);
    buffer.string_size = length.wire + 1;
    return buffer;
}

static VValue clone_string(VParser *p, VValue text, int at) {
    expect(p, ')', "')' after clone");
    VValue length = collection_length(p, text, at);
    uint16_t result = typed_slot(p, VT_STRING);
    uint32_t done = label(p);
    write_slot(p, result, string_constant(p, ""));
    branch(p, OP_BRZ, length.wire, done);
    write_slot(p, result, copy_string(p, text, length, at));
    mark(p, done);
    VValue value = read_slot(p, VT_STRING, result);
    if (text.string_size) value.string_size = length.wire + 1;
    return value;
}

static VValue free_string(VParser *p, VValue text, int at) {
    if (!p->unsafe) cf_die(at, "V: string.free requires unsafe");
    expect(p, ')', "')' after free");
    VValue allocation = take_string_allocation(p, text, at);
    uint32_t done = label(p);
    branch(p, OP_BRZ, allocation.wire, done);
    release_string_allocation(p, allocation);
    if (text.string_address) {
        VValue storage = {.type = VT_POINTER, .wire = text.string_address - 1};
        VValue empty = string_constant(p, "");
        store_field(p, storage, &(VField){.type = text.type}, empty);
    }
    mark(p, done);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static bool take_string_clone(VParser *p) {
    VLexer after = p->lex;
    if (after.token.kind != '.') return false;
    v_advance(&after);
    if (after.token.kind != V_NAME || !cf_str_eq(after.token.text, CF_STR_LIT("clone"))) return false;
    v_advance(&after);
    if (after.token.kind != '(') return false;
    v_advance(&after);
    if (after.token.kind != ')') return false;
    v_advance(&after);
    p->lex = after;
    return true;
}

static void reuse_terminated_string(VParser *p, VValue pointer, VValue length, VValue capacity,
                                    uint16_t result, uint32_t copy, uint32_t done) {
    branch(p, OP_BRNZ, compare(p, CC_EQ, length, capacity).wire, copy);
    VValue end = {.type = VT_POINTER, .wire = op(p, OP_ADD, pointer.wire, length.wire)};
    VValue terminator = load_field(p, end, &(VField){.type = VT_BYTE});
    branch(p, OP_BRNZ, terminator.wire, copy);
    pointer.type = VT_STRING;
    write_slot(p, result, pointer);
    jump(p, done);
}

static VValue string_from_bytes(VParser *p, VValue pointer, VValue length, bool clone, bool borrow, int at) {
    VValue zero = constant(p, VT_INT, 0);
    guard_or_panic(p, compare(p, CC_GE, length, zero).wire, "negative V string length");
    VValue nonempty = compare(p, CC_NE, length, zero);
    VValue present = compare(p, CC_NE, pointer, constant(p, VT_POINTER, 0));
    uint16_t valid = borrow ? present.wire : op(p, OP_OR, present.wire, op(p, OP_LNOT, nonempty.wire, WIRE_NONE));
    guard_or_panic(p, valid, "nil V string buffer");

    length.type = VT_USIZE;
    uint16_t result = typed_slot(p, VT_STRING);
    uint32_t copy = label(p), done = label(p);
    write_slot(p, result, string_constant(p, ""));
    if (pointer.buffer_storage) {
        VValue storage = {.type = VT_POINTER, .wire = pointer.buffer_storage - 1};
        branch(p, OP_BRZ, storage.wire, copy);
        /* An allocation site in a loop can have reused its metadata slot. */
        VValue base = load_field(p, storage, &raw_buffer_address);
        branch(p, OP_BRNZ, compare(p, CC_NE, base, pointer).wire, copy);
        VValue capacity = load_field(p, storage, &raw_buffer_capacity);
        guard_or_panic(p, compare(p, CC_LE, length, capacity).wire, "V string length exceeds buffer size");
        if (!clone) {
            adopt_raw_buffer(p, pointer, storage, at);
            if (!borrow) branch(p, OP_BRZ, nonempty.wire, done);
            reuse_terminated_string(p, pointer, length, capacity, result, copy, done);
        }
    } else if (borrow && pointer.buffer_capacity) {
        VValue capacity = {.type = VT_USIZE, .wire = pointer.buffer_capacity - 1};
        guard_or_panic(p, compare(p, CC_LE, length, capacity).wire, "V string length exceeds buffer size");
        reuse_terminated_string(p, pointer, length, capacity, result, copy, done);
    }
    mark(p, copy);
    branch(p, OP_BRZ, nonempty.wire, done);
    write_slot(p, result, copy_string(p, pointer, length, at));
    mark(p, done);
    VValue value = read_slot(p, VT_STRING, result);
    value.string_size = length.wire + 1;
    return value;
}

static VValue terminated_buffer_length(VParser *p, VValue pointer) {
    guard_or_panic(p, pointer.wire, "nil V string buffer");
    VValue limit = constant(p, VT_USIZE, (uint64_t)INT32_MAX + 1);
    VValue capacity = limit;
    if (pointer.buffer_capacity) {
        capacity.wire = pointer.buffer_capacity - 1;
    } else if (pointer.buffer_storage) {
        VValue storage = {.type = VT_POINTER, .wire = pointer.buffer_storage - 1};
        uint16_t slot = typed_slot(p, VT_USIZE);
        uint32_t ready = label(p);
        write_slot(p, slot, limit);
        branch(p, OP_BRZ, storage.wire, ready);
        VValue base = load_field(p, storage, &raw_buffer_address);
        branch(p, OP_BRNZ, compare(p, CC_NE, pointer, base).wire, ready);
        write_slot(p, slot, load_field(p, storage, &raw_buffer_capacity));
        mark(p, ready);
        capacity = read_slot(p, VT_USIZE, slot);
    }
    VValue fits = compare(p, CC_LT, capacity, limit);
    capacity.wire = emit(p, OP_MUX, FLAG_PURE, 0, capacity.wire, limit.wire, fits.wire, 0);
    pointer.type = VT_POINTER;
    VValue args[] = {pointer, capacity};
    VValue length = native_call(p, "strnlen", VT_USIZE, args, 2, 2);
    guard_or_panic(p, compare(p, CC_LT, length, capacity).wire, "V string has no terminator within its buffer");
    length.type = VT_INT;
    return length;
}

static VValue vstring_from_pointer(VParser *p, VValue pointer, VToken method) {
    int at = method.line;
    bool sized = cf_str_eq(method.text, CF_STR_LIT("vstring_with_len"));
    if (!p->unsafe) cf_die(at, "V: %.*s requires unsafe", CF_STR_FMT(method.text));
    VValue length = sized ? coerce(p, VT_INT, typed_expression(p, 1, VT_INT), at, false)
                          : terminated_buffer_length(p, pointer);
    expect(p, ')', "')' after vstring arguments");
    /* A chained clone copies the view. Its original buffer remains caller-owned. */
    return string_from_bytes(p, pointer, length, take_string_clone(p), false, at);
}

static VValue tos_string(VParser *p, int at) {
    if (!p->unsafe) cf_die(at, "V: tos requires unsafe");
    const VType params[] = {typed_pointer_tag(VT_BYTE, 1, at), VT_INT};
    VValue args[MAX_CALL_ARGS];
    parse_args(p, params, 0, 2, (VParameterMask){0}, false, args);
    return string_from_bytes(p, args[0], args[1], false, true, at);
}

static VValue raw_string_literal(VParser *p, int at) {
    expect(p, '{', "'{' after string");
    if (take(p, '}')) return string_constant(p, "");
    if (!p->unsafe && current_module(p) != V_BUILTIN_NAMESPACE)
        cf_die(at, "V: initializing string storage requires unsafe");

    VValue pointer = {0}, length = {0}, literal_flag = {0};
    do {
        VToken field = expect(p, V_NAME, "a string storage field");
        expect(p, ':', "':' after string storage field");
        VValue *value;
        VType type = VT_INT;
        if (cf_str_eq(field.text, CF_STR_LIT("str"))) {
            value = &pointer;
            type = VT_POINTER;
        } else if (cf_str_eq(field.text, CF_STR_LIT("len"))) {
            value = &length;
        } else if (cf_str_eq(field.text, CF_STR_LIT("is_lit"))) {
            value = &literal_flag;
        } else {
            cf_die(field.line, "V: unknown string storage field '%.*s'", CF_STR_FMT(field.text));
        }
        if (value->type) cf_die(field.line, "V: duplicate string storage field '%.*s'", CF_STR_FMT(field.text));
        *value = coerce(p, type, typed_expression(p, 1, type), field.line, false);
        if (!take(p, ',') && kind(p) != '}' && line(p) == field.line)
            cf_die(line(p), "V: expected ',' or '}' after string storage field");
    } while (!take(p, '}'));
    if (!pointer.type || !length.type) cf_die(at, "V: string storage requires str and len");

    VValue zero = constant(p, VT_INT, 0), nil = constant(p, VT_POINTER, 0);
    uint16_t nonnegative = compare(p, CC_GE, length, zero).wire;
    guard_or_panic(p, nonnegative, "negative V string length");
    uint16_t present = compare(p, CC_NE, pointer, nil).wire;
    uint16_t empty = compare(p, CC_EQ, length, zero).wire;
    guard_or_panic(p, op(p, OP_OR, present, empty), "nil V string buffer");
    if (pointer.buffer_capacity) {
        VValue capacity = {.type = VT_INT, .wire = pointer.buffer_capacity - 1};
        guard_or_panic(p, compare(p, CC_LE, length, capacity).wire, "V string length exceeds buffer size");
    }
    if (pointer.buffer_storage) {
        VValue storage = {.type = VT_POINTER, .wire = pointer.buffer_storage - 1};
        uint32_t borrowed = label(p);
        branch(p, OP_BRZ, storage.wire, borrowed);
        VValue base = load_field(p, storage, &raw_buffer_address);
        branch(p, OP_BRNZ, compare(p, CC_NE, pointer, base).wire, borrowed);
        VValue size = {.type = VT_USIZE, .wire = length.wire};
        VValue capacity = load_field(p, storage, &raw_buffer_capacity);
        guard_or_panic(p, compare(p, CC_LE, size, capacity).wire, "V string length exceeds buffer size");
        if (literal_flag.type) branch(p, OP_BRNZ, literal_flag.wire, borrowed);
        adopt_raw_buffer(p, pointer, storage, at);
        mark(p, borrowed);
    }
    VValue fallback = string_constant(p, "");
    uint16_t text = emit(p, OP_MUX, FLAG_PURE, 0, pointer.wire, fallback.wire, present, 0);
    return (VValue){.type = VT_STRING, .wire = text, .string_size = length.wire + 1};
}

static VValue slice_string(VParser *p, VValue text, VValue start, VValue end, VValue length, bool to_end, int at) {
    VValue suffix = {.type = VT_STRING, .wire = op(p, OP_ADD, text.wire, start.wire)};
    if (text.string_size) suffix.string_size = int_op(p, OP_SUB, end, start).wire + 1;
    if (to_end) return suffix;
    uint16_t result = typed_slot(p, VT_STRING);
    uint32_t tail = label(p), done = label(p);
    write_slot(p, result, string_constant(p, ""));
    branch(p, OP_BRNZ, compare(p, CC_EQ, start, end).wire, done);
    branch(p, OP_BRNZ, compare(p, CC_EQ, end, length).wire, tail);
    VValue size = int_op(p, OP_SUB, end, start);
    write_slot(p, result, copy_string(p, suffix, size, at));
    jump(p, done);
    mark(p, tail);
    write_slot(p, result, suffix);
    mark(p, done);
    VValue value = read_slot(p, VT_STRING, result);
    value.string_size = suffix.string_size;
    return value;
}

static VValue bytestr(VParser *p, VValue array, int at) {
    expect(p, ')', "')' after bytestr");
    VValue length = array_length(p, array);
    VValue capacity = length;
    capacity.type = VT_USIZE;
    capacity = int_op(p, OP_ADD, capacity, constant(p, VT_USIZE, 1));
    VValue result = allocate_string(p, capacity, at);
    VValue zero = constant(p, VT_INT, 0);
    uint16_t counter = slot(p);
    write_slot(p, counter, zero);
    uint32_t loop = label(p), done = label(p);
    mark(p, loop);
    VValue index = read_slot(p, VT_INT, counter);
    VValue more = compare(p, CC_LT, index, length);
    branch(p, OP_BRZ, more.wire, done);
    VValue byte = load_element(p, array, index);
    uint16_t address = op(p, OP_ADD, result.wire, index.wire);
    emit(p, OP_MEM_ST, 0, MEM_U8, address, WIRE_NONE, byte.wire, 0);
    write_slot(p, counter, int_op(p, OP_ADD, index, constant(p, VT_INT, 1)));
    jump(p, loop);
    mark(p, done);
    address = op(p, OP_ADD, result.wire, length.wire);
    emit(p, OP_MEM_ST, 0, MEM_U8, address, WIRE_NONE, zero.wire, 0);
    return result;
}

typedef enum {
    V_STRING_INDEX, V_STRING_LAST_INDEX, V_STRING_CONTAINS, V_STRING_PREFIX, V_STRING_SUFFIX,
    V_STRING_INDEX_BYTE, V_STRING_LAST_INDEX_BYTE, V_STRING_CONTAINS_BYTE,
    V_STRING_INDEX_AFTER, V_STRING_INDEX_AFTER_INT, V_STRING_NO_SEARCH
} VStringSearch;

static VStringSearch string_search_method(CfStr name) {
    static const CfStr names[V_STRING_NO_SEARCH] = {
        [V_STRING_INDEX] = CF_STR_INIT("index"), [V_STRING_LAST_INDEX] = CF_STR_INIT("last_index"),
        [V_STRING_CONTAINS] = CF_STR_INIT("contains"), [V_STRING_PREFIX] = CF_STR_INIT("starts_with"),
        [V_STRING_SUFFIX] = CF_STR_INIT("ends_with"),
        [V_STRING_INDEX_BYTE] = CF_STR_INIT("index_u8"), [V_STRING_LAST_INDEX_BYTE] = CF_STR_INIT("last_index_u8"),
        [V_STRING_CONTAINS_BYTE] = CF_STR_INIT("contains_u8"),
        [V_STRING_INDEX_AFTER] = CF_STR_INIT("index_after"), [V_STRING_INDEX_AFTER_INT] = CF_STR_INIT("index_after_"),
    };
    for (unsigned i = 0; i < V_STRING_NO_SEARCH; i++)
        if (cf_str_eq(name, names[i])) return (VStringSearch)i;
    return V_STRING_NO_SEARCH;
}

static VValue string_matches_bytes(VParser *p, VValue text, VValue needle, VValue count) {
    text.type = needle.type = VT_POINTER;
    count.type = VT_USIZE;
    VValue args[] = {text, needle, count};
    VValue order = native_call(p, "memcmp", VT_INT, args, 3, 3);
    return compare(p, CC_EQ, order, constant(p, VT_INT, 0));
}

static VValue find_string_match(VParser *p, VValue text, VValue needle) {
    text.type = needle.type = VT_C_STRING;
    VValue args[] = {text, needle};
    VValue match = native_call(p, "strstr", VT_C_STRING, args, 2, 2);
    match.type = VT_POINTER;
    return match;
}

static VValue string_index_option(VParser *p, VValue index, VValue found, int at) {
    VType type = option_tag(p, VT_INT, at);
    VValue result = new_record(p, type);
    store_field(p, result, &sum_tag_field, found);
    store_field(p, result, &record_of(type)->fields[0], index);
    return result;
}

static VValue find_byte(VParser *p, VValue text, VValue needle, VValue length) {
    text.type = VT_POINTER;
    needle.type = VT_INT;
    length.type = VT_USIZE;
    VValue args[] = {text, needle, length};
    return native_call(p, "memchr", VT_POINTER, args, 3, 3);
}

static VValue search_string_byte(VParser *p, VValue text, VStringSearch method, int at) {
    VValue needle = coerce(p, VT_BYTE, typed_expression(p, 1, VT_BYTE), at, false);
    expect(p, ')', "')' after search byte");
    VValue length = collection_length(p, text, at);
    if (method != V_STRING_LAST_INDEX_BYTE) {
        VValue match = find_byte(p, text, needle, length);
        VValue found = compare(p, CC_NE, match, constant(p, VT_POINTER, 0));
        if (method == V_STRING_CONTAINS_BYTE) return found;
        uint16_t offset = op(p, OP_SUB, match.wire, text.wire);
        VValue missing = constant(p, VT_INT, -1);
        offset = emit(p, OP_MUX, FLAG_PURE, 0, offset, missing.wire, found.wire, 0);
        return normalize_register(p, (VValue){.type = VT_INT, .wire = offset});
    }

    VValue zero = constant(p, VT_INT, 0), one = constant(p, VT_INT, 1);
    uint16_t position = typed_slot(p, VT_INT);
    uint16_t result = typed_slot(p, VT_INT);
    uint32_t next = label(p), done = label(p);
    write_slot(p, position, length);
    write_slot(p, result, constant(p, VT_INT, -1));
    mark(p, next);
    VValue index = read_slot(p, VT_INT, position);
    branch(p, OP_BRNZ, compare(p, CC_LE, index, zero).wire, done);
    index = int_op(p, OP_SUB, index, one);
    write_slot(p, position, index);
    VValue byte = load_element(p, text, index);
    branch(p, OP_BRNZ, compare(p, CC_NE, byte, needle).wire, next);
    write_slot(p, result, index);
    mark(p, done);
    return read_slot(p, VT_INT, result);
}

static VValue find_string_after(VParser *p, VValue text, VValue length,
                                VValue needle, VValue size, VValue start) {
    VValue one = constant(p, VT_INT, 1);
    uint16_t result = typed_slot(p, VT_INT), position = typed_slot(p, VT_INT);
    uint32_t done = label(p), empty_needle = label(p), next = label(p), found = label(p);
    write_slot(p, result, constant(p, VT_INT, -1));
    branch(p, OP_BRNZ, compare(p, CC_GE, start, length).wire, done);
    branch(p, OP_BRZ, size.wire, empty_needle);
    VValue last = int_op(p, OP_SUB, length, size);
    VValue first = load_field(p, needle, &(VField){.type = VT_BYTE});
    first.type = VT_INT;
    write_slot(p, position, start);
    mark(p, next);
    VValue index = read_slot(p, VT_INT, position);
    branch(p, OP_BRNZ, compare(p, CC_GT, index, last).wire, done);
    /* Only consider starts with enough bytes left for the entire needle. */
    VValue count = int_op(p, OP_ADD, int_op(p, OP_SUB, last, index), one);
    VValue haystack = {.type = VT_POINTER, .wire = op(p, OP_ADD, text.wire, index.wire)};
    VValue match = find_byte(p, haystack, first, count);
    branch(p, OP_BRZ, match.wire, done);
    VValue candidate = normalize_register(p, (VValue){.type = VT_INT, .wire = op(p, OP_SUB, match.wire, text.wire)});
    branch(p, OP_BRNZ, compare(p, CC_EQ, size, one).wire, found);
    VValue check[] = {match, {.type = VT_POINTER, .wire = needle.wire}, {.type = VT_USIZE, .wire = size.wire}};
    VValue order = native_call(p, "memcmp", VT_INT, check, 3, 3);
    branch(p, OP_BRZ, order.wire, found);
    write_slot(p, position, int_op(p, OP_ADD, candidate, one));
    jump(p, next);
    mark(p, found);
    write_slot(p, result, candidate);
    jump(p, done);
    mark(p, empty_needle);
    write_slot(p, result, start);
    mark(p, done);
    return read_slot(p, VT_INT, result);
}

static VValue search_string_after(VParser *p, VValue text, VValue needle, int at) {
    expect(p, ',', "',' before search start");
    VValue start = coerce(p, VT_INT, typed_expression(p, 1, VT_INT), at, false);
    expect(p, ')', "')' after search start");
    VValue zero = constant(p, VT_INT, 0);
    uint16_t negative = compare(p, CC_LT, start, zero).wire;
    start.wire = emit(p, OP_MUX, FLAG_PURE, 0, zero.wire, start.wire, negative, 0);
    VValue length = collection_length(p, text, at), size = collection_length(p, needle, at);
    return find_string_after(p, text, length, needle, size, start);
}

static VValue replace_string_once(VParser *p, VValue text, VValue length, VValue needle, VValue size,
                                   VValue replacement, VValue replacement_size, int at) {
    VValue zero = constant(p, VT_INT, 0), one = constant(p, VT_USIZE, 1);
    uint16_t result = typed_slot(p, VT_STRING), result_size = typed_slot(p, VT_INT);
    uint16_t offset = slot(p);
    uint32_t found = label(p), unchanged = label(p), done = label(p);
    write_slot(p, result, string_constant(p, ""));
    write_slot(p, result_size, length);
    write_slot(p, offset, zero);
    /* An empty needle inserts at byte zero, including in an empty string. */
    branch(p, OP_BRZ, size.wire, found);
    VValue index = find_string_after(p, text, length, needle, size, zero);
    branch(p, OP_BRNZ, compare(p, CC_LT, index, zero).wire, unchanged);
    write_slot(p, offset, index);

    mark(p, found);
    VValue remaining = {.type = VT_USIZE, .wire = int_op(p, OP_SUB, length, size).wire};
    VValue total = int_op(p, OP_ADD, remaining, replacement_size);
    guard_or_panic(p, compare(p, CC_LE, total, constant(p, VT_USIZE, INT32_MAX)).wire,
                  "replaced string is too long");
    write_slot(p, result_size, (VValue){.type = VT_INT, .wire = total.wire});
    branch(p, OP_BRZ, total.wire, done);
    VValue buffer = allocate_string(p, int_op(p, OP_ADD, total, one), at);
    index = read_slot(p, VT_INT, offset);
    VValue out = copy_string_part(p, buffer, text, index);
    out = copy_string_part(p, out, replacement, replacement_size);
    VValue after = int_op(p, OP_ADD, index, size);
    VValue suffix = {.type = VT_STRING, .wire = op(p, OP_ADD, text.wire, after.wire)};
    out = copy_string_part(p, out, suffix, int_op(p, OP_SUB, length, after));
    emit(p, OP_MEM_ST, 0, MEM_U8, out.wire, WIRE_NONE, zero.wire, 0);
    write_slot(p, result, buffer);
    jump(p, done);

    mark(p, unchanged);
    branch(p, OP_BRZ, length.wire, done);
    write_slot(p, result, copy_string(p, text, length, at));
    mark(p, done);
    VValue value = read_slot(p, VT_STRING, result);
    value.string_size = read_slot(p, VT_INT, result_size).wire + 1;
    return value;
}

static VValue replace_string(VParser *p, VValue text, bool once, int at) {
    VValue needle = coerce(p, VT_STRING, typed_expression(p, 1, VT_STRING), at, false);
    expect(p, ',', "',' before replacement string");
    VValue replacement = coerce(p, VT_STRING, typed_expression(p, 1, VT_STRING), at, false);
    expect(p, ')', "')' after replacement string");

    VValue length = collection_length(p, text, at), size = collection_length(p, needle, at);
    VValue replacement_size = collection_length(p, replacement, at);
    if (once) return replace_string_once(p, text, length, needle, size, replacement, replacement_size, at);
    VValue zero = constant(p, VT_INT, 0), one = constant(p, VT_USIZE, 1);
    uint16_t result = typed_slot(p, VT_STRING), result_size = typed_slot(p, VT_INT);
    uint16_t cursor = typed_slot(p, VT_INT), matches = typed_slot(p, VT_USIZE);
    uint16_t output = typed_slot(p, VT_STRING);
    uint32_t pass = label(p), next = label(p), advance = label(p), finish = label(p);
    uint32_t unchanged = label(p), tail = label(p), done = label(p);
    write_slot(p, result, string_constant(p, ""));
    write_slot(p, result_size, length);
    branch(p, OP_BRZ, length.wire, done);
    branch(p, OP_BRZ, size.wire, unchanged);
    write_slot(p, output, constant(p, VT_STRING, 0));

    mark(p, pass);
    write_slot(p, cursor, zero);
    write_slot(p, matches, constant(p, VT_USIZE, 0));
    mark(p, next);
    VValue start = read_slot(p, VT_INT, cursor);
    VValue index = find_string_after(p, text, length, needle, size, start);
    branch(p, OP_BRNZ, compare(p, CC_LT, index, zero).wire, finish);
    VValue out = read_slot(p, VT_STRING, output);
    branch(p, OP_BRZ, out.wire, advance);
    VValue part = {.type = VT_STRING, .wire = op(p, OP_ADD, text.wire, start.wire)};
    VValue end = copy_string_part(p, out, part, int_op(p, OP_SUB, index, start));
    write_slot(p, output, copy_string_part(p, end, replacement, replacement_size));
    mark(p, advance);
    VValue count = read_slot(p, VT_USIZE, matches);
    write_slot(p, matches, int_op(p, OP_ADD, count, one));
    write_slot(p, cursor, int_op(p, OP_ADD, index, size));
    jump(p, next);

    /* Count matches first so replacement needs only one exact-sized allocation. */
    mark(p, finish);
    out = read_slot(p, VT_STRING, output);
    branch(p, OP_BRNZ, out.wire, tail);
    count = read_slot(p, VT_USIZE, matches);
    branch(p, OP_BRZ, count.wire, unchanged);
    VValue remaining = {.type = VT_USIZE, .wire = length.wire};
    remaining = int_op(p, OP_SUB, remaining, int_op(p, OP_MUL, count, size));
    VValue total = int_op(p, OP_ADD, remaining, int_op(p, OP_MUL, count, replacement_size));
    VValue limit = constant(p, VT_USIZE, INT32_MAX);
    guard_or_panic(p, compare(p, CC_LE, total, limit).wire, "replaced string is too long");
    write_slot(p, result_size, (VValue){.type = VT_INT, .wire = total.wire});
    branch(p, OP_BRZ, total.wire, done);
    VValue buffer = allocate_string(p, int_op(p, OP_ADD, total, one), at);
    write_slot(p, result, buffer);
    write_slot(p, output, buffer);
    jump(p, pass);

    mark(p, tail);
    part.wire = op(p, OP_ADD, text.wire, start.wire);
    end = copy_string_part(p, out, part, int_op(p, OP_SUB, length, start));
    emit(p, OP_MEM_ST, 0, MEM_U8, end.wire, WIRE_NONE, zero.wire, 0);
    jump(p, done);
    mark(p, unchanged);
    write_slot(p, result, copy_string(p, text, length, at));
    mark(p, done);
    VValue value = read_slot(p, VT_STRING, result);
    value.string_size = read_slot(p, VT_INT, result_size).wire + 1;
    return value;
}

static VValue search_string(VParser *p, VValue text, VStringSearch method, int at) {
    if (method == V_STRING_INDEX_BYTE || method == V_STRING_LAST_INDEX_BYTE || method == V_STRING_CONTAINS_BYTE)
        return search_string_byte(p, text, method, at);
    VValue needle = coerce(p, VT_STRING, typed_expression(p, 1, VT_STRING), at, false);
    if (method == V_STRING_INDEX_AFTER || method == V_STRING_INDEX_AFTER_INT) {
        VValue index = search_string_after(p, text, needle, at);
        if (method == V_STRING_INDEX_AFTER_INT) return index;
        VValue found = compare(p, CC_GE, index, constant(p, VT_INT, 0));
        return string_index_option(p, index, found, at);
    }
    expect(p, ')', "')' after search argument");
    bool forward = method == V_STRING_INDEX || method == V_STRING_CONTAINS;
    if (forward && !text.string_size && !needle.string_size) {
        VValue match = find_string_match(p, text, needle);
        VValue found = compare(p, CC_NE, match, constant(p, VT_POINTER, 0));
        if (method == V_STRING_CONTAINS) return found;
        VValue index = normalize_register(p, (VValue){.type = VT_INT, .wire = op(p, OP_SUB, match.wire, text.wire)});
        return string_index_option(p, index, found, at);
    }
    VValue needle_size = collection_length(p, needle, at);
    VValue length = collection_length(p, text, at);
    VValue zero = constant(p, VT_INT, 0);
    if (forward) {
        VValue index = find_string_after(p, text, length, needle, needle_size, zero);
        index.wire = emit(p, OP_MUX, FLAG_PURE, 0, index.wire, zero.wire, needle_size.wire, 0);
        VValue found = compare(p, CC_GE, index, zero);
        return method == V_STRING_CONTAINS ? found : string_index_option(p, index, found, at);
    }
    VValue start = int_op(p, OP_SUB, length, needle_size);
    uint16_t position = typed_slot(p, VT_INT), matched = typed_slot(p, VT_BOOL);
    write_slot(p, position, method == V_STRING_PREFIX ? zero : start);
    write_slot(p, matched, constant(p, VT_BOOL, 0));
    uint32_t search = label(p), done = label(p);
    branch(p, OP_BRNZ, compare(p, CC_LT, start, zero).wire, done);
    mark(p, search);
    VValue index = read_slot(p, VT_INT, position);
    branch(p, OP_BRNZ, compare(p, CC_LT, index, zero).wire, done);
    VValue suffix = {.type = VT_STRING, .wire = op(p, OP_ADD, text.wire, index.wire)};
    VValue equal = string_matches_bytes(p, suffix, needle, needle_size);
    write_slot(p, matched, equal);
    if (method == V_STRING_LAST_INDEX) {
        branch(p, OP_BRNZ, equal.wire, done);
        write_slot(p, position, int_op(p, OP_SUB, index, constant(p, VT_INT, 1)));
        jump(p, search);
    }
    mark(p, done);
    VValue found = read_slot(p, VT_BOOL, matched);
    if (method != V_STRING_LAST_INDEX) return found;
    return string_index_option(p, read_slot(p, VT_INT, position), found, at);
}

static void check_utf8_continuation(VParser *p, VValue byte, uint32_t invalid) {
    VValue high = int_op(p, OP_AND, byte, constant(p, VT_USIZE, 0xc0));
    branch(p, OP_BRNZ, compare(p, CC_NE, high, constant(p, VT_USIZE, 0x80)).wire, invalid);
}

static VValue append_utf8_bits(VParser *p, VValue prefix, VValue byte) {
    byte.type = VT_USIZE;
    VValue bits = int_op(p, OP_AND, byte, constant(p, VT_USIZE, 0x3f));
    return int_op(p, OP_OR, int_op(p, OP_SHL, prefix, constant(p, VT_USIZE, 6)), bits);
}

static VValue decode_utf8(VParser *p, VValue text, VValue remaining, VValue *code) {
    /* A malformed UTF-8 sequence consumes one byte, as in V's rune decoder. */
    VValue one = constant(p, VT_USIZE, 1), two = constant(p, VT_USIZE, 2);
    uint16_t result = typed_slot(p, VT_USIZE);
    uint16_t decoded = WIRE_NONE, prefix = WIRE_NONE;
    uint32_t done = label(p);
    write_slot(p, result, one);
    VValue lead = load_element(p, text, constant(p, VT_USIZE, 0));
    if (code) {
        decoded = typed_slot(p, VT_RUNE);
        prefix = typed_slot(p, VT_USIZE);
        VValue ascii = compare(p, CC_LT, lead, constant(p, VT_BYTE, 0x80));
        VValue replacement = constant(p, VT_RUNE, 0xfffd);
        uint16_t initial = emit(p, OP_MUX, FLAG_PURE, 0, lead.wire, replacement.wire, ascii.wire, 0);
        write_slot(p, decoded, (VValue){.type = VT_RUNE, .wire = initial});
    }
    branch(p, OP_BRNZ, compare(p, CC_LT, lead, constant(p, VT_BYTE, 0xc2)).wire, done);
    branch(p, OP_BRNZ, compare(p, CC_GT, lead, constant(p, VT_BYTE, 0xf4)).wire, done);
    VValue third = compare(p, CC_GE, lead, constant(p, VT_BYTE, 0xe0));
    VValue fourth = compare(p, CC_GE, lead, constant(p, VT_BYTE, 0xf0));
    VValue width = int_op(p, OP_ADD, int_op(p, OP_ADD, two, third), fourth);
    branch(p, OP_BRNZ, compare(p, CC_LT, remaining, width).wire, done);

    VValue next = load_element(p, text, one);
    check_utf8_continuation(p, next, done);
    static const struct { uint8_t lead, limit, comparison; } bounds[] = {
        {0xe0, 0xa0, CC_LT}, {0xed, 0xa0, CC_GE}, {0xf0, 0x90, CC_LT}, {0xf4, 0x90, CC_GE},
    };
    for (size_t i = 0; i < sizeof(bounds) / sizeof(*bounds); i++) {
        VValue limited = compare(p, CC_EQ, lead, constant(p, VT_BYTE, bounds[i].lead));
        VValue outside = compare(p, bounds[i].comparison, next, constant(p, VT_BYTE, bounds[i].limit));
        branch(p, OP_BRNZ, op(p, OP_AND, limited.wire, outside.wire), done);
    }
    if (code) {
        VValue mask = int_op(p, OP_LSR, constant(p, VT_USIZE, 0x7f), width);
        lead.type = VT_USIZE;
        write_slot(p, prefix, append_utf8_bits(p, int_op(p, OP_AND, lead, mask), next));
    }
    uint32_t valid = label(p);
    branch(p, OP_BRZ, third.wire, valid);
    next = load_element(p, text, two);
    check_utf8_continuation(p, next, done);
    if (code) write_slot(p, prefix, append_utf8_bits(p, read_slot(p, VT_USIZE, prefix), next));
    branch(p, OP_BRZ, fourth.wire, valid);
    next = load_element(p, text, constant(p, VT_USIZE, 3));
    check_utf8_continuation(p, next, done);
    if (code) write_slot(p, prefix, append_utf8_bits(p, read_slot(p, VT_USIZE, prefix), next));
    mark(p, valid);
    write_slot(p, result, width);
    if (code) write_slot(p, decoded, read_slot(p, VT_RUNE, prefix));
    mark(p, done);
    if (code) *code = read_slot(p, VT_RUNE, decoded);
    return read_slot(p, VT_USIZE, result);
}

static VValue decode_string_runes(VParser *p, VValue text, VValue length, int at) {
    length.type = VT_USIZE;
    guard_or_panic(p, compare(p, CC_LE, length, constant(p, VT_USIZE, INT32_MAX)).wire, "rune array is too large");
    VType type = array_tag(VT_RUNE, 0, at);
    VValue zero = constant(p, VT_USIZE, 0), one = constant(p, VT_USIZE, 1);
    uint16_t result = typed_slot(p, type);
    uint32_t loop = label(p), finish = label(p), done = label(p);
    write_slot(p, result, empty_array(p, type));
    branch(p, OP_BRZ, length.wire, done);
    VValue array = allocate_array(p, type, zero, length, p->array_scope);
    p->array_scope_used = true;
    uint16_t cursor = typed_slot(p, VT_USIZE), count = typed_slot(p, VT_USIZE);
    write_slot(p, cursor, zero);
    write_slot(p, count, zero);
    mark(p, loop);
    VValue start = read_slot(p, VT_USIZE, cursor);
    branch(p, OP_BRNZ, compare(p, CC_GE, start, length).wire, finish);
    VValue part = {.type = VT_STRING, .wire = op(p, OP_ADD, text.wire, start.wire)};
    VValue rune;
    VValue width = decode_utf8(p, part, int_op(p, OP_SUB, length, start), &rune);
    VValue index = read_slot(p, VT_USIZE, count);
    store_field(p, element_address(p, array, index), &(VField){.type = VT_RUNE}, rune);
    write_slot(p, count, int_op(p, OP_ADD, index, one));
    write_slot(p, cursor, int_op(p, OP_ADD, start, width));
    jump(p, loop);
    mark(p, finish);
    store_field(p, array, &(VField){.type = VT_INT, .offset = V_ARRAY_LENGTH}, read_slot(p, VT_INT, count));
    write_slot(p, result, array);
    mark(p, done);
    return read_slot(p, type, result);
}

static VValue string_runes(VParser *p, VValue text, int at) {
    expect(p, ')', "')' after runes");
    return decode_string_runes(p, text, collection_length(p, text, at), at);
}

static VValue utf8_scalar_value(VParser *p, VValue rune) {
    rune.type = VT_USIZE;
    VValue above_max = compare(p, CC_GT, rune, constant(p, VT_USIZE, 0x10ffff));
    VValue first_surrogate = compare(p, CC_GE, rune, constant(p, VT_USIZE, 0xd800));
    VValue last_surrogate = compare(p, CC_LE, rune, constant(p, VT_USIZE, 0xdfff));
    uint16_t surrogate = op(p, OP_AND, first_surrogate.wire, last_surrogate.wire);
    uint16_t invalid = op(p, OP_OR, above_max.wire, surrogate);
    VValue replacement = constant(p, VT_USIZE, 0xfffd);
    rune.wire = emit(p, OP_MUX, FLAG_PURE, 0, replacement.wire, rune.wire, invalid, 0);
    return rune;
}

static void write_utf8_rune(VParser *p, VValue dest, VValue rune, VValue width) {
    VValue one = constant(p, VT_USIZE, 1), six = constant(p, VT_USIZE, 6);
    VValue shift = int_op(p, OP_MUL, int_op(p, OP_SUB, width, one), six);
    VValue payload = int_op(p, OP_LSR, rune, shift);
    VValue prefix = int_op(p, OP_SHL, constant(p, VT_USIZE, 0xff),
                           int_op(p, OP_SUB, constant(p, VT_USIZE, 8), width));
    VValue multibyte = compare(p, CC_GT, width, one);
    prefix.wire = emit(p, OP_MUX, FLAG_PURE, 0, prefix.wire, constant(p, VT_USIZE, 0).wire, multibyte.wire, 0);
    emit(p, OP_MEM_ST, 0, MEM_U8, dest.wire, WIRE_NONE, op(p, OP_OR, payload.wire, prefix.wire), 0);
    uint32_t done = label(p);
    for (unsigned i = 1; i < 4; i++) {
        branch(p, OP_BRNZ, compare(p, CC_LE, width, constant(p, VT_USIZE, i)).wire, done);
        shift = int_op(p, OP_SUB, shift, six);
        payload = int_op(p, OP_LSR, rune, shift);
        VValue bits = int_op(p, OP_AND, payload, constant(p, VT_USIZE, 0x3f));
        VValue byte = int_op(p, OP_OR, bits, constant(p, VT_USIZE, 0x80));
        emit(p, OP_MEM_ST, 0, MEM_U8, dest.wire, WIRE_NONE, byte.wire, i);
    }
    mark(p, done);
}

static VValue utf8_rune_width(VParser *p, VValue rune) {
    VValue one = constant(p, VT_USIZE, 1);
    VValue two = compare(p, CC_GE, rune, constant(p, VT_USIZE, 0x80));
    VValue three = compare(p, CC_GE, rune, constant(p, VT_USIZE, 0x800));
    VValue four = compare(p, CC_GE, rune, constant(p, VT_USIZE, 0x10000));
    return int_op(p, OP_ADD, int_op(p, OP_ADD, one, two), int_op(p, OP_ADD, three, four));
}

static VValue encode_utf32_buffer(VParser *p, VToken name, bool terminate) {
    if (!p->unsafe) cf_die(name.line, "V: %.*s requires unsafe", CF_STR_FMT(name.text));
    VValue code = coerce(p, VT_RUNE, typed_expression(p, 1, VT_RUNE), name.line, false);
    expect(p, ',', "',' before UTF-8 output buffer");
    expect(p, V_MUT, "'mut' before UTF-8 output buffer");
    VValue dest = expression(p, 1);
    if (!byte_pointer(dest.type) || !dest.writable)
        cf_die(name.line, "V: UTF-8 output requires a mutable byte pointer");
    expect(p, ')', "')' after UTF-8 output buffer");
    guard_or_panic(p, dest.wire, "nil UTF-8 output buffer");
    if (dest.buffer_capacity) {
        VValue capacity = {.type = VT_INT, .wire = dest.buffer_capacity - 1};
        VValue required = constant(p, VT_INT, terminate ? 5 : 4);
        guard_or_panic(p, compare(p, CC_GE, capacity, required).wire, "UTF-8 output buffer is too small");
    }
    VValue rune = utf8_scalar_value(p, code);
    VValue width = utf8_rune_width(p, rune);
    write_utf8_rune(p, dest, rune, width);
    if (!terminate) return (VValue){.type = VT_INT, .wire = width.wire};
    uint16_t end = op(p, OP_ADD, dest.wire, width.wire);
    emit(p, OP_MEM_ST, 0, MEM_U8, end, WIRE_NONE, constant(p, VT_BYTE, 0).wire, 0);
    return (VValue){.type = VT_STRING, .wire = dest.wire, .string_size = width.wire + 1};
}

static VValue encode_rune_span(VParser *p, VValue array, VValue first, VValue end, int at) {
    VValue zero = constant(p, VT_USIZE, 0), one = constant(p, VT_USIZE, 1);
    uint16_t result = typed_slot(p, VT_STRING), buffer = typed_slot(p, VT_STRING);
    uint16_t index = typed_slot(p, VT_USIZE), length = typed_slot(p, VT_USIZE);
    uint32_t pass = label(p), loop = label(p), advance = label(p), finish = label(p);
    uint32_t terminate = label(p), done = label(p);
    write_slot(p, result, string_constant(p, ""));
    write_slot(p, length, zero);
    branch(p, OP_BRNZ, compare(p, CC_EQ, first, end).wire, done);
    write_slot(p, buffer, constant(p, VT_STRING, 0));
    mark(p, pass);
    write_slot(p, index, first);
    write_slot(p, length, zero);
    mark(p, loop);
    VValue i = read_slot(p, VT_USIZE, index);
    branch(p, OP_BRNZ, compare(p, CC_GE, i, end).wire, finish);
    VValue rune = utf8_scalar_value(p, load_element(p, array, i));
    VValue width = utf8_rune_width(p, rune);
    VValue out = read_slot(p, VT_STRING, buffer), used = read_slot(p, VT_USIZE, length);
    branch(p, OP_BRZ, out.wire, advance);
    VValue dest = {.type = VT_POINTER, .wire = op(p, OP_ADD, out.wire, used.wire)};
    write_utf8_rune(p, dest, rune, width);
    mark(p, advance);
    write_slot(p, length, int_op(p, OP_ADD, used, width));
    write_slot(p, index, int_op(p, OP_ADD, i, one));
    jump(p, loop);

    /* Measure before allocating so ASCII input only needs one byte per rune. */
    mark(p, finish);
    out = read_slot(p, VT_STRING, buffer);
    used = read_slot(p, VT_USIZE, length);
    branch(p, OP_BRNZ, out.wire, terminate);
    VValue limit = constant(p, VT_USIZE, INT32_MAX);
    guard_or_panic(p, compare(p, CC_LE, used, limit).wire, "encoded rune string is too long");
    write_slot(p, buffer, allocate_string(p, int_op(p, OP_ADD, used, one), at));
    jump(p, pass);
    mark(p, terminate);
    uint16_t terminator = op(p, OP_ADD, out.wire, used.wire);
    emit(p, OP_MEM_ST, 0, MEM_U8, terminator, WIRE_NONE, zero.wire, 0);
    write_slot(p, result, out);
    mark(p, done);
    VValue text = read_slot(p, VT_STRING, result);
    text.string_size = read_slot(p, VT_INT, length).wire + 1;
    return text;
}

static VValue runes_string(VParser *p, VValue array, int at) {
    expect(p, ')', "')' after string");
    return encode_rune_span(p, array, constant(p, VT_INT, 0), array_length(p, array), at);
}

typedef enum {
    V_TRIM_NONE = 0, V_TRIM_LEFT = 1, V_TRIM_RIGHT = 2,
    V_TRIM_BOTH = V_TRIM_LEFT | V_TRIM_RIGHT, V_TRIM_SPACE = 4,
} VStringTrim;

static VStringTrim string_trim_method(CfStr name) {
    static const CfStr names[] = {
        [V_TRIM_LEFT] = CF_STR_INIT("trim_left"),
        [V_TRIM_RIGHT] = CF_STR_INIT("trim_right"),
        [V_TRIM_BOTH] = CF_STR_INIT("trim"),
        [V_TRIM_SPACE | V_TRIM_LEFT] = CF_STR_INIT("trim_space_left"),
        [V_TRIM_SPACE | V_TRIM_RIGHT] = CF_STR_INIT("trim_space_right"),
        [V_TRIM_SPACE | V_TRIM_BOTH] = CF_STR_INIT("trim_space"),
    };
    for (unsigned i = 1; i < sizeof(names) / sizeof(*names); i++)
        if (cf_str_eq(name, names[i])) return (VStringTrim)i;
    return V_TRIM_NONE;
}

static VValue trim_edge(VParser *p, VValue text, VValue cutset, VValue size,
                        VValue start, VValue end, bool right) {
    uint16_t position = slot(p);
    uint32_t next = label(p), done = label(p);
    VValue one = constant(p, VT_INT, 1);
    write_slot(p, position, right ? end : start);
    mark(p, next);
    VValue cursor = read_slot(p, VT_INT, position);
    VValue bound = right ? start : end;
    branch(p, OP_BRNZ, compare(p, CC_EQ, cursor, bound).wire, done);
    VValue index = right ? int_op(p, OP_SUB, cursor, one) : cursor;
    VValue item = load_element(p, text, index);
    if (array_type(text.type)) {
        VValue found = array_index_of(p, item, cutset);
        branch(p, OP_BRNZ, compare(p, CC_LT, found, constant(p, VT_INT, 0)).wire, done);
    } else {
        branch(p, OP_BRZ, find_byte(p, cutset, item, size).wire, done);
    }
    write_slot(p, position, right ? index : int_op(p, OP_ADD, cursor, one));
    jump(p, next);
    mark(p, done);
    return read_slot(p, VT_INT, position);
}

static VValue trim_bytes(VParser *p, VValue text, VValue length, VValue cutset, VValue size,
                         VStringTrim mode, int at) {
    VValue start = constant(p, VT_INT, 0), end = length;
    if (mode & V_TRIM_LEFT) start = trim_edge(p, text, cutset, size, start, end, false);
    if (mode & V_TRIM_RIGHT) end = trim_edge(p, text, cutset, size, start, end, true);
    VValue count = int_op(p, OP_SUB, end, start);
    uint16_t result = typed_slot(p, VT_STRING);
    uint32_t done = label(p);
    write_slot(p, result, string_constant(p, ""));
    branch(p, OP_BRZ, count.wire, done);
    VValue body = {.type = VT_STRING, .wire = op(p, OP_ADD, text.wire, start.wire)};
    write_slot(p, result, copy_string(p, body, count, at));
    mark(p, done);
    VValue value = read_slot(p, VT_STRING, result);
    value.string_size = count.wire + 1;
    return value;
}

static VValue trim_string(VParser *p, VValue text, VStringTrim mode, int at) {
    VValue cutset = mode & V_TRIM_SPACE ? string_constant(p, " \t\n\v\f\r")
        : coerce(p, VT_STRING, typed_expression(p, 1, VT_STRING), at, false);
    expect(p, ')', "')' after trim arguments");
    VValue length = collection_length(p, text, at), size = collection_length(p, cutset, at);
    const Node *literal = &g_cf.nodes[cutset.wire];
    if (!cutset.string_size && literal->op == OP_STR_ADDR) {
        const unsigned char *data = (const unsigned char *)g_cf.str_pool + literal->imm;
        const unsigned char *scan = data;
        while (*scan && *scan < 0x80) scan++;
        if (!*scan || (mode == V_TRIM_RIGHT && !data[1]))
            return trim_bytes(p, text, length, cutset, size, mode, at);
    }

    uint32_t next = label(p), bytes = label(p), runes = label(p), done = label(p);
    VValue zero = constant(p, VT_INT, 0), one = constant(p, VT_INT, 1);
    branch(p, OP_BRZ, length.wire, bytes);
    if (mode == V_TRIM_RIGHT) branch(p, OP_BRNZ, compare(p, CC_LE, size, one).wire, bytes);
    uint16_t position = slot(p);
    write_slot(p, position, zero);
    mark(p, next);
    VValue cursor = read_slot(p, VT_INT, position);
    branch(p, OP_BRNZ, compare(p, CC_GE, cursor, size).wire, bytes);
    VValue byte = load_element(p, cutset, cursor);
    branch(p, OP_BRNZ, compare(p, CC_GE, byte, constant(p, VT_BYTE, 0x80)).wire, runes);
    write_slot(p, position, int_op(p, OP_ADD, cursor, one));
    jump(p, next);

    mark(p, runes);
    VValue values = decode_string_runes(p, text, length, at);
    VValue cuts = decode_string_runes(p, cutset, size, at);
    VValue start = zero, end = array_length(p, values);
    if (mode & V_TRIM_LEFT) start = trim_edge(p, values, cuts, zero, start, end, false);
    if (mode & V_TRIM_RIGHT) end = trim_edge(p, values, cuts, zero, start, end, true);
    VJoin join = {.slot = WIRE_NONE};
    store_join_value(p, &join, encode_rune_span(p, values, start, end, at), at);
    jump(p, done);
    mark(p, bytes);
    store_join_value(p, &join, trim_bytes(p, text, length, cutset, size, mode, at), at);
    mark(p, done);
    return join_value(p, join);
}

static VValue split_string(VParser *p, VValue text, int at) {
    VValue sep = coerce(p, VT_STRING, typed_expression(p, 1, VT_STRING), at, false);
    expect(p, ')', "')' after split argument");
    VValue length = native_call(p, "strlen", VT_USIZE, &text, 1, 1);
    VValue sep_size = native_call(p, "strlen", VT_USIZE, &sep, 1, 1);
    VValue zero = constant(p, VT_USIZE, 0), one = constant(p, VT_USIZE, 1);
    VType type = array_tag(VT_STRING, 0, at);
    uint16_t result = typed_slot(p, type), output = typed_slot(p, VT_STRING);
    uint16_t cursor = typed_slot(p, VT_USIZE), parts = typed_slot(p, VT_USIZE);
    uint16_t part_end = typed_slot(p, VT_USIZE);
    uint32_t pass = label(p), head = label(p), delimiter = label(p), no_match = label(p);
    uint32_t emit_part = label(p), count_part = label(p), end_pass = label(p), single = label(p), done = label(p);
    write_slot(p, result, empty_array(p, type));
    write_slot(p, output, constant(p, VT_STRING, 0));
    mark(p, pass);
    write_slot(p, cursor, zero);
    write_slot(p, parts, zero);
    mark(p, head);
    VValue start = read_slot(p, VT_USIZE, cursor);
    branch(p, OP_BRNZ, compare(p, CC_GT, start, length).wire, end_pass);
    VValue part = {.type = VT_STRING, .wire = op(p, OP_ADD, text.wire, start.wire)};
    branch(p, OP_BRNZ, sep_size.wire, delimiter);
    branch(p, OP_BRNZ, compare(p, CC_EQ, start, length).wire, end_pass);
    VValue width = decode_utf8(p, part, int_op(p, OP_SUB, length, start), NULL);
    VValue rune_end = int_op(p, OP_ADD, start, width);
    write_slot(p, part_end, rune_end);
    write_slot(p, cursor, rune_end);
    jump(p, emit_part);

    mark(p, delimiter);
    VValue match = find_string_match(p, part, sep);
    branch(p, OP_BRZ, match.wire, no_match);
    VValue match_index = {.type = VT_USIZE, .wire = op(p, OP_SUB, match.wire, text.wire)};
    write_slot(p, part_end, match_index);
    write_slot(p, cursor, int_op(p, OP_ADD, match_index, sep_size));
    jump(p, emit_part);
    mark(p, no_match);
    write_slot(p, part_end, length);
    write_slot(p, cursor, int_op(p, OP_ADD, length, one));

    mark(p, emit_part);
    VValue i = read_slot(p, VT_USIZE, parts);
    VValue out = read_slot(p, VT_STRING, output);
    branch(p, OP_BRZ, out.wire, count_part);
    VValue size = int_op(p, OP_SUB, read_slot(p, VT_USIZE, part_end), start);
    VValue terminator = copy_string_part(p, out, part, size);
    emit(p, OP_MEM_ST, 0, MEM_U8, terminator.wire, WIRE_NONE, zero.wire, 0);
    VValue array = read_slot(p, type, result);
    store_field(p, element_address(p, array, i), &(VField){.type = VT_STRING}, out);
    out.wire = op(p, OP_ADD, terminator.wire, one.wire);
    write_slot(p, output, out);
    mark(p, count_part);
    write_slot(p, parts, int_op(p, OP_ADD, i, one));
    jump(p, head);

    /* Count first, then fill one exact-sized array and one string buffer. */
    mark(p, end_pass);
    branch(p, OP_BRNZ, read_slot(p, VT_STRING, output).wire, done);
    VValue count = read_slot(p, VT_USIZE, parts);
    branch(p, OP_BRZ, count.wire, done);
    VValue limit = constant(p, VT_USIZE, INT32_MAX);
    guard_or_panic(p, compare(p, CC_LE, count, limit).wire, "split has too many parts");
    array = allocate_array(p, type, count, count, p->array_scope);
    p->array_scope_used = true;
    write_slot(p, result, array);
    branch(p, OP_BRNZ, compare(p, CC_EQ, count, one).wire, single);
    /* A nonempty delimiter leaves room for each new terminator. */
    VValue nonempty = compare(p, CC_NE, sep_size, zero);
    VValue extra = {.type = VT_USIZE, .wire = emit(p, OP_MUX, FLAG_PURE, 0, one.wire, count.wire, nonempty.wire, 0)};
    VValue buffer = allocate_string(p, int_op(p, OP_ADD, length, extra), at);
    write_slot(p, output, buffer);
    jump(p, pass);
    mark(p, single);
    store_field(p, element_address(p, array, zero), &(VField){.type = VT_STRING}, text);
    mark(p, done);
    return read_slot(p, type, result);
}

static VValue join_strings(VParser *p, VValue array, int at) {
    VValue sep = coerce(p, VT_STRING, typed_expression(p, 1, VT_STRING), at, false);
    expect(p, ')', "')' after join argument");
    VValue count = array_length(p, array);
    VValue zero = constant(p, VT_USIZE, 0), one = constant(p, VT_USIZE, 1);
    uint16_t result = typed_slot(p, VT_STRING);
    uint32_t single = label(p), done = label(p);
    write_slot(p, result, string_constant(p, ""));
    branch(p, OP_BRZ, count.wire, done);
    branch(p, OP_BRNZ, compare(p, CC_EQ, count, one).wire, single);

    VValue sep_size = native_call(p, "strlen", VT_USIZE, &sep, 1, 1);
    VValue limit = constant(p, VT_USIZE, INT32_MAX);
    guard_or_panic(p, compare(p, CC_LE, sep_size, limit).wire, "joined string is too long");
    count.type = VT_USIZE;
    VValue separators = int_op(p, OP_SUB, count, one);
    VValue total = int_op(p, OP_MUL, separators, sep_size);
    guard_or_panic(p, compare(p, CC_LE, total, limit).wire, "joined string is too long");
    uint16_t index = typed_slot(p, VT_USIZE), length = typed_slot(p, VT_USIZE);
    uint32_t measure = label(p), allocate = label(p);
    write_slot(p, index, zero);
    write_slot(p, length, total);
    mark(p, measure);
    VValue i = read_slot(p, VT_USIZE, index);
    branch(p, OP_BRNZ, compare(p, CC_GE, i, count).wire, allocate);
    VValue text = load_element(p, array, i);
    VValue size = native_call(p, "strlen", VT_USIZE, &text, 1, 1);
    total = read_slot(p, VT_USIZE, length);
    VValue remaining = int_op(p, OP_SUB, limit, total);
    guard_or_panic(p, compare(p, CC_LE, size, remaining).wire, "joined string is too long");
    write_slot(p, length, int_op(p, OP_ADD, total, size));
    write_slot(p, index, int_op(p, OP_ADD, i, one));
    jump(p, measure);

    mark(p, allocate);
    total = read_slot(p, VT_USIZE, length);
    branch(p, OP_BRZ, total.wire, done);
    VValue buffer = allocate_string(p, int_op(p, OP_ADD, total, one), at);
    write_slot(p, result, buffer);
    uint16_t output = typed_slot(p, VT_STRING);
    uint32_t copy = label(p), terminate = label(p);
    write_slot(p, output, buffer);
    write_slot(p, index, zero);
    mark(p, copy);
    i = read_slot(p, VT_USIZE, index);
    text = load_element(p, array, i);
    size = native_call(p, "strlen", VT_USIZE, &text, 1, 1);
    VValue end = copy_string_part(p, read_slot(p, VT_STRING, output), text, size);
    write_slot(p, output, end);
    VValue next = int_op(p, OP_ADD, i, one);
    branch(p, OP_BRNZ, compare(p, CC_GE, next, count).wire, terminate);
    write_slot(p, output, copy_string_part(p, end, sep, sep_size));
    write_slot(p, index, next);
    jump(p, copy);
    mark(p, terminate);
    emit(p, OP_MEM_ST, 0, MEM_U8, end.wire, WIRE_NONE, zero.wire, 0);
    jump(p, done);
    mark(p, single);
    write_slot(p, result, load_element(p, array, zero));
    mark(p, done);
    return read_slot(p, VT_STRING, result);
}
