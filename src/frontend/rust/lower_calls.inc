/* Declare every signature before emitting bodies. Split pair arguments into
 * scalar ABI slots. A hidden first argument points at caller-owned storage
 * for multiword results, including recursive calls. */
static bool indirect_result(Lower *l, Type t) { return pair(t) || record(l, t); }

static void declare_function(Lower *l, const RsFn *fn, const char *path) {
    unsigned id = g_cf.core_count++;
    IPCore *c = &g_cf.cores[id];
    cf_reset_core(c);
    if (fn->name_len >= sizeof(c->name))
        cf_micro_diag_error_at(fn->span.line, fn->span.col, "function name too long");
    memcpy(c->name, fn->name, fn->name_len);
    for (unsigned i = 0; i < id; i++)
        if (!strcmp(c->name, g_cf.cores[i].name))
            cf_micro_diag_error_at(fn->span.line, fn->span.col, "duplicate function '%s'", c->name);
    cf_core_origin(c, path, fn->span.line, "%s", c->name);
    bool main = !strcmp(c->name, "main");
    if (main) g_cf.main_core_id = id;
    Type ret = type(fn->ret_type, fn->ret_struct_id);
    bool hidden = indirect_result(l, ret);
    if (main && hidden) cf_micro_diag_error_at(fn->span.line, fn->span.col, "invalid main return type");
    if (main) ret = scalar(RS_TY_I32);
    if (hidden) ret = scalar(RS_TY_VOID);
    c->ret_type = abi_type(ret);
    c->is_defined = true;
    c->hls_ret_bits = width(ret);
    c->hls_ret_unsigned = uns(ret);
    for (const RsAttr *a = fn->attrs; a; a = a->next) {
        if (a->kind == RS_ATTR_HW) c->hls_kernel = 1;
        if (a->kind == RS_ATTR_STREAM) c->hls_stream = 1;
        if (a->kind == RS_ATTR_PIPELINE) c->hls_pipeline_ii = a->arg > 0 ? a->arg : 1;
    }
    c->is_static = !main && !fn->is_public && !c->hls_kernel && !c->hls_stream;
    c->inline_hint = !main && !c->hls_kernel && fn->body.count <= 16;
    Type params[1 + 2 * 64];
    unsigned n = 0;
    if (hidden) params[n++] = scalar(RS_TY_PTR);
    for (size_t i = 0; i < fn->param_count; i++) {
        const RsParam *p = &fn->params[i];
        Type t = type(p->type, p->struct_id);
        if (record(l, t) || p->is_ref) t = scalar(RS_TY_PTR);
        params[n++] = part(t, 0);
        if (pair(t)) params[n++] = part(t, 1);
    }
    if (n > MAX_CALL_ARGS) cf_micro_diag_error_at(fn->span.line, fn->span.col, "too many ABI arguments");
    c->num_params = n;
    c->param_offset = cf_reserve_param_types(n);
    l->core = c;
    for (unsigned i = 0; i < n; i++) {
        g_cf.param_types[c->param_offset + i] = abi_type(params[i]);
        new_slot(l, params[i]);
        if (i < 16) {
            c->hls_param_bits[i] = width(params[i]);
            c->hls_param_unsigned[i] = uns(params[i]);
        }
    }
}

static int runtime(const char *name, bool print) {
    for (unsigned i = 0; i < g_cf.extern_count; i++)
        if (!strcmp(g_cf.externs[i].name, name)) return i;
    if (g_cf.extern_count == MAX_EXTERNS) cf_die(0, "rust: too many runtime symbols");
    int id = g_cf.extern_count++;
    ExternFn *e = &g_cf.externs[id];
    *e = (ExternFn){.num_params = 1, .param_offset = cf_reserve_param_types(1),
                    .ret_type.base = print ? TY_I32 : TY_VOID, .is_variadic = print};
    strcpy(e->name, name);
    g_cf.param_types[e->param_offset] = abi_type(scalar(print ? RS_TY_PTR : RS_TY_I32));
    return id;
}

