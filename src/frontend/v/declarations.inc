typedef struct {
    CfStr export_name;
    uint8_t pack;
    bool inline_hint, no_inline, direct_array_access, unsafe_call, manualfree, params, heap, c_typedef;
    bool markused, noinit, c_extern, no_profile, no_trace, conditional, inactive, noreturn, trusted, ignore_overflow;
    bool cinit, noalloc, flag, json_as_number;
    VDeprecation deprecated;
} VAttributes;

typedef struct {
    CfStr name, receiver, owner;
    VType collection_receiver;
    VLexer declaration, parameters;
    VTypeParams type_params;
    VAttributes attrs;
    uint16_t file, module;
    uint8_t receiver_params, receiver_slots[V_MAX_TYPE_PARAMS];
    bool public;
} VGenericFunction;

static CF_VEC(VGenericFunction) generic_functions;

static CfStr attribute_string(VParser *p) {
    VToken value = expect(p, V_STRING, "an attribute string");
    return cf_str(value.text.ptr + 1, value.text.len - 2);
}

static CfStr deprecation_date(VParser *p, int at) {
    expect(p, ':', "':' before deprecation date");
    CfStr date = attribute_string(p);
    if (date.len != 10) cf_die(at, "V: deprecation date must use YYYY-MM-DD");
    for (size_t i = 0; i < date.len; i++) {
        bool valid = (i == 4 || i == 7) ? date.ptr[i] == '-' : isdigit((unsigned char)date.ptr[i]) != 0;
        if (!valid) cf_die(at, "V: deprecation date must use YYYY-MM-DD");
    }
    return date;
}

static VAttributes declaration_attributes(VParser *p) {
    VAttributes attrs = {0};
    while (take(p, '@')) {
        expect(p, '[', "'[' in attribute");
        do {
            VToken attribute = token(p);
            if (take(p, V_UNSAFE)) {
                attrs.unsafe_call = true;
                continue;
            }
            if (take(p, V_IF)) {
                bool enabled = comptime_condition(p, 1);
                attrs.conditional = true;
                attrs.inactive |= !enabled;
                continue;
            }
            expect(p, V_NAME, "an attribute name");
            if (cf_str_eq(attribute.text, CF_STR_LIT("inline"))) {
                attrs.inline_hint = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("noinline"))) {
                attrs.no_inline = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("direct_array_access"))) {
                attrs.direct_array_access = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("manualfree"))) {
                attrs.manualfree = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("markused"))) {
                attrs.markused = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("noinit"))) {
                attrs.noinit = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("c_extern"))) {
                attrs.c_extern = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("cinit"))) {
                attrs.cinit = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("no_profile"))) {
                attrs.no_profile = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("no_trace"))) {
                attrs.no_trace = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("noalloc"))) {
                attrs.noalloc = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("noreturn"))) {
                attrs.noreturn = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("trusted"))) {
                /* Fixed-signature C declarations are already callable outside unsafe blocks. */
                attrs.trusted = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("ignore_overflow"))) {
                /* Native integer arithmetic already wraps at its result width. */
                attrs.ignore_overflow = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("params"))) {
                attrs.params = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("heap"))) {
                attrs.heap = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("flag"))) {
                attrs.flag = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("json_as_number"))) {
                attrs.json_as_number = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("packed")) || cf_str_eq(attribute.text, CF_STR_LIT("_packed"))) {
                attrs.pack = 1;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("_pack"))) {
                expect(p, ':', "':' after _pack");
                CfStr size = attribute_string(p);
                static const char *const sizes[] = {"1", "2", "4", "8", "16"};
                unsigned i = 0;
                while (i < sizeof(sizes) / sizeof(*sizes) && !cf_str_eq(size, cf_str_cstr(sizes[i]))) i++;
                if (i == sizeof(sizes) / sizeof(*sizes)) cf_die(attribute.line, "V: _pack requires 1, 2, 4, 8, or 16");
                attrs.pack = (uint8_t)(1u << i);
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("typedef"))) {
                attrs.c_typedef = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("deprecated"))) {
                attrs.deprecated.present = true;
                if (take(p, ':')) attrs.deprecated.message = attribute_string(p);
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("deprecated_after"))) {
                attrs.deprecated.deadline = deprecation_date(p, attribute.line);
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("export"))) {
                if (attrs.export_name.len) cf_die(attribute.line, "V: duplicate export attribute");
                expect(p, ':', "':' in export attribute");
                VToken string = expect(p, V_STRING, "a C symbol name");
                CfStr name = cf_str(string.text.ptr + 1, string.text.len - 2);
                if (!c_symbol(name) || cf_str_eq(name, CF_STR_LIT("main")))
                    cf_die(string.line, "V: invalid or reserved C export name '%.*s'", CF_STR_FMT(name));
                attrs.export_name = name;
            } else {
                cf_die(attribute.line, "V: unsupported attribute '%.*s'", CF_STR_FMT(attribute.text));
            }
        } while (take(p, ';') && kind(p) != ']');
        expect(p, ']', "']' after attribute");
    }
    if (attrs.inline_hint && attrs.no_inline) cf_die(line(p), "V: conflicting inlining attributes");
    return attrs;
}

static void check_export(CfStr name, VToken function, const VFunction *signature,
                         uint8_t count, VType result, int replaced) {
    if (signature->receiver || (!signature->owner.len && cf_str_eq(function.text, CF_STR_LIT("main"))))
        cf_die(function.line, "V: C exports require a function other than main");
    for (uint32_t i = 0; i < g_cf.core_count; i++)
        if ((int)i != replaced && !g_cf.cores[i].is_static && cf_str_eq(name, cf_str_cstr(g_cf.cores[i].name)))
            cf_die(function.line, "V: duplicate C export '%.*s'", CF_STR_FMT(name));
    if (!c_abi_type(result))
        cf_die(function.line, "V: unsupported C export result type '%s'", type_name(result));
    for (uint8_t i = 0; i < count; i++)
        if (!c_abi_type(signature->params[i]))
            cf_die(function.line, "V: unsupported C export parameter type '%s'", type_name(signature->params[i]));
}

static void check_mutable_parameter(VType type, bool bound, int at) {
    if (uses_mutable_cell(type) && !bound && !alias_type(type) && !c_pointer(type))
        cf_die(at, "V: mutable parameters require a struct, array, map, pointer, alias, or type parameter");
}

