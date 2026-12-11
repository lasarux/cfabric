static void save_field_default(VField *field, VLexer expression) {
    if (field_defaults.count == UINT32_MAX) cf_die(expression.token.line, "V: too many field initializers");
    VFieldDefault *data = cf_vec_reserve(field_defaults.data, &field_defaults.capacity,
                                       field_defaults.count + 1, sizeof(*data));
    if (!data) cf_die(expression.token.line, "V: out of memory for struct field defaults");
    field_defaults.data = data;
    data[field_defaults.count++] = (VFieldDefault){.expression = expression, .function = WIRE_NONE};
    field->default_expression = (uint32_t)field_defaults.count;
}

static bool c_constant_reference(VLexer lex);
static VType constant_cast_type(VToken token);
static void skip_constant_args(VParser *p);
static void skip_constant_fallback(VParser *p);

static bool defer_named_field_default(VParser *p, VField *field, bool allow_reference) {
    VLexer start = p->lex, after = start;
    if (after.token.kind != V_NAME) return false;
    v_advance(&after);
    bool qualified = after.token.kind == '.';
    if (qualified) {
        v_advance(&after);
        if (after.token.kind != V_NAME) return false;
        v_advance(&after);
    }
    if (after.token.kind == '(') {
        if (!qualified && (constant_cast_type(start.token) || cf_str_eq(start.token.text, CF_STR_LIT("sizeof"))))
            return false;
        p->lex = after;
        v_advance(&p->lex);
        skip_constant_args(p);
        if (take(p, V_OR_BLOCK)) skip_constant_fallback(p);
    } else {
        if (!allow_reference || after.token.kind == '{' || after.token.kind == '[') return false;
        if (after.token.line == start.token.line && after.token.kind != '}' &&
            after.token.kind != ';' && after.token.kind != '@') return false;
        p->lex = after;
    }
    save_field_default(field, start);
    return true;
}

static void register_field_default(VParser *p, VField *field) {
    if (callback_type(field->type) && kind(p) == V_FN) {
        save_field_default(field, p->lex);
        skip_alias_target(p);
        if (kind(p) != '{') cf_die(line(p), "V: expected a callback body");
        skip_block(&p->lex);
        return;
    }
    if (underlying(field->type) == VT_ERROR && kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("none"))) {
        v_advance(&p->lex);
        field->has_default = true;
        return;
    }
    if (c_constant_reference(p->lex)) {
        VLexer after = p->lex;
        for (int i = 0; i < 3; i++) v_advance(&after);
        if (!arith_op(after.token.kind)) {
            /* The declaration and its C header bridge are registered after layout. */
            save_field_default(field, p->lex);
            p->lex = after;
            return;
        }
    }
    if (enum_type(field->type)) {
        if (!take(p, '.')) {
            VToken name = expect(p, V_NAME, "an enum type name");
            if (unqualified_alias(p, name) != field->type)
                cf_die(name.line, "V: expected a member of '%s'", type_name(field->type));
            expect(p, '.', "'.' before enum member");
        }
        field->initial.integer = find_enum_member(field->type, expect_member_name(p, "an enum member"));
        field->has_default = true;
        return;
    }
    VLexer start = p->lex;
    bool negative = take(p, '-');
    bool positive = !negative && take(p, '+');
    VToken value = token(p);
    VType type = underlying(field->type);
    bool literal = true;
    if (!negative && !positive && (c_pointer(type) || callback_type(type)) && take(p, V_UNSAFE)) {
        expect(p, '{', "'{' before nil");
        VToken nil = expect(p, V_NAME, "nil");
        if (!cf_str_eq(nil.text, CF_STR_LIT("nil"))) cf_die(nil.line, "V: expected nil as a pointer default");
        expect(p, '}', "'}' after nil");
        field->initial.integer = 0;
    } else if (type == VT_RUNE && !negative && !positive && take(p, V_RUNE)) {
        field->initial.integer = v_rune_value(value);
    } else if ((type == VT_INT || type == VT_I64 || type == VT_USIZE ||
               narrow_integer(type) || type == VT_RUNE || floating(type)) &&
               take(p, V_INTEGER)) {
        int64_t integer = signed_integer_literal(value, negative, type);
        if (type == VT_USIZE && integer < 0) cf_die(value.line, "V: negative usize default");
        if (type == VT_RUNE && integer < 0) cf_die(value.line, "V: negative rune default");
        if (narrow_integer(type) && !fits_narrow_integer(type, integer, false))
            cf_die(value.line, "V: integer default overflows %s", type_name(type));
        if (floating(type)) field->initial.real = (double)integer;
        else field->initial.integer = integer;
    } else if (floating(type) && take(p, V_FLOAT)) {
        double real = float_literal(value);
        field->initial.real = negative ? -real : real;
    } else if (!negative && !positive && type == VT_BOOL &&
               (take(p, V_TRUE) || take(p, V_FALSE))) {
        field->initial.integer = value.kind == V_TRUE;
    } else if (!negative && !positive && type == VT_STRING && (take(p, V_STRING) || take(p, V_RAWSTRING))) {
        field->initial.string = v_store_string(value);
    } else {
        literal = false;
    }
    if (!literal || arith_op(kind(p))) {
        p->lex = start;
        VStaticValue initial = parse_static_value(p, field->name);
        if (initial.type != type && initial.type != field->type) {
            bool integer = initial.type == VT_INT || initial.type == VT_RUNE;
            bool fits = integer && (type == VT_I64 || (type == VT_INT && initial.value.integer <= INT32_MAX) ||
                (narrow_integer(type) &&
                fits_narrow_integer(type, initial.value.integer, false)) ||
                ((type == VT_RUNE || type == VT_USIZE) && initial.value.integer >= 0));
            if (!fits && !(floating(type) && (initial.type == VT_INT || floating(initial.type))))
                cf_die(value.line, "V: expected a %s constant as a struct field default", type_name(field->type));
            initial = cast_static_value(initial, type, value.line);
        }
        field->initial = initial.value;
    }
    field->has_default = true;
}

