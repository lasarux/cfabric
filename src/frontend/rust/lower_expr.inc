static Value conditional(Lower *l, const RsExpr *e, Type t);
static Value match_expr(Lower *l, const RsExpr *e, Type t);

/* A fixed array made from consecutive reads of the same byte slice can
 * use one unaligned load on these targets. Only accept side-effect-free,
 * identical bindings and consecutive offsets. Evaluate at initialization
 * so later writes to the original slice cannot change the copied value. */
static Wire contiguous_bytes(Lower *l, Type t, const RsExpr *e) {
    if (t.kind != RS_TY_ARRAY || t.elem != RS_TY_U8 || (t.len != 4 && t.len != 8) ||
        e->kind != RS_EXPR_ARRAY_LIT || e->array_len != t.len ||
        (g_cf.cli_flags & CLI_VERILOG) ||
        (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64)) return WIRE_NONE;
    unsigned base = 0, index = 0;
    uint64_t first = 0;
    for (size_t i = 0; i < t.len; i++) {
        const RsExpr *item = e->u.array_lit.elems.items[i];
        if (item->kind != RS_EXPR_INDEX || item->type != RS_TY_U8) return WIRE_NONE;
        const RsExpr *src = item->u.index.base, *idx = item->u.index.index;
        if (src->kind != RS_EXPR_VAR || src->constant || !idx) return WIRE_NONE;
        uint64_t off = 0;
        if (idx->kind == RS_EXPR_BINARY && idx->u.binary.op == RS_BIN_ADD &&
            idx->u.binary.rhs->kind == RS_EXPR_INT) {
            off = idx->u.binary.rhs->u.int_lit.val;
            idx = idx->u.binary.lhs;
        }
        if (idx->kind != RS_EXPR_VAR || idx->constant || (idx->type != RS_TY_USIZE && idx->type != RS_TY_U64 && idx->type != RS_TY_I64))
            return WIRE_NONE;
        if (!i) {
            base = src->binding;
            index = idx->binding;
            first = off;
        } else if (src->binding != base || idx->binding != index || off != first + i) return WIRE_NONE;
    }
    Wire ptr = get(l->locals[base]).w, pos = get(l->locals[index]).w;
    Wire addr = op2(OP_ADD, ptr, first ? op2(OP_ADD, pos, num(first)) : pos);
    return load(scalar(t.len == 4 ? RS_TY_U32 : RS_TY_U64), addr, 0);
}

