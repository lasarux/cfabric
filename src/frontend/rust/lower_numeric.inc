/* Integer extension is explicit at typed boundaries. The frontend permits
 * promoted arithmetic on bytes and halfwords (e.g. summing RGB components). */
static Wire narrow(Type t, Wire w) {
    unsigned bits = width(t);
    if (bits == 64) return w;
    const Node *input = &g_cf.nodes[w];
    if (input->op == OP_CONST) {
        uint64_t x = g_cf.consts[input->imm];
        uint64_t y = bits == 1 ? x != 0 : x & (UINT64_MAX >> (64 - bits));
        if (!uns(t) && (y >> (bits - 1))) y |= UINT64_MAX << bits;
        return x == y ? w : num(y);
    }
    if (input->op == OP_MEM_LD && MEM_AUX_KIND(input->aux) == mem_kind(t)) return w;
    if (bits == 1) return g_cf.nodes[w].flags & FLAG_BOOL ? w : cmp(CC_NE, w, num(0));
    uint8_t op = bits == 8 ? OP_SXTB : bits == 16 ? OP_SXTH : OP_SXTW;
    if (uns(t)) op += OP_UXTB - OP_SXTB;
    if (g_cf.nodes[w].op == op) return w;
    Wire r = node(op, FLAG_PURE | flags(t), 0, w, WIRE_NONE, WIRE_NONE, 0);
    cf_ir_set_node_bits(r, bits, uns(t));
    return r;
}

static Value convert(Lower *l, Type t, Value v) {
    Type from = v.type;
    if (t.kind == RS_TY_VOID) return unit();
    if (from.kind == RS_TY_VOID)
        cf_micro_diag_error_at(l->span.line, l->span.col, "expected a value");
    if (t.kind == RS_TY_SLICE && from.kind == RS_TY_SLICE) {
        const RsSliceDef *dst = &l->mod->slices[t.id], *src = &l->mod->slices[from.id];
        if (dst->elem_type != src->elem_type || dst->elem_struct_id != src->elem_struct_id)
            cf_micro_diag_error_at(l->span.line, l->span.col, "slice element type mismatch");
        if (dst->is_mut && !src->is_mut)
            cf_micro_diag_error_at(l->span.line, l->span.col, "expected mutable slice");
        v.type = t;
        return v;
    }
    if (record(l, t) || record(l, from) || t.kind == RS_TY_SLICE || from.kind == RS_TY_SLICE) {
        if (t.kind != from.kind || (t.kind != RS_TY_ARRAY && t.id != from.id) ||
            (t.kind == RS_TY_ARRAY && (t.len != from.len || t.elem != from.elem ||
                                       (t.elem >= RS_TY_STRUCT && t.elem_id != from.elem_id))))
            cf_micro_diag_error_at(l->span.line, l->span.col, "incompatible aggregate types");
        return v;
    }
    Wire w = v.w;
    if (wide(t)) {
        if (fp(from)) cf_micro_diag_error_at(l->span.line, l->span.col, "float to 128-bit cast unsupported");
        Wire hi = wide(from) ? v.hi : uns(from) ? num(0) : shift(OP_ASR_IMM, w, 63);
        return (Value){t, w, hi};
    }
    if (fp(t)) {
        if (wide(from)) cf_micro_diag_error_at(l->span.line, l->span.col, "128-bit to float cast unsupported");
        if (from.kind == t.kind) return v;
        int op = fp(from) ? (t.kind == RS_TY_F32 ? OP_F64_TO_F32 : OP_F32_TO_F64) :
                            (uns(from) ? OP_UTOF : OP_ITOF);
        return value(t, node(op, FLAG_PURE | flags(t), 0, w, WIRE_NONE, WIRE_NONE, 0));
    }
    if (fp(from))
        w = node(uns(t) ? OP_FTOU : OP_FTOI, FLAG_PURE | (from.kind == RS_TY_F32 ? FLAG_F32 : 0),
                 0, w, WIRE_NONE, WIRE_NONE, 0);
    return value(t, narrow(t, w));
}

static Value wide_neg(Value x) {
    Wire lo = op1(OP_NEG, x.w);
    Wire hi = op2(OP_SUB, op1(OP_NEG, x.hi), cmp(CC_NE, x.w, num(0)));
    return (Value){x.type, lo, hi};
}
static Value select_pair(Wire cond, Value a, Value b) {
    return (Value){a.type, mux(cond, a.w, b.w), mux(cond, a.hi, b.hi)};
}
static Wire wide_less(Value a, Value b, bool sign) {
    return mux(cmp(CC_EQ, a.hi, b.hi), cmp(CC_LO, a.w, b.w),
               cmp(sign ? CC_LT : CC_LO, a.hi, b.hi));
}
static Value wide_sub(Value a, Value b) {
    Wire borrow = cmp(CC_LO, a.w, b.w);
    Wire hi = op2(OP_SUB, op2(OP_SUB, a.hi, b.hi), borrow);
    return (Value){a.type, op2(OP_SUB, a.w, b.w), hi};
}