static VStaticValue integer_bits(VType type, uint64_t bits) {
    unsigned width = integer_width(type);
    uint64_t mask = UINT64_MAX >> (64 - width);
    bits &= mask;
    if (!unsigned_integer(type) && (bits & (UINT64_C(1) << (width - 1)))) bits |= ~mask;
    VStaticValue value = {.type = type};
    memcpy(&value.value.integer, &bits, sizeof(bits));
    return value;
}

static VType static_integer_type(VStaticValue left, VStaticValue right, VToken op) {
    if (!integer_width(left.type) || !integer_width(right.type))
        cf_die(op.line, "V: constant operator requires integer operands");
    if (left.type == right.type || op.kind == V_SHL || op.kind == V_SHR || op.kind == V_USHR)
        return left.type;
    if (left.type == VT_USIZE || right.type == VT_USIZE) {
        VStaticValue other = left.type == VT_USIZE ? right : left;
        if (other.value.integer < 0 || other.type == VT_I64)
            cf_die(op.line, "V: incompatible integer types in constant expression");
        return VT_USIZE;
    }
    if (left.type == VT_INT) {
        VStaticValue swap = left;
        left = right;
        right = swap;
    }
    if (left.type == VT_I64 || right.type == VT_I64) return VT_I64;
    if (right.type == VT_INT && narrow_integer(left.type) &&
        fits_narrow_integer(left.type, right.value.integer, false)) return left.type;
    return VT_INT;
}

static VStaticValue fold_integer(VStaticValue left, VStaticValue right, VToken op) {
    VType type = static_integer_type(left, right, op);
    unsigned width = integer_width(type);
    uint64_t mask = UINT64_MAX >> (64 - width);
    uint64_t a = (uint64_t)left.value.integer, b = (uint64_t)right.value.integer;
    uint64_t bits;
    switch (op.kind) {
    case '+': bits = a + b; break;
    case '-': bits = a - b; break;
    case '*': bits = a * b; break;
    case '/': case '%': {
        if (!b) cf_die(op.line, "V: division by zero in constant expression");
        if (unsigned_integer(type)) {
            bits = op.kind == '/' ? a / b : a % b;
        } else {
            int64_t dividend = left.value.integer, divisor = right.value.integer;
            if (dividend == INT64_MIN && divisor == -1)
                cf_die(op.line, "V: signed division overflows in constant expression");
            bits = op.kind == '/' ? dividend / divisor : dividend % divisor;
        }
        break;
    }
    case '&': bits = a & b; break;
    case '|': bits = a | b; break;
    case '^': bits = a ^ b; break;
    case V_SHL: case V_SHR: case V_USHR:
        if (b >= width) cf_die(op.line, "V: shift count out of range in constant expression");
        if (op.kind == V_SHL) {
            bits = a << b;
        } else {
            bits = (a & mask) >> b;
            if (op.kind == V_SHR && !unsigned_integer(type) && left.value.integer < 0)
                bits |= mask ^ (mask >> b);
        }
        break;
    default: cf_die(op.line, "V: unsupported constant operator");
    }
    return integer_bits(type, bits);
}

static VType constant_cast_type(VToken token) {
    VType type = builtin_type(token);
    return type == VT_INT || type == VT_I64 || narrow_integer(type) || type == VT_RUNE || type == VT_USIZE ||
        floating(type) ? type : VT_VOID;
}

static VType constant_alias_cast(VParser *p, VLexer *lex) {
    VLexer after = *lex;
    VToken name = after.token;
    if (name.kind != V_NAME) return VT_VOID;
    v_advance(&after);
    int module = -1;
    if (after.token.kind == '.') {
        module = v_find_import(&p->program->files[p->file], name.text, false);
        if (module < 0) return VT_VOID;
        v_advance(&after);
        name = after.token;
        if (name.kind != V_NAME) return VT_VOID;
        v_advance(&after);
    }
    if (after.token.kind != '(') return VT_VOID;
    *lex = after;
    if (p->scanning_static) return VT_VOID;
    VType alias = module < 0 ? unqualified_alias(p, name) : accessible_alias(p, (uint16_t)module, name);
    VType base = underlying(alias);
    if (!alias || enum_type(alias) || (!integer_width(base) && !floating(base))) return VT_VOID;
    return alias;
}

static void resolve_constant(VParser *p, VConstant *value);

static VStaticValue parse_static_condition(VParser *p, CfStr name) {
    VStaticValue value = {0};
    bool otherwise = false, chosen = false;
    enter(p);
    do {
        bool enabled = otherwise || comptime_condition(p, 1);
        if (kind(p) != '{') cf_die(line(p), "V: expected a compile-time constant branch");
        if (enabled && !chosen) {
            chosen = true;
            v_advance(&p->lex);
            value = parse_static_value(p, name);
            expect(p, '}', "'}' after compile-time constant");
        } else {
            skip_block(&p->lex);
        }
        if (otherwise || !take(p, V_CT_ELSE)) break;
        otherwise = !take(p, V_CT_IF);
    } while (true);
    p->depth--;
    if (!chosen) cf_die(line(p), "V: no selected branch for constant '%.*s'", CF_STR_FMT(name));
    return value;
}

