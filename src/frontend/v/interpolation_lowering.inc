typedef struct {
    VValue args[MAX_CALL_ARGS];
    char format[8 * MAX_CALL_ARGS];
    size_t format_len;
    uint8_t count;
} VInterpolation;

typedef struct {
    CfStr modifiers;
    char conversion;
    bool precision;
} VInterpolationFormat;

static VInterpolationFormat parse_interpolation_format(const char *begin, const char *end, int at) {
    VInterpolationFormat result = {0};
    const char *p = begin;
    if (p < end && (*p == '-' || *p == '+')) p++;
    while (p < end && isdigit((unsigned char)*p)) p++;
    if (p < end && *p == '.') {
        result.precision = true;
        const char *digits = ++p;
        while (p < end && isdigit((unsigned char)*p)) p++;
        if (p == digits) cf_die(at, "V: expected digits after interpolation precision");
    }
    result.modifiers = cf_str_between(begin, p);
    if (p < end && strchr("dfFeEgGxX", *p)) result.conversion = *p++;
    if (p != end || p == begin || result.modifiers.len > 20)
        cf_die(at, "V: unsupported interpolation format");
    return result;
}

static VValue format_string(VParser *p, const char *format, VValue *args, uint8_t count, int at) {
    args[0] = constant(p, VT_C_STRING, 0);
    args[1] = constant(p, VT_USIZE, 0);
    args[2] = string_constant(p, format);
    VValue length = native_call(p, "snprintf", VT_INT, args, count, 3);
    VValue valid = compare(p, CC_GE, length, constant(p, VT_INT, 0));
    guard_or_panic(p, valid.wire, "cannot format V string");
    length.type = VT_USIZE;
    args[1] = int_op(p, OP_ADD, length, constant(p, VT_USIZE, 1));
    VValue result = allocate_string(p, args[1], at);
    args[0] = result;
    native_call(p, "snprintf", VT_INT, args, count, 3);
    result.string_size = length.wire + 1;
    return result;
}

static VValue error_string(VParser *p, VValue error, int at) {
    uint16_t result = typed_slot(p, VT_STRING);
    uint32_t done = label(p);
    write_slot(p, result, string_constant(p, "none"));
    branch(p, OP_BRZ, error.wire, done);
    VValue code = error_value(p, error, false);
    VValue message = error_value(p, error, true);
    write_slot(p, result, message);
    branch(p, OP_BRNZ, compare(p, CC_LE, code, constant(p, VT_INT, 0)).wire, done);
    VValue args[5] = {[3] = message, [4] = code};
    write_slot(p, result, format_string(p, "%s; code: %d", args, 5, at));
    mark(p, done);
    return read_slot(p, VT_STRING, result);
}

static VValue interpolate_enum(VParser *p, VValue value, int at) {
    const VNamedType *enumeration = alias_of(value.type);
    int method = find_function(p, enumeration->module, CF_STR_LIT("str"), value.type);
    if (method >= 0) {
        if (functions[method].param_count != 1 || functions[method].result != VT_STRING)
            cf_die(at, "V: an enum str method must take no arguments and return string");
        return invoke_function(p, method, &value, at);
    }

    uint16_t result = typed_slot(p, VT_STRING);
    uint32_t end = label(p);
    for (size_t i = 0; i < enumeration->enum_count; i++) {
        const VEnumMember *member = &enum_members.data[enumeration->enum_first + i];
        uint32_t next = label(p);
        VValue matches = compare(p, CC_EQ, value, constant(p, value.type, member->value));
        branch(p, OP_BRZ, matches.wire, next);
        write_slot(p, result, literal(p, v_store_string_text(member->name, at)));
        jump(p, end);
        mark(p, next);
    }

    /* A 64-bit decimal needs at most 20 characters plus the terminator. */
    VValue buffer = stack_value(p, VT_STRING, reserve_stack(p, 21, 1));
    bool uns = unsigned_integer(enumeration->base);
    value.type = uns ? VT_USIZE : VT_I64;
    VValue args[] = {buffer, constant(p, VT_USIZE, 21),
                     string_constant(p, uns ? "%" PRIu64 : "%" PRId64), value};
    native_call(p, "snprintf", VT_INT, args, 4, 3);
    write_slot(p, result, buffer);
    mark(p, end);
    return read_slot(p, VT_STRING, result);
}