/* Restoring division. Shift the dividend out of q while shifting quotient
 * bits back in. The signed variant works on magnitudes and restores signs. */
static Value wide_div(Lower *l, Value a, Value b, bool rem) {
    Wire neg = WIRE_NONE;
    if (!uns(a.type)) {
        Wire na = cmp(CC_LT, a.hi, num(0)), nb = cmp(CC_LT, b.hi, num(0));
        a = select_pair(na, wide_neg(a), a);
        b = select_pair(nb, wide_neg(b), b);
        neg = rem ? na : op2(OP_XOR, na, nb);
    }
    Binding q = temporary(l, a.type), r = temporary(l, a.type);
    Wire count = new_slot(l, scalar(RS_TY_U64));
    write_slot(count, num(128));
    set(l, q, a);
    set(l, r, (Value){a.type, num(0), num(0)});
    unsigned start = label();
    mark(start);
    Value x = get(q), y = get(r);
    y.hi = op2(OP_OR, shift(OP_SHL_IMM, y.hi, 1), shift(OP_LSR_IMM, y.w, 63));
    y.w = op2(OP_OR, shift(OP_SHL_IMM, y.w, 1), shift(OP_LSR_IMM, x.hi, 63));
    Wire ge = op1(OP_LNOT, wide_less(y, b, false));
    set(l, r, select_pair(ge, wide_sub(y, b), y));
    x.hi = op2(OP_OR, shift(OP_SHL_IMM, x.hi, 1), shift(OP_LSR_IMM, x.w, 63));
    x.w = op2(OP_OR, shift(OP_SHL_IMM, x.w, 1), ge);
    set(l, q, x);
    Wire left = op2(OP_SUB, read_slot(scalar(RS_TY_U64), count), num(1));
    write_slot(count, left);
    branch(OP_BRNZ, left, start);
    Value result = get(rem ? r : q);
    return neg == WIRE_NONE ? result : select_pair(neg, wide_neg(result), result);
}

static Wire unsigned_high(Wire a, Wire b) {
    if (!(g_cf.cli_flags & CLI_VERILOG) && (g_cf.target_arch == ARCH_ARM64 ||
        g_cf.target_arch == ARCH_X64 || g_cf.target_arch == ARCH_RV64 || g_cf.target_arch == ARCH_WASM)) {
        /* Recover the unsigned high half from signed multiply-high. */
        Wire high = op2(OP_SMULH, a, b);
        high = op2(OP_ADD, high, op2(OP_AND, shift(OP_ASR_IMM, a, 63), b));
        return op2(OP_ADD, high, op2(OP_AND, shift(OP_ASR_IMM, b, 63), a));
    }
    /* Backends without multiply-high use four 32-bit partial products. */
    Wire al = op1(OP_UXTW, a), ah = shift(OP_LSR_IMM, a, 32);
    Wire bl = op1(OP_UXTW, b), bh = shift(OP_LSR_IMM, b, 32);
    Wire carry = shift(OP_LSR_IMM, op2(OP_MUL, al, bl), 32);
    Wire x = op2(OP_ADD, op2(OP_MUL, ah, bl), carry);
    Wire y = op2(OP_ADD, op2(OP_MUL, al, bh), op1(OP_UXTW, x));
    Wire high = op2(OP_ADD, op2(OP_MUL, ah, bh), shift(OP_LSR_IMM, x, 32));
    return op2(OP_ADD, high, shift(OP_LSR_IMM, y, 32));
}