static VStaticValue coerce_static_element(VStaticValue value, VType type, int at) {
    if (!type || !value.type || value.type == type) return value;
    if (record_type(type) && underlying(type) == underlying(value.type)) {
        value.type = type;
        return value;
    }
    if (value.type == VT_INT || value.type == VT_RUNE) {
        int64_t number = value.value.integer;
        if (narrow_integer(type)) {
            if (!fits_narrow_integer(type, number, false))
                cf_die(at, "V: constant array element overflows %s", type_name(type));
            return cast_static_value(value, type, at);
        }
        if (type == VT_INT || type == VT_I64 || ((type == VT_RUNE || type == VT_USIZE) && number >= 0) || floating(type))
            return cast_static_value(value, type, at);
    }
    if (type == VT_F32 && value.type == VT_F64) return cast_static_value(value, type, at);
    cf_die(at, "V: constant array elements must have one type");
}

static size_t reserve_static_items(size_t count, int at) {
    size_t base = static_array_items.count;
    if (!count) return base;
    VStaticValue *data = cf_vec_reserve(static_array_items.data, &static_array_items.capacity,
                                       base + count, sizeof(*data));
    if (!data) cf_die(at, "V: cannot collect constant collection elements");
    static_array_items.data = data;
    static_array_items.count += count;
    return base;
}

static void collect_static_items(const VStaticValue *items, size_t count, int at) {
    size_t base = reserve_static_items(count, at);
    if (count) memcpy(static_array_items.data + base, items, count * sizeof(*items));
}

static uint32_t finish_static_items(size_t base, bool save, int at) {
    size_t count = static_array_items.count - base;
    static_array_items.count = base;
    size_t first = array_constants.count;
    if (save && count) {
        if (count > UINT32_MAX - first) cf_die(at, "V: too many constant collection elements");
        VStaticValue *data = cf_vec_reserve(array_constants.data, &array_constants.capacity,
                                            first + count, sizeof(*data));
        if (!data) cf_die(at, "V: cannot allocate constant collection literal");
        array_constants.data = data;
        memcpy(data + first, static_array_items.data + base, count * sizeof(*data));
        array_constants.count += count;
    }
    return (uint32_t)first;
}

static bool fixed_array_initializer(VLexer lex) {
    do {
        unsigned brackets = 0;
        int at;
        do {
            if (!lex.token.kind) return false;
            at = lex.token.line;
            if (lex.token.kind == '[') brackets++;
            if (lex.token.kind == ']') brackets--;
            v_advance(&lex);
        } while (brackets);
        if (lex.token.line != at) return false;
    } while (lex.token.kind == '[');
    while (lex.token.kind == '&' || lex.token.kind == V_AND || lex.token.kind == '?') v_advance(&lex);
    if (lex.token.kind != V_NAME) return false;
    v_advance(&lex);
    if (lex.token.kind == '.') {
        v_advance(&lex);
        if (lex.token.kind != V_NAME) return false;
        v_advance(&lex);
    }
    return lex.token.kind == '{' || type_application_followed_by(lex, '{');
}

static VStaticValue parse_fixed_array_constant(VParser *p, CfStr name, int at) {
    if (p->scanning_static) {
        skip_alias_target(p);
        if (kind(p) != '{') cf_die(line(p), "V: expected '{' after fixed array type");
        skip_block(&p->lex);
        return (VStaticValue){0};
    }
    VType type = parse_type(p);
    VArrayType array = array_of(type);
    expect(p, '{', "'{' after fixed array type");
    VStaticValue initial = {0};
    if (!take(p, '}')) {
        enter(p);
        VToken field = expect(p, V_NAME, "init in fixed array literal");
        if (!cf_str_eq(field.text, CF_STR_LIT("init"))) cf_die(field.line, "V: expected init in fixed array literal");
        expect(p, ':', "':' after init");
        initial = coerce_static_element(parse_static_value(p, name), array.element, at);
        take(p, ',');
        expect(p, '}', "'}' after fixed array initializer");
        p->depth--;
    }
    size_t base = static_array_items.count;
    collect_static_items(&initial, 1, at);
    uint32_t first = finish_static_items(base, true, at);
    return (VStaticValue){.type = type, .first = first, .count = array.length, .repeated = true};
}

static VStaticValue parse_static_array(VParser *p, CfStr name) {
    int at = line(p);
    if (peek(p) == ']') {
        VType type = parse_type(p);
        expect(p, '{', "'{' after constant array type");
        expect(p, '}', "'}' for an empty constant array");
        return (VStaticValue){.type = type};
    }
    if (fixed_array_initializer(p->lex)) return parse_fixed_array_constant(p, name, at);
    expect(p, '[', "'[' in constant array");
    size_t base = static_array_items.count;
    bool save = p->declaring_records || p->saving_static;
    enter(p);
    VType element = VT_VOID;
    uint32_t count = 0;
    bool pending = false, untyped = true;
    do {
        if (!kind(p)) cf_die(at, "V: unterminated constant array literal");
        int element_line = line(p);
        VType expected = p->expected_enum, integer = p->expected_integer;
        p->expected_enum = enum_type(element) ? element : VT_VOID;
        p->expected_integer = wide_integer(element) ? element : VT_VOID;
        VStaticValue value = parse_static_value(p, name);
        p->expected_enum = expected;
        p->expected_integer = integer;
        if (!count) element = value.type;
        if (untyped && value.untyped_integer && element == VT_INT && value.type == VT_I64) {
            element = VT_I64;
            for (size_t i = base; i < static_array_items.count; i++) static_array_items.data[i].type = element;
        }
        untyped &= value.untyped_integer;
        if (count == UINT32_MAX) cf_die(at, "V: too many constant array elements");
        value = coerce_static_element(value, element, element_line);
        pending |= !value.type;
        if (save && !pending) collect_static_items(&value, 1, at);
        count++;
        take(p, ',');
    } while (kind(p) != ']');
    expect(p, ']', "']' after constant array");
    p->depth--;
    bool fixed = take(p, '!');
    uint32_t first = finish_static_items(base, save && !pending, at);
    if (pending) return (VStaticValue){0};
    VType type = array_tag(element, fixed ? count : 0, at);
    return (VStaticValue){.type = type, .first = first, .count = count};
}

