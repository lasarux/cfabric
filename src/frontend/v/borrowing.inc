static CfStr function_parameter_name(const VFunction *function, unsigned parameter) {
    const IPCore *core = &g_cf.cores[function - functions];
    return g_cf.body_params[core->body_param_offset + indirect_result(function->result) + parameter].name;
}

static bool uses_record_fields(VLexer path) {
    if (path.token.kind != '.') return false;
    while (path.token.kind == '.' || path.token.kind == '[') {
        if (path.token.kind == '[') {
            if (!skip_group(&path, '[', ']')) return false;
            continue;
        }
        v_advance(&path);
        VToken field = path.token;
        if (field.kind != V_NAME || cf_str_eq(field.text, CF_STR_LIT("data")) ||
            cf_str_eq(field.text, CF_STR_LIT("str"))) return false;
        v_advance(&path);
    }
    return path.token.kind != '(';
}

/* Prove a short borrow only for plain field reads and forwarding to
 * another known method on the same receiver. Everything else may escape. */
static bool short_record_borrow(VParser *p, const VFunction *function, unsigned parameter, unsigned depth) {
    if (!function || parameter >= function->param_count || depth == 16 ||
        function->unsafe_call || parameter_is_mutable(function->mutable_params, parameter) ||
        !record_type(single_pointer_target(function->params[parameter]))) return false;
    CfStr name = function_parameter_name(function, parameter);
    CfStr receiver = function->receiver ? function_parameter_name(function, 0) : (CfStr){0};
    bool forwards = false, shadows_receiver = false;
    VToken previous[4] = {0};
    VLexer body = function->body;
    unsigned braces = 0;
    do {
        VToken token = body.token;
        v_advance(&body);
        if (token.kind == '{') braces++;
        if (token.kind == '}') braces--;
        if (token.kind == V_UNSAFE || token.kind == V_INTERPOLATED_STRING) return false;
        if (token.kind == V_NAME && receiver.len && cf_str_eq(token.text, receiver) && body.token.kind != '.')
            shadows_receiver = true;
        if (token.kind == V_NAME && cf_str_eq(token.text, name)) {
            if (previous[0].kind == '&' || previous[0].kind == V_MUT) return false;
            if (!uses_record_fields(body)) {
                if (!receiver.len || previous[0].kind != '(' || previous[1].kind != V_NAME ||
                    previous[2].kind != '.' || !cf_str_eq(previous[3].text, receiver) ||
                    (body.token.kind != ',' && body.token.kind != ')')) return false;
                int module = method_module(function->receiver);
                int callee = module < 0 ? -1 : find_function(p, (uint16_t)module, previous[1].text, function->receiver);
                if (callee < 0 || !short_record_borrow(p, &functions[callee], 1, depth + 1)) return false;
                forwards = true;
            }
        }
        previous[3] = previous[2];
        previous[2] = previous[1];
        previous[1] = previous[0];
        previous[0] = token;
    } while (braces && body.token.kind);
    return !forwards || !shadows_receiver;
}