static Value wide_binary(Lower *l, RsBinaryOp op, Value a, Value b) {
    Type t = a.type;
    if (op == RS_BIN_SHL || op == RS_BIN_SHR) {
        bool left = op == RS_BIN_SHL;
        Wire n = op2(OP_AND, b.w, num(63)), big = op2(OP_AND, b.w, num(64));
        Wire inv = op2(OP_AND, op1(OP_NEG, n), num(63));
        int right = uns(t) ? OP_LSR : OP_ASR;
        Wire cross = op2(left ? OP_LSR : OP_SHL, left ? a.w : a.hi, inv);
        cross = mux(n, cross, num(0));
        Wire lo = op2(left ? OP_SHL : OP_LSR, a.w, n);
        Wire hi = op2(left ? OP_SHL : right, a.hi, n);
        if (left) return (Value){t, mux(big, num(0), lo), mux(big, lo, op2(OP_OR, hi, cross))};
        Wire fill = uns(t) ? num(0) : shift(OP_ASR_IMM, a.hi, 63);
        return (Value){t, mux(big, hi, op2(OP_OR, lo, cross)), mux(big, fill, hi)};
    }
    b = convert(l, t, b);
    if (op == RS_BIN_ADD) {
        Wire lo = op2(OP_ADD, a.w, b.w);
        Wire hi = op2(OP_ADD, op2(OP_ADD, a.hi, b.hi), cmp(CC_LO, lo, a.w));
        return (Value){t, lo, hi};
    }
    if (op == RS_BIN_SUB) return wide_sub(a, b);
    if (op == RS_BIN_MUL) {
        Wire high = unsigned_high(a.w, b.w);
        high = op2(OP_ADD, high, op2(OP_MUL, a.w, b.hi));
        high = op2(OP_ADD, high, op2(OP_MUL, a.hi, b.w));
        return (Value){t, op2(OP_MUL, a.w, b.w), high};
    }
    if (op == RS_BIN_DIV || op == RS_BIN_MOD) return wide_div(l, a, b, op == RS_BIN_MOD);
    if (op >= RS_BIN_BITAND && op <= RS_BIN_BITXOR) {
        int gate = OP_AND + (op - RS_BIN_BITAND);
        return (Value){t, op2(gate, a.w, b.w), op2(gate, a.hi, b.hi)};
    }
    Wire test;
    if (op == RS_BIN_EQ || op == RS_BIN_NEQ) {
        test = op2(OP_AND, cmp(CC_EQ, a.w, b.w), cmp(CC_EQ, a.hi, b.hi));
    } else {
        bool reverse = op == RS_BIN_GT || op == RS_BIN_LE;
        test = reverse ? wide_less(b, a, !uns(t)) : wide_less(a, b, !uns(t));
    }
    if (op == RS_BIN_NEQ || op == RS_BIN_LE || op == RS_BIN_GE) test = op1(OP_LNOT, test);
    return value(scalar(RS_TY_BOOL), test);
}

static Value binary(Lower *l, RsBinaryOp op, Value a, Value b) {
    Type t = a.type;
    if (wide(t)) return wide_binary(l, op, a, b);
    if (record(l, t) || record(l, b.type) || pair(b.type) || pair(t) ||
        a.w == WIRE_NONE || b.w == WIRE_NONE)
        cf_micro_diag_error_at(l->span.line, l->span.col, "expected scalar operands");
    if (fp(t) || fp(b.type)) {
        if (!fp(t)) t = b.type;
        a = convert(l, t, a);
        b = convert(l, t, b);
        if (op >= RS_BIN_EQ)
            return value(scalar(RS_TY_BOOL), node(OP_FCMP, FLAG_PURE | FLAG_BOOL |
                         (t.kind == RS_TY_F32 ? FLAG_F32 : 0), op - RS_BIN_EQ, a.w, b.w, WIRE_NONE, 0));
        if (op > RS_BIN_DIV) cf_micro_diag_error_at(l->span.line, l->span.col, "invalid float operation");
        return value(t, node(OP_FADD + op, FLAG_PURE | flags(t), 0, a.w, b.w, WIRE_NONE, 0));
    }
    if (op >= RS_BIN_EQ) {
        int cc = op - RS_BIN_EQ;
        if (cc >= CC_LT && uns(t)) cc += CC_LO - CC_LT;
        return value(scalar(RS_TY_BOOL), cmp(cc, a.w, b.w));
    }
    static const uint8_t ops[] = {OP_ADD, OP_SUB, OP_MUL, OP_SDIV, OP_SMOD,
                                    OP_AND, OP_OR, OP_XOR, OP_SHL, OP_ASR};
    int gate = ops[op];
    if (uns(t)) {
        if (op == RS_BIN_DIV) gate = OP_UDIV;
        if (op == RS_BIN_MOD) gate = OP_UMOD;
        if (op == RS_BIN_SHR) gate = OP_LSR;
    }
    Wire w = op2(gate, a.w, b.w);
    if (width(t) == 32) w = narrow(t, w);
    cf_ir_set_node_bits(w, width(t), uns(t));
    return value(t, w);
}