static bool operator_method_name(int kind) {
    return arithmetic_method_name(kind) || kind == V_EQ || kind == '<';
}

static CfStr static_method_owner(VParser *p, bool has_receiver, VToken *name) {
    if (has_receiver || !take(p, '.')) return (CfStr){0};
    VToken owner = *name;
    if (!declared_type(current_module(p), owner.text))
        cf_die(owner.line, "V: unknown local type '%.*s' for static method", CF_STR_FMT(owner.text));
    *name = expect_member_name(p, "a static method name");
    return owner.text;
}

static uint16_t register_function(VParser *p, bool public, VAttributes attrs, uint16_t generic) {
    CfStr export_name = attrs.export_name;
    expect(p, V_FN, "a function declaration");
    VFunction function = {.file = p->file, .public = public, .direct_array_access = attrs.direct_array_access,
                          .bindings = p->bindings, .generic = generic,
                          .unsafe_call = attrs.unsafe_call, .deprecated = attrs.deprecated};
    CfStr names[MAX_CALL_ARGS + 1] = {0};
    uint8_t count = 0;
    uint16_t module = current_module(p);
    if (take(p, '(')) {
        bool mutable = take(p, V_MUT);
        names[1] = expect(p, V_NAME, "a method receiver name").text;
        function.borrow_receiver = take(p, '&');
        function.receiver = parse_type(p);
        if (function.borrow_receiver && !record_type(function.receiver) && !array_type(function.receiver))
            cf_die(line(p), "V: a borrowed receiver must be a struct or an array");
        if (method_module(function.receiver) != module &&
            !(module == V_BUILTIN_NAMESPACE && vlib_scalar_receiver(function.receiver)))
            cf_die(line(p), "V: method receiver must be a local type");
        if (mutable) {
            if (uses_mutable_cell(function.receiver))
                cf_die(line(p), "V: a mutable receiver must be a struct or an array");
            set_parameter_mutable(&function.mutable_params, 0);
        }
        function.params[count++] = function.borrow_receiver && record_type(function.receiver)
            ? typed_pointer_tag(function.receiver, 1, line(p)) : function.receiver;
        expect(p, ')', "')' after method receiver");
    }
    VToken name = token(p);
    bool operator = function.receiver && operator_method_name(name.kind);
    if (operator) v_advance(&p->lex);
    else if (function.receiver) name = expect_member_name(p, "a method name");
    else name = expect(p, V_NAME, "a function or method name");
    function.owner = static_method_owner(p, function.receiver != VT_VOID, &name);
    int replaced = generic ? -1 : find_qualified_function(p, module, name.text, function.receiver, function.owner);
    if (name.text.len >= CF_IDENT_SIZE || (replaced < 0 && g_cf.core_count == MAX_CORES))
        cf_die(name.line, "V: function or name limit exceeded");
    if (replaced >= 0 && !v_source_override(p->program->files[functions[replaced].file].path,
                                            p->program->files[p->file].path))
        cf_die(name.line, "V: duplicate function '%.*s'", CF_STR_FMT(name.text));
    if (generic && take(p, '[')) type_parameter_names(p);
    expect(p, '(', "'(' in function signature");
    if (kind(p) != ')') {
        do {
            uint8_t first = count;
            bool mutable = take(p, V_MUT);
            do {
                if (count == MAX_CALL_ARGS) cf_die(line(p), "V: too many parameters");
                names[++count] = expect(p, V_NAME, "a parameter name").text;
            } while (take(p, ','));
            VType type = parse_parameter_type(p, mutable, &function.variadic);
            if (function.variadic && count != first + 1)
                cf_die(line(p), "V: a variadic parameter must have one name");
            for (uint8_t i = first; i < count; i++) {
                function.params[i] = type;
                if (mutable) set_parameter_mutable(&function.mutable_params, i);
            }
        } while (take(p, ',') && kind(p) != ')');
    }
    expect(p, ')', "')' in function signature");
    VType result = parse_return_type(p);
    bool sized_receiver = vlib_string_receiver(function.receiver, module);
    bool sized_result = sized_receiver && underlying(result) == VT_STRING;
    uint8_t num_params = native_parameter_count(result, count + sized_receiver + sized_result, name.line);
    if (attrs.conditional && result != VT_VOID)
        cf_die(name.line, "V: conditional functions cannot return values");
    if (operator && (count != 2 || function.variadic || result == VT_VOID))
        cf_die(name.line, "V: a binary operator method requires one argument and a return value");
    if (operator && (name.kind == V_EQ || name.kind == '<') &&
        (result != VT_BOOL || function.params[1] != function.params[0] ||
         has_mutable_parameters(function.mutable_params) ||
         (function.borrow_receiver && !pointer_type(function.params[0]))))
        cf_die(name.line, "V: a comparison method requires two operands of the same type and returns bool");
    bool free_function = !function.receiver && !function.owner.len;
    bool is_main = module == 0 && free_function && cf_str_eq(name.text, CF_STR_LIT("main"));
    if (is_main && (count || result != VT_VOID)) cf_die(name.line, "V: main must have no parameters or return type");
    if (free_function && cf_str_eq(name.text, CF_STR_LIT("init")) && (count || result != VT_VOID))
        cf_die(name.line, "V: init must have no parameters or return type");
    if (export_name.len) check_export(export_name, name, &function, count, result, replaced);
    uint32_t id = replaced < 0 ? g_cf.core_count++ : (uint32_t)replaced;
    IPCore *core = &g_cf.cores[id];
    cf_reset_core(core);
    core->inline_hint = attrs.inline_hint;
    core->no_inline = attrs.no_inline;
    core->no_profile = attrs.no_profile;
    if (export_name.len) cf_str_terminate(core->name, export_name);
    else if (module == 0 && free_function && !generic) cf_str_terminate(core->name, name.text);
    else snprintf(core->name, sizeof(core->name), ".Lcf_v_%u_%u", module, id);
    core->is_static = !is_main && !export_name.len;
    uint8_t hidden = indirect_result(result);
    bool owns = owns_array_result(result);
    core->ret_type = abi_type(is_main ? VT_INT : hidden ? VT_VOID : result);
    core->num_params = num_params;
    core->param_offset = cf_reserve_param_types(core->num_params);
    if (hidden) g_cf.param_types[core->param_offset] = abi_type(result);
    for (uint8_t i = 0; i < count; i++) {
        VType type = function.params[i];
        if (parameter_is_mutable(function.mutable_params, i) && uses_mutable_cell(type)) type = VT_POINTER;
        g_cf.param_types[core->param_offset + hidden + i] = abi_type(type);
    }
    uint32_t extra = core->param_offset + hidden + count;
    if (sized_receiver) g_cf.param_types[extra++] = abi_type(VT_INT);
    if (sized_result) g_cf.param_types[extra++] = abi_type(VT_POINTER);
    if (owns) g_cf.param_types[extra] = abi_type(VT_POINTER);
    core->body_param_offset = cf_save_body_params(names + (hidden ? 0 : 1), core->num_params);
    if (is_main) g_cf.main_core_id = (int32_t)id;
    if (kind(p) != '{') cf_die(line(p), "V: expected a function body");
    function.name = name.text;
    function.body = p->lex;
    function.result = result;
    function.param_count = count;
    function.inactive = attrs.inactive;
    function.noreturn = attrs.noreturn;
    function.markused = attrs.markused;
    functions[id] = function;
    skip_block(&p->lex);
    return (uint16_t)id;
}