static Value typed_expr(Lower *l, const RsExpr *e, Type t) {
    if (e->kind == RS_EXPR_IF) return conditional(l, e, t);
    if (e->kind == RS_EXPR_MATCH) return match_expr(l, e, t);
    if (e->kind == RS_EXPR_ARRAY_LIT || e->kind == RS_EXPR_ARRAY_REPEAT ||
        e->kind == RS_EXPR_TUPLE_LIT) {
        if (t.kind != e->type)
            cf_micro_diag_error_at(e->span.line, e->span.col, "incompatible literal type");
        Wire dest = frame(l, t);
        if (t.kind == RS_TY_TUPLE) {
            const RsTupleDef *td = &l->mod->tuples[t.id];
            if (td->count != e->u.tuple_lit.elems.count)
                cf_micro_diag_error_at(e->span.line, e->span.col, "tuple length mismatch");
            Layout r = layout(l, t);
            for (size_t i = 0; i < td->count; i++) {
                Type field = type(td->types[i], td->struct_ids[i]);
                put(l, dest, r.offsets[i], typed_expr(l, e->u.tuple_lit.elems.items[i], field));
            }
        } else {
            if (e->array_len != t.len)
                cf_micro_diag_error_at(e->span.line, e->span.col, "array length mismatch");
            Type el = element(l, t);
            unsigned size = layout(l, el).size;
            if (e->kind == RS_EXPR_ARRAY_REPEAT) {
                const RsExpr *init = e->u.array_repeat.val;
                if (init->kind == RS_EXPR_INT && !init->u.int_lit.val && !record(l, el)) {
                    copy_bytes(dest, WIRE_NONE, size * t.len);
                } else {
                    Value item = typed_expr(l, init, el);
                    if (t.len > 16) {
                        Type idx = scalar(RS_TY_USIZE);
                        Wire slot = new_slot(l, idx);
                        write_slot(slot, num(0));
                        unsigned loop = label();
                        mark(loop);
                        Wire i = read_slot(idx, slot);
                        put(l, indexed(l, dest, el, i), 0, item);
                        Wire next = op2(OP_ADD, i, num(1));
                        write_slot(slot, next);
                        branch(OP_BRNZ, cmp(CC_LO, next, num(t.len)), loop);
                    } else {
                        for (size_t i = 0; i < t.len; i++) put(l, dest, i * size, item);
                    }
                }
            } else {
                const RsExprList *items = &e->u.array_lit.elems;
                for (size_t i = 0; i < t.len; i++) {
                    /* Pack runs of literal elements in large, mutable arrays
                     * into word stores, keeping register pressure bounded. */
                    if (t.len >= 16 && el.kind >= RS_TY_I8 && el.kind <= RS_TY_USIZE &&
                        size < 8 && i + 8 / size <= t.len && cf_ptr_size() == 8 &&
                        !(g_cf.cli_flags & CLI_VERILOG)) {
                        unsigned count = 8 / size, j = 0;
                        uint64_t bits = 0, mask = UINT64_MAX >> (64 - size * 8);
                        while (j < count && items->items[i + j]->kind == RS_EXPR_INT) {
                            unsigned k = cf_target_big_endian() ? count - j - 1 : j;
                            bits |= (items->items[i + j]->u.int_lit.val & mask) << (8 * k * size);
                            j++;
                        }
                        if (j == count) {
                            store(scalar(RS_TY_U64), dest, i * size, num(bits));
                            i += count - 1;
                            continue;
                        }
                    }
                    put(l, dest, i * size, typed_expr(l, items->items[i], el));
                }
            }
        }
        return value(t, dest);
    }
    return convert(l, t, expression(l, e));
}

static Wire tag(Lower *l, Value v) {
    return record(l, v.type) ? load(scalar(RS_TY_I32), v.w, 0) : v.w;
}
static Value payload(Lower *l, Value v, int variant) {
    const RsEnumVariant *ev = &l->mod->enums[v.type.id].variants[variant];
    if (!ev->has_payload)
        cf_micro_diag_error_at(l->span.line, l->span.col, "variant has no payload");
    Type t = type(ev->payload_type, ev->payload_struct_id);
    return fetch(l, t, v.w, layout(l, v.type).offsets[0]);
}
static Value path_expr(Lower *l, const RsExpr *e) {
    if (e->callee) return invoke(l, e->callee, NULL, &e->u.path.args);
    Type t = expr_type(e);
    if (t.kind != RS_TY_ENUM) {
        Value bytes = expression(l, e->u.path.args.items[0]);
        unsigned n = width(t) / 8;
        if (bytes.type.kind != RS_TY_ARRAY || bytes.type.len != n)
            cf_micro_diag_error_at(e->span.line, e->span.col, "expected %u bytes", n);
        if (bytes.hi != WIRE_NONE) {
            Wire w = e->u.path.member[5] == 'l' ? bytes.hi : swap_bytes(bytes.hi, n * 8);
            return value(t, w);
        }
        Wire result = WIRE_NONE;
        for (unsigned i = 0; i < n; i++) {
            Type el = element(l, bytes.type);
            Value byte = fetch(l, el, bytes.w, i * layout(l, el).size);
            unsigned k = e->u.path.member[5] == 'l' ? i : n - 1 - i;
            Wire w = shift(OP_SHL_IMM, convert(l, scalar(RS_TY_U8), byte).w, k * 8);
            result = i ? op2(OP_OR, result, w) : w;
        }
        return value(t, result);
    }
    const RsEnumDef *ed = &l->mod->enums[t.id];
    int vid = rs_find_enum_variant(ed, e->u.path.member, e->u.path.member_len);
    if (!ed->has_any_payload) return value(t, num(vid));
    Wire dest = frame(l, t);
    store(scalar(RS_TY_I32), dest, 0, num(vid));
    if (e->u.path.is_call) {
        const RsEnumVariant *v = &ed->variants[vid];
        Type pt = type(v->payload_type, v->payload_struct_id);
        put(l, dest, layout(l, t).offsets[0], typed_expr(l, e->u.path.args.items[0], pt));
    } else if (layout(l, t).size == 8) {
        store(scalar(RS_TY_U32), dest, 4, num(0));
    }
    return value(t, dest);
}

