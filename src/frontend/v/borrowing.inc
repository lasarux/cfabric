static CfStr function_parameter_name(const VFunction *function, unsigned parameter) {
    const IPCore *core = &g_cf.cores[function - functions];
    return g_cf.body_params[core->body_param_offset + indirect_result(function->result) + parameter].name;
}

static bool uses_record_fields(VLexer path, VType type) {
    if (path.token.kind != '.') return false;
    while (path.token.kind == '.' || path.token.kind == '[') {
        if (path.token.kind == '[') {
            if (!skip_group(&path, '[', ']')) return false;
            if (array_type(type)) type = array_of(type).element;
            else if (type != VT_STRING) type = VT_VOID;
            continue;
        }
        v_advance(&path);
        VToken field = path.token;
        if (field.kind != V_NAME || cf_str_eq(field.text, CF_STR_LIT("data")) ||
            cf_str_eq(field.text, CF_STR_LIT("str"))) return false;
        v_advance(&path);
        if (path.token.kind == '(') return type == VT_STRING;
        type = method_receiver_type(type);
        VField selected;
        type = record_type(type) && select_field(record_of(type), field, &selected) ? selected.type : VT_VOID;
    }
    return path.token.kind != '(';
}

typedef struct {
    VToken method, receiver;
    unsigned parameter, braces, brackets;
} VBorrowCall;

static bool unshadowed_call_name(VLexer body, CfStr name, int following) {
    unsigned braces = 0;
    do {
        VToken token = body.token;
        v_advance(&body);
        if (token.kind == '{') braces++;
        if (token.kind == '}') braces--;
        if (token.kind == V_NAME && cf_str_eq(token.text, name) && body.token.kind != following)
            return false;
    } while (braces && body.token.kind);
    return true;
}

static int borrow_callee(VParser *p, const VFunction *function, VBorrowCall call) {
    if (call.method.kind != V_NAME) return -1;
    if (call.receiver.kind) {
        if (!unshadowed_call_name(function->body, call.receiver.text, '.')) return -1;
        for (uint8_t i = 0; i < function->param_count; i++) {
            if (!cf_str_eq(call.receiver.text, function_parameter_name(function, i))) continue;
            VType receiver = i == 0 && function->receiver ? function->receiver : method_receiver_type(function->params[i]);
            int module = method_module(receiver);
            return module < 0 ? -1 : find_function(p, (uint16_t)module, call.method.text, receiver);
        }
        return -1;
    }
    if (!unshadowed_call_name(function->body, call.method.text, '(')) return -1;
    uint16_t module = p->program->files[function->file].module;
    return find_function(p, module, call.method.text, VT_VOID);
}

static int borrow_receiver_method(VParser *p, VType type, VLexer path) {
    if (path.token.kind != '.') return -1;
    v_advance(&path);
    VToken method = path.token;
    v_advance(&path);
    if (method.kind != V_NAME || path.token.kind != '(') return -1;
    VType receiver = single_pointer_target(type);
    int module = method_module(receiver);
    return module < 0 ? -1 : find_function(p, (uint16_t)module, method.text, receiver);
}

static bool interpolation_mentions(CfStr text, CfStr name) {
    if (text.len < name.len) return false;
    for (size_t i = 0; i <= text.len - name.len; i++)
        if (!memcmp(text.ptr + i, name.ptr, name.len)) return true;
    return false;
}

typedef struct VBorrowPath {
    const VFunction *function;
    const struct VBorrowPath *previous;
    unsigned parameter, depth;
} VBorrowPath;