static bool builtin_c_condition(void *context, VLexer condition);

static int register_builtin_declaration(VParser *p, int file, VLexer declaration, bool foreign) {
    VLexer saved = p->lex;
    uint16_t saved_file = p->file, saved_bindings = p->bindings;
    const char *saved_path = g_cf.diagnostic_file;
    g_cf.diagnostic_file = p->program->files[file].path;
    p->lex = declaration;
    p->file = (uint16_t)file;
    p->bindings = 0;
    v_bind_builtin_imports(p->program, p->file, builtin_c_condition, p);
    VAttributes attrs = declaration_attributes(p);
    bool public = take(p, V_PUB);
    if (attrs.noalloc && !foreign) cf_die(line(p), "V: noalloc is currently supported on C declarations");
    int function = -1;
    if (foreign) register_foreign(p, true, attrs.noreturn);
    else if (kind(p) == V_STRUCT) register_record(p, public, attrs.params, attrs.noinit, attrs.heap, attrs.pack);
    else if (take(p, V_ENUM)) {
        bool declaring = p->declaring_records;
        p->declaring_records = true;
        register_enum(p, public, attrs.flag, declaration);
        p->declaring_records = declaring;
    }
    else function = register_function(p, public, attrs, 0);
    p->lex = saved;
    p->file = saved_file;
    p->bindings = saved_bindings;
    g_cf.diagnostic_file = saved_path;
    return function;
}

static int register_vlib_function(VParser *p, VType receiver, VToken name) {
    int function = find_function(p, V_BUILTIN_NAMESPACE, name.text, receiver);
    bool local = current_module(p) == V_BUILTIN_NAMESPACE;
    if (function >= 0) return local || functions[function].public ? function : -1;
    VLexer declaration;
    CfStr receiver_name = receiver ? cf_str_cstr(receiver == VT_USIZE ? "u64" : type_name(receiver)) : (CfStr){0};
    int file = v_find_builtin_function(p->program, name.text, receiver_name, local, &declaration);
    return file < 0 ? -1 : register_builtin_declaration(p, file, declaration, false);
}

static VRecord *register_vlib_record(VParser *p, VToken name) {
    VLexer declaration;
    int file = v_find_builtin_record(p->program, name.text, current_module(p) == V_BUILTIN_NAMESPACE, &declaration);
    if (file < 0) return NULL;
    register_builtin_declaration(p, file, declaration, false);
    return find_record(V_BUILTIN_NAMESPACE, name.text);
}

static VType register_vlib_enum(VParser *p, VToken name) {
    VLexer declaration;
    bool local = current_module(p) == V_BUILTIN_NAMESPACE;
    int file = v_find_builtin_enum(p->program, name.text, local, &declaration);
    if (file < 0) return VT_VOID;
    register_builtin_declaration(p, file, declaration, false);
    return find_alias(V_BUILTIN_NAMESPACE, name.text);
}

static bool builtin_c_condition(void *context, VLexer condition) {
    VParser *p = context;
    VLexer after = p->lex;
    p->lex = condition;
    bool selected = comptime_condition(p, 1);
    p->lex = after;
    return selected;
}

static VForeign *register_vlib_foreign(VParser *p, VToken symbol) {
    VLexer declaration;
    int file = v_find_builtin_c_function(p->program, symbol.text, builtin_c_condition, p, &declaration);
    if (file < 0) return NULL;
    register_builtin_declaration(p, file, declaration, true);
    return find_foreign(symbol.text);
}

static const VConstant *register_vlib_constant(VParser *p, VToken name, bool local) {
    VLexer declaration;
    int file = v_find_builtin_constant(p->program, name.text, local, &declaration);
    if (file < 0) return NULL;
    VLexer after = p->lex;
    uint16_t caller = p->file, bindings = p->bindings;
    const char *path = g_cf.diagnostic_file;
    VType integer = p->expected_integer;
    p->file = (uint16_t)file;
    p->lex = declaration;
    p->bindings = 0;
    p->expected_integer = VT_VOID;
    g_cf.diagnostic_file = p->program->files[file].path;
    v_bind_builtin_imports(p->program, p->file, builtin_c_condition, p);
    VAttributes attrs = declaration_attributes(p);
    bool public = take(p, V_PUB);
    expect(p, V_CONST, "a builtin constant declaration");
    size_t index = constants.count;
    p->declaring_records = true;
    register_constant(p, public, attrs.markused);
    p->declaring_records = false;
    resolve_constant(p, &constants.data[index]);
    const VConstant *value = &constants.data[index];
    if (runtime_constant(value))
        cf_die(declaration.token.line, "V: builtin constant '%.*s' requires a runtime initializer", CF_STR_FMT(name.text));
    p->lex = after;
    p->file = caller;
    p->bindings = bindings;
    p->expected_integer = integer;
    g_cf.diagnostic_file = path;
    return value;
}

static int parameter_index(const VTypeParams *params, CfStr name) {
    for (uint8_t i = 0; i < params->count; i++)
        if (cf_str_eq(params->names[i], name)) return i;
    return -1;
}