static Value slice_method(Lower *l, const RsExpr *e, Value s, Value *args) {
    const char *name = e->u.method_call.name;
    size_t n = e->u.method_call.name_len;
    Type t = expr_type(e), el = element(l, s.type);
    if (named(name, n, "len")) return value(t, s.hi);
    if (named(name, n, "is_empty")) return value(t, cmp(CC_EQ, s.hi, num(0)));
    if (t.kind == RS_TY_PTR) return value(t, s.w);
    if (named(name, n, "swap")) {
        Wire a = indexed(l, s.w, el, args[0].w);
        Wire b = indexed(l, s.w, el, args[1].w);
        Value x = fetch(l, el, a, 0);
        if (record(l, el)) {
            Wire tmp = frame(l, el);
            put(l, tmp, 0, x);
            x.w = tmp;
        }
        put(l, a, 0, fetch(l, el, b, 0));
        put(l, b, 0, x);
        return unit();
    }
    bool last = named(name, n, "last");
    if (t.kind != RS_TY_ENUM) {
        Wire ptr = last ? indexed(l, s.w, el, op2(OP_SUB, s.hi, num(1))) : s.w;
        return fetch(l, el, ptr, 0);
    }
    const RsEnumDef *ed = &l->mod->enums[t.id];
    Wire dest = frame(l, t);
    unsigned done = label();
    store(scalar(RS_TY_I32), dest, 0, num(rs_find_enum_variant(ed, "None", 4)));
    branch(OP_BRZ, s.hi, done);
    store(scalar(RS_TY_I32), dest, 0, num(rs_find_enum_variant(ed, "Some", 4)));
    Wire ptr = last ? indexed(l, s.w, el, op2(OP_SUB, s.hi, num(1))) : s.w;
    put(l, dest, layout(l, t).offsets[0], fetch(l, el, ptr, 0));
    mark(done);
    return value(t, dest);
}

static Value method(Lower *l, const RsExpr *e) {
    const RsExprList *list = &e->u.method_call.args;
    if (e->callee) return invoke(l, e->callee, e->u.method_call.receiver, list);
    Value a = expression(l, e->u.method_call.receiver);
    Value args[2];
    if (list->count > 2) cf_micro_diag_error_at(e->span.line, e->span.col, "invalid builtin method");
    for (size_t i = 0; i < list->count; i++) args[i] = expression(l, list->items[i]);
    if (a.type.kind == RS_TY_PTR)
        return value(a.type, indexed(l, a.w, element(l, a.type), args[0].w));
    if (a.type.kind == RS_TY_SLICE) return slice_method(l, e, a, args);
    if (a.type.kind != RS_TY_ENUM) return numeric_method(l, e, a, args);

    const RsEnumDef *ed = &l->mod->enums[a.type.id];
    int ok = rs_find_enum_variant(ed, "Some", 4);
    if (ok < 0) ok = rs_find_enum_variant(ed, "Ok", 2);
    const char *name = e->u.method_call.name;
    size_t len = e->u.method_call.name_len;
    Wire test = cmp(CC_EQ, tag(l, a), num(ok));
    if (len >= 3 && !memcmp(name, "is_", 3)) {
        if (named(name, len, "is_none") || named(name, len, "is_err")) test = op1(OP_LNOT, test);
        return value(scalar(RS_TY_BOOL), test);
    }
    unsigned good = label();
    branch(OP_BRNZ, test, good);
    if (!list->count) {
        fail(l, e->span.line);
        mark(good);
        return payload(l, a, ok);
    }
    Type t = expr_type(e);
    Binding result = temporary(l, t);
    set(l, result, convert(l, t, args[0]));
    unsigned end = label();
    jump(end);
    mark(good);
    set(l, result, payload(l, a, ok));
    mark(end);
    return get(result);
}

