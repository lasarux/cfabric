struct VComptimeField {
    const VComptimeField *outer;
    CfStr name;
    const VField *field;
    VType enum_type;
    VEnumMember enum_member;
    VFieldAttribute attribute;
};

static const VComptimeField *find_comptime_binding(const VParser *p, CfStr name) {
    for (const VComptimeField *binding = p->comptime_field; binding; binding = binding->outer)
        if (cf_str_eq(name, binding->name)) return binding;
    return NULL;
}

static const VField *find_comptime_field(const VParser *p, CfStr name) {
    const VComptimeField *binding = find_comptime_binding(p, name);
    return binding ? binding->field : NULL;
}

static uint32_t field_attribute_literal(VFieldAttribute *attribute, int at) {
    if (attribute->literal_plus_one) return attribute->literal_plus_one - 1;
    CfStr name = attribute->name;
    VToken argument = attribute->argument;
    uint32_t offset;
    if (!argument.kind) {
        offset = v_store_string_text(name, at);
    } else {
        bool quoted = argument.kind == V_STRING;
        uint32_t argument_offset = quoted ? v_store_string(argument) : 0;
        size_t length = quoted ? g_cf.str_used - argument_offset - 1 : argument.text.len;
        offset = cf_reserve_literal(name.len + 2 + length + 2 * quoted + 1);
        char *destination = g_cf.str_pool + offset;
        memcpy(destination, name.ptr, name.len);
        destination += name.len;
        memcpy(destination, ": ", 2);
        destination += 2;
        if (quoted) *destination++ = argument.text.ptr[0];
        memcpy(destination, quoted ? g_cf.str_pool + argument_offset : argument.text.ptr, length);
        destination += length;
        if (quoted) *destination++ = argument.text.ptr[0];
        *destination = '\0';
    }
    attribute->literal_plus_one = offset + 1;
    return offset;
}

static VValue comptime_member_attributes(VParser *p, VMemberAttributes attributes, int at) {
    VType type = array_tag(VT_STRING, 0, at);
    if (!attributes.count) return empty_array(p, type);
    VValue value = reserve_array_literal(p, type, attributes.count);
    for (uint32_t i = 0; i < attributes.count; i++) {
        VFieldAttribute *attribute = &field_attributes.data[attributes.start + i];
        VValue item = literal(p, field_attribute_literal(attribute, at));
        store_array_literal_element(p, value, i, item);
    }
    return value;
}

static int comptime_field_flag(const VField *field, CfStr name) {
    if (cf_str_eq(name, CF_STR_LIT("is_embed"))) return field->embedded;
    if (cf_str_eq(name, CF_STR_LIT("is_pub"))) return field->public;
    if (cf_str_eq(name, CF_STR_LIT("is_mut"))) return field->mutable;
    /* Shared field declarations are not yet supported. */
    if (cf_str_eq(name, CF_STR_LIT("is_shared"))) return 0;
    return -1;
}

static VValue comptime_field_value(VParser *p, VToken name) {
    const VComptimeField *binding = find_comptime_binding(p, name.text);
    if (!binding) return (VValue){0};
    expect(p, '.', "'.' before compile-time field property");
    VToken member = expect(p, V_NAME, "a compile-time field property");
    if (binding->attribute.name.len) {
        if (cf_str_eq(member.text, CF_STR_LIT("name")))
            return literal(p, v_store_string_text(binding->attribute.name, member.line));
        cf_die(member.line, "V: unsupported compile-time attribute property '%.*s'", CF_STR_FMT(member.text));
    }
    if (binding->enum_type) {
        if (cf_str_eq(member.text, CF_STR_LIT("value")))
            return constant(p, binding->enum_type, binding->enum_member.value);
        if (cf_str_eq(member.text, CF_STR_LIT("name")))
            return literal(p, v_store_string_text(binding->enum_member.name, member.line));
        if (cf_str_eq(member.text, CF_STR_LIT("attrs")))
            return comptime_member_attributes(p, binding->enum_member.attributes, member.line);
        cf_die(member.line, "V: unsupported compile-time enum property '%.*s'", CF_STR_FMT(member.text));
    }
    const VField *field = binding->field;
    if (cf_str_eq(member.text, CF_STR_LIT("name")))
        return literal(p, v_store_string_text(field->name, member.line));
    if (cf_str_eq(member.text, CF_STR_LIT("attrs")))
        return comptime_member_attributes(p, field->attributes, member.line);
    int flag = comptime_field_flag(field, member.text);
    if (flag >= 0) return constant(p, VT_BOOL, flag);
    cf_die(member.line, "V: unsupported compile-time field property '%.*s'", CF_STR_FMT(member.text));
}