static VStaticValue parse_static_map(VParser *p, CfStr name) {
    int at = expect(p, '{', "'{' in constant map").line;
    size_t base = static_array_items.count;
    bool save = p->declaring_records || p->saving_static, pending = false, runtime = false;
    VType key = VT_VOID, value = VT_VOID;
    uint32_t count = 0;
    enter(p);
    do {
        int entry_line = line(p);
        VStaticValue items[2];
        items[0] = parse_static_value(p, name);
        expect(p, ':', "':' after map key");
        unsigned value_depth = p->constant_map_value_depth;
        p->constant_map_value_depth = p->resolving_constant_map ? p->depth : 0;
        items[1] = parse_static_value(p, name);
        p->constant_map_value_depth = value_depth;
        if (!count) {
            key = items[0].type;
            value = items[1].type;
        }
        if ((key && items[0].type && key != items[0].type) ||
            (value && items[1].type && value != items[1].type))
            cf_die(entry_line, "V: constant map keys and values must have consistent types");
        pending |= !items[0].type || !items[1].type;
        if (items[0].runtime) cf_die(entry_line, "V: a constant map key must be known at compile time");
        runtime |= items[1].runtime;
        if (save && !pending && !runtime) {
            VType base_key = underlying(key);
            if (!integer_width(base_key) && base_key != VT_STRING)
                cf_die(entry_line, "V: unsupported map key type '%s'", type_name(key));
            for (size_t i = base; i < static_array_items.count; i += 2) {
                const VStaticValue *existing = &static_array_items.data[i];
                bool equal = base_key == VT_STRING
                    ? !strcmp(g_cf.str_pool + existing->value.string, g_cf.str_pool + items[0].value.string)
                    : existing->value.integer == items[0].value.integer;
                if (equal) cf_die(entry_line, "V: duplicate key in constant map literal");
            }
            collect_static_items(items, 2, at);
        }
        if (count == UINT32_MAX / 2) cf_die(at, "V: too many constant map entries");
        count++;
        take(p, ',');
    } while (!take(p, '}'));
    p->depth--;
    uint32_t first = finish_static_items(base, save && !pending && !runtime, at);
    if (pending) return (VStaticValue){0};
    return (VStaticValue){.type = map_tag(key, value, at), .first = first, .count = count, .runtime = runtime};
}

static bool static_record_literal(VLexer lex, VLexer *body) {
    if (lex.token.kind != V_NAME) return false;
    v_advance(&lex);
    if (lex.token.kind == '.') {
        v_advance(&lex);
        if (lex.token.kind != V_NAME) return false;
        v_advance(&lex);
    }
    if (lex.token.kind != '{') return false;
    *body = lex;
    return true;
}

static VStaticValue parse_static_record(VParser *p, CfStr constant_name, VLexer body) {
    if (p->scanning_static) {
        p->lex = body;
        skip_block(&p->lex);
        return (VStaticValue){0};
    }
    int at = line(p);
    VType type = parse_type(p);
    if (!record_type(type) || record_of(type)->is_sum || record_of(type)->is_union ||
        record_of(type)->is_interface || record_of(type)->is_map)
        cf_die(at, "V: expected a struct type in constant literal");
    VRecord *record = record_of(type);
    layout_record(p, record);
    if (record->noinit && record->module != current_module(p))
        cf_die(at, "V: @[noinit] struct '%s' can only be initialized in its own module", record->name);
    expect(p, '{', "'{' in constant struct literal");
    size_t base = reserve_static_items(record->field_count, at);
    if (record->field_count)
        memset(static_array_items.data + base, 0, record->field_count * sizeof(*static_array_items.data));
    size_t initialized = begin_field_set(record, at);
    bool named = kind(p) == V_NAME && peek(p) == ':';
    uint32_t position = 0;
    enter(p);
    while (!take(p, '}')) {
        int field_at = line(p), index;
        if (named) {
            VToken name = expect(p, V_NAME, "a field name");
            expect(p, ':', "':' after field name");
            index = field_index(record, name.text);
            if (index < 0) cf_die(name.line, "V: unknown field '%.*s' of '%s'", CF_STR_FMT(name.text), record->name);
        } else {
            if (position == record->field_count) cf_die(field_at, "V: too many fields in '%s' literal", record->name);
            index = (int)position++;
        }
        const VField *field = &record->fields[index];
        check_field_access(p, record, field, field_at);
        mark_field_initialized(record, initialized + (size_t)index, field_at);
        VType expected = p->expected_enum;
        p->expected_enum = enum_type(field->type) ? field->type : VT_VOID;
        VStaticValue value = coerce_static_element(parse_static_value(p, constant_name), field->type, field_at);
        static_array_items.data[base + (size_t)index] = value;
        p->expected_enum = expected;
        if (!take(p, ',') && kind(p) != '}' && (!named || line(p) == field_at))
            cf_die(line(p), "V: expected ',' or '}' after field value");
    }
    p->depth--;
    if (position && position != record->field_count)
        cf_die(at, "V: positional '%s' literal requires all fields", record->name);
    check_required_fields(p, type, initialized, at);
    initialized_fields.count = initialized;
    uint32_t first = finish_static_items(base, true, at);
    return (VStaticValue){.type = type, .first = first, .count = record->field_count};
}