/* Evaluate arguments before staging any OP_ARG, so nested calls cannot
 * overwrite the outer call's registers. */
static Wire call(Lower *l, bool external, int id, Type ret, Wire *args, unsigned n) {
    bool variadic = external && g_cf.externs[id].is_variadic;
    bool gprs = variadic && g_cf.target_arch == ARCH_ARM64 && cf_target_windows();
    unsigned base = external ? g_cf.externs[id].param_offset : g_cf.cores[id].param_offset;
    unsigned gp = 0, floats = 0;
    for (unsigned i = 0; i < n; i++) {
        bool va = variadic && i > 0;
        uint8_t fl = g_cf.nodes[args[i]].flags & (FLAG_FLOAT | FLAG_F32);
        unsigned idx = (fl & FLAG_FLOAT) && !gprs ? floats++ : gp++;
        unsigned bytes = va ? 8 : cf_type_size(g_cf.param_types[base + i]);
        Wire arg = node(OP_ARG, fl, idx, args[i], WIRE_NONE, WIRE_NONE, bytes);
        g_cf.nodes[arg].next = va ? i - 1 : gprs ? ARG_NAMED_IN_GPR : UINT16_MAX;
    }
    l->core->has_calls = true;
    Wire w = node(external ? OP_EXTERN_CALL : OP_CORE_CALL, flags(ret), n,
                  WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
    g_cf.nodes[w].next = variadic ? n - 1 : 0;
    return w;
}

static Value typed_expr(Lower *l, const RsExpr *e, Type t);

static Value invoke(Lower *l, const RsFn *fn, const RsExpr *recv, const RsExprList *args) {
    Type ret = type(fn->ret_type, fn->ret_struct_id);
    Wire argv[MAX_CALL_ARGS], dest = WIRE_NONE;
    unsigned n = 0;
    if (indirect_result(l, ret)) argv[n++] = dest = frame(l, ret);
    for (unsigned i = 0; i < fn->param_count; i++) {
        const RsParam *p = &fn->params[i];
        const RsExpr *e = recv && !i ? recv : args->items[i - (recv != NULL)];
        Type t = type(p->type, p->struct_id);
        Value v = typed_expr(l, e, t);
        if (p->is_ref && !record(l, t)) {
            Wire tmp = frame(l, t);
            put(l, tmp, 0, v);
            argv[n++] = tmp;
        } else {
            /* The borrow pass guarantees an owned, moved argument is dead
             * in the caller. Only Copy values need a private mutable copy. */
            if (record(l, t) && !p->is_ref && !e->moves && p->is_mut) {
                Wire tmp = frame(l, t);
                put(l, tmp, 0, v);
                v.w = tmp;
            }
            argv[n++] = v.w;
            if (pair(t)) argv[n++] = v.hi;
        }
    }
    Wire w = call(l, false, fn - l->mod->fns, dest == WIRE_NONE ? ret : scalar(RS_TY_VOID), argv, n);
    if (dest != WIRE_NONE) return fetch(l, ret, dest, 0);
    if (ret.kind == RS_TY_VOID) return unit();
    return value(ret, fp(ret) ? w : narrow(ret, w));
}

static Value fixed_point(Lower *l, const RsExpr *e) {
    Type t = expr_type(e);
    Wire a = typed_expr(l, e->u.call.args.items[0], t).w;
    Wire b = typed_expr(l, e->u.call.args.items[1], t).w;
    if (named(e->u.call.name, e->u.call.name_len, "cf_q15_sat_add"))
        return value(t, saturate(t, a, b, false));
    Wire w = shift(OP_ASR_IMM, op2(OP_MUL, a, b), width(t) / 2);
    return value(t, narrow(t, w));
}

static char unescape(Lower *l, const char *s, size_t n, size_t *i) {
    if (s[*i] != '\\' || *i + 1 == n) return s[*i];
    switch (s[++*i]) {
    case 'n': return '\n';
    case 'r': return '\r';
    case 't': return '\t';
    case '0': return 0;
    case 'x': {
        if (*i + 2 >= n || rs_hex_val(s[*i + 1]) < 0 || rs_hex_val(s[*i + 2]) < 0)
            cf_micro_diag_error_at(l->span.line, l->span.col, "invalid hex escape");
        *i += 2;
        return rs_hex_val(s[*i - 1]) * 16 + rs_hex_val(s[*i]);
    }
    default: return s[*i];
    }
}
static Wire literal(const char *s, size_t n) {
    return node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_store_literal(s, n + 1));
}
static Value print_expr(Lower *l, const RsExpr *e) {
    const RsExprList *args = &e->u.println.args;
    if (args->count >= MAX_CALL_ARGS)
        cf_micro_diag_error_at(e->span.line, e->span.col, "too many print arguments");
    const char *s = e->u.println.fmt;
    size_t n = e->u.println.fmt_len, len = 0, index = 0;
    char *fmt = rs_alloc(&l->mod->arena, n * 2 + 2);
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '{' && i + 1 < n && s[i + 1] == '}' && index < args->count) {
            Type t = expr_type(args->items[index++]);
            const char *spec = fp(t) ? "%g" : uns(t) ? "%llu" : "%lld";
            memcpy(fmt + len, spec, strlen(spec));
            len += strlen(spec);
            i++;
        } else {
            char c = unescape(l, s, n, &i);
            if (c == '%') fmt[len++] = '%';
            fmt[len++] = c;
        }
    }
    if (!e->u.println.no_newline) fmt[len++] = '\n';
    Wire argv[MAX_CALL_ARGS];
    argv[0] = literal(fmt, len);
    for (size_t i = 0; i < args->count; i++) {
        Value v = expression(l, args->items[i]);
        Type t = scalar(fp(v.type) ? RS_TY_F64 : uns(v.type) ? RS_TY_U64 : RS_TY_I64);
        argv[i + 1] = convert(l, t, v).w;
    }
    call(l, true, runtime("printf", true), scalar(RS_TY_I32), argv, args->count + 1);
    return unit();
}
static void fail(Lower *l, int line) {
    char message[80];
    int n = snprintf(message, sizeof(message), "assertion failed at line %d\n", line);
    Wire arg = literal(message, n);
    call(l, true, runtime("printf", true), scalar(RS_TY_I32), &arg, 1);
    arg = num(1);
    call(l, true, runtime("exit", false), scalar(RS_TY_VOID), &arg, 1);
}