static VToken reflected_selector(const VParser *p, VLexer *lex, const VField **declared) {
    VLexer after = *lex;
    if (after.token.kind != '$') return (VToken){0};
    int at = after.token.line;
    v_advance(&after);
    if (after.token.kind != '(') return (VToken){0};
    v_advance(&after);
    if (after.token.kind != V_NAME) return (VToken){0};
    const VField *field = find_comptime_field(p, after.token.text);
    v_advance(&after);
    if (!field || after.token.kind != '.') return (VToken){0};
    v_advance(&after);
    if (!cf_str_eq(after.token.text, CF_STR_LIT("name"))) return (VToken){0};
    v_advance(&after);
    if (after.token.kind != ')') return (VToken){0};
    v_advance(&after);
    *lex = after;
    if (declared) *declared = field;
    return (VToken){field->name, V_NAME, at};
}

static VToken field_selector(VParser *p, const char *what, const VField **declared) {
    if (kind(p) != '$') return expect_member_name(p, what);
    VToken member = reflected_selector(p, &p->lex, declared);
    if (!member.kind) cf_die(line(p), "V: expected a compile-time field name in member selector");
    return member;
}

static VType comptime_base_type(VType type) {
    while (alias_type(type) && !enum_type(type))
        type = alias_of(type)->aliased;
    return type;
}

static bool comptime_struct_type(VType type) {
    return type != VT_ARRAY_VIEW && record_type(type) && !record_of(type)->is_union &&
           !sum_type(type) && !option_type(type) && !interface_type(type) && !map_type(type) && !tuple_type(type);
}

static bool comptime_type_group(VType type, VToken group) {
    VType base = comptime_base_type(type);
    CfStr name = group.text;
    if (cf_str_eq(name, CF_STR_LIT("$shared"))) return false;
    if (cf_str_eq(name, CF_STR_LIT("$alias"))) return alias_type(type) && !enum_type(type);
    if (cf_str_eq(name, CF_STR_LIT("$enum"))) return enum_type(base);
    if (cf_str_eq(name, CF_STR_LIT("$int"))) return integer_width(base) != 0;
    if (cf_str_eq(name, CF_STR_LIT("$float"))) return floating(base);
    if (cf_str_eq(name, CF_STR_LIT("$string"))) return base == VT_STRING;
    if (cf_str_eq(name, CF_STR_LIT("$option"))) return option_type(base);
    if (cf_str_eq(name, CF_STR_LIT("$sumtype"))) return sum_type(base);
    if (cf_str_eq(name, CF_STR_LIT("$map"))) return map_type(base);
    if (cf_str_eq(name, CF_STR_LIT("$function"))) return callback_type(base);
    if (cf_str_eq(name, CF_STR_LIT("$pointer"))) return base != VT_NIL && c_pointer(base);
    if (cf_str_eq(name, CF_STR_LIT("$interface"))) return base == VT_ERROR || interface_type(base);
    if (cf_str_eq(name, CF_STR_LIT("$array"))) return base == VT_ARRAY_VIEW || array_type(base);
    if (cf_str_eq(name, CF_STR_LIT("$array_fixed"))) return array_type(base) && array_of(base).length;
    if (cf_str_eq(name, CF_STR_LIT("$array_dynamic")))
        return base == VT_ARRAY_VIEW || (array_type(base) && !array_of(base).length);
    if (cf_str_eq(name, CF_STR_LIT("$struct"))) return comptime_struct_type(base);
    cf_die(group.line, "V: unsupported compile-time type group '%.*s'", CF_STR_FMT(name));
}