static VStaticValue cast_static_value(VStaticValue value, VType type, int at) {
    value.type = underlying(value.type);
    if (value.type == VT_BOOL && (integer_width(type) || floating(type))) value.type = VT_INT;
    bool integer = integer_width(value.type) != 0;
    if (!integer && !floating(value.type)) cf_die(at, "V: constant cast requires a number");
    if (floating(type)) {
        double real = floating(value.type) ? value.value.real : value.type == VT_USIZE
            ? (double)(uint64_t)value.value.integer : (double)value.value.integer;
        if (type == VT_F32) real = (float)real;
        return (VStaticValue){.type = type, .value.real = real};
    }
    if (!integer) {
        bool uns = unsigned_integer(type);
        double result = trunc(value.value.real);
        double limit = ldexp(1.0, (int)integer_width(type) - !uns);
        if (!(result >= (uns ? 0.0 : -limit) && result < limit))
            cf_die(at, "V: constant cast overflows %s", type_name(type));
        uint64_t bits = uns ? (uint64_t)result : (uint64_t)(int64_t)result;
        return integer_bits(type, bits);
    }
    int64_t n = value.value.integer;
    if (narrow_integer(type)) {
        if (!fits_narrow_integer(type, n, true)) cf_die(at, "V: constant cast overflows %s", type_name(type));
        n = narrow_integer_value(type, n);
    }
    switch (type) {
    case VT_RUNE: n = (uint32_t)n; break;
    case VT_INT: n = (int32_t)n; break;
    }
    return (VStaticValue){.type = type, .value.integer = n};
}

static VStaticValue signed_static_value(VStaticValue value, VToken token, bool negative) {
    if (integer_width(value.type)) {
        uint64_t bits = (uint64_t)value.value.integer;
        return integer_bits(value.type, negative ? 0 - bits : bits);
    }
    if (floating(value.type)) {
        if (negative) value.value.real = -value.value.real;
    } else if (value.type) {
        cf_die(token.line, "V: unary sign requires a numeric constant");
    }
    return value;
}

static VStaticValue parse_define_value(VParser *p, int at) {
    expect(p, '(', "'(' after $d");
    VToken token = expect(p, V_STRING, "a define name in $d");
    CfStr name = cf_str(token.text.ptr + 1, token.text.len - 2);
    expect(p, ',', "',' before the $d default value");
    enter(p);
    VStaticValue value = parse_static_value(p, name);
    p->depth--;
    expect(p, ')', "')' after the $d default value");
    if (!value.type) return value;
    if (value.type != VT_BOOL && value.type != VT_STRING && !integer_width(value.type) && !floating(value.type))
        cf_die(at, "V: $d requires a scalar default value");

    const char *input = NULL;
    for (uint32_t i = g_cf.cli_def_count; i; i--) {
        if (!cf_str_eq(name, cf_str_cstr(g_cf.cli_defs_name[i - 1]))) continue;
        input = g_cf.cli_defs_val[i - 1];
        break;
    }
    if (!input) return value;
    if (value.type == VT_STRING) {
        if (p->declaring_records || p->saving_static) value.value.string = cf_store_literal(input, strlen(input) + 1);
        return value;
    }
    if (value.type == VT_BOOL) {
        if (!strcmp(input, "true") || !strcmp(input, "1")) value.value.integer = true;
        else if (!strcmp(input, "false") || !strcmp(input, "0")) value.value.integer = false;
        else cf_die(at, "V: expected a bool value for -D%.*s", CF_STR_FMT(name));
        return value;
    }
    VLexer lex = {.next = input, .token.line = at};
    v_advance(&lex);
    bool negative = lex.token.kind == '-';
    if (negative || lex.token.kind == '+') v_advance(&lex);
    VToken number = lex.token;
    v_advance(&lex);
    if (lex.token.kind || (number.kind != V_INTEGER && !(number.kind == V_FLOAT && floating(value.type))))
        cf_die(at, "V: expected a numeric literal for -D%.*s", CF_STR_FMT(name));
    if (floating(value.type)) {
        double result = number.kind == V_FLOAT ? float_literal(number)
                                               : (double)signed_integer_literal(number, false, VT_I64);
        result = negative ? -result : result;
        value.value.real = value.type == VT_F32 ? (float)result : result;
    } else {
        VType wide = value.type == VT_USIZE || value.type == VT_RUNE ? value.type : VT_I64;
        int64_t result = signed_integer_literal(number, negative, wide);
        if ((negative && unsigned_integer(value.type)) ||
            (narrow_integer(value.type) && !fits_narrow_integer(value.type, result, false)) ||
            (value.type == VT_INT && (result < INT32_MIN || result > INT32_MAX)))
            cf_die(at, "V: -D%.*s overflows %s", CF_STR_FMT(name), type_name(value.type));
        value.value.integer = result;
    }
    return value;
}

static VStaticValue fold_float(VStaticValue left, VStaticValue right, VToken op) {
    bool f32 = left.type == VT_F32 || right.type == VT_F32;
    bool f64 = (left.type == VT_F64 && !left.untyped_float) || (right.type == VT_F64 && !right.untyped_float);
    VType type = f32 && !f64 ? VT_F32 : VT_F64;
    double a = cast_static_value(left, type, op.line).value.real;
    double b = cast_static_value(right, type, op.line).value.real;
    double result;
    switch (op.kind) {
    case '+': result = a + b; break;
    case '-': result = a - b; break;
    case '*': result = a * b; break;
    case '/':
        if (b == 0) cf_die(op.line, "V: division by zero in constant expression");
        result = a / b;
        break;
    default: cf_die(op.line, "V: unsupported floating-point constant operator");
    }
    return (VStaticValue){.type = type, .untyped_float = !f32 && !f64,
                          .value.real = type == VT_F32 ? (float)result : result};
}