static void read_generic_receiver(VParser *p, VGenericFunction *generic) {
    take(p, V_MUT);
    expect(p, V_NAME, "a method receiver name");
    take(p, '&');
    if (kind(p) == '[' || (kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("map")) && peek(p) == '[')) {
        generic->collection_receiver = parse_type(p);
        if (method_module(generic->collection_receiver) != generic->module)
            cf_die(line(p), "V: method receiver must be a local type");
        expect(p, ')', "')' after method receiver");
        return;
    }
    generic->receiver = expect(p, V_NAME, "a method receiver type").text;
    if (take(p, '[')) {
        unsigned bracket_depth = 1, slot = 0;
        bool first_token = true;
        while (bracket_depth && kind(p)) {
            VToken arg = token(p);
            if (bracket_depth == 1 && first_token && arg.kind == V_NAME && isupper((unsigned char)arg.text.ptr[0]) &&
                (peek(p) == ',' || peek(p) == ']') && !builtin_type(arg) &&
                !find_alias(V_BUILTIN_NAMESPACE, arg.text) &&
                !find_alias(generic->module, arg.text) && !find_record(generic->module, arg.text) &&
                find_generic_record(generic->module, arg.text) < 0 &&
                v_find_import(&p->program->files[p->file], arg.text, true) < 0 &&
                parameter_index(&generic->type_params, arg.text) < 0) {
                if (slot >= V_MAX_TYPE_PARAMS) cf_die(arg.line, "V: too many generic receiver parameters");
                generic->receiver_slots[generic->type_params.count] = (uint8_t)slot;
                generic->type_params.names[generic->type_params.count++] = arg.text;
            }
            first_token = bracket_depth == 1 && arg.kind == ',';
            if (first_token) slot++;
            if (arg.kind == '[') bracket_depth++;
            if (arg.kind == ']') bracket_depth--;
            v_advance(&p->lex);
        }
        if (bracket_depth) cf_die(line(p), "V: unterminated generic receiver type");
    }
    generic->receiver_params = generic->type_params.count;
    expect(p, ')', "')' after method receiver");
}

static bool register_generic_function(VParser *p, bool public, VAttributes attrs) {
    VGenericFunction generic = {.declaration = p->lex, .attrs = attrs, .file = p->file,
                                .module = current_module(p), .public = public};
    expect(p, V_FN, "a function declaration");
    bool has_receiver = take(p, '(');
    if (has_receiver) read_generic_receiver(p, &generic);
    VToken name = token(p);
    if (has_receiver && operator_method_name(name.kind)) v_advance(&p->lex);
    else if (has_receiver) name = expect_member_name(p, "a method name");
    else name = expect(p, V_NAME, "a function or method name");
    generic.owner = static_method_owner(p, has_receiver, &name);
    generic.name = name.text;
    if (take(p, '[')) {
        VTypeParams explicit = type_parameter_names(p);
        for (uint8_t i = 0; i < explicit.count; i++) {
            CfStr param = explicit.names[i];
            int index = parameter_index(&generic.type_params, param);
            if (index < 0) {
                if (generic.type_params.count == V_MAX_TYPE_PARAMS) cf_die(name.line, "V: too many generic parameters");
                index = generic.type_params.count++;
                generic.type_params.names[index] = param;
            }
            generic.type_params.constraints[index] = explicit.constraints[i];
        }
    }
    if (!generic.type_params.count) {
        p->lex = generic.declaration;
        return false;
    }
    generic.parameters = p->lex;
    if (attrs.export_name.len || (!has_receiver && !generic.owner.len &&
        (cf_str_eq(name.text, CF_STR_LIT("main")) || cf_str_eq(name.text, CF_STR_LIT("init")))))
        cf_die(name.line, "V: entry points and C exports cannot be generic");
    size_t i = 0;
    for (; i < generic_functions.count; i++) {
        const VGenericFunction *other = &generic_functions.data[i];
        if (other->module == generic.module && cf_str_eq(other->name, generic.name) &&
            other->collection_receiver == generic.collection_receiver &&
            cf_str_eq(other->receiver, generic.receiver) && cf_str_eq(other->owner, generic.owner)) {
            if (!v_source_override(p->program->files[other->file].path, p->program->files[p->file].path))
                cf_die(name.line, "V: duplicate generic function '%.*s'", CF_STR_FMT(generic.name));
            break;
        }
    }
    if (i == generic_functions.count) {
        if (generic_functions.count == UINT16_MAX) cf_die(name.line, "V: too many generic functions");
        VGenericFunction *data = cf_vec_reserve(generic_functions.data, &generic_functions.capacity,
                                               i + 1, sizeof(*data));
        if (!data) cf_die(name.line, "V: cannot allocate generic functions");
        generic_functions.data = data;
        generic_functions.count++;
    }
    generic_functions.data[i] = generic;
    while (kind(p) && kind(p) != '{' && kind(p) != '}') v_advance(&p->lex);
    if (kind(p) != '{') cf_die(line(p), "V: expected a generic function body");
    skip_block(&p->lex);
    return true;
}

static VNumericOperand inference_expression(VParser *p, VLexer *argument, int min_prec, unsigned depth);
static VType inference_call_result(VParser *p, uint16_t module, VToken name, VType receiver,
                                   VLexer arguments, unsigned depth);

static VType inference_record_literal(VParser *p, uint16_t module, VToken name, VLexer *argument) {
    VType type = record_name_type(p, module, name);
    if (!type || !skip_group(argument, '{', '}')) return VT_VOID;
    return path_value_type(p, type, argument, true);
}