static bool comptime_implements(const VParser *p, VType type, VType interface) {
    const VRecord *required = record_of(interface);
    VType receiver = interface_tag(type);
    VType base = comptime_base_type(receiver);
    if (base == VT_VOID || option_type(base)) return false;
    for (uint32_t i = 0; i < required->field_count; i++) {
        const VField *method = &required->fields[i];
        if (interface_type(base)) {
            if (!interface_method_match(record_of(base), method)) return false;
            continue;
        }
        int module = method_module(receiver);
        if (module >= 0 && implementation_method(p, receiver, (uint16_t)module, method) >= 0)
            continue;
        module = method_module(base);
        if (base == receiver || module < 0 || implementation_method(p, base, (uint16_t)module, method) < 0)
            return false;
    }
    return true;
}

static unsigned pointer_depth(VType type) {
    unsigned depth = 0;
    while (pointer_type(type)) {
        const VPointerType *pointer = &pointer_types.data[underlying(type) - VT_POINTER_BASE];
        depth += pointer->depth;
        type = pointer->target;
    }
    return depth + (underlying(type) == VT_C_STRING);
}

static bool comptime_indirections(VParser *p, VType type) {
    VToken relation = token(p);
    if (relation.kind != V_EQ && relation.kind != V_NE && relation.kind != '<' && relation.kind != '>' &&
        relation.kind != V_LE && relation.kind != V_GE)
        cf_die(relation.line, "V: expected a pointer-depth comparison");
    v_advance(&p->lex);
    VStaticValue limit = parse_static_value(p, CF_STR_LIT("indirections"));
    if (!integer_width(underlying(limit.type))) cf_die(relation.line, "V: expected an integer pointer depth");
    int64_t actual = pointer_depth(type), expected = limit.value.integer;
    switch (relation.kind) {
    case V_EQ: return actual == expected;
    case V_NE: return actual != expected;
    case '<': return actual < expected;
    case '>': return actual > expected;
    case V_LE: return actual <= expected;
    default: return actual >= expected;
    }
}

static VType comptime_subject_type(VParser *p, VToken subject) {
    int local = find_local(p, subject.text);
    VType type = local >= 0 ? p->locals[local].type : bound_type(p, subject.text);
    if (!type) type = builtin_type(subject);
    if (!type)
        cf_die(subject.line, "V: unknown compile-time type or variable '%.*s'", CF_STR_FMT(subject.text));
    return type;
}

static VType comptime_type_property(VType type, VToken member) {
    if (cf_str_eq(member.text, CF_STR_LIT("unaliased_typ"))) return comptime_base_type(type);
    if (cf_str_eq(member.text, CF_STR_LIT("typ"))) return type;
    if (!cf_str_eq(member.text, CF_STR_LIT("pointee_type")))
        cf_die(member.line, "V: unsupported compile-time type property '%.*s'", CF_STR_FMT(member.text));
    if (option_type(type)) type = record_of(type)->fields[0].type;
    if (result_type(type)) type = result_payload_type(type);
    if (underlying(type) == VT_C_STRING)
        return builtin_type((VToken){.text = CF_STR_LIT("char")});
    if (!pointer_type(type)) return VT_VOID;
    VPointerType pointer = pointer_types.data[underlying(type) - VT_POINTER_BASE];
    if (pointer.depth == 1) return pointer.target;
    if (pointer.target) return typed_pointer_tag(pointer.target, pointer.depth - 1, member.line);
    bool foreign = !strncmp(pointer.name + pointer.depth, "C.", 2);
    VToken name = {.text = cf_str_cstr(pointer.name + pointer.depth + (foreign ? 2 : 0)), .line = member.line};
    return pointer_tag(name, pointer.depth - 1, foreign, VT_VOID);
}