static VStaticValue static_constant_reference(VParser *p, VToken name) {
    CfStr qualifier = {0};
    if (take(p, '.')) {
        qualifier = name.text;
        name = expect_member_name(p, "a qualified constant name");
        if (take(p, '.')) {
            VToken member = expect_member_name(p, "an enum member");
            if (p->scanning_static) return (VStaticValue){0};
            int module = v_find_import(&p->program->files[p->file], qualifier, false);
            VType type = module < 0 ? VT_VOID : accessible_alias(p, (uint16_t)module, name);
            if (!enum_type(type)) cf_die(name.line, "V: expected a qualified enum type");
            return (VStaticValue){.type = type, .value.integer = find_enum_member(type, member)};
        }
        if (!p->scanning_static) {
            VType type = unqualified_alias(p, (VToken){.text = qualifier, .line = name.line});
            if (enum_type(type))
                return (VStaticValue){.type = type, .value.integer = find_enum_member(type, name)};
        }
    }
    if (p->scanning_static) return (VStaticValue){0};
    VConstant *value = constant_reference(p, qualifier, name);
    size_t index = (size_t)(value - constants.data);
    unsigned value_depth = p->constant_map_value_depth;
    bool inferring = value_depth && p->depth == value_depth;
    p->constant_map_value_depth = 0;
    resolve_constant(p, value);
    p->constant_map_value_depth = value_depth;
    value = &constants.data[index];
    if (value->aliased_constant) value = &constants.data[value->aliased_constant - 1];
    if (runtime_constant(value) && inferring)
        return (VStaticValue){.type = infer_constant_type(p, value), .runtime = true};
    if (!value->type || runtime_constant(value) || value->process_arguments)
        cf_die(name.line, "V: '%.*s' is not a compile-time constant", CF_STR_FMT(name.text));
    return (VStaticValue){.type = value->type, .untyped_float = value->untyped_float, .repeated = value->array_repeated,
                          .value = value->value,
                          .first = value->array_first, .count = value->array_count};
}

static VStaticValue parse_static_atom(VParser *p, CfStr name) {
    if (take(p, V_CT_IF)) return parse_static_condition(p, name);
    bool negative = take(p, '-');
    bool positive = !negative && take(p, '+');
    VToken literal_token = token(p);
    VLexer operand = p->lex;
    VType alias_cast = negative || positive ? VT_VOID : constant_alias_cast(p, &operand);
    VLexer body;
    VStaticValue entry = {0};
    if (take(p, V_CT_DEFINE)) {
        entry = parse_define_value(p, literal_token.line);
        if (negative || positive) entry = signed_static_value(entry, literal_token, negative);
    } else if (take(p, V_INTEGER)) {
        entry.type = p->expected_integer ? p->expected_integer : VT_I64;
        entry.untyped_integer = !p->expected_integer;
        entry.value.integer = signed_integer_literal(literal_token, negative, entry.type);
        if (entry.untyped_integer && entry.value.integer >= INT32_MIN && entry.value.integer <= INT32_MAX)
            entry.type = VT_INT;
    } else if (take(p, '(')) {
        enter(p);
        entry = parse_static_value(p, name);
        expect(p, ')', "')' after constant expression");
        p->depth--;
        if (negative || positive) entry = signed_static_value(entry, literal_token, negative);
    } else if (take(p, V_FLOAT)) {
        entry.type = VT_F64;
        entry.untyped_float = true;
        double value = float_literal(literal_token);
        entry.value.real = negative ? -value : value;
    } else if (!negative && !positive && (take(p, V_STRING) || take(p, V_RAWSTRING))) {
        entry.type = VT_STRING;
        if (p->declaring_records || p->saving_static) entry.value.string = v_store_string(literal_token);
    } else if (!negative && !positive && take(p, V_CT_VMOD_FILE)) {
        entry.type = VT_STRING;
        if (p->declaring_records || p->saving_static)
            entry.value.string = v_manifest_literal(p->program, p->file, literal_token.line);
    } else if (!negative && !positive && take(p, V_CT_VEXEROOT)) {
        entry.type = VT_STRING;
        if (p->declaring_records || p->saving_static)
            entry.value.string = vexeroot_literal(p, literal_token.line);
    } else if (!negative && !positive && (take(p, V_CT_FN) || take(p, V_CT_METHOD))) {
        entry.type = VT_STRING;
        if (p->declaring_records || p->saving_static)
            entry.value.string = v_store_string_text(CF_STR_LIT(""), literal_token.line);
    } else if (!negative && !positive && take(p, V_RUNE)) {
        entry.type = VT_RUNE;
        entry.value.integer = v_rune_value(literal_token);
    } else if (!negative && !positive && take(p, '.')) {
        VToken member = expect_member_name(p, "an enum member");
        if (p->scanning_static) return (VStaticValue){0};
        if (!p->expected_enum) cf_die(member.line, "V: shorthand enum member needs a known enum type");
        entry.type = p->expected_enum;
        entry.value.integer = find_enum_member(entry.type, member);
    } else if (!negative && !positive && (take(p, V_TRUE) || take(p, V_FALSE))) {
        entry.type = VT_BOOL;
        entry.value.integer = literal_token.kind == V_TRUE;
    } else if (!negative && !positive && kind(p) == '[') {
        return parse_static_array(p, name);
    } else if (!negative && !positive && kind(p) == '{') {
        return parse_static_map(p, name);
    } else if (!negative && !positive && static_record_literal(p->lex, &body)) {
        return parse_static_record(p, name, body);
    } else if (kind(p) == V_NAME &&
               cf_str_eq(literal_token.text, CF_STR_LIT("C")) && peek(p) == '.') {
        v_advance(&p->lex);
        expect(p, '.', "'.' before C symbol");
        entry = c_integer_constant(p, expect(p, V_NAME, "a C integer constant"));
        if (negative) entry = integer_bits(entry.type, 0 - (uint64_t)entry.value.integer);
    } else if (kind(p) == V_NAME && cf_str_eq(literal_token.text, CF_STR_LIT("sizeof"))) {
        v_advance(&p->lex);
        expect(p, '(', "'(' after sizeof");
        entry = parse_sizeof(p, literal_token.line);
        if (negative) entry = signed_static_value(entry, literal_token, true);
    } else if (kind(p) == V_NAME && cf_str_eq(literal_token.text, CF_STR_LIT("__offsetof"))) {
        v_advance(&p->lex);
        expect(p, '(', "'(' after __offsetof");
        entry = parse_offsetof(p, literal_token.line);
        if (negative) entry = signed_static_value(entry, literal_token, true);
    } else if (literal_token.kind == V_NAME && operand.token.kind == '(') {
        VType type = alias_cast ? underlying(alias_cast) : constant_cast_type(literal_token);
        p->lex = operand;
        v_advance(&p->lex);
        if (!type && p->scanning_static) {
            skip_constant_args(p);
            return (VStaticValue){0};
        }
        if (!type) cf_die(literal_token.line, "V: unsupported initializer for constant '%.*s'", CF_STR_FMT(name));
        enter(p);
        int64_t literal;
        VStaticValue value = take_wide_integer_literal(p, type, &literal)
            ? (VStaticValue){.type = type, .value.integer = literal} : parse_static_value(p, name);
        p->depth--;
        expect(p, ')', "')' after constant cast operand");
        if (!value.type) return value;
        value = cast_static_value(value, type, literal_token.line);
        if (alias_cast) value.type = alias_cast;
        return value;
    } else if (take(p, V_NAME)) {
        entry = static_constant_reference(p, literal_token);
        if (negative || positive) entry = signed_static_value(entry, literal_token, negative);
    } else {
        cf_die(literal_token.line, "V: unsupported initializer for constant '%.*s'", CF_STR_FMT(name));
    }
    return entry;
}