static VValue interpolate_signed_hex(VParser *p, VValue value, VInterpolationFormat spec, int at) {
    const char *flags = spec.modifiers.ptr;
    bool left = spec.modifiers.len && *flags == '-';
    bool zeros = spec.modifiers.len > left && flags[left] == '0';
    int64_t width = 0;
    for (size_t i = left; i < spec.modifiers.len; i++) {
        width = width * 10 + flags[i] - '0';
        if (width > INT32_MAX) cf_die(at, "V: hex interpolation width is too large");
    }

    VValue zero = constant(p, VT_INT, 0), empty = string_constant(p, "");
    VValue negative = compare(p, CC_LT, value, zero);
    VValue dash = string_constant(p, "-");
    VValue sign = {.type = VT_STRING, .wire = emit(p, OP_MUX, FLAG_PURE, 0,
                                                  dash.wire, empty.wire, negative.wire, 0)};
    VValue magnitude = {.type = VT_USIZE, .wire = op(p, OP_ABS, value.wire, WIRE_NONE)};
    VValue padding = int_op(p, OP_SUB, constant(p, VT_INT, width), negative);
    bool upper = spec.conversion == 'X';
    if (width && !left && !zeros) {
        /* Count the digits first so the spaces precede the sign. */
        uint16_t nonzero = op(p, OP_OR, magnitude.wire, constant(p, VT_USIZE, 1).wire);
        VValue leading = {.type = VT_INT, .wire = op(p, OP_CLZ, nonzero, WIRE_NONE)};
        VValue bits = int_op(p, OP_SUB, constant(p, VT_INT, 67), leading);
        VValue digits = int_op(p, OP_ASR, bits, constant(p, VT_INT, 2));
        padding = int_op(p, OP_SUB, padding, digits);
        VValue positive = compare(p, CC_GT, padding, zero);
        padding.wire = emit(p, OP_MUX, FLAG_PURE, 0, padding.wire, zero.wire, positive.wire, 0);
        VValue args[7] = {[3] = padding, [4] = empty, [5] = sign, [6] = magnitude};
        return format_string(p, upper ? "%*s%s%llX" : "%*s%s%llx", args, 7, at);
    }
    if (!width) padding = zero;
    const char *format = left ? (upper ? "%s%-*llX" : "%s%-*llx") : (upper ? "%s%0*llX" : "%s%0*llx");
    VValue args[6] = {[3] = sign, [4] = padding, [5] = magnitude};
    return format_string(p, format, args, 6, at);
}