/* Treat only field reads and forwarding to proven direct calls as short borrows. */
static bool short_record_borrow(VParser *p, const VFunction *function, unsigned parameter,
                                const VBorrowPath *path) {
    if (!function || parameter >= function->param_count || function->unsafe_call) return false;
    for (const VBorrowPath *entry = path; entry; entry = entry->previous)
        if (entry->function == function && entry->parameter == parameter) return true;
    unsigned depth = path ? path->depth + 1 : 0;
    if (depth == 16) return false;
    VBorrowPath current = {.function = function, .previous = path, .parameter = parameter, .depth = depth};
    bool mutable = parameter_is_mutable(function->mutable_params, parameter);
    bool interface = mutable && interface_type(function->params[parameter]);
    VType target = single_pointer_target(function->params[parameter]);
    if (!interface && (mutable || !record_type(target))) return false;
    CfStr name = function_parameter_name(function, parameter);
    VToken previous[4] = {0};
    VBorrowCall calls[V_MAX_DEPTH];
    VLexer body = function->body;
    unsigned braces = 0, brackets = 0, parens = 0;
    do {
        VToken token = body.token;
        v_advance(&body);
        if (token.kind == '{') braces++;
        if (token.kind == '}') braces--;
        if (token.kind == '[') brackets++;
        if (token.kind == ']') brackets--;
        if (token.kind == '(') {
            if (parens == V_MAX_DEPTH) return false;
            VToken receiver = previous[1].kind == '.' ? previous[2] : (VToken){0};
            calls[parens++] = (VBorrowCall){.method = previous[0], .receiver = receiver,
                                          .braces = braces, .brackets = brackets};
        }
        if (token.kind == ')' && parens) parens--;
        VBorrowCall *call = parens ? &calls[parens - 1] : NULL;
        bool argument = call && call->braces == braces && call->brackets == brackets;
        if (token.kind == ',' && argument) call->parameter++;
        if (token.kind == V_UNSAFE ||
            (token.kind == V_INTERPOLATED_STRING && interpolation_mentions(token.text, name))) return false;
        if (token.kind == V_NAME && cf_str_eq(token.text, name)) {
            int before = previous[0].kind;
            if (before == '&' || (!interface && before == V_MUT)) return false;
            bool direct_method = false;
            if (interface && body.token.kind == '.') {
                VLexer member = body;
                v_advance(&member);
                int index = field_index(record_of(function->params[parameter]), member.token.text);
                v_advance(&member);
                direct_method = index >= 0 && member.token.kind == '(';
            }
            if (!direct_method && (interface || !uses_record_fields(body, target))) {
                int callee = interface ? -1 : borrow_receiver_method(p, function->params[parameter], body);
                unsigned index = 0;
                int separator = interface && before == V_MUT ? previous[1].kind : before;
                if (callee < 0 && argument && (separator == '(' || separator == ',') &&
                    (body.token.kind == ',' || body.token.kind == ')')) {
                    callee = borrow_callee(p, function, *call);
                    index = call->parameter + !!call->receiver.kind;
                }
                if (callee < 0 || !short_record_borrow(p, &functions[callee], index, &current)) return false;
            }
        }
        previous[2] = previous[1];
        previous[1] = previous[0];
        previous[0] = token;
    } while (braces && body.token.kind);
    return true;
}

static bool borrow_comparison(int token) {
    return token == V_EQ || token == V_NE || token == '<' || token == '>' || token == V_LE || token == V_GE;
}

/* A comparison uses a string reference only for the duration of the call. */
static bool short_string_borrow(const VFunction *function, unsigned parameter) {
    if (!function || function->unsafe_call) return false;
    CfStr name = function_parameter_name(function, parameter);
    VLexer body = function->body;
    int previous = 0;
    unsigned braces = 0;
    do {
        VToken token = body.token;
        v_advance(&body);
        if (token.kind == '{') braces++;
        if (token.kind == '}') braces--;
        if (token.kind == V_UNSAFE || token.kind == V_INTERPOLATED_STRING) return false;
        if (token.kind == V_NAME && cf_str_eq(token.text, name)) {
            int next = body.token.kind;
            bool left = borrow_comparison(next) && previous != '&' && previous != V_MUT;
            bool boundary = next == '{' || next == '}' || next == ',' || next == ')' || next == ']' ||
                            next == ';' || next == V_AND || next == V_OR;
            bool right = borrow_comparison(previous) && boundary;
            if (!left && !right) return false;
        }
        previous = token.kind;
    } while (braces && body.token.kind);
    return true;
}