static VType inference_named_operand(VParser *p, VToken name, VLexer *argument, unsigned depth) {
    VType type = local_or_global_type(p, name);
    const VFile *scope = &p->program->files[p->file];
    int imported = v_find_import(scope, name.text, true);
    if (!type && argument->token.kind != '(' &&
        (argument->token.kind != '.' || v_find_import(scope, name.text, false) < 0)) {
        const VConstant *value = unqualified_constant(p, name, imported);
        if (value) type = value->type;
    }
    if (type) type = path_value_type(p, type, argument, true);
    if (!type && argument->token.kind == '{')
        return inference_record_literal(p, current_module(p), name, argument);
    if (argument->token.kind == '.') {
        v_advance(argument);
        VToken member = argument->token;
        v_advance(argument);
        int module;
        VType receiver = VT_VOID;
        if (type) {
            receiver = method_receiver_type(type);
            module = method_module(receiver);
        } else {
            module = v_find_import(scope, name.text, false);
        }
        if (!receiver && module >= 0 && argument->token.kind == '{')
            return inference_record_literal(p, (uint16_t)module, member, argument);
        if (argument->token.kind != '(') {
            const VConstant *value = receiver ? NULL : accessible_constant(p, module, member);
            return value ? path_value_type(p, value->type, argument, true) : VT_VOID;
        }
        VLexer args = *argument;
        if (!skip_group(argument, '(', ')') || module < 0) return VT_VOID;
        return inference_call_result(p, (uint16_t)module, member, receiver, args, depth + 1);
    }
    if (argument->token.kind == '(') {
        VLexer args = *argument;
        if (!skip_group(argument, '(', ')')) return VT_VOID;
        if (callback_type(type)) return callback_of(type)->result;
        if (type) return VT_VOID;
        uint16_t module = current_module(p);
        VType cast = call_cast_type(p, name, module);
        if (cast) return cast;
        VType result = inference_call_result(p, module, name, VT_VOID, args, depth + 1);
        if (!result && imported >= 0)
            result = inference_call_result(p, (uint16_t)imported, name, VT_VOID, args, depth + 1);
        return result;
    }
    return type;
}

static VNumericOperand inference_operand(VParser *p, VLexer *argument, unsigned depth) {
    VToken value = argument->token;
    v_advance(argument);
    switch (value.kind) {
    case '(': {
        VNumericOperand inner = inference_expression(p, argument, 1, depth + 1);
        if (argument->token.kind != ')') return (VNumericOperand){0};
        v_advance(argument);
        return inner;
    }
    case '&': case '*': case '!': case '-': case '~': {
        VNumericOperand inner = inference_expression(p, argument, 6, depth + 1);
        if (!inner.type) return inner;
        switch (value.kind) {
        case '&': return (VNumericOperand){.type = typed_pointer_tag(inner.type, 1, value.line)};
        case '*': return (VNumericOperand){.type = single_pointer_target(inner.type)};
        case '!': return (VNumericOperand){.type = VT_BOOL};
        case '-': if (inner.constant && inner.type == VT_INT) inner.integer = -inner.integer; break;
        default: inner.constant = false; break;
        }
        inner.type = numeric_base(inner.type);
        return inner;
    }
    case V_NAME: return (VNumericOperand){.type = inference_named_operand(p, value, argument, depth)};
    case V_INTEGER: {
        int64_t integer = signed_integer_literal(value, false, VT_USIZE);
        return (VNumericOperand){VT_INT, (uint64_t)integer <= INT32_MAX, integer};
    }
    case V_FLOAT: return (VNumericOperand){VT_F64, true, 0};
    case V_TRUE: case V_FALSE: return (VNumericOperand){.type = VT_BOOL};
    case V_RUNE: return (VNumericOperand){.type = VT_RUNE};
    case V_STRING: case V_INTERPOLATED_STRING: case V_RAWSTRING:
        return (VNumericOperand){.type = path_value_type(p, VT_STRING, argument, true)};
    default: return (VNumericOperand){0};
    }
}

static VNumericOperand inference_expression(VParser *p, VLexer *argument, int min_prec, unsigned depth) {
    if (depth >= V_MAX_DEPTH) return (VNumericOperand){0};
    VNumericOperand lhs = inference_operand(p, argument, depth);
    for (int prec; (prec = precedence(argument->token.kind)) >= min_prec;) {
        int op = argument->token.kind;
        if (op == V_ARROW || op == V_IS || op == V_NOT_IS) return (VNumericOperand){0};
        v_advance(argument);
        VNumericOperand rhs = inference_expression(p, argument, prec + 1, depth + 1);
        if (!lhs.type || !rhs.type) return (VNumericOperand){0};
        if (prec <= 3) {
            lhs = (VNumericOperand){.type = VT_BOOL};
            continue;
        }
        lhs.type = numeric_base(lhs.type);
        rhs.type = numeric_base(rhs.type);
        VType type = VT_VOID;
        if (op == '+' && lhs.type == VT_STRING && rhs.type == VT_STRING) type = VT_STRING;
        else if ((op == '+' || op == '-') && scalar_pointer_target(lhs.type)) type = lhs.type;
        else if (lhs.type == array_flags_type ||
                 ((op == V_SHL || op == V_SHR || op == V_USHR) && integer_width(lhs.type)))
            type = lhs.type;
        else if ((integer_width(lhs.type) || floating(lhs.type)) &&
                 (integer_width(rhs.type) || floating(rhs.type))) type = common_numeric_type(lhs, rhs);
        lhs = (VNumericOperand){.type = type};
    }
    return lhs;
}

static VNumericOperand infer_argument(VParser *p, VLexer argument, unsigned depth) {
    VNumericOperand value = inference_expression(p, &argument, 1, depth);
    return argument.token.kind == ',' || argument.token.kind == ')' ? value : (VNumericOperand){0};
}