static Wire pattern(Lower *l, Value subject, const RsMatchPat *p) {
    if (p->is_wildcard) return num(1);
    const RsExpr *lo = p->lo;
    if (lo->kind == RS_EXPR_PATH && subject.type.kind == RS_TY_ENUM) {
        const RsEnumDef *ed = &l->mod->enums[subject.type.id];
        int vid = rs_find_enum_variant(ed, lo->u.path.member, lo->u.path.member_len);
        if (vid < 0) cf_micro_diag_error_at(lo->span.line, lo->span.col, "invalid variant pattern");
        return cmp(CC_EQ, tag(l, subject), num(vid));
    }
    if (lo->kind == RS_EXPR_TUPLE_LIT && subject.type.kind == RS_TY_TUPLE) {
        const RsTupleDef *td = &l->mod->tuples[subject.type.id];
        Layout r = layout(l, subject.type);
        if (td->count != lo->u.tuple_lit.elems.count)
            cf_micro_diag_error_at(lo->span.line, lo->span.col, "tuple pattern length mismatch");
        Wire test = num(1);
        for (size_t i = 0; i < td->count; i++) {
            const RsExpr *el = lo->u.tuple_lit.elems.items[i];
            Type t = type(td->types[i], td->struct_ids[i]);
            Value v = fetch(l, t, subject.w, r.offsets[i]);
            if (el->kind == RS_EXPR_VAR) {
                if (!named(el->u.var.name, el->u.var.len, "_")) bind(l, direct(v), false, true);
            } else {
                Wire eq = binary(l, RS_BIN_EQ, v, expression(l, el)).w;
                test = op2(OP_AND, test, eq);
            }
        }
        return test;
    }
    Value lower = expression(l, lo);
    if (!p->is_range) return binary(l, RS_BIN_EQ, subject, lower).w;
    Wire ge = binary(l, RS_BIN_GE, subject, lower).w;
    Wire le = binary(l, RS_BIN_LE, subject, expression(l, p->hi)).w;
    return op2(OP_AND, ge, le);
}

static Value match_expr(Lower *l, const RsExpr *e, Type t) {
    Value subject = expression(l, e->u.match_expr.subject);
    Binding result = temporary(l, t);
    unsigned end = label();
    for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
        const RsMatchArm *arm = &e->u.match_expr.arms[i];
        unsigned saved = l->count, next = label();
        Wire test = WIRE_NONE;
        bool wildcard = false;
        for (size_t j = 0; j < arm->pat_count; j++) {
            Wire cond = pattern(l, subject, &arm->pats[j]);
            test = j ? op2(OP_OR, test, cond) : cond;
            wildcard |= arm->pats[j].is_wildcard;
        }
        if (!wildcard) branch(OP_BRZ, test, next);
        for (size_t j = 0; j < arm->pat_count; j++) {
            const RsMatchPat *p = &arm->pats[j];
            if (!p->bind_name) continue;
            const RsExpr *lo = p->lo;
            if (subject.type.kind != RS_TY_ENUM)
                cf_micro_diag_error_at(lo->span.line, lo->span.col, "expected enum subject");
            const RsEnumDef *ed = &l->mod->enums[subject.type.id];
            int vid = rs_find_enum_variant(ed, lo->u.path.member, lo->u.path.member_len);
            bind(l, direct(payload(l, subject, vid)), false, true);
        }
        if (arm->guard) branch(OP_BRZ, expression(l, arm->guard).w, next);
        set(l, result, typed_expr(l, arm->body, t));
        l->count = saved;
        jump(end);
        mark(next);
        if (wildcard && !arm->guard) break;
    }
    mark(end);
    return get(result);
}