static Binding direct(Value v) {
    return (Binding){.value = v, .live = WIRE_NONE, .drop = -1};
}
static void bind(Lower *l, Binding b, bool owned, bool initialized) {
    if (l->count == 256) cf_micro_diag_error_at(l->span.line, l->span.col, "too many bindings");
    if (owned && b.value.type.kind == RS_TY_STRUCT) {
        b.drop = l->drops[b.value.type.id];
        if (b.drop >= 0) {
            b.live = new_slot(l, scalar(RS_TY_BOOL));
            write_slot(b.live, num(initialized));
        }
    }
    l->locals[l->count++] = b;
}
static void drop_one(Lower *l, Binding b) {
    if (b.drop < 0) return;
    unsigned done = label();
    branch(OP_BRZ, read_slot(scalar(RS_TY_BOOL), b.live), done);
    call(l, false, b.drop, scalar(RS_TY_VOID), &b.value.w, 1);
    mark(done);
}
static void cleanup(Lower *l, unsigned base) {
    for (unsigned i = l->count; i > base; i--) drop_one(l, l->locals[i - 1]);
}
static void return_value(Lower *l, Value v) {
    Type ret = type(l->fn->ret_type, l->fn->ret_struct_id);
    if (l->core - g_cf.cores == g_cf.main_core_id) {
        ret = scalar(RS_TY_I32);
        if (v.type.kind == RS_TY_VOID) v = value(ret, num(0));
    }
    v = convert(l, ret, v);
    if (l->result != WIRE_NONE) {
        put(l, l->result, 0, v);
        v = unit();
    }
    cleanup(l, 0);
    node(OP_RET, flags(v.type), 0, v.w, WIRE_NONE, WIRE_NONE, 0);
}