static bool infer_call_bindings(VParser *p, const VGenericFunction *generic, VLexer argument,
                               VTypeBindings *bindings, unsigned depth) {
    VType literal_types[V_MAX_TYPE_PARAMS] = {0};
    VLexer parameter = generic->parameters;
    v_advance(&parameter);
    while (parameter.token.kind && parameter.token.kind != ')' && argument.token.kind && argument.token.kind != ')') {
        if (parameter.token.kind == V_MUT) v_advance(&parameter);
        unsigned count = 1;
        v_advance(&parameter); /* Parameter name. */
        while (parameter.token.kind == ',') {
            v_advance(&parameter);
            v_advance(&parameter);
            count++;
        }
        bool option = parameter.token.kind == '?';
        if (option) v_advance(&parameter);
        bool reference = parameter.token.kind == '&';
        if (reference) v_advance(&parameter);
        bool map = parameter.token.kind == V_NAME && cf_str_eq(parameter.token.text, CF_STR_LIT("map"));
        int key_index = -1;
        if (map) {
            VLexer parts = parameter;
            v_advance(&parts);
            if (parts.token.kind == '[') {
                v_advance(&parts);
                VToken key = parts.token;
                if (key.kind == V_NAME) {
                    v_advance(&parts);
                    if (parts.token.kind == ']') {
                        v_advance(&parts);
                        key_index = parameter_index(&bindings->params, key.text);
                        parameter = parts;
                    }
                }
            }
        }
        unsigned arrays = 0;
        while (parameter.token.kind == '[') {
            VLexer after = parameter;
            v_advance(&after);
            if (after.token.kind != ']') break;
            v_advance(&after);
            parameter = after;
            arrays++;
        }
        int index = parameter.token.kind == V_NAME ? parameter_index(&bindings->params, parameter.token.text) : -1;
        v_advance(&parameter);
        if (parameter.token.kind != ',' && parameter.token.kind != ')') index = -1;
        while (parameter.token.kind && parameter.token.kind != ',' && parameter.token.kind != ')') {
            if (parameter.token.kind == '[') skip_group(&parameter, '[', ']');
            else if (parameter.token.kind == '(') skip_group(&parameter, '(', ')');
            else v_advance(&parameter);
        }
        for (unsigned i = 0; i < count; i++) {
            if (argument.token.kind == V_MUT) v_advance(&argument);
            bool infer_value = index >= generic->receiver_params && !bindings->types[index];
            bool infer_key = key_index >= generic->receiver_params && !bindings->types[key_index];
            if (infer_value || infer_key) {
                VNumericOperand actual = infer_argument(p, argument, depth);
                if (option)
                    actual.type = option_type(actual.type) ? record_of(actual.type)->fields[0].type : VT_VOID;
                if (reference) actual.type = single_pointer_target(actual.type);
                if (map) {
                    const VRecord *record = map_type(actual.type) ? record_of(actual.type) : NULL;
                    if (infer_key && record) bindings->types[key_index] = array_of(record->fields[0].type).element;
                    actual.type = record ? array_of(record->fields[1].type).element : VT_VOID;
                }
                for (unsigned level = 0; level < arrays; level++)
                    actual.type = array_type(actual.type) ? array_of(actual.type).element : VT_VOID;
                if (infer_value && !option && !reference && !arrays && !map && actual.constant &&
                    (actual.type == VT_INT || actual.type == VT_F64)) {
                    if (!literal_types[index] || actual.type == VT_F64) literal_types[index] = actual.type;
                } else if (infer_value && !bindings->types[index]) {
                    bindings->types[index] = actual.type;
                }
            }
            while (argument.token.kind && argument.token.kind != ',' && argument.token.kind != ')') {
                if (argument.token.kind == '[') skip_group(&argument, '[', ']');
                else if (argument.token.kind == '(') skip_group(&argument, '(', ')');
                else if (argument.token.kind == '{') skip_group(&argument, '{', '}');
                else v_advance(&argument);
            }
            if (argument.token.kind != ',') break;
            v_advance(&argument);
        }
        if (parameter.token.kind != ',') break;
        v_advance(&parameter);
    }
    for (uint8_t i = generic->receiver_params; i < bindings->params.count; i++) {
        if (!bindings->types[i]) bindings->types[i] = literal_types[i];
        if (!bindings->types[i]) return false;
    }
    return true;
}

static int find_generic_function(uint16_t module, CfStr name, VType receiver, CfStr owner) {
    CfStr receiver_name = {0};
    const VRecord *record = record_type(receiver) ? record_of(receiver) : NULL;
    VType collection = VT_VOID;
    if (alias_type(receiver)) receiver_name = cf_str_cstr(alias_of(receiver)->name);
    else if (array_type(receiver) || map_type(receiver)) collection = receiver;
    else if (record) receiver_name = record->generic
        ? generic_records.data[record->generic - 1].name : cf_str_cstr(record->name);
    for (size_t index = 0; index < generic_functions.count; index++) {
        const VGenericFunction *candidate = &generic_functions.data[index];
        if (candidate->module == module && cf_str_eq(candidate->name, name) &&
            candidate->collection_receiver == collection &&
            cf_str_eq(candidate->receiver, receiver_name) && cf_str_eq(candidate->owner, owner)) return (int)index;
    }
    return -1;
}

static VType inference_call_result(VParser *p, uint16_t module, VToken name, VType receiver,
                                   VLexer arguments, unsigned depth) {
    int function = find_function(p, module, name.text, receiver);
    if (function >= 0) return functions[function].result;
    if (depth >= V_MAX_DEPTH) return VT_VOID;
    int id = find_generic_function(module, name.text, receiver, (CfStr){0});
    if (id < 0) return VT_VOID;
    const VGenericFunction *generic = &generic_functions.data[id];
    if (!generic->public && module != current_module(p)) return VT_VOID;
    VLexer result = generic->parameters;
    if (!skip_group(&result, '(', ')') || result.token.kind != V_NAME) return VT_VOID;
    VToken return_type = result.token;
    v_advance(&result);
    if (result.token.kind != '{') return VT_VOID;
    VTypeBindings bindings = {.params = generic->type_params};
    int index = parameter_index(&bindings.params, return_type.text);
    if (index < 0) return builtin_type(return_type);
    if (generic->receiver_params) {
        const VRecord *record = record_type(receiver) ? record_of(receiver) : NULL;
        if (!record || !record->bindings) return VT_VOID;
        for (uint8_t i = 0; i < generic->receiver_params; i++)
            bindings.types[i] = type_bindings.data[record->bindings - 1].types[generic->receiver_slots[i]];
    }
    v_advance(&arguments);
    return infer_call_bindings(p, generic, arguments, &bindings, depth) ? bindings.types[index] : VT_VOID;
}