static Value conditional(Lower *l, const RsExpr *e, Type t) {
    Wire cond = expression(l, e->u.if_expr.cond).w;
    Binding result = temporary(l, t);
    unsigned otherwise = label(), end = label();
    branch(OP_BRZ, cond, otherwise);
    Value a = block(l, &e->u.if_expr.then_blk, t);
    if (a.type.kind != RS_TY_VOID) set(l, result, a);
    jump(end);
    mark(otherwise);
    if (e->u.if_expr.has_else) {
        Value b = block(l, &e->u.if_expr.else_blk, t);
        if (b.type.kind != RS_TY_VOID) set(l, result, b);
    } else if (t.kind != RS_TY_VOID) {
        cf_micro_diag_error_at(e->span.line, e->span.col, "value-producing if requires else");
    }
    mark(end);
    return get(result);
}

static Value expression(Lower *l, const RsExpr *e) {
    if (!e) return unit();
    l->span = e->span;
    if (CF_DEBUG) CF_DEBUG->current.line = e->span.line;
    Type t = expr_type(e);
    if (e->constant) {
        unsigned i = e->constant - 1;
        if (l->evaluating[i]) cf_micro_diag_error_at(e->span.line, e->span.col, "cyclic constant");
        l->evaluating[i] = true;
        Value v = typed_expr(l, l->mod->consts[i].value, t);
        l->evaluating[i] = false;
        return v;
    }
    switch (e->kind) {
    case RS_EXPR_INT: {
        Wire w = num(e->u.int_lit.val);
        if (wide(t)) return (Value){t, w, num(0)};
        return value(t, narrow(t, w));
    }
    case RS_EXPR_FLOAT: {
        uint64_t bits = 0;
        if (t.kind == RS_TY_F32) {
            float x = e->u.float_lit.val;
            uint32_t u;
            memcpy(&u, &x, sizeof(u));
            bits = u;
        } else memcpy(&bits, &e->u.float_lit.val, sizeof(bits));
        return value(t, node(OP_CONST, FLAG_PURE | flags(t), 0,
                             WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(bits)));
    }
    case RS_EXPR_BOOL: return value(t, num(e->u.bool_val));
    case RS_EXPR_STR:
    case RS_EXPR_BSTR: {
        bool bytes = e->kind == RS_EXPR_BSTR;
        const char *s = bytes ? e->u.bstr_lit.ptr : e->u.str_lit.ptr;
        size_t n = bytes ? e->u.bstr_lit.len : e->u.str_lit.len;
        char *data = rs_alloc(&l->mod->arena, n + 1);
        size_t len = 0;
        for (size_t i = 0; i < n; i++) data[len++] = unescape(l, s, n, &i);
        Wire ptr = literal(data, len);
        if (!bytes) return value(scalar(RS_TY_PTR), ptr);
        return (Value){t, ptr, num(len)};
    }
    case RS_EXPR_VAR: {
        Binding b = l->locals[e->binding];
        if (e->moves && b.live != WIRE_NONE) write_slot(b.live, num(0));
        return get(b);
    }
    case RS_EXPR_UNARY: {
        Value v = expression(l, e->u.unary.operand);
        if (e->u.unary.op == RS_UN_DEREF) {
            if (v.type.kind != RS_TY_PTR)
                cf_micro_diag_error_at(e->span.line, e->span.col, "expected pointer");
            return fetch(l, t, v.w, 0);
        }
        bool neg = e->u.unary.op == RS_UN_NEG;
        if (wide(t)) {
            if (neg) return wide_neg(v);
            return (Value){t, op1(OP_BITNOT, v.w), op1(OP_BITNOT, v.hi)};
        }
        if (fp(t) && neg) return value(t, node(OP_FNEG, FLAG_PURE | flags(t), 0, v.w, WIRE_NONE, WIRE_NONE, 0));
        if (v.w == WIRE_NONE || record(l, t) || pair(t) || fp(t))
            cf_micro_diag_error_at(e->span.line, e->span.col, "invalid unary operand");
        if (t.kind == RS_TY_BOOL) return value(t, op1(OP_LNOT, v.w));
        return value(t, narrow(t, op1(neg ? OP_NEG : OP_BITNOT, v.w)));
    }
    case RS_EXPR_BINARY: {
        RsBinaryOp op = e->u.binary.op;
        Value a = expression(l, e->u.binary.lhs);
        if (op == RS_BIN_AND || op == RS_BIN_OR) {
            Binding result = temporary(l, t);
            unsigned done = label();
            set(l, result, convert(l, t, a));
            branch(op == RS_BIN_AND ? OP_BRZ : OP_BRNZ, get(result).w, done);
            set(l, result, typed_expr(l, e->u.binary.rhs, t));
            mark(done);
            return get(result);
        }
        Value b = expression(l, e->u.binary.rhs);
        return binary(l, op, a, b);
    }
    case RS_EXPR_CAST: return typed_expr(l, e->u.cast.expr, t);
    case RS_EXPR_CALL:
        return e->callee ? invoke(l, e->callee, NULL, &e->u.call.args) : fixed_point(l, e);
    case RS_EXPR_PRINTLN: return print_expr(l, e);
    case RS_EXPR_IF: return conditional(l, e, t);
    case RS_EXPR_STRUCT_LIT: {
        Wire dest = frame(l, t);
        if (e->u.struct_lit.field_count < l->mod->structs[t.id].field_count)
            copy_bytes(dest, WIRE_NONE, layout(l, t).size);
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++) {
            const RsFieldInit *f = &e->u.struct_lit.fields[i];
            Type ft = field_type(&l->mod->structs[t.id].fields[f->index]);
            unsigned off = layout(l, t).offsets[f->index];
            put(l, dest, off, typed_expr(l, f->value, ft));
        }
        return value(t, dest);
    }
    case RS_EXPR_FIELD: {
        Value base = expression(l, e->u.field.base);
        return fetch(l, t, base.w, layout(l, base.type).offsets[e->u.field.index]);
    }
    case RS_EXPR_TUPLE_LIT:
    case RS_EXPR_ARRAY_LIT:
    case RS_EXPR_ARRAY_REPEAT:
        return typed_expr(l, e, t);
    case RS_EXPR_TUPLE_INDEX: {
        Value base = expression(l, e->u.tuple_index.base);
        return fetch(l, t, base.w, layout(l, base.type).offsets[e->u.tuple_index.index]);
    }
    case RS_EXPR_INDEX: {
        Value base = expression(l, e->u.index.base);
        Wire i = e->u.index.index ? expression(l, e->u.index.index).w : num(0);
        Type el = element(l, base.type);
        Wire addr = indexed(l, base.w, el, i);
        if (!e->u.index.is_range) return fetch(l, el, addr, 0);
        Wire hi = e->u.index.hi ? expression(l, e->u.index.hi).w :
                  base.type.kind == RS_TY_SLICE ? base.hi : num(base.type.len);
        return (Value){t, addr, op2(OP_SUB, hi, i)};
    }
    case RS_EXPR_BORROW: {
        Value v = expression(l, e->u.borrow.expr);
        return (Value){t, v.w, v.type.kind == RS_TY_ARRAY ? num(v.type.len) : v.hi};
    }
    case RS_EXPR_PATH: return path_expr(l, e);
    case RS_EXPR_MATCH: return match_expr(l, e, t);
    case RS_EXPR_METHOD_CALL: return method(l, e);
    case RS_EXPR_TRY: {
        Value v = expression(l, e->u.try_expr.expr);
        int ok = e->u.try_expr.ok_variant;
        unsigned good = label();
        branch(OP_BRNZ, cmp(CC_EQ, tag(l, v), num(ok)), good);
        return_value(l, v);
        mark(good);
        return payload(l, v, ok);
    }
    case RS_EXPR_ASSERT: {
        unsigned good = label();
        branch(OP_BRNZ, expression(l, e->u.assert_expr.cond).w, good);
        fail(l, e->span.line);
        mark(good);
        return unit();
    }
    case RS_EXPR_SIZEOF:
        return value(t, num(layout(l, (Type){e->elem_type, e->struct_id, e->u.sizeof_elem,
                                               e->elem_struct_id, e->array_len}).size));
    }
    cf_micro_diag_error_at(e->span.line, e->span.col, "unhandled expression");
}
