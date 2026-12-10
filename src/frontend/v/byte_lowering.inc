static uint16_t byte_in_range(VParser *p, VValue byte, uint8_t first, uint8_t last) {
    VValue low = constant(p, VT_BYTE, first);
    if (first == last) return compare(p, CC_EQ, byte, low).wire;
    VValue offset = {.type = VT_USIZE, .wire = op(p, OP_SUB, byte.wire, low.wire)};
    return compare(p, CC_LE, offset, constant(p, VT_USIZE, last - first)).wire;
}

static VValue byte_predicate(VParser *p, VValue byte, VToken method) {
    static const struct {
        CfStr name;
        uint8_t count;
        struct { uint8_t first, last; } ranges[4];
    } predicates[] = {
        {CF_STR_INIT("is_space"), 4, {{9, 13}, {' ', ' '}, {0x85, 0x85}, {0xa0, 0xa0}}},
        {CF_STR_INIT("is_digit"), 1, {{'0', '9'}}},
        {CF_STR_INIT("is_hex_digit"), 3, {{'0', '9'}, {'a', 'f'}, {'A', 'F'}}},
        {CF_STR_INIT("is_oct_digit"), 1, {{'0', '7'}}},
        {CF_STR_INIT("is_bin_digit"), 1, {{'0', '1'}}},
        {CF_STR_INIT("is_letter"), 2, {{'a', 'z'}, {'A', 'Z'}}},
        {CF_STR_INIT("is_alnum"), 3, {{'a', 'z'}, {'A', 'Z'}, {'0', '9'}}},
        {CF_STR_INIT("is_capital"), 1, {{'A', 'Z'}}},
    };
    for (size_t i = 0; i < sizeof(predicates) / sizeof(*predicates); i++) {
        if (!cf_str_eq(method.text, predicates[i].name)) continue;
        int function = register_vlib_function(p, VT_BYTE, method);
        if (function >= 0) return parse_function_args(p, function, &byte);
        expect(p, ')', "')' after byte predicate");
        uint16_t match = byte_in_range(p, byte, predicates[i].ranges[0].first, predicates[i].ranges[0].last);
        for (uint8_t range = 1; range < predicates[i].count; range++) {
            uint16_t next = byte_in_range(p, byte, predicates[i].ranges[range].first,
                                         predicates[i].ranges[range].last);
            match = op(p, OP_OR, match, next);
        }
        return (VValue){.type = VT_BOOL, .wire = match};
    }
    return (VValue){0};
}

static VValue filled_byte_string(VParser *p, VValue byte, VValue length, int at) {
    VValue capacity = {.type = VT_USIZE, .wire = length.wire};
    capacity = int_op(p, OP_ADD, capacity, constant(p, VT_USIZE, 1));
    VValue text = allocate_string(p, capacity, at);
    VValue args[] = {{.type = VT_POINTER, .wire = text.wire},
                     {.type = VT_INT, .wire = byte.wire}, {.type = VT_USIZE, .wire = length.wire}};
    native_call(p, "memset", VT_POINTER, args, 3, 3);
    uint16_t end = op(p, OP_ADD, text.wire, length.wire);
    emit(p, OP_MEM_ST, 0, MEM_U8, end, WIRE_NONE, constant(p, VT_BYTE, 0).wire, 0);
    text.string_size = length.wire + 1;
    return text;
}

static VValue format_byte(VParser *p, VValue byte, const char *format, unsigned capacity, int at) {
    VValue size = constant(p, VT_USIZE, capacity);
    VValue text = allocate_string(p, size, at);
    byte.type = VT_INT;
    VValue args[] = {text, size, string_constant(p, format), byte};
    native_call(p, "snprintf", VT_INT, args, 4, 3);
    return text;
}

static VValue escaped_byte(VParser *p, VValue byte, int at) {
    static const struct { uint8_t byte; const char *text; } escapes[] = {
        {0, "`\\0`"}, {7, "`\\a`"}, {8, "`\\b`"}, {9, "`\\t`"}, {10, "`\\n`"},
        {11, "`\\v`"}, {12, "`\\f`"}, {13, "`\\r`"}, {27, "`\\e`"},
    };
    uint16_t result = typed_slot(p, VT_STRING);
    uint32_t printable = label(p), done = label(p);
    branch(p, OP_BRNZ, byte_in_range(p, byte, ' ', '~'), printable);
    for (size_t i = 0; i < sizeof(escapes) / sizeof(*escapes); i++) {
        uint32_t next = label(p);
        branch(p, OP_BRZ, byte_in_range(p, byte, escapes[i].byte, escapes[i].byte), next);
        write_slot(p, result, string_constant(p, escapes[i].text));
        jump(p, done);
        mark(p, next);
    }
    write_slot(p, result, format_byte(p, byte, "0x%02x", 5, at));
    jump(p, done);
    mark(p, printable);
    write_slot(p, result, filled_byte_string(p, byte, constant(p, VT_INT, 1), at));
    mark(p, done);
    return read_slot(p, VT_STRING, result);
}

static VValue byte_method(VParser *p, VValue byte, VToken method) {
    VValue predicate = byte_predicate(p, byte, method);
    if (predicate.type) return predicate;
    int at = method.line;
    if (cf_str_eq(method.text, CF_STR_LIT("repeat"))) {
        VValue length = coerce(p, VT_INT, typed_expression(p, 1, VT_INT), at, false);
        expect(p, ')', "')' after repeat count");
        VValue zero = constant(p, VT_INT, 0);
        uint16_t result = typed_slot(p, VT_STRING), count = typed_slot(p, VT_INT);
        uint32_t done = label(p);
        write_slot(p, result, string_constant(p, ""));
        write_slot(p, count, zero);
        branch(p, OP_BRNZ, compare(p, CC_LE, length, zero).wire, done);
        write_slot(p, result, filled_byte_string(p, byte, length, at));
        write_slot(p, count, length);
        mark(p, done);
        VValue text = read_slot(p, VT_STRING, result);
        text.string_size = read_slot(p, VT_INT, count).wire + 1;
        return text;
    }
    if (cf_str_eq(method.text, CF_STR_LIT("ascii_str"))) {
        expect(p, ')', "')' after ascii_str");
        return filled_byte_string(p, byte, constant(p, VT_INT, 1), at);
    }
    if (cf_str_eq(method.text, CF_STR_LIT("str_escaped"))) {
        expect(p, ')', "')' after str_escaped");
        return escaped_byte(p, byte, at);
    }
    if (cf_str_eq(method.text, CF_STR_LIT("str"))) {
        expect(p, ')', "')' after str");
        return format_byte(p, byte, "%u", 4, at);
    }
    if (cf_str_eq(method.text, CF_STR_LIT("hex")) || cf_str_eq(method.text, CF_STR_LIT("hex_full"))) {
        expect(p, ')', "')' after hex");
        return format_byte(p, byte, "%02x", 3, at);
    }
    return (VValue){0};
}