static int specialize_qualified_function(VParser *p, uint16_t module, VToken name, VType receiver,
                                         CfStr owner, bool explicit_types) {
    int index = find_generic_function(module, name.text, receiver, owner);
    if (index < 0) return -1;
    const VRecord *record = record_type(receiver) ? record_of(receiver) : NULL;
    const VGenericFunction *generic = &generic_functions.data[index];
    if (!generic->public && module != current_module(p))
        cf_die(name.line, "V: generic function '%.*s' is private", CF_STR_FMT(name.text));
    if (generic->receiver_params && (!record || !record->bindings))
        cf_die(name.line, "V: generic method requires a specialized receiver");
    VTypeBindings bindings = {.params = generic->type_params};
    for (uint8_t i = 0; i < generic->receiver_params; i++)
        bindings.types[i] = type_bindings.data[record->bindings - 1].types[generic->receiver_slots[i]];
    if (explicit_types) {
        parse_type_arguments(p, &bindings, generic->receiver_params);
    } else if (generic->receiver_params < bindings.params.count) {
        VLexer argument = p->lex;
        if (owner.len && argument.token.kind == '(') v_advance(&argument);
        if (!infer_call_bindings(p, generic, argument, &bindings, 0))
            cf_die(name.line, "V: generic function '%.*s' requires type arguments", CF_STR_FMT(name.text));
    }
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const VFunction *function = &functions[i];
        if (function->generic == index + 1 && function->receiver == receiver &&
            !memcmp(type_bindings.data[function->bindings - 1].types, bindings.types,
                    bindings.params.count * sizeof(*bindings.types))) return (int)i;
    }
    VLexer after = p->lex;
    uint16_t file = p->file, caller_bindings = p->bindings;
    const char *path = g_cf.diagnostic_file;
    uint16_t binding_id = save_type_bindings(&bindings, name.line);
    check_type_constraints(p, &bindings, generic->file, binding_id, name.line);
    p->bindings = binding_id;
    p->lex = generic->declaration;
    p->file = generic->file;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    uint16_t id = register_function(p, generic->public, generic->attrs, (uint16_t)(index + 1));
    if (functions[id].receiver != receiver)
        cf_die(name.line, "V: generic receiver does not match the method declaration");
    p->lex = after;
    p->file = file;
    p->bindings = caller_bindings;
    g_cf.diagnostic_file = path;
    return id;
}

#include "directives.inc"

static VType global_array_type(VParser *p, int at) {
    expect(p, '[', "'[' in global array length");
    uint32_t length = fixed_array_length(p);
    expect(p, ']', "']' after global array length");
    VType element = parse_type(p);
    if (element != VT_USIZE && element != VT_I64 && element != VT_F64 && element != VT_POINTER)
        cf_die(at, "V: global arrays currently require word-sized scalar elements");
    expect(p, '{', "'{' after global array type");
    expect(p, '}', "'}' for a zero-initialized global array");
    return array_tag(element, length, at);
}

static VToken cinit_name(VParser *p, const char *what) {
    VToken prefix = expect(p, V_NAME, "'C' in a C initializer");
    if (!cf_str_eq(prefix.text, CF_STR_LIT("C")))
        cf_die(prefix.line, "V: expected a C-qualified %s", what);
    expect(p, '.', "'.' after C");
    VToken name = expect(p, V_NAME, what);
    if (!c_symbol(name.text)) cf_die(name.line, "V: invalid C identifier");
    return name;
}

static void register_global(VParser *p, bool cinit) {
    VToken name = expect(p, V_NAME, "a global variable name");
    VGlobal global = {.name = name.text, .line = name.line, .file = p->file, .module = current_module(p)};
    if (cinit) {
        global.c_type = cinit_name(p, "type name");
        expect(p, '=', "'=' in a C-initialized global");
        global.c_initializer = cinit_name(p, "initializer name");
        if (!p->declaring_records) global.type = pointer_tag(global.c_type, 1, true, VT_VOID);
    } else {
        bool typed = line(p) == name.line && type_starts(kind(p));
        if (typed) {
            if (p->declaring_records) skip_alias_target(p);
            else global.type = parse_type(p);
        }
        if (take(p, '=')) {
            if (kind(p) == '[' && peek(p) == ']') {
                if (p->declaring_records) {
                    skip_alias_target(p);
                } else {
                    VType type = parse_type(p);
                    if (!array_type(type) || array_of(type).length || (typed && underlying(global.type) != type))
                        cf_die(name.line, "V: global array initializer must match the declared type");
                    if (!typed) global.type = type;
                }
                expect(p, '{', "'{' after global array type");
                expect(p, '}', "'}' for an empty global array");
            } else if (!typed && kind(p) == '[') {
                global.type = global_array_type(p, name.line);
            } else if (!typed && kind(p) == '?') {
                if (p->declaring_records) skip_alias_target(p);
                else global.type = parse_type(p);
                expect(p, '(', "'(' in global option initializer");
                VToken none = expect(p, V_NAME, "none as a global option initializer");
                if (!cf_str_eq(none.text, CF_STR_LIT("none")))
                    cf_die(none.line, "V: expected none as a global option initializer");
                expect(p, ')', "')' after none");
                global.initial.type = VT_NONE;
            } else if (typed && kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("none"))) {
                v_advance(&p->lex);
                global.initial.type = VT_NONE;
            } else if (kind(p) == V_NAME && peek(p) == '(' && !constant_cast_type(token(p))) {
                global.initializer = expect(p, V_NAME, "a global initializer");
                expect(p, '(', "'(' after global initializer name");
                expect(p, ')', "')' after a parameterless global initializer");
            } else {
                global.initial = parse_static_value(p, name.text);
            }
        } else if (!typed) {
            cf_die(name.line, "V: a global needs a type or an initializer");
        }
    }
    if (p->declaring_records) return;
    if (find_global(global.module, name.text))
        cf_die(name.line, "V: duplicate global '%.*s'", CF_STR_FMT(name.text));
    VGlobal *data = cf_vec_reserve(globals.data, &globals.capacity, globals.count + 1, sizeof(*data));
    if (!data) cf_die(name.line, "V: cannot allocate global variables");
    globals.data = data;
    data[globals.count++] = global;
}

