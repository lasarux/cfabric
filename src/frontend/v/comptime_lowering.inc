static VType comptime_base_type(VType type) {
    while (alias_type(type) && !enum_type(type))
        type = alias_of(type)->aliased;
    return type;
}

static bool comptime_type_group(VType type, VToken group) {
    VType base = comptime_base_type(type);
    CfStr name = group.text;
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
    if (cf_str_eq(name, CF_STR_LIT("$struct")))
        return base != VT_ARRAY_VIEW && record_type(base) && !record_of(base)->is_union &&
               !sum_type(base) && !option_type(base) && !interface_type(base) && !map_type(base) && !tuple_type(base);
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

static bool comptime_type_condition(VParser *p, VToken subject) {
    int local = find_local(p, subject.text);
    VType type = local >= 0 ? p->locals[local].type : bound_type(p, subject.text);
    if (!type) type = builtin_type(subject);
    if (!type)
        cf_die(subject.line, "V: unknown compile-time type or variable '%.*s'", CF_STR_FMT(subject.text));
    if (take(p, '.')) {
        VToken member = expect(p, V_NAME, "a compile-time type property");
        if (!cf_str_eq(member.text, CF_STR_LIT("unaliased_typ")))
            cf_die(member.line, "V: unsupported compile-time type property '%.*s'", CF_STR_FMT(member.text));
        type = comptime_base_type(type);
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