static Wire saturate(Type t, Wire a, Wire b, bool sub) {
    unsigned bits = width(t);
    Wire r = op2(sub ? OP_SUB : OP_ADD, a, b);
    if (uns(t)) {
        if (sub) return mux(cmp(CC_LO, a, b), num(0), r);
        Wire max = num(UINT64_MAX >> (64 - bits));
        return mux(bits == 64 ? cmp(CC_LO, r, a) : cmp(CC_HI, r, max), max, r);
    }
    int64_t max = INT64_MAX >> (64 - bits);
    Wire hi = num(max), lo = num(-max - 1);
    if (bits == 64) {
        Wire ov = cf_ir_i64_overflow(sub ? OP_SUB : OP_ADD, a, b, r);
        return mux(ov, mux(cmp(CC_LT, a, num(0)), lo, hi), r);
    }
    return mux(cmp(CC_GT, r, hi), hi, mux(cmp(CC_LT, r, lo), lo, r));
}

static Wire swap_bytes(Wire w, unsigned bits) {
    /* The backend recognizes this mask/shift tree as a byte reversal. */
    if (bits < 64) w = op2(OP_AND, w, num(UINT64_MAX >> (64 - bits)));
    Wire result = shift(OP_LSR_IMM, w, bits - 8);
    for (unsigned n = 0; n + 8 < bits; n += 8) {
        unsigned dest = bits - 8 - n;
        Wire byte = dest > n ? shift(OP_SHL_IMM, op2(OP_AND, w, num(UINT64_C(255) << n)), dest - n)
                             : op2(OP_AND, shift(OP_LSR_IMM, w, n - dest), num(UINT64_C(255) << dest));
        result = op2(OP_OR, result, byte);
    }
    return result;
}

static Value numeric_method(Lower *l, const RsExpr *e, Value a, Value *args) {
    Type t = a.type;
    unsigned bits = width(t);
    Wire x = a.w, w;
    const char *name = e->u.method_call.name;
    size_t len = e->u.method_call.name_len;
    if (named(name, len, "min") || named(name, len, "max") || named(name, len, "clamp")) {
        for (size_t i = 0; i < e->u.method_call.args.count; i++) {
            bool min = i || named(name, len, "min");
            Value b = convert(l, t, args[i]);
            Wire test = binary(l, min ? RS_BIN_LT : RS_BIN_GT, a, b).w;
            a.w = mux(test, a.w, b.w);
        }
        return a;
    }
    if (named(name, len, "abs")) w = uns(t) ? x : op1(OP_ABS, x);
    else if (named(name, len, "wrapping_neg")) w = op1(OP_NEG, x);
    else if (named(name, len, "swap_bytes")) w = swap_bytes(x, bits);
    else if (e->type == RS_TY_ARRAY) {
        Type at = expr_type(e);
        Wire addr = frame(l, at);
        for (unsigned i = 0; i < at.len; i++) {
            unsigned k = name[3] == 'l' ? i : at.len - 1 - i;
            store(scalar(RS_TY_U8), addr, i, shift(OP_LSR_IMM, x, 8 * k));
        }
        return value(at, addr);
    } else if (!e->u.method_call.args.count) {
        if (bits < 64) x = op2(OP_AND, x, num(UINT64_MAX >> (64 - bits)));
        if (named(name, len, "count_ones")) w = op1(OP_POPCNT, x);
        else if (named(name, len, "leading_zeros")) w = op2(OP_SUB, op1(OP_CLZ, x), num(64 - bits));
        else w = op1(OP_CTZ, bits == 64 ? x : op2(OP_OR, x, num(UINT64_C(1) << bits)));
        return value(scalar(RS_TY_U32), w);
    } else {
        Wire y = convert(l, t, args[0]).w;
        if (named(name, len, "wrapping_add")) w = op2(OP_ADD, x, y);
        else if (named(name, len, "wrapping_sub")) w = op2(OP_SUB, x, y);
        else if (named(name, len, "wrapping_mul")) w = op2(OP_MUL, x, y);
        else if (named(name, len, "saturating_add") || named(name, len, "saturating_sub"))
            w = saturate(t, x, y, name[11] == 's');
        else {
            if (bits < 64) x = op2(OP_AND, x, num(UINT64_MAX >> (64 - bits)));
            if (named(name, len, "rotate_right")) y = op1(OP_NEG, y);
            Wire n = op2(OP_AND, y, num(bits - 1));
            Wire inv = op2(OP_AND, op1(OP_NEG, y), num(bits - 1));
            w = op2(OP_OR, op2(OP_SHL, x, n), op2(OP_LSR, x, inv));
        }
    }
    return value(t, narrow(t, w));
}