static void register_declarations(VParser *p) {
    while (kind(p) && kind(p) != '}') {
        if (kind(p) == V_IMPORT) {
            v_skip_imports(&p->lex);
            continue;
        }
        if (take(p, V_CT_IF)) {
            comptime_control(p, NULL, true);
            continue;
        }
        if (kind(p) == '#') {
            register_directive(p);
            continue;
        }
        VLexer attributes = p->lex;
        VAttributes attrs = declaration_attributes(p);
        bool public = take(p, V_PUB);
        bool foreign = foreign_declaration(p->lex);
        bool foreign_record = foreign_record_declaration(p->lex);
        bool global = kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("__global"));
        if (attrs.params && kind(p) != V_STRUCT)
            cf_die(line(p), "V: params attribute requires a struct");
        if (attrs.noinit && kind(p) != V_STRUCT)
            cf_die(line(p), "V: noinit attribute requires a struct");
        if (attrs.pack && kind(p) != V_STRUCT && kind(p) != V_UNION)
            cf_die(line(p), "V: pack attribute requires a struct or union");
        if (attrs.heap && kind(p) != V_STRUCT)
            cf_die(line(p), "V: heap attribute requires a struct");
        if (attrs.flag && kind(p) != V_ENUM)
            cf_die(line(p), "V: flag attribute requires an enum");
        if (attrs.json_as_number && kind(p) != V_ENUM)
            cf_die(line(p), "V: json_as_number attribute requires an enum");
        if (attrs.c_typedef && !foreign_record)
            cf_die(line(p), "V: typedef attribute requires a foreign C struct");
        if (attrs.cinit && !global)
            cf_die(line(p), "V: cinit attribute requires a global variable");
        if (attrs.markused && kind(p) != V_CONST && kind(p) != V_STRUCT && kind(p) != V_FN && kind(p) != V_TYPE)
            cf_die(line(p), "V: markused requires a constant, struct, type, or function declaration");
        if (attrs.c_extern && !foreign)
            cf_die(line(p), "V: c_extern is currently supported on C functions");
        if (attrs.noalloc && !foreign)
            cf_die(line(p), "V: noalloc is currently supported on C declarations");
        if (attrs.noreturn && kind(p) != V_FN)
            cf_die(line(p), "V: noreturn attribute requires a function");
        if (attrs.trusted && kind(p) != V_FN)
            cf_die(line(p), "V: trusted attribute requires a function");
        if ((foreign || kind(p) != V_FN) &&
            (attrs.export_name.len || attrs.inline_hint || attrs.no_inline || attrs.direct_array_access ||
             attrs.unsafe_call || attrs.manualfree || attrs.no_profile || attrs.no_trace ||
             attrs.conditional || attrs.ignore_overflow || (kind(p) != V_INTERFACE && kind(p) != V_ENUM &&
             kind(p) != V_STRUCT &&
             (attrs.deprecated.present || attrs.deprecated.deadline.len))))
            cf_die(line(p), "V: function attributes require a V function");
        if (foreign) register_foreign(p, attrs.c_extern, attrs.noreturn);
        else if (foreign_record) register_foreign_record(p, attrs.c_typedef);
        else if (take(p, V_TYPE)) register_alias(p, public);
        else if (take(p, V_ENUM)) register_enum(p, public, attrs.flag, attributes);
        else if (take(p, V_INTERFACE)) register_interface(p, public);
        else if (take(p, V_CONST)) register_constant(p, public, attrs.markused);
        else if (global) {
            v_advance(&p->lex);
            if (take(p, '(')) {
                while (!take(p, ')')) register_global(p, attrs.cinit);
            } else {
                register_global(p, attrs.cinit);
            }
        }
        else if ((kind(p) == V_STRUCT || kind(p) == V_UNION) && p->declaring_records)
            register_record(p, public, attrs.params, attrs.noinit, attrs.heap, attrs.pack);
        else if (kind(p) == V_FN && !p->declaring_records) {
            if (!register_generic_function(p, public, attrs)) register_function(p, public, attrs, 0);
        }
        else if (kind(p) == V_STRUCT || kind(p) == V_UNION || kind(p) == V_FN) {
            while (kind(p) && kind(p) != '{' && kind(p) != '}') v_advance(&p->lex);
            if (kind(p) != '{') cf_die(line(p), "V: expected a declaration body");
            skip_block(&p->lex);
        } else {
            cf_die(line(p), "V: expected a function, type, or constant declaration");
        }
    }
}

static uint16_t register_function_literal(VParser *p, int at) {
    uint32_t capture_start = (uint32_t)closure_captures.count;
    uint32_t capture_size = read_closure_captures(p, capture_start);
    uint16_t capture_count = (uint16_t)(closure_captures.count - capture_start);
    CfStr names[MAX_CALL_ARGS + 1] = {0};
    VCallback signature = parse_callback_signature(p, names + 1, false);
    if (kind(p) != '{') cf_die(line(p), "V: expected a callback body");
    if (g_cf.core_count == MAX_CORES) cf_die(at, "V: too many functions");
    uint32_t id = g_cf.core_count++;
    IPCore *core = &g_cf.cores[id];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), ".Lcf_v_lambda_%u", id);
    core->is_static = true;
    uint8_t hidden = indirect_result(signature.result);
    bool owns = owns_array_result(signature.result);
    core->ret_type = abi_type(hidden ? VT_VOID : signature.result);
    unsigned native_count = signature.count + hidden + owns + (capture_count != 0);
    if (native_count > MAX_CALL_ARGS) cf_die(at, "V: too many closure parameters");
    core->num_params = (uint8_t)native_count;
    core->param_offset = cf_reserve_param_types(core->num_params);
    if (hidden) g_cf.param_types[core->param_offset] = abi_type(signature.result);
    for (uint8_t i = 0; i < signature.count; i++) {
        VType type = signature.params[i];
        if (parameter_is_mutable(signature.mutable_params, i) && uses_mutable_cell(type)) type = VT_POINTER;
        g_cf.param_types[core->param_offset + hidden + i] = abi_type(type);
    }
    if (owns) g_cf.param_types[core->param_offset + hidden + signature.count] = abi_type(VT_POINTER);
    if (capture_count) g_cf.param_types[core->param_offset + native_count - 1] = abi_type(VT_POINTER);
    core->body_param_offset = cf_save_body_params(names + (hidden ? 0 : 1), core->num_params);
    VFunction *function = &functions[id];
    *function = (VFunction){.name = cf_str_cstr(core->name), .body = p->lex, .file = p->file,
                            .result = signature.result, .param_count = signature.count,
                            .capture_start = capture_start, .capture_size = capture_size,
                            .capture_count = capture_count,
                            .mutable_params = signature.mutable_params, .variadic = signature.variadic,
                            .bindings = p->bindings};
    memcpy(function->params, signature.params, signature.count * sizeof(*signature.params));
    skip_block(&p->lex);
    return (uint16_t)id;
}

static VValue parse_function_literal(VParser *p, int at) {
    uint16_t id = register_function_literal(p, at);
    VValue code = function_reference(p, id, (VToken){functions[id].name, V_FN, at});
    return capture_closure(p, &functions[id], code, at);
}