static void interpolation_argument(VParser *p, VInterpolation *interpolation, VValue value,
                                   VInterpolationFormat spec, int at) {
    if (interpolation->count == MAX_CALL_ARGS)
        cf_die(at, "V: too many string interpolation parts for a native format call");
    bool reference = false;
    if (enum_type(value.type)) {
        value = interpolate_enum(p, value, at);
    } else if (record_type(method_receiver_type(value.type)) || alias_type(value.type)) {
        VValue receiver = value;
        receiver.type = method_receiver_type(value.type);
        VToken name = {.text = CF_STR_LIT("str"), .kind = V_NAME, .line = at};
        int id = find_method(p, receiver, name, false);
        if (id >= 0) {
            const VFunction *method = &functions[id];
            if (method->param_count != 1 || method->result != VT_STRING ||
                parameter_is_mutable(method->mutable_params, 0) || method->inactive)
                cf_die(at, "V: interpolation requires an active str() string method with a read-only receiver");
            reference = receiver.type != value.type;
            receiver.type = method->params[0];
            if (reference) {
                uint16_t result = typed_slot(p, VT_STRING);
                uint32_t done = label(p);
                write_slot(p, result, string_constant(p, "nil"));
                branch(p, OP_BRZ, receiver.wire, done);
                write_slot(p, result, invoke_function(p, id, &receiver, at));
                mark(p, done);
                value = read_slot(p, VT_STRING, result);
            } else {
                value = invoke_function(p, id, &receiver, at);
            }
        }
    }
    value.type = underlying(value.type);
    if (value.type == VT_ERROR) value = error_string(p, value, at);
    if (value.type == VT_BOOL) value = bool_string(p, value);
    if (spec.conversion == 'x' || spec.conversion == 'X') {
        if (!integer_width(value.type) || spec.precision || (spec.modifiers.len && *spec.modifiers.ptr == '+'))
            cf_die(at, "V: hex interpolation requires an integer and optional padding");
        if (!unsigned_integer(value.type)) {
            value = interpolate_signed_hex(p, value, spec, at);
            spec = (VInterpolationFormat){0};
        } else {
            value.type = VT_USIZE;
        }
    }
    if (narrow_integer(value.type)) value.type = VT_INT;
    if (spec.precision && !spec.conversion && integer_width(value.type)) {
        const char *point = memchr(spec.modifiers.ptr, '.', spec.modifiers.len);
        spec.modifiers = cf_str_between(spec.modifiers.ptr, point);
        spec.precision = false;
    }
    const char *conversion;
    switch (value.type) {
    case VT_STRING: conversion = "s"; break;
    case VT_INT: conversion = "d"; break;
    case VT_RUNE: conversion = "u"; break;
    case VT_I64: conversion = "lld"; break;
    case VT_USIZE: conversion = "llu"; break;
    case VT_F32:
        value = coerce(p, VT_F64, value, at, false);
        /* fall through */
    case VT_F64: conversion = "g"; break;
    default: cf_die(at, "V: cannot interpolate a value of type %s", type_name(value.type));
    }
    char float_conversion[2] = {spec.conversion, 0};
    if (spec.modifiers.len && value.type == VT_STRING)
        cf_die(at, "V: interpolation width currently requires a number");
    if (spec.modifiers.len && spec.modifiers.ptr[0] == '+' && unsigned_integer(value.type))
        cf_die(at, "V: explicit interpolation signs require a signed number");
    if (spec.precision && !floating(value.type)) cf_die(at, "V: interpolation precision requires a float");
    if (spec.conversion) {
        if (floating(value.type) && strchr("fFeEgG", spec.conversion)) conversion = float_conversion;
        else if (spec.conversion == 'x') conversion = "llx";
        else if (spec.conversion == 'X') conversion = "llX";
        else if (!(spec.conversion == 'd' && integer_width(value.type)))
            cf_die(at, "V: interpolation format '%c' is invalid for %s", spec.conversion, type_name(value.type));
    }
    size_t length = strlen(conversion);
    if (interpolation->format_len + reference + 1 + spec.modifiers.len + length >= sizeof(interpolation->format))
        cf_die(at, "V: too many interpolation format characters");
    char *format = interpolation->format + interpolation->format_len;
    if (reference) *format++ = '&';
    *format++ = '%';
    if (spec.modifiers.len) {
        memcpy(format, spec.modifiers.ptr, spec.modifiers.len);
        format += spec.modifiers.len;
    }
    memcpy(format, conversion, length);
    interpolation->format_len = (size_t)(format + length - interpolation->format);
    interpolation->args[interpolation->count++] = value;
}

static VValue interpolate_string(VParser *p, VToken text) {
    VInterpolation interpolation = {.count = 3};
    VLexer after = p->lex;
    const char *part = text.text.ptr + 1, *end = text.text.ptr + text.text.len - 1;
    int at = text.line, part_line = at;
    for (const char *s = part; s < end;) {
        if (*s != '$' || s[1] != '{') {
            if (*s == '\\' && s + 1 < end) s++;
            at += *s == '\n' || (*s == '\r' && s[1] != '\n');
            s++;
            continue;
        }
        if (s != part) {
            VValue prefix = literal(p, v_store_string_text(cf_str_between(part, s), part_line));
            interpolation_argument(p, &interpolation, prefix, (VInterpolationFormat){0}, part_line);
        }
        int value_line = at;
        p->lex = (VLexer){.next = s + 2, .token.line = at};
        v_advance(&p->lex);
        VValue value = expression(p, 1);
        VInterpolationFormat spec = {0};
        if (kind(p) == ':') {
            const char *format = p->lex.next;
            const char *close = format < end ? memchr(format, '}', (size_t)(end - format)) : NULL;
            if (!close) cf_die(line(p), "V: expected '}' after interpolation format");
            spec = parse_interpolation_format(format, close, line(p));
            s = close + 1;
        } else {
            if (kind(p) != '}') cf_die(line(p), "V: expected '}' after interpolation expression");
            s = p->lex.next;
        }
        at = line(p);
        p->lex = after;
        interpolation_argument(p, &interpolation, value, spec, value_line);
        part = s;
        part_line = at;
    }
    if (part != end) {
        VValue suffix = literal(p, v_store_string_text(cf_str_between(part, end), part_line));
        interpolation_argument(p, &interpolation, suffix, (VInterpolationFormat){0}, part_line);
    }
    interpolation.format[interpolation.format_len] = '\0';
    return format_string(p, interpolation.format, interpolation.args, interpolation.count, text.line);
}