static VStaticValue concat_static_strings(VParser *p, VStaticValue left, VStaticValue right) {
    VStaticValue value = {.type = VT_STRING};
    if (p->declaring_records || p->saving_static) {
        size_t left_size = strlen(g_cf.str_pool + left.value.string);
        size_t right_size = strlen(g_cf.str_pool + right.value.string) + 1;
        uint32_t offset = cf_reserve_literal(left_size + right_size);
        memcpy(g_cf.str_pool + offset, g_cf.str_pool + left.value.string, left_size);
        memcpy(g_cf.str_pool + offset + left_size, g_cf.str_pool + right.value.string, right_size);
        value.value.string = offset;
    }
    return value;
}

static VStaticValue parse_static_expression(VParser *p, CfStr name, int min_prec) {
    VStaticValue value = parse_static_atom(p, name);
    for (int prec; (prec = precedence(kind(p))) >= min_prec && arith_op(kind(p));) {
        VToken op = token(p);
        v_advance(&p->lex);
        enter(p);
        VStaticValue right = parse_static_expression(p, name, prec + 1);
        p->depth--;
        if (value.runtime || right.runtime)
            cf_die(op.line, "V: runtime map entries must be direct constant references");
        if (!enum_type(value.type)) value.type = underlying(value.type);
        if (!enum_type(right.type)) right.type = underlying(right.type);
        if (!value.type || !right.type) value = (VStaticValue){0};
        else if (op.kind == '+' && value.type == VT_STRING && right.type == VT_STRING)
            value = concat_static_strings(p, value, right);
        else if (floating(value.type) || floating(right.type)) value = fold_float(value, right, op);
        else value = fold_integer(value, right, op);
    }
    return value;
}

static VStaticValue parse_static_value(VParser *p, CfStr name) {
    return parse_static_expression(p, name, 1);
}

static void skip_constant_args(VParser *p) {
    unsigned depth = 1;
    while (depth) {
        if (!kind(p)) cf_die(line(p), "V: unterminated initializer call");
        if (kind(p) == '(') depth++;
        if (kind(p) == ')') depth--;
        v_advance(&p->lex);
    }
}

static void skip_constant_fallback(VParser *p) {
    if (kind(p) != '{') cf_die(line(p), "V: expected a block after or");
    skip_block(&p->lex);
}

static void set_static_constant(VConstant *entry, VStaticValue value) {
    entry->type = value.type;
    entry->untyped_float = value.untyped_float;
    entry->value = value.value;
    entry->array_first = value.first;
    entry->array_count = value.count;
    entry->array_repeated = value.repeated;
}

static bool c_constant_reference(VLexer lex) {
    if (lex.token.kind != V_NAME || !cf_str_eq(lex.token.text, CF_STR_LIT("C"))) return false;
    v_advance(&lex);
    if (lex.token.kind != '.') return false;
    v_advance(&lex);
    if (lex.token.kind != V_NAME) return false;
    v_advance(&lex);
    return lex.token.kind != '(';
}

static bool dotted_call(VLexer lex) {
    if (lex.token.kind != '.') return false;
    v_advance(&lex);
    if (!word_token(lex.token)) return false;
    v_advance(&lex);
    return lex.token.kind == '(';
}