static bool comptime_type_condition(VParser *p, VToken subject) {
    const VField *field = find_comptime_field(p, subject.text);
    VType type;
    if (field) {
        expect(p, '.', "'.' before compile-time field property");
        VToken member = expect(p, V_NAME, "a compile-time field property");
        int flag = comptime_field_flag(field, member.text);
        if (flag >= 0) return flag;
        type = comptime_type_property(field->type, member);
    } else {
        type = comptime_subject_type(p, subject);
    }
    while (take(p, '.')) {
        VToken member = expect(p, V_NAME, "a compile-time type property");
        if (cf_str_eq(member.text, CF_STR_LIT("indirections"))) return comptime_indirections(p, type);
        type = comptime_type_property(type, member);
    }
    bool negate = take(p, V_NOT_IS);
    if (!negate) expect(p, V_IS, "'is' or '!is' in compile-time type check");
    bool matches;
    VToken target = token(p);
    if (target.kind == '$') {
        v_advance(&p->lex);
        matches = comptime_type_group(type, target);
    } else {
        VType expected = comptime_base_type(parse_type(p));
        matches = comptime_base_type(type) == expected ||
                  (interface_type(expected) && comptime_implements(p, type, expected));
    }
    return matches != negate;
}

static VType comptime_match_subject(VParser *p) {
    VToken name = expect(p, V_NAME, "a compile-time match subject");
    const VField *field = find_comptime_field(p, name.text);
    VType type = field ? field->type : comptime_subject_type(p, name);
    while (take(p, '.'))
        type = comptime_type_property(type, expect(p, V_NAME, "a compile-time type property"));
    return type;
}

static bool comptime_match(VParser *p, VJoin *join) {
    enter(p);
    VType subject = comptime_match_subject(p);
    expect(p, '{', "'{' before compile-time match arms");
    bool chosen = false, terminates = false;
    while (kind(p) && kind(p) != '}') {
        bool otherwise = take(p, V_CT_ELSE);
        bool matches = otherwise;
        if (!otherwise) {
            do {
                if (kind(p) == '$') {
                    VToken group = token(p);
                    v_advance(&p->lex);
                    matches |= comptime_type_group(subject, group);
                } else {
                    VType pattern = parse_type(p);
                    matches |= subject == pattern || subject == comptime_base_type(pattern);
                }
            } while (take(p, ',') && kind(p) != '{');
        }
        if (kind(p) != '{') cf_die(line(p), "V: expected a compile-time match arm body");
        if (matches && !chosen) {
            chosen = true;
            terminates = block(p, join);
        } else {
            skip_block(&p->lex);
        }
        if (otherwise) break;
    }
    expect(p, '}', "'}' after compile-time match arms");
    if (join && !chosen) cf_die(line(p), "V: no selected arm in compile-time match expression");
    p->depth--;
    return terminates;
}

static bool comptime_field_loop(VParser *p) {
    VToken name = expect(p, V_NAME, "a compile-time loop variable");
    expect(p, V_IN, "'in' after compile-time loop variable");
    VType type = comptime_base_type(parse_type(p));
    expect(p, '.', "'.' before compile-time collection");
    VToken member = expect(p, V_NAME, "a compile-time collection");
    bool values = cf_str_eq(member.text, CF_STR_LIT("values"));
    bool attributes = cf_str_eq(member.text, CF_STR_LIT("attributes"));
    if (!values && !attributes && !cf_str_eq(member.text, CF_STR_LIT("fields")))
        cf_die(member.line, "V: unsupported compile-time collection '%.*s'", CF_STR_FMT(member.text));
    if (kind(p) != '{') cf_die(line(p), "V: expected a compile-time loop body");
    VLexer body = p->lex, after = body;
    skip_block(&after);
    const VRecord *record = !values && !attributes && comptime_struct_type(type) ? record_of(type) : NULL;
    const VNamedType *enumeration = (values || attributes) && enum_type(type) ? alias_of(type) : NULL;
    size_t first = 0, count = record ? record->field_count : 0;
    if (enumeration) {
        first = attributes ? enumeration->attributes.start : enumeration->enum_first;
        count = attributes ? enumeration->attributes.count : enumeration->enum_count;
    }
    VComptimeField binding = {.outer = p->comptime_field, .name = name.text};
    if (values && enumeration) binding.enum_type = type;
    p->comptime_field = &binding;
    bool terminates = false;
    for (size_t i = 0; i < count && !terminates; i++) {
        if (record) binding.field = &record->fields[i];
        else if (attributes) binding.attribute = field_attributes.data[first + i];
        else binding.enum_member = enum_members.data[first + i];
        p->lex = body;
        terminates = block(p, NULL);
    }
    p->comptime_field = binding.outer;
    p->lex = after;
    return terminates;
}