static void register_constant(VParser *p, bool public, bool markused) {
    VToken name = expect(p, V_NAME, "a constant name");
    if (cf_str_eq(name.text, CF_STR_LIT("C")) && take(p, '.')) {
        register_foreign_constant(p);
        return;
    }
    expect(p, '=', "'=' in constant declaration");
    uint16_t module = current_module(p);
    VConstant entry = {.name = name.text, .module = module, .file = p->file, .public = public, .markused = markused};
    VLexer expression = p->lex;
    if (kind(p) == V_NAME && !c_constant_reference(p->lex) &&
        !cf_str_eq(token(p).text, CF_STR_LIT("sizeof")) && !cf_str_eq(token(p).text, CF_STR_LIT("__offsetof")) &&
        !constant_cast_type(token(p))) {
        VToken target = expect(p, V_NAME, "a constant initializer");
        VToken member = {0};
        if (take(p, '.')) member = expect_member_name(p, "a constant initializer member");
        bool imported = member.kind && v_find_import(&p->program->files[p->file], target.text, false) >= 0;
        if (imported && dotted_call(p->lex)) {
            v_advance(&p->lex);
            member = expect_member_name(p, "a static method name");
        }
        if (take(p, '(')) {
            bool parameterless = kind(p) == ')';
            skip_constant_args(p);
            if (!member.kind && parameterless && kind(p) != V_OR_BLOCK && kind(p) != '.')
                entry.initializer = target;
            else
                entry.expression = expression;
            if (take(p, V_OR_BLOCK)) skip_constant_fallback(p);
        } else if (kind(p) == '{') {
            entry.expression = expression;
            skip_block(&p->lex);
        } else if (arith_op(kind(p)) && (!member.kind || imported)) {
            p->lex = expression;
        } else if (member.kind && (!imported || kind(p) == '.')) {
            entry.expression = expression;
        } else {
            entry.reference = member.kind ? member : target;
            if (member.kind) entry.qualifier = target.text;
        }
        if (entry.expression.token.kind) {
            while (take(p, '.')) expect(p, V_NAME, "a field name in the constant initializer");
            if (take(p, '+')) {
                p->scanning_static = true;
                parse_static_value(p, name.text);
                p->scanning_static = false;
            }
        }
    }
    if (!entry.initializer.kind && !entry.reference.kind && !entry.expression.token.kind) {
        size_t first_array = array_constants.count;
        p->scanning_static = true;
        VStaticValue value = parse_static_value(p, name.text);
        p->scanning_static = false;
        if (value.type) {
            set_static_constant(&entry, value);
        } else {
            array_constants.count = first_array;
            entry.static_initializer = expression;
        }
    }
    if (precedence(kind(p)) || kind(p) == '.' || kind(p) == '(' || kind(p) == '[')
        cf_die(line(p), "V: unsupported initializer for constant '%.*s'", CF_STR_FMT(name.text));
    take(p, ';');
    if (!p->declaring_records) return;
    if (find_constant(module, name.text))
        cf_die(name.line, "V: duplicate constant '%.*s'", CF_STR_FMT(name.text));
    save_constant(entry, name.line);
}

static void resolve_constant(VParser *p, VConstant *value) {
    size_t index = (size_t)(value - constants.data);
    if (value->expression.token.kind) {
        uint16_t file = p->file;
        const char *path = g_cf.diagnostic_file;
        p->file = value->file;
        g_cf.diagnostic_file = p->program->files[p->file].path;
        VLexer cast = value->expression;
        VType alias = constant_alias_cast(p, &cast);
        value = &constants.data[index];
        if (alias) {
            value->static_initializer = value->expression;
            value->expression.token.kind = 0;
        }
        p->file = file;
        g_cf.diagnostic_file = path;
    }
    bool pending = value->static_initializer.token.kind != 0;
    if (!pending && (!value->reference.kind || value->aliased_constant)) return;
    if (value->resolving)
        cf_die(pending ? value->static_initializer.token.line : value->reference.line,
               "V: circular reference in constant '%.*s'", CF_STR_FMT(value->name));
    value->resolving = true;
    enter(p);
    uint16_t file = p->file;
    VLexer after = p->lex;
    const char *path = g_cf.diagnostic_file;
    p->file = value->file;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    if (pending) {
        bool saving = p->saving_static, resolving_map = p->resolving_constant_map;
        p->saving_static = true;
        p->lex = value->static_initializer;
        p->resolving_constant_map = kind(p) == '{';
        VStaticValue initial = parse_static_value(p, value->name);
        value = &constants.data[index];
        if (initial.runtime) {
            value->expression = value->static_initializer;
            value->type = initial.type;
        } else {
            set_static_constant(value, initial);
        }
        value->static_initializer.token.kind = 0;
        p->saving_static = saving;
        p->resolving_constant_map = resolving_map;
    } else {
        VConstant *target = constant_reference(p, value->qualifier, value->reference);
        size_t target_index = (size_t)(target - constants.data);
        resolve_constant(p, target);
        target = &constants.data[target_index];
        value = &constants.data[index];
        value->aliased_constant = target->aliased_constant ? target->aliased_constant
                                                          : (size_t)(target - constants.data) + 1;
        if (value->markused) constants.data[value->aliased_constant - 1].markused = true;
    }
    value->resolving = false;
    p->file = file;
    p->lex = after;
    g_cf.diagnostic_file = path;
    p->depth--;
}

static VValue constant_array_data(VParser *p, const VConstant *value, int at) {
    VType element = array_of(value->type).element, base = underlying(element);
    if (!c_abi_scalar(base))
        cf_die(at, "V: taking a constant array element address requires a scalar element type");
    uint32_t offset;
    if (value->array_storage_plus_one) {
        offset = value->array_storage_plus_one - 1;
    } else {
        uint32_t stride = cf_type_size(abi_type(base));
        if (value->array_count > DATA_ARENA_SIZE / stride)
            cf_die(at, "V: constant array storage is too large");
        uint32_t size = value->array_count * stride;
        offset = reserve_global_storage(element, size ? size : stride, at);
        for (uint32_t i = 0; i < value->array_count; i++) {
            VStaticValue item = array_constants.data[value->array_first + (value->array_repeated ? 0 : i)];
            VScalar initial = item.value;
            if (!item.type && enum_type(element))
                initial.integer = enum_default_value(element);
            initialize_scalar_storage(base, offset + i * stride, initial);
        }
        constants.data[value - constants.data].array_storage_plus_one = offset + 1;
    }
    return (VValue){.type = VT_POINTER,
                    .wire = emit(p, OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, offset)};
}
