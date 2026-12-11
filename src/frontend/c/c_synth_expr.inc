/* ============================================================================
 * Expression & LValue Synthesis
 * ============================================================================ */
static ExprVal synth_expr(void);
static ExprVal synth_assign(void);
static ExprVal synth_cond(void);
static ExprVal synth_unary(void);
static void    synth_stmt(void);
static void    synth_stmt_value(ExprVal *value);
static void    synth_block(ExprVal *value);
/* The function body shares its scope with the parameters; nested blocks do
 * not. */
static void    synth_block_in_scope(ExprVal *value, bool same_scope);
static bool    fn_signature_matches(CType old_ret, uint8_t old_np, uint32_t old_off,
                                    bool old_va, CType new_ret, uint8_t new_np,
                                    uint32_t new_off, bool new_va);
static uint32_t reserve_local_storage(CType type, uint8_t requested);
static uint32_t parse_label_address(void);
static uint16_t lval_address(LVal lv);
static void emit_object_copy(uint16_t dst, uint16_t src, uint32_t bytes, uint8_t dst_aux, uint8_t src_aux);
static void emit_struct_copy(uint16_t dst_addr, uint16_t src_addr, uint32_t bytes);

static uint8_t volatile_mem_aux(CType type) {
    return cf_volatile_qualified(type) ? MEM_AUX_VOLATILE : 0;
}

static bool is_va_list(CType type) {
    if (uses_sysv_va_record())
        return type.base == TY_ARM_VA_LIST && !type.ptr_to_arr &&
               (type.is_array ? type.ptr_depth == 0 && !type.inner_shape : type.ptr_depth == 1);
    CType builtin = builtin_va_list_type();
    return type.base == builtin.base && type.ptr_depth == builtin.ptr_depth &&
           !type.is_array;
}

static uint64_t bit_mask(unsigned bits) {
    return UINT64_MAX >> (64 - bits);
}

static uint16_t mask_wire(uint16_t wire, uint64_t mask) {
    if (mask == UINT64_MAX) return wire;
    return emit_node(OP_AND, FLAG_PURE, 0, wire, emit_const_int((int64_t)mask), WIRE_NONE, 0);
}

static uint16_t narrow_bitfield(LVal lv, uint16_t wire) {
    unsigned width = (unsigned)lv.slot >> 3;
    if (ty_is_unsigned(lv.type)) return mask_wire(wire, bit_mask(width));
    if (width == 64) return wire;
    wire = emit_node(OP_SHL_IMM, FLAG_PURE, 64 - width, wire, WIRE_NONE, WIRE_NONE, 0);
    return emit_node(OP_ASR_IMM, FLAG_PURE, 64 - width, wire, WIRE_NONE, WIRE_NONE, 0);
}

/* Access only the bytes the field occupies, even at the end of a packed type. */
static uint16_t access_bitfield(LVal lv, uint16_t value) {
    unsigned width = (unsigned)lv.slot >> 3;
    unsigned shift = (unsigned)lv.slot & 7;
    uint16_t result = WIRE_NONE;
    uint8_t vaux = volatile_mem_aux(lv.type);
    for (unsigned done = 0; done < width; shift = 0) {
        unsigned bytes = (width - done + shift + 7) / 8;
        unsigned size = bytes >= 8 ? 8 : bytes >= 4 ? 4 : bytes >= 2 ? 2 : 1;
        unsigned count = size * 8 - shift;
        if (count > width - done) count = width - done;
        uint8_t mk = size == 8 ? MEM_I64 : size == 4 ? MEM_U32 : size == 2 ? MEM_U16 : MEM_U8;
        uint64_t mask = bit_mask(count);
        bool store = value != WIRE_NONE;
        uint16_t old = WIRE_NONE;
        if (!store || count != size * 8)
            old = emit_node(OP_MEM_LD, vaux ? 0 : FLAG_PURE, MEM_AUX(mk, lv.scale) | vaux,
                            lv.addr_wire, lv.idx_wire, WIRE_NONE, lv.offset);
        if (store) {
            uint16_t piece = value;
            if (done) piece = emit_node(OP_LSR_IMM, FLAG_PURE, done, piece, WIRE_NONE, WIRE_NONE, 0);
            if (old != WIRE_NONE) {
                piece = mask_wire(piece, mask);
                if (shift) piece = emit_node(OP_SHL_IMM, FLAG_PURE, shift, piece, WIRE_NONE, WIRE_NONE, 0);
                old = mask_wire(old, ~(mask << shift));
                piece = emit_node(OP_OR, FLAG_PURE, 0, old, piece, WIRE_NONE, 0);
            }
            emit_node(OP_MEM_ST, 0, MEM_AUX(mk, lv.scale) | vaux, lv.addr_wire, lv.idx_wire, piece, lv.offset);
        } else {
            if (shift) old = emit_node(OP_LSR_IMM, FLAG_PURE, shift, old, WIRE_NONE, WIRE_NONE, 0);
            if (count + shift < size * 8) old = mask_wire(old, mask);
            if (done) {
                old = emit_node(OP_SHL_IMM, FLAG_PURE, done, old, WIRE_NONE, WIRE_NONE, 0);
                result = emit_node(OP_OR, FLAG_PURE, 0, result, old, WIRE_NONE, 0);
            } else {
                result = old;
            }
        }
        lv.offset += size;
        done += count;
    }
    return value != WIRE_NONE || ty_is_unsigned(lv.type) ? result : narrow_bitfield(lv, result);
}

static uint16_t emit_atomic(uint8_t op, CType type, uint16_t addr, uint16_t value, int order) {
    uint8_t mk = type_to_mem_kind(type);
    uint16_t wire = emit_node(op, 0, mk, addr, value, WIRE_NONE, order);
    /* The atomic result is one machine word: U64 on LP64, U32 on ILP32.
     * Coercing from TY_U64 on IA-32 treats the 32-bit result as the low half
     * of an 8-byte pair and materialises the bogus high half from the stack. */
    if (op != OP_ATOMIC_ST && !ty_is_unsigned(type))
        wire = coerce_wire(wire, word_int_type(true), type);
    return wire;
}

static uint16_t atomic_addend(CType type, ExprVal delta, bool subtract) {
    uint16_t step = coerce_wire(delta.wire, delta.type, type.ptr_depth
                                    ? make_type(cf_target_ilp32() ? TY_U32 : TY_I64)
                                    : type);
    if (type.ptr_depth) {
        uint32_t stride = cf_type_size(cf_deref_type(type));
        if (stride != 1)
            step = emit_node(OP_MUL, FLAG_PURE, 0, step, emit_const_int(stride), WIRE_NONE, 0);
    }
    return subtract ? emit_node(OP_NEG, FLAG_PURE, 0, step, WIRE_NONE, WIRE_NONE, 0) : step;
}

static ExprVal atomic_update(LVal lv, ExprVal delta, bool subtract, bool return_new) {
    CType type = lv.type;
    type.atomic_level = 0;
    if (!type.ptr_depth && type.base == TY_BOOL)
        cf_die((int)cur_line(), "atomic arithmetic requires an integer other than _Bool or a pointer");
    uint16_t step = atomic_addend(type, delta, subtract);
    uint16_t value = emit_atomic(OP_ATOMIC_ADD, type, lval_address(lv), step, ATOMIC_SEQ_CST);
    if (return_new) {
        value = emit_node(OP_ADD, FLAG_PURE, 0, value, step, WIRE_NONE, 0);
        value = coerce_wire(value, word_int_type(false), type);
    }
    return (ExprVal){value, type};
}

static uint16_t atomic_new_value(enum AtomicRmw rmw, CType type, uint16_t old, uint16_t value);

/* &=, |= and ^= on an atomic object. */
static ExprVal atomic_bitwise_update(LVal lv, ExprVal operand, uint16_t aop) {
    CType type = lv.type;
    type.atomic_level = 0;
    if (type.ptr_depth || type.base == TY_BOOL)
        cf_die((int)cur_line(), "atomic bitwise assignment requires an integer other than _Bool");
    enum AtomicRmw rmw = aop == TOK_AMPEQ ? ATOMIC_RMW_AND : aop == TOK_PIPEEQ ? ATOMIC_RMW_OR : ATOMIC_RMW_XOR;
    uint16_t value = coerce_wire(operand.wire, operand.type, type);
    uint16_t old = emit_atomic(OP_ATOMIC_RMW, type, lval_address(lv), value,
                               ATOMIC_SEQ_CST | (int)rmw << ATOMIC_ORDER_BITS);
    return (ExprVal){atomic_new_value(rmw, type, old, value), type};
}

static uint16_t emit_mem_load(LVal lv) {
    if (ty_is_quad(lv.type) || ty_is_wide_int(lv.type)) return lval_address(lv);
    if (lv.kind == LV_BITFIELD) return access_bitfield(lv, WIRE_NONE);
    if (atomic_object(lv.type))
        return emit_atomic(OP_ATOMIC_LD, lv.type, lval_address(lv), WIRE_NONE, ATOMIC_SEQ_CST);
    uint8_t mk = type_to_mem_kind(lv.type);
    uint8_t vaux = volatile_mem_aux(lv.type);
    uint8_t fl = type_wire_flags(lv.type) | (vaux ? 0 : FLAG_PURE);
    if (mk == MEM_U8 || mk == MEM_U16 || mk == MEM_U32) fl |= FLAG_NONNEG;
    return emit_node(OP_MEM_LD, fl, MEM_AUX(mk, lv.scale) | vaux,
                     lv.addr_wire, lv.idx_wire, WIRE_NONE, lv.offset);
}

static void emit_mem_store(LVal lv, uint16_t val_wire) {
    if (ty_is_quad(lv.type) || ty_is_wide_int(lv.type)) {
        /* Wide integers are one logical object split into two words, so the
         * copy must not be forwarded half-by-half. */
        uint8_t aux = ty_is_wide_int(lv.type) ? MEM_AUX_VOLATILE : volatile_mem_aux(lv.type);
        emit_object_copy(lval_address(lv), val_wire, ty_is_quad(lv.type) ? 16u : 8u, aux, 0);
        return;
    }
    if (lv.kind == LV_BITFIELD) {
        if (s_check_overflow && lv.type.base != TY_BOOL && !ty_is_unsigned(lv.type))
            check_signed_range(val_wire, (unsigned)lv.slot >> 3, false);
        access_bitfield(lv, val_wire);
        return;
    }
    if (atomic_object(lv.type)) {
        emit_atomic(OP_ATOMIC_ST, lv.type, lval_address(lv), val_wire, ATOMIC_SEQ_CST);
        return;
    }
    uint8_t mk = type_to_mem_kind(lv.type);
    uint8_t fl = type_wire_flags(lv.type);
    emit_node(OP_MEM_ST, fl, MEM_AUX(mk, lv.scale) | volatile_mem_aux(lv.type),
              lv.addr_wire, lv.idx_wire, val_wire, lv.offset);
}

static uint16_t lval_address(LVal lv) {
    if (lv.kind == LV_BITFIELD) cf_die((int)cur_line(), "cannot take the address of a bit-field");
    if (lv.kind != LV_MEM) {
        cf_die((int)cur_line(), "cannot take address of non-memory expression");
    }
    uint16_t addr = lv.addr_wire;
    if (lv.idx_wire != WIRE_NONE) {
        uint16_t scaled = lv.idx_wire;
        if (lv.scale > 0) {
            scaled = emit_node(OP_SHL_IMM, FLAG_PURE, lv.scale, lv.idx_wire, WIRE_NONE, WIRE_NONE, 0);
        }
        addr = emit_node(OP_ADD, FLAG_PURE, 0, addr, scaled, WIRE_NONE, 0);
    }
    if (lv.offset != 0) {
        uint16_t c = emit_const_int(lv.offset);
        addr = emit_node(OP_ADD, FLAG_PURE, 0, addr, c, WIRE_NONE, 0);
    }
    return addr;
}

static LVal member_lval(const StructField *field, uint16_t base) {
    LVal lv = {LV_MEM, 0, base, WIRE_NONE, (int32_t)field->offset, 0, field->type};
    if (field->bit_size) {
        lv.kind = LV_BITFIELD;
        lv.slot = ((field->bit_size - 1) << 3) | field->bit_shift;
    }
    return lv;
}

static void emit_object_copy(uint16_t dst_addr, uint16_t src_addr, uint32_t bytes,
                             uint8_t dst_aux, uint8_t src_aux) {
    bool ordinary = !(dst_aux | src_aux);
    if (ordinary && dst_addr == src_addr) return;
    /* Small copies stay unrolled so store-to-load forwarding and the load-CSE
     * passes keep seeing plain MEM_LD/MEM_ST; anything bigger becomes one
     * block node, which the backends lower to a tight register loop. */
    if (ordinary && cf_bulk_mem_ok() && bytes > 64) {
        emit_node(OP_MEM_BLOCK, 0, 0, dst_addr, src_addr, WIRE_NONE, (int32_t)bytes);
        return;
    }
    if (ordinary && cf_batches_object_ir() && bytes > 4) {
        emit_node(OP_MEM_BLOCK, 0, 0, dst_addr, src_addr, WIRE_NONE, (int32_t)bytes);
        return;
    }
    uint32_t word = cf_target_ilp32() ? 4u : 8u;
    for (uint32_t off = 0; off < bytes;) {
        uint32_t left = bytes - off;
        uint32_t width = left >= word ? word : left >= 4 ? 4 : 1;
        uint8_t mk = width == 8 ? MEM_I64 : width == 4 ? MEM_U32 : MEM_U8;
        uint16_t v = emit_node(OP_MEM_LD, src_aux ? 0 : FLAG_PURE, MEM_AUX(mk, 0) | src_aux,
                               src_addr, WIRE_NONE, WIRE_NONE, (int32_t)off);
        emit_node(OP_MEM_ST, 0, MEM_AUX(mk, 0) | dst_aux,
                  dst_addr, WIRE_NONE, v, (int32_t)off);
        off += width;
    }
}

static void emit_struct_copy(uint16_t dst_addr, uint16_t src_addr, uint32_t bytes) {
    emit_object_copy(dst_addr, src_addr, bytes, 0, 0);
}

static ExprVal lval_to_rval(LVal lv) {
    ExprVal ev;
    ev.type = lv.type;
    if (lv.kind == LV_FLOP) {
        ev.wire = read_flop((uint16_t)lv.slot);
        return ev;
    }
    if (lv.type.is_array && !lv.type.ptr_to_arr) {
        /* Array objects decay to address (cf_ptr_to keeps the row shape for 2-D
         * arrays: T[M][N] decays to T(*)[N], so a second subscript chains
         * through it); structs pass around by address internally. A pointer to
         * array (ptr_to_arr) is an ordinary 8-byte pointer value, loaded. */
        ev.wire = lval_address(lv);
        ev.type = cf_ptr_to(lv.type);
        return ev;
    }
    if (ty_is_struct(lv.type) || ty_is_quad(lv.type) || ty_is_wide_int(lv.type)) {
        ev.wire = lval_address(lv);
        if (cf_volatile_qualified(lv.type)) {
            uint32_t off = reserve_local_storage(lv.type, 0);
            uint16_t copy = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
            emit_object_copy(copy, ev.wire, cf_type_size(lv.type), 0, MEM_AUX_VOLATILE);
            ev.wire = copy;
            cf_unqualify_volatile(&ev.type);
        }
        return ev;
    }
    ev.wire = emit_mem_load(lv);
    if (atomic_object(ev.type)) ev.type.atomic_level = 0;
    cf_unqualify_volatile(&ev.type);
    if (lv.kind == LV_BITFIELD && (lv.slot >> 3) < 32 && cf_type_size(lv.type) <= 4)
        ev.type = make_type(TY_I32);
    return ev;
}

static CF_NOINLINE ExprVal synth_call_by_name(CfStr name, uint32_t line, uint32_t bucket);
static CF_NOINLINE ExprVal finish_call_by_name(CfStr name, uint32_t line, uint32_t bucket, const ExprVal *args,
                                               uint8_t nargs);

/* Parse postfix / primary returning either LVal (if out_lv != NULL and lvalue) or ExprVal */
static CType fn_ptr_type_for_core(int cid) {
    const IPCore *c = &g_cf.cores[cid];
    FnSig sig = {.ret_type = c->ret_type, .param_offset = c->param_offset,
                 .num_params = c->num_params, .is_variadic = c->is_variadic};
    return (CType){.base = TY_VOID, .ptr_depth = 1, .fn_sig = cf_register_fn_sig(sig)};
}

static CType fn_ptr_type_for_extern(int eid) {
    const ExternFn *ef = &g_cf.externs[eid];
    FnSig sig = {.ret_type = ef->ret_type, .param_offset = ef->param_offset,
                 .num_params = ef->num_params, .is_variadic = ef->is_variadic};
    return (CType){.base = TY_VOID, .ptr_depth = 1, .fn_sig = cf_register_fn_sig(sig)};
}

/* C99 requires an argument count that exactly matches the prototype.  A
 * mismatch used to pass silently: the missing register kept whatever the caller
 * last left there, so `f(1)` for `int f(int, int)` read a garbage second
 * argument, and an extra argument was simply dropped.
 *
 * `num_params == 0` is deliberately left alone: `int f()` is an *unspecified*
 * parameter list in C99 (not a zero-argument one) and calling it with arguments
 * is legal, so we cannot tell a prototype from an old-style declaration.
 * Variadic callees only get the lower-bound check. */
static void check_call_arity(int line, CfStr name, unsigned nargs,
                             uint8_t num_params, bool variadic) {
    if (num_params == 0) return;
    if (variadic) {
        if (nargs < (unsigned)num_params)
            cf_die(line, "'%.*s' expects at least %u argument(s), got %u",
                   CF_STR_FMT(name), (unsigned)num_params, nargs);
        return;
    }
    if (nargs != (unsigned)num_params)
        cf_die(line, "'%.*s' expects %u argument(s), got %u",
               CF_STR_FMT(name), (unsigned)num_params, nargs);
}

/* An extern or indirect call's result is only defined in the low bits of x0 for
 * types narrower than 64 bits -- the AAPCS64/SysV upper bits are unspecified,
 * and real callees genuinely differ: Darwin's strcmp returns -1 as a full
 * 64-bit -1 while ASan's interceptor zero-extends it, so `strcmp("abc","abd")
 * < 0` used to answer differently depending only on which strcmp got bound.
 * CFabric compared the raw wire, so normalise it to the declared width.
 * 64-bit integers, pointers, floats, void and struct returns are left alone. */
/* Integers narrower than 64 bits arrive from other code with their upper
 * bits unspecified: AAPCS64 and SysV x86-64 leave them so for arguments and
 * results alike. */
static uint16_t normalize_incoming(uint16_t w, CType t) {
    if (t.base == TY_VOID && t.ptr_depth == 0) return w;
    if (ty_is_float(t) || ty_is_struct(t)) return w;
    if (t.ptr_depth > 0 || t.is_array) return w;
    uint32_t size = cf_type_size(t);
    if (size >= 8) return w;
    bool uns = ty_is_unsigned(t);
    uint16_t op = size == 1 ? (uns ? OP_UXTB : OP_SXTB) : size == 2 ? (uns ? OP_UXTH : OP_SXTH)
                                                                    : (uns ? OP_UXTW : OP_SXTW);
    return emit_node(op, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
}

static CType promote_vararg(CType type) {
    if (ty_is_f32(type)) return make_type(TY_F64);
    if (!ty_is_ptr_or_arr(type) && !ty_is_struct(type) && cf_type_size(type) < 4)
        return make_type(TY_I32);
    return type;
}

static CType variadic_arg_type(CType type) {
    reject_unsupported_long_double(type, "variadic argument");
    return promote_vararg(type);
}

static uint16_t external_arg(ExprVal arg, CType type) {
    uint16_t wire = convert_value(arg.wire, arg.type, type);
    if (uses_arm_va_record() && is_va_list(type)) {
        uint16_t copy = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                  (int32_t)reserve_local_storage(type, 0));
        emit_struct_copy(copy, wire, (uint32_t)sizeof(ArmVaList));
        return copy;
    }
    return wire;
}

/* Windows arm64 passes every argument of a variadic function, floating point
 * included, in x0-x7 and then in 8-byte stack slots. */
static bool variadic_args_in_gprs(bool variadic) {
    return variadic && g_cf.target_arch == ARCH_ARM64 && cf_target_windows();
}

static uint16_t emit_typed_arg(CType type, uint16_t wire, uint8_t *gp, uint8_t *fp) {
    bool quad = ty_is_quad(type);
    uint8_t flags = type_wire_flags(type);
    /* SysV x86-64 passes x87 `long double` in memory: it consumes neither a
     * GPR nor an XMM slot (and must not shift later arguments' indices). */
    uint8_t index;
    if (quad && cf_uses_x87_quad()) index = 0;
    else if (quad || (flags & FLAG_FLOAT)) index = (*fp)++;
    else index = (*gp)++;
    uint32_t size = 0;
    if ((g_cf.target_arch == ARCH_CUDA || (CF_ABI_DARWIN && g_cf.target_arch == ARCH_ARM64)) &&
        !ty_is_struct(type))
        size = ty_is_ptr_or_arr(type) ? 8u : cf_type_size(type);
    /* IA-32 cdecl passes structs by value on the stack: tell the backend how
     * many bytes to push so a GCC/libgcc callee sees the real ABI layout.
     * The size is encoded as a negative imm so it can never be confused with
     * the wide-integer marker (imm == 8). aux stays a plain register index. */
    bool struct_arg = ty_is_struct(type) && g_cf.target_arch == ARCH_X86;
    if (struct_arg) size = cf_type_size(type);
    /* Wide integers are addressed objects: the IA-32 emitter pushes both
     * words when imm == 8. */
    if (ty_is_wide_int(type)) size = 8;
    return emit_node(OP_ARG, flags, index | (quad ? ARG_QUAD : 0),
                     wire, WIRE_NONE, WIRE_NONE,
                     struct_arg ? -(int32_t)size : (int32_t)size);
}

#ifdef CF_EMBED
#include "embed/c_abi.inc"
#endif

static uint16_t quad_result_slot(CType type) {
    if (!ty_is_quad(type)) return WIRE_NONE;
    return emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                     (int32_t)reserve_local_storage(type, 0));
}

/* x86-64: x87 extended-precision operations.  `long double` values are the
 * addresses of 16-byte objects, so arithmetic consumes two addresses and
 * writes the result slot passed as in2. */
static uint16_t x87_node(uint8_t sub, uint8_t flags, uint16_t in0, uint16_t in1,
                         uint16_t in2) {
    return emit_node(OP_X87, flags, sub, in0, in1, in2, 0);
}

static uint16_t quad_libcall(const char *symbol, CType result, const ExprVal *args, uint8_t count) {
    CfStr name = cf_str_cstr(symbol);
    int id = cf_synth_find_symbol(SYM_EXTERN, name);
    if (id < 0) {
        if (g_cf.extern_count >= MAX_EXTERNS) cf_die((int)cur_line(), "too many externs");
        id = (int)g_cf.extern_count++;
        ExternFn *fn = &g_cf.externs[id];
        memset(fn, 0, sizeof(*fn));
        sym_index_add(SYM_EXTERN, id, cf_str_terminate(fn->name, name));
        fn->ret_type = result;
        fn->num_params = count;
        fn->param_offset = cf_reserve_param_types(count);
        for (uint8_t i = 0; i < count; i++) g_cf.param_types[fn->param_offset + i] = args[i].type;
    }
    uint16_t quad = quad_result_slot(result);
    uint8_t gp = 0, fp = 0;
    for (uint8_t i = 0; i < count; i++) {
        uint16_t arg = emit_typed_arg(args[i].type, args[i].wire, &gp, &fp);
        g_cf.nodes[arg].next = UINT16_MAX;
    }
    uint16_t call = emit_node(OP_EXTERN_CALL, type_wire_flags(result), count,
                              WIRE_NONE, WIRE_NONE, quad, id);
    g_cf.nodes[call].next = 0;
    return quad != WIRE_NONE ? quad : normalize_incoming(call, result);
}

static uint16_t quad_half(uint16_t address, int32_t offset) {
    return emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_I64, 0), address, WIRE_NONE, WIRE_NONE, offset);
}

static uint16_t quad_magnitude_high(uint16_t address) {
    return emit_node(OP_AND, FLAG_PURE, 0, quad_half(address, 8), emit_const_int(INT64_MAX), WIRE_NONE, 0);
}

static uint16_t quad_truth(uint16_t address) {
    if (cf_uses_x87_quad())
        return x87_node(X87_TRUTH, FLAG_PURE | FLAG_BOOL, address, WIRE_NONE, WIRE_NONE);
    uint16_t bits = emit_node(OP_OR, FLAG_PURE, 0, quad_half(address, 0),
                              quad_magnitude_high(address), WIRE_NONE, 0);
    return emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE, bits, WIRE_NONE, WIRE_NONE, 0);
}

static uint16_t convert_quad(uint16_t wire, CType from, CType to) {
    if (ty_is_quad(from) && ty_is_quad(to)) return wire;
    if (ty_is_ptr_or_arr(from) || ty_is_ptr_or_arr(to) || ty_is_struct(from) || ty_is_struct(to))
        cf_die((int)cur_line(), "invalid long double conversion");
    if (cf_uses_x87_quad()) {
        if (ty_is_quad(to)) {
            uint16_t slot = quad_result_slot(to);
            if (ty_is_float(from)) {
                bool f32 = ty_is_f32(from);
                /* The node's result is the result slot's address, an integer:
                 * FLAG_FLOAT here would make PnR hand it an XMM register. */
                return x87_node(f32 ? X87_FROM_F32 : X87_FROM_F64,
                                0, wire, WIRE_NONE, slot);
            }
            CType integer = make_type(ty_is_unsigned(from) ? TY_U64 : TY_I64);
            wire = coerce_wire(wire, from, integer);
            return x87_node(ty_is_unsigned(integer) ? X87_FROM_U64 : X87_FROM_I64,
                            0, wire, WIRE_NONE, slot);
        }
        if (to.base == TY_BOOL) return quad_truth(wire);
        if (ty_is_float(to)) {
            bool f32 = ty_is_f32(to);
            return x87_node(f32 ? X87_TO_F32 : X87_TO_F64,
                            FLAG_PURE | (f32 ? FLAG_FLOAT | FLAG_F32 : FLAG_FLOAT),
                            wire, WIRE_NONE, WIRE_NONE);
        }
        CType integer = make_type(ty_is_unsigned(to) ? TY_U64 : TY_I64);
        uint16_t r = x87_node(ty_is_unsigned(to) ? X87_TO_U64 : X87_TO_I64,
                              FLAG_PURE, wire, WIRE_NONE, WIRE_NONE);
        return coerce_wire(r, integer, to);
    }
    const char *symbol;
    CType result = to;
    if (ty_is_quad(to)) {
        if (ty_is_float(from)) {
            symbol = ty_is_f32(from) ? "__extendsftf2" : "__extenddftf2";
        } else {
            CType integer = make_type(ty_is_unsigned(from) ? TY_U64 : TY_I64);
            symbol = ty_is_unsigned(from) ? "__floatunditf" : "__floatditf";
            wire = coerce_wire(wire, from, integer);
            from = integer;
        }
    } else if (to.base == TY_BOOL) {
        return quad_truth(wire);
    } else if (ty_is_float(to)) {
        symbol = ty_is_f32(to) ? "__trunctfsf2" : "__trunctfdf2";
    } else {
        result = make_type(ty_is_unsigned(to) ? TY_U64 : TY_I64);
        symbol = ty_is_unsigned(to) ? "__fixunstfdi" : "__fixtfdi";
    }
    ExprVal arg = {wire, from};
    wire = quad_libcall(symbol, result, &arg, 1);
    return result.base == to.base ? wire : coerce_wire(wire, result, to);
}

/* --- 64-bit integers on IA-32 ------------------------------------------------
 * Values are addresses of 8-byte objects.  Every access materialises a fresh
 * stack address so that a wire can never be spilled, recycled, and then read
 * back as if it still held the object's base.
 */
static uint16_t wide_slot(void) {
    return emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                     (int32_t)reserve_local_storage(make_type(TY_I64), 0));
}
static uint16_t wide_addr(uint16_t handle) {
    const Node *h = &g_cf.nodes[handle];
    /* A stack slot is materialised fresh so a recycled wire can never be read
     * back as a stale base.  Anything else is already an ordinary address
     * value (e.g. &member for a wide lvalue): use it as-is - its `imm` field
     * belongs to whatever node it is, not to a stack offset. */
    if (h->op != OP_STACK_ADDR) return handle;
    return emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, h->imm);
}
/* The two halves are separate 4-byte accesses to one logical 8-byte object.
 * Marking them volatile keeps the word-granular optimizer from forwarding or
 * eliminating one half based on the other. */
static uint16_t wide_ld(uint16_t handle, int32_t off) {
    return emit_node(OP_MEM_LD, 0, MEM_AUX(MEM_U32, 0) | MEM_AUX_VOLATILE,
                     wide_addr(handle), WIRE_NONE, WIRE_NONE, off);
}
static void wide_st(uint16_t handle, int32_t off, uint16_t value) {
    emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U32, 0) | MEM_AUX_VOLATILE,
              wide_addr(handle), WIRE_NONE, value, off);
}
static uint16_t wide_make(uint16_t lo, uint16_t hi) {
    uint16_t a = wide_slot();
    wide_st(a, 0, lo);
    wide_st(a, 4, hi);
    return a;
}
/* A count register kept in its own stack slot: the shift loop reads and
 * decrements it, so it must not live in a register across the loop. */
static uint16_t wide_addr_cnt(uint32_t off) {
    return emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
}
static uint16_t wide_from_const(uint64_t bits) {
    return wide_make(emit_const_int((int64_t)(uint32_t)bits),
                     emit_const_int((int64_t)(uint32_t)(bits >> 32)));
}
static uint16_t wide_truth(uint16_t handle) {
    uint16_t bits = emit_node(OP_OR, FLAG_PURE, 0, wide_ld(handle, 0), wide_ld(handle, 4), WIRE_NONE, 0);
    return emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE, bits, WIRE_NONE, WIRE_NONE, 0);
}
static uint16_t wide_result_slot(CType type) {
    if (!ty_is_wide_int(type)) return WIRE_NONE;
    return wide_slot();
}

static uint16_t convert_wide(uint16_t w, CType from, CType to) {
    if (ty_is_wide_int(from) && ty_is_wide_int(to)) return w;
    if (ty_is_wide_int(to)) {
        if (ty_is_float(from) || ty_is_quad(from))
            cf_die((int)cur_line(), "conversion between 64-bit integers and floating point is not implemented yet");
        bool extend = !ty_is_unsigned(from) && !ty_is_ptr_or_arr(from) && from.base != TY_BOOL;
        if (extend) w = coerce_wire(w, from, make_type(TY_I32));
        uint16_t hi = extend ? emit_node(OP_ASR_IMM, FLAG_PURE, 31, w, WIRE_NONE, WIRE_NONE, 0)
                             : emit_const_int(0);
        return wide_make(w, hi);
    }
    if (ty_is_wide_int(from)) {
        if (to.base == TY_BOOL) return wide_truth(w);
        if (ty_is_float(to) || ty_is_quad(to))
            cf_die((int)cur_line(), "conversion between 64-bit integers and floating point is not implemented yet");
        return coerce_wire(wide_ld(w, 0), make_type(ty_is_unsigned(from) ? TY_U32 : TY_I32), to);
    }
    return w;
}

/* a < b as a boolean wire. */
static uint16_t wide_lt(uint16_t a, uint16_t b, bool is_unsigned) {
    uint16_t ah = wide_ld(a, 4), bh = wide_ld(b, 4);
    uint16_t al = wide_ld(a, 0), bl = wide_ld(b, 0);
    uint16_t hi_lt = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, is_unsigned ? CC_LO : CC_LT,
                               ah, bh, WIRE_NONE, 0);
    uint16_t hi_eq = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ah, bh, WIRE_NONE, 0);
    uint16_t lo_lt = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, al, bl, WIRE_NONE, 0);
    return emit_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, hi_lt,
                     emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, hi_eq, lo_lt, WIRE_NONE, 0),
                     WIRE_NONE, 0);
}

static ExprVal wide_shift(ExprVal lhs, ExprVal rhs, bool left, bool arith) {
    if (!ty_is_wide_int(lhs.type)) {
        uint16_t cnt = convert_wide(rhs.wire, rhs.type, make_type(TY_U32));
        uint16_t w = emit_node(left ? OP_SHL : (arith ? OP_ASR : OP_LSR), FLAG_PURE, 0,
                               lhs.wire, cnt, WIRE_NONE, 0);
        return (ExprVal){ w, make_type(TY_I32) };
    }
    uint16_t src = convert_wide(lhs.wire, lhs.type, make_type(TY_I64));
    /* Constant counts are the common case: unroll them into a handful of
     * machine-word shifts instead of the runtime bit-at-a-time loop. */
    const Node *cn = &g_cf.nodes[rhs.wire];
    int64_t kconst = -1;
    if (cn->op == OP_CONST && !(cn->flags & FLAG_FLOAT)) kconst = g_cf.consts[cn->imm];
    else if (cn->op == OP_AND && g_cf.nodes[cn->in1].op == OP_CONST) {
        const Node *m = &g_cf.nodes[cn->in1];
        if (g_cf.consts[m->imm] == 63 && g_cf.nodes[cn->in0].op == OP_CONST)
            kconst = g_cf.consts[g_cf.nodes[cn->in0].imm] & 63;
    }
    if (kconst >= 0) {
        unsigned k = (unsigned)(kconst & 63);
        uint16_t lo = wide_ld(src, 0), hi = wide_ld(src, 4);
        if (k == 0) return (ExprVal){ wide_make(lo, hi), lhs.type };
        uint16_t nlo, nhi;
        if (left) {
            if (k < 32) {
                nlo = emit_node(OP_SHL_IMM, FLAG_PURE, k, lo, WIRE_NONE, WIRE_NONE, 0);
                nhi = emit_node(OP_OR, FLAG_PURE, 0,
                                emit_node(OP_SHL_IMM, FLAG_PURE, k, hi, WIRE_NONE, WIRE_NONE, 0),
                                emit_node(OP_LSR_IMM, FLAG_PURE, 32 - k, lo, WIRE_NONE, WIRE_NONE, 0),
                                WIRE_NONE, 0);
            } else if (k == 32) {
                nlo = emit_const_int(0); nhi = lo;
            } else {
                nlo = emit_const_int(0);
                nhi = emit_node(OP_SHL_IMM, FLAG_PURE, k - 32, lo, WIRE_NONE, WIRE_NONE, 0);
            }
        } else if (k < 32) {
            nlo = emit_node(OP_OR, FLAG_PURE, 0,
                            emit_node(OP_LSR_IMM, FLAG_PURE, k, lo, WIRE_NONE, WIRE_NONE, 0),
                            emit_node(OP_SHL_IMM, FLAG_PURE, 32 - k, hi, WIRE_NONE, WIRE_NONE, 0),
                            WIRE_NONE, 0);
            nhi = emit_node(arith ? OP_ASR_IMM : OP_LSR_IMM, FLAG_PURE, k, hi, WIRE_NONE, WIRE_NONE, 0);
        } else if (k == 32) {
            nlo = hi;
            nhi = arith ? emit_node(OP_ASR_IMM, FLAG_PURE, 31, hi, WIRE_NONE, WIRE_NONE, 0)
                        : emit_const_int(0);
        } else {
            nlo = arith ? emit_node(OP_ASR_IMM, FLAG_PURE, k - 32, hi, WIRE_NONE, WIRE_NONE, 0)
                        : emit_node(OP_LSR_IMM, FLAG_PURE, k - 32, hi, WIRE_NONE, WIRE_NONE, 0);
            nhi = arith ? emit_node(OP_ASR_IMM, FLAG_PURE, 31, hi, WIRE_NONE, WIRE_NONE, 0)
                        : emit_const_int(0);
        }
        return (ExprVal){ wide_make(nlo, nhi), lhs.type };
    }
    uint16_t cnt = emit_node(OP_AND, FLAG_PURE, 0,
                             convert_wide(rhs.wire, rhs.type, make_type(TY_U32)),
                             emit_const_int(63), WIRE_NONE, 0);
    uint32_t cnt_off = reserve_local_storage(make_type(TY_U32), 0);
    uint16_t cnt_addr = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                  (int32_t)cnt_off);
    emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U32, 0), cnt_addr, WIRE_NONE, cnt, 0);
    uint16_t res = wide_make(wide_ld(src, 0), wide_ld(src, 4));

    uint32_t top = alloc_label(), end = alloc_label();
    emit_label(top);
    uint16_t c = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_U32, 0), wide_addr_cnt(cnt_off),
                           WIRE_NONE, WIRE_NONE, 0);
    emit_node(OP_BRZ, 0, 0, c, WIRE_NONE, WIRE_NONE, (int32_t)end);
    uint16_t lo = wide_ld(res, 0), hi = wide_ld(res, 4);
    uint16_t nlo, nhi;
    if (left) {
        nhi = emit_node(OP_OR, FLAG_PURE, 0,
                        emit_node(OP_SHL_IMM, FLAG_PURE, 1, hi, WIRE_NONE, WIRE_NONE, 0),
                        emit_node(OP_LSR_IMM, FLAG_PURE, 31, lo, WIRE_NONE, WIRE_NONE, 0),
                        WIRE_NONE, 0);
        nlo = emit_node(OP_SHL_IMM, FLAG_PURE, 1, lo, WIRE_NONE, WIRE_NONE, 0);
    } else {
        nlo = emit_node(OP_OR, FLAG_PURE, 0,
                        emit_node(OP_LSR_IMM, FLAG_PURE, 1, lo, WIRE_NONE, WIRE_NONE, 0),
                        emit_node(OP_SHL_IMM, FLAG_PURE, 31, hi, WIRE_NONE, WIRE_NONE, 0),
                        WIRE_NONE, 0);
        nhi = emit_node(arith ? OP_ASR_IMM : OP_LSR_IMM, FLAG_PURE, 1, hi, WIRE_NONE, WIRE_NONE, 0);
    }
    wide_st(res, 0, nlo);
    wide_st(res, 4, nhi);
    uint16_t cnt2 = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_U32, 0), wide_addr_cnt(cnt_off),
                              WIRE_NONE, WIRE_NONE, 0);
    emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U32, 0), wide_addr_cnt(cnt_off), WIRE_NONE,
              emit_node(OP_SUB, FLAG_PURE, 0, cnt2, emit_const_int(1), WIRE_NONE, 0), 0);
    emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)top);
    emit_label(end);
    return (ExprVal){ res, lhs.type };
}

static ExprVal wide_binary(uint16_t op, ExprVal lhs, ExprVal rhs);

/* Unsigned 64-bit division by a restoring loop over the bits of `a`.  The
 * loop body is emitted once; `i` lives in its own stack slot. */
static uint16_t wide_udivmod(uint16_t a_in, uint16_t b_in, bool want_rem) {
    /* Loop-carried state lives in fixed slots and is updated in place, so both
     * sides of the `if` merge on the same memory (SSA wires cannot). */
    uint16_t q = wide_from_const(0);
    uint16_t r = wide_from_const(0);
    uint16_t x = wide_make(wide_ld(a_in, 0), wide_ld(a_in, 4));
    uint32_t i_off = reserve_local_storage(make_type(TY_U32), 0);
    emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U32, 0), wide_addr_cnt(i_off), WIRE_NONE,
              emit_const_int(64), 0);
    uint32_t top = alloc_label(), end = alloc_label(), skip = alloc_label();
    emit_label(top);
    uint16_t i = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_U32, 0), wide_addr_cnt(i_off),
                           WIRE_NONE, WIRE_NONE, 0);
    emit_node(OP_BRZ, 0, 0, i, WIRE_NONE, WIRE_NONE, (int32_t)end);
    emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U32, 0), wide_addr_cnt(i_off), WIRE_NONE,
              emit_node(OP_SUB, FLAG_PURE, 0, i, emit_const_int(1), WIRE_NONE, 0), 0);

    ExprVal one = { emit_const_int(1), make_type(TY_I32) };
    ExprVal sh63 = { emit_const_int(63), make_type(TY_I32) };
    CType u64 = make_type(TY_U64);

    /* r = (r << 1) | (x >> 63) */
    ExprVal rv = wide_binary(TOK_LSHIFT, (ExprVal){ r, u64 }, one);
    ExprVal tb = wide_binary(TOK_RSHIFT, (ExprVal){ x, u64 }, sh63);
    tb = wide_binary(TOK_AMP, tb, one);
    rv = wide_binary(TOK_PIPE, rv, tb);
    emit_object_copy(wide_addr(r), rv.wire, 8, 0, 0);
    /* x <<= 1; q <<= 1 */
    ExprVal xv = wide_binary(TOK_LSHIFT, (ExprVal){ x, u64 }, one);
    emit_object_copy(wide_addr(x), xv.wire, 8, 0, 0);
    ExprVal qv = wide_binary(TOK_LSHIFT, (ExprVal){ q, u64 }, one);
    emit_object_copy(wide_addr(q), qv.wire, 8, 0, 0);

    /* if (r < b) skip, else subtract (r == b must still subtract). */
    uint16_t lt = wide_lt(r, b_in, true);
    emit_node(OP_BRNZ, 0, 0, lt, WIRE_NONE, WIRE_NONE, (int32_t)skip);
    ExprVal diff = wide_binary(TOK_MINUS, (ExprVal){ r, u64 }, (ExprVal){ b_in, u64 });
    emit_object_copy(wide_addr(r), diff.wire, 8, 0, 0);
    ExprVal qor = wide_binary(TOK_PIPE, (ExprVal){ q, u64 }, one);
    emit_object_copy(wide_addr(q), qor.wire, 8, 0, 0);
    emit_label(skip);
    emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)top);
    emit_label(end);
    return want_rem ? r : q;
}

static ExprVal wide_binary(uint16_t op, ExprVal lhs, ExprVal rhs) {
    if (op == TOK_LSHIFT) return wide_shift(lhs, rhs, true, false);
    if (op == TOK_RSHIFT) return wide_shift(lhs, rhs, false, !ty_is_unsigned(lhs.type));

    CType wt = make_type((ty_is_unsigned(lhs.type) || ty_is_unsigned(rhs.type)) ? TY_U64 : TY_I64);
    uint16_t a = convert_wide(lhs.wire, lhs.type, wt);
    uint16_t b = convert_wide(rhs.wire, rhs.type, wt);
    if ((op == TOK_SLASH || op == TOK_PERCENT) && ty_is_wide_int(lhs.type)) {
        bool sgn = !ty_is_unsigned(wt);
        CType u64 = make_type(TY_U64);
        /* Work on magnitudes selected with branches (a MUX over handles would
         * select an address, not a value). */
        uint16_t ua = wide_make(wide_ld(a, 0), wide_ld(a, 4));
        uint16_t ub = wide_make(wide_ld(b, 0), wide_ld(b, 4));
        uint16_t neg_a = 0, neg_b = 0;
        if (sgn) {
            uint32_t la = alloc_label(), lb = alloc_label();
            neg_a = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, wide_ld(a, 4),
                              emit_const_int(0), WIRE_NONE, 0);
            emit_node(OP_BRZ, 0, 0, neg_a, WIRE_NONE, WIRE_NONE, (int32_t)la);
            /* Negate as 0 - a: `a - 0` would be a no-op. */
            emit_object_copy(wide_addr(ua),
                             wide_binary(TOK_MINUS, (ExprVal){wide_from_const(0), make_type(TY_I64)},
                                         (ExprVal){a, make_type(TY_I64)}).wire,
                             8, 0, 0);
            emit_label(la);
            neg_b = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, wide_ld(b, 4),
                              emit_const_int(0), WIRE_NONE, 0);
            emit_node(OP_BRZ, 0, 0, neg_b, WIRE_NONE, WIRE_NONE, (int32_t)lb);
            emit_object_copy(wide_addr(ub),
                             wide_binary(TOK_MINUS, (ExprVal){wide_from_const(0), make_type(TY_I64)},
                                         (ExprVal){b, make_type(TY_I64)}).wire,
                             8, 0, 0);
            emit_label(lb);
        }
        uint16_t res = wide_udivmod(ua, ub, op == TOK_PERCENT);
        if (sgn) {
            /* C: the quotient takes the sign of the dividend; the remainder
             * takes the sign of the dividend too. */
            uint16_t neg = op == TOK_PERCENT ? neg_a
                                            : emit_node(OP_XOR, FLAG_PURE | FLAG_BOOL, 0,
                                                        neg_a, neg_b, WIRE_NONE, 0);
            uint32_t done = alloc_label();
            emit_node(OP_BRZ, 0, 0, neg, WIRE_NONE, WIRE_NONE, (int32_t)done);
            emit_object_copy(wide_addr(res),
                             wide_binary(TOK_MINUS, (ExprVal){wide_from_const(0), make_type(TY_I64)},
                                         (ExprVal){res, make_type(TY_I64)}).wire,
                             8, 0, 0);
            emit_label(done);
        }
        (void)u64;
        return (ExprVal){ res, wt };
    }

    uint16_t al = wide_ld(a, 0), ah = wide_ld(a, 4);
    uint16_t bl = wide_ld(b, 0), bh = wide_ld(b, 4);
    uint16_t lo, hi;
    switch (op) {
    case TOK_PLUS:
        lo = emit_node(OP_ADD, FLAG_PURE, 0, al, bl, WIRE_NONE, 0);
        hi = emit_node(OP_ADD, FLAG_PURE, 0,
                       emit_node(OP_ADD, FLAG_PURE, 0, ah, bh, WIRE_NONE, 0),
                       emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, lo, al, WIRE_NONE, 0),
                       WIRE_NONE, 0);
        return (ExprVal){ wide_make(lo, hi), wt };
    case TOK_MINUS:
        lo = emit_node(OP_SUB, FLAG_PURE, 0, al, bl, WIRE_NONE, 0);
        hi = emit_node(OP_SUB, FLAG_PURE, 0,
                       emit_node(OP_SUB, FLAG_PURE, 0, ah, bh, WIRE_NONE, 0),
                       emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, al, bl, WIRE_NONE, 0),
                       WIRE_NONE, 0);
        return (ExprVal){ wide_make(lo, hi), wt };
    case TOK_STAR: {
        /* Schoolbook 64x64->64 multiply on 32-bit limbs. */
        /* The low 64 bits are the same for signed and unsigned operands, so
         * only the unsigned high word of the limb product is needed. */
        uint16_t lo = emit_node(OP_MUL, FLAG_PURE, 0, al, bl, WIRE_NONE, 0);
        uint16_t t1 = emit_node(OP_MULHI32, FLAG_PURE, 0, al, bl, WIRE_NONE, 0);
        uint16_t t2 = emit_node(OP_MUL, FLAG_PURE, 0, al, bh, WIRE_NONE, 0);
        uint16_t t3 = emit_node(OP_MUL, FLAG_PURE, 0, ah, bl, WIRE_NONE, 0);
        uint16_t hi = emit_node(OP_ADD, FLAG_PURE, 0, t1,
                                emit_node(OP_ADD, FLAG_PURE, 0, t2, t3, WIRE_NONE, 0),
                                WIRE_NONE, 0);
        return (ExprVal){ wide_make(lo, hi), wt };
    }
    case TOK_AMP: case TOK_PIPE: case TOK_CARET:
        return (ExprVal){ wide_make(
            emit_node(op == TOK_AMP ? OP_AND : op == TOK_PIPE ? OP_OR : OP_XOR,
                      FLAG_PURE, 0, al, bl, WIRE_NONE, 0),
            emit_node(op == TOK_AMP ? OP_AND : op == TOK_PIPE ? OP_OR : OP_XOR,
                      FLAG_PURE, 0, ah, bh, WIRE_NONE, 0)), wt };
    case TOK_EQ: case TOK_NE: {
        uint16_t diff = emit_node(OP_OR, FLAG_PURE, 0,
                                  emit_node(OP_XOR, FLAG_PURE, 0, al, bl, WIRE_NONE, 0),
                                  emit_node(OP_XOR, FLAG_PURE, 0, ah, bh, WIRE_NONE, 0),
                                  WIRE_NONE, 0);
        uint16_t eq = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                diff, emit_const_int(0), WIRE_NONE, 0);
        if (op == TOK_NE)
            eq = emit_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, eq, WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){ eq, make_type(TY_I32) };
    }
    case TOK_LT: case TOK_LE: case TOK_GT: case TOK_GE: {
        bool u = ty_is_unsigned(wt);
        uint16_t r;
        if (op == TOK_LT) r = wide_lt(a, b, u);
        else if (op == TOK_GE) r = emit_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0,
                                            wide_lt(a, b, u), WIRE_NONE, WIRE_NONE, 0);
        else if (op == TOK_GT) r = wide_lt(b, a, u);
        else r = emit_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0,
                           wide_lt(b, a, u), WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){ r, make_type(TY_I32) };
    }
    default:
        cf_die((int)cur_line(), "this 64-bit operator is not implemented yet on IA-32");
        return (ExprVal){ WIRE_NONE, wt };
    }
}

static ExprVal wide_increment(LVal lv, bool subtract, bool updated) {
    ExprVal old = lval_to_rval(lv);
    if (!updated) {
        uint16_t copy = wide_make(wide_ld(old.wire, 0), wide_ld(old.wire, 4));
        old.wire = copy;
    }
    ExprVal one = { emit_const_int(1), make_type(TY_I32) };
    ExprVal value = wide_binary(subtract ? TOK_MINUS : TOK_PLUS, old, one);
    emit_mem_store(lv, value.wire);
    return updated ? value : old;
}

static ExprVal quad_binary(uint16_t op, ExprVal lhs, ExprVal rhs) {
    CType type = make_type(TY_F128);
    if (cf_uses_x87_quad()) {
        uint16_t a = coerce_wire(lhs.wire, lhs.type, type);
        uint16_t b = coerce_wire(rhs.wire, rhs.type, type);
        uint8_t sub;
        switch (op) {
        case TOK_PLUS:  sub = X87_ADD; break;
        case TOK_MINUS: sub = X87_SUB; break;
        case TOK_STAR:  sub = X87_MUL; break;
        case TOK_SLASH: sub = X87_DIV; break;
        case TOK_EQ:    sub = X87_CMP_EQ; break;
        case TOK_NE:    sub = X87_CMP_NE; break;
        case TOK_LT:    sub = X87_CMP_LT; break;
        case TOK_LE:    sub = X87_CMP_LE; break;
        case TOK_GT:    sub = X87_CMP_GT; break;
        case TOK_GE:    sub = X87_CMP_GE; break;
        default:
            cf_die((int)cur_line(), "invalid long double operator");
            return (ExprVal){WIRE_NONE, type};
        }
        if (op >= TOK_PLUS && op <= TOK_SLASH) {
            uint16_t slot = quad_result_slot(type);
            /* The node's own result is the address of the slot, so the value's
             * dataflow keeps the write ordered with its later reads. */
            return (ExprVal){x87_node(sub, 0, a, b, slot), type};
        }
        uint16_t r = x87_node(sub, FLAG_PURE | FLAG_BOOL, a, b, WIRE_NONE);
        return (ExprVal){r, make_type(TY_I32)};
    }
    const char *symbol;
    uint8_t comparison = 0;
    switch (op) {
    case TOK_PLUS: symbol = "__addtf3"; break;
    case TOK_MINUS: symbol = "__subtf3"; break;
    case TOK_STAR: symbol = "__multf3"; break;
    case TOK_SLASH: symbol = "__divtf3"; break;
    case TOK_EQ: symbol = "__eqtf2"; comparison = CC_EQ; break;
    case TOK_NE: symbol = "__netf2"; comparison = CC_NE; break;
    case TOK_LT: symbol = "__letf2"; comparison = CC_LT; break;
    case TOK_LE: symbol = "__letf2"; comparison = CC_LE; break;
    case TOK_GT: symbol = "__getf2"; comparison = CC_GT; break;
    case TOK_GE: symbol = "__getf2"; comparison = CC_GE; break;
    default:
        cf_die((int)cur_line(), "invalid long double operator");
        return (ExprVal){WIRE_NONE, type};
    }
    ExprVal args[] = {{coerce_wire(lhs.wire, lhs.type, type), type},
                      {coerce_wire(rhs.wire, rhs.type, type), type}};
    if (op >= TOK_PLUS && op <= TOK_SLASH) {
        return (ExprVal){quad_libcall(symbol, type, args, 2), type};
    }
    CType integer = make_type(TY_I32);
    uint16_t difference = quad_libcall(symbol, integer, args, 2);
    return (ExprVal){emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, comparison,
                               difference, WIRE_NONE, WIRE_NONE, 0), integer};
}

static ExprVal quad_increment(LVal lv, bool subtract, bool updated) {
    ExprVal old = lval_to_rval(lv);
    if (!updated) {
        uint16_t copy = quad_result_slot(old.type);
        emit_struct_copy(copy, old.wire, 16);
        old.wire = copy;
    }
    ExprVal one = {emit_const_int(1), make_type(TY_I32)};
    ExprVal value = quad_binary(subtract ? TOK_MINUS : TOK_PLUS, old, one);
    emit_mem_store(lv, value.wire);
    return updated ? value : old;
}

/* Arguments of the calls being parsed, innermost last.  Nested calls share
 * this array instead of each keeping MAX_CALL_ARGS of them on the stack. */
static ExprVal *s_call_args;
static uint32_t s_call_arg_count, s_call_arg_capacity;

/* Parses `args)` onto s_call_args, from the returned index on. */
static uint32_t parse_call_args(uint32_t line, uint8_t *count) {
    uint32_t base = s_call_arg_count;
    uint8_t nargs = 0;
    if (peek_kind() != TOK_RPAREN) {
        for (;;) {
            if (nargs >= MAX_CALL_ARGS) cf_die((int)line, "too many call arguments (max %d)", MAX_CALL_ARGS);
            ExprVal arg = synth_assign();
            if (s_call_arg_count == s_call_arg_capacity) {
                uint32_t capacity = s_call_arg_capacity ? 2 * s_call_arg_capacity : 64;
                ExprVal *args = realloc(s_call_args, (size_t)capacity * sizeof(*args));
                if (!args) cf_die((int)line, "cannot grow call argument stack");
                s_call_args = args;
                s_call_arg_capacity = capacity;
            }
            s_call_args[s_call_arg_count++] = arg;
            nargs++;
            if (peek_kind() == TOK_COMMA) { cf_token_pos++; continue; }
            break;
        }
    }
    expect_tok(TOK_RPAREN, "')'");
    *count = nargs;
    return base;
}

static CF_NOINLINE ExprVal finish_indirect_call(ExprVal fn_ev, uint32_t line, const ExprVal *args, uint8_t nargs);

static CF_NOINLINE ExprVal synth_indirect_call(ExprVal fn_ev, uint32_t line) {
    expect_tok(TOK_LPAREN, "'('");
    if (fn_ev.type.fn_sig == 0) {
        cf_die((int)line, "called object is not a function or function pointer");
    }
    uint8_t nargs;
    uint32_t base = parse_call_args(line, &nargs);
    ExprVal result = finish_indirect_call(fn_ev, line, s_call_args + base, nargs);
    s_call_arg_count = base;
    return result;
}

static CF_NOINLINE ExprVal finish_indirect_call(ExprVal fn_ev, uint32_t line, const ExprVal *args, uint8_t nargs) {
    const FnSig *sig = &g_cf.fn_sigs[fn_ev.type.fn_sig - 1];
    check_call_arity((int)line, CF_STR_LIT("indirect call"), (unsigned)nargs,
                     sig->num_params, sig->is_variadic != 0);
    uint16_t coerced[MAX_CALL_ARGS];
    CType    ptys[MAX_CALL_ARGS];
    bool     is_vas[MAX_CALL_ARGS];
    for (uint8_t i = 0; i < nargs; i++) {
        is_vas[i] = sig->is_variadic && (i >= sig->num_params);
        if (!is_vas[i] && i < sig->num_params) {
            ptys[i] = g_cf.param_types[sig->param_offset + i];
        } else {
            ptys[i] = variadic_arg_type(args[i].type);
        }
        coerced[i] = external_arg(args[i], ptys[i]);
    }
#ifdef CF_EMBED
    if (embed_abi_wanted(sig->ret_type, ptys, (uint8_t)nargs))
        return embed_abi_call(CF_ABI_TARGET_INDIRECT, 0, fn_ev.wire, sig->ret_type, ptys, coerced, (uint8_t)nargs,
                              sig->is_variadic ? sig->num_params : (uint8_t)nargs, sig->is_variadic, line);
#endif
    uint16_t quad = quad_result_slot(sig->ret_type);
    uint16_t wide = wide_result_slot(sig->ret_type);
    uint16_t slot = quad != WIRE_NONE ? quad : wide;
    uint8_t int_idx = 0, fp_idx = 0;
    uint16_t vararg_cnt = 0;
    bool in_gprs = variadic_args_in_gprs(sig->is_variadic);
    for (uint8_t i = 0; i < nargs; i++) {
        uint16_t an = emit_typed_arg(ptys[i], coerced[i], &int_idx, in_gprs ? &int_idx : &fp_idx);
        g_cf.nodes[an].next = is_vas[i] ? vararg_cnt++ : in_gprs ? ARG_NAMED_IN_GPR : 0xFFFFu;
    }
    uint8_t rfl = type_wire_flags(sig->ret_type);
    uint16_t call_w = emit_node(OP_CALL_IND, rfl, (uint8_t)nargs,
                                fn_ev.wire, WIRE_NONE, slot, 0);
    g_cf.nodes[call_w].next = vararg_cnt;
    /* imm: declared return kind (0 void, 1 int/ptr, 2 f64, 3 f32). Backends
     * that need an exact callee signature (Wasm call_indirect) use it; the
     * fixed-register backends ignore it. */
    g_cf.nodes[call_w].imm = wide != WIRE_NONE ? 8
                           : (sig->ret_type.base == TY_VOID) ? 0
                           : ty_is_f32(sig->ret_type) ? 3
                           : ty_is_float(sig->ret_type) ? 2 : 1;
    /* A wide integer result is an address.  On IA-32 the call writes the pair to
     * the hidden result slot and leaves nothing in a register, so the slot is
     * the value; elsewhere the call's own result wire already carries it. */
    ExprVal r = { (g_cf.target_arch == ARCH_X86 && wide != WIRE_NONE) ? wide
                   : quad != WIRE_NONE ? quad : normalize_incoming(call_w, sig->ret_type), sig->ret_type };
    return r;
}

static ExprVal synth_postfix(LVal *out_lv);
static ExprVal synth_postfix_tail(LVal *out_lv, LVal lv, ExprVal ev);
static LVal synth_compound_literal(CType type);

static LVal function_name_literal(void) {
    uint32_t len = (uint32_t)strlen(s_cur_core->name) + 1;
    uint32_t *saved = &s_cur_core->name_literal;
    if (!*saved) *saved = cf_store_literal(s_cur_core->name, len) + 1;
    uint16_t addr = emit_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                              (int32_t)(*saved - 1));
    CType array = make_type(TY_I8);
    cf_decl_apply_dims(&array, len);
    return (LVal){LV_MEM, 0, addr, WIRE_NONE, 0, 0, array};
}

/* Index of the closing token, or zero for an unbalanced group. */
static uint32_t token_group_close(uint32_t start, uint16_t open, uint16_t close) {
    unsigned depth = 1;
    for (uint32_t i = start + 1; i < g_cf.tok_count; i++) {
        uint16_t kind = g_cf.tokens[i].kind;
        if (kind == open) depth++;
        else if (kind == close && --depth == 0) return i;
    }
    return 0;
}

static uint32_t paren_group_close(uint32_t start) {
    return token_group_close(start, TOK_LPAREN, TOK_RPAREN);
}

static bool is_compound_literal(uint32_t pos) {
    if (g_cf.tokens[pos].kind != TOK_LPAREN || !cf_is_type_start(pos + 1)) return false;
    uint32_t close = paren_group_close(pos);
    return close && g_cf.tokens[close + 1].kind == TOK_LBRACE;
}

/* Recognize the grouped postfix chains for which the caller needs an lvalue.
 * Subscripts and grouped bases can contain arbitrary expressions. */
static bool paren_group_is_lvalue(uint32_t lp) {
    CF_CHECK_STACK();
    uint32_t p = lp + 1;
    if (p >= g_cf.tok_count || cf_is_type_start(p)) return false;
    bool dereference = g_cf.tokens[p].kind == TOK_STAR;
    while (g_cf.tokens[p].kind == TOK_STAR) p++;
    while (dereference && g_cf.tokens[p].kind == TOK_LPAREN && cf_is_type_start(p + 1)) {
        uint32_t close = paren_group_close(p);
        if (!close) return false;
        p = close + 1;
    }
    bool lvalue;
    if (g_cf.tokens[p].kind == TOK_IDENT || is_string_token(&g_cf.tokens[p])) {
        lvalue = true;
        p++;
    } else if (g_cf.tokens[p].kind == TOK_LPAREN) {
        uint32_t close = paren_group_close(p);
        if (!close) return false;
        bool cast = cf_is_type_start(p + 1) && g_cf.tokens[close + 1].kind != TOK_LBRACE;
        if (cast && !dereference) return false;
        lvalue = !cast && (dereference || paren_group_is_lvalue(p));
        p = close + 1;
    } else {
        return false;
    }
    while (p < g_cf.tok_count) {
        uint16_t k = g_cf.tokens[p++].kind;
        if (k == TOK_RPAREN) return lvalue || dereference;
        if (k == TOK_DOT || k == TOK_ARROW) {
            if (g_cf.tokens[p++].kind != TOK_IDENT) return false;
            lvalue = true;
        } else if (k == TOK_LPAREN) {
            uint32_t close = paren_group_close(p - 1);
            if (!close) return false;
            p = close + 1;
            lvalue = false;
        } else if (k == TOK_LBRACK) {
            unsigned depth = 1;
            while (p < g_cf.tok_count && depth) {
                k = g_cf.tokens[p++].kind;
                if (k == TOK_LBRACK) depth++;
                else if (k == TOK_RBRACK) depth--;
            }
            lvalue = true;
        } else {
            return false;
        }
    }
    return false;
}

/* Parse `( <postfix chain> )` and return its value, reporting the lvalue when
 * the group really is one (out_lv->kind stays LV_NONE otherwise).  The caller
 * checks paren_group_is_lvalue() first, so this never re-parses.
 *
 * The dereference case has to mirror what the ordinary `*` operator does rather
 * than invent a memory lvalue: `(*fp)` on a function pointer is still a function
 * designator (C99 6.3.2.3), and for struct/array operands `*p` yields the
 * *address*, not a load.  Fabricating an LV_MEM there emitted a wild load
 * (SIGBUS on tests/programs/13) and an extra address node elsewhere. */
static ExprVal synth_paren_lvalue(LVal *out_lv) {
    expect_tok(TOK_LPAREN, "'('");
    out_lv->kind     = LV_NONE;
    out_lv->idx_wire = WIRE_NONE;

    ExprVal ev;
    if (peek_kind() == TOK_STAR) {
        cf_token_pos++;
        ExprVal p = synth_unary();
        CType dt = cf_deref_type(p.type);
        if (p.type.fn_sig > 0 && !p.type.is_array) {
            ev = p;                                  /* (*fp) == fp */
        } else {
            out_lv->kind      = LV_MEM;
            out_lv->addr_wire = p.wire;
            out_lv->idx_wire  = WIRE_NONE;
            out_lv->offset    = 0;
            out_lv->scale     = 0;
            out_lv->type      = dt;
            ev.wire = WIRE_NONE;
            ev.type = dt;
        }
    } else {
        ev = synth_postfix(out_lv);
    }

    expect_tok(TOK_RPAREN, "')'");
    return ev;
}

static ExprVal synth_postfix(LVal *out_lv) {
    CF_CHECK_STACK();
    if (out_lv) out_lv->kind = LV_NONE;
    Token *t = cur_tok();
    ExprVal ev = { WIRE_NONE, make_type(TY_I32) };
    LVal lv;
    memset(&lv, 0, sizeof(lv));
    lv.kind = LV_NONE;
    lv.idx_wire = WIRE_NONE;

    if (t->kind == TOK_INT) {
        cf_token_pos++;
        ev.wire = emit_const_int(t->val);
        ev.type = int_literal_type(t);
        if (ty_is_wide_int(ev.type)) ev.wire = wide_from_const((uint64_t)t->val);
    } else if (t->kind == TOK_CHAR) {
        cf_token_pos++;
        ev.wire = emit_const_int(t->val);
        ev.type = char_literal_type(t);
    } else if (t->kind == TOK_KW_TRUE) {
        cf_token_pos++;
        ev.wire = emit_const_int(1);
        ev.type = make_type(TY_BOOL);
    } else if (t->kind == TOK_KW_FALSE) {
        cf_token_pos++;
        ev.wire = emit_const_int(0);
        ev.type = make_type(TY_BOOL);
    } else if (t->kind == TOK_KW_NULL) {
        cf_token_pos++;
        ev.wire = emit_const_int(0);
        ev.type = cf_ptr_to(make_type(TY_VOID));
    } else if (t->kind == TOK_FLOAT) {
        cf_token_pos++;
        if (t->len == TOKEN_FLOAT128) {
            ev.wire = emit_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)t->val);
            ev.type = make_type(TY_F128);
        } else if (t->len == 1) {
            double dv = 0.0;
            memcpy(&dv, &t->val, 8);
            ev.wire = emit_const_f32((float)dv);
            ev.type = make_type(TY_F32);
        } else {
            ev.wire = emit_const_f64(t->val);
            ev.type = t->len == TOKEN_FLOAT_LONG_DOUBLE ? long_double_type() : make_type(TY_F64);
        }
    } else if (is_string_token(t)) {
        cf_token_pos++;
        uint16_t wire = emit_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                  (int32_t)string_pool_offset(t));
        CType type = string_element_type(t);
        cf_decl_apply_dims(&type, (uint32_t)t->len + 1);
        lv = (LVal){LV_MEM, 0, wire, WIRE_NONE, 0, 0, type};
    } else if (t->kind == TOK_LPAREN) {
        /* Keep the lvalue when a grouped operand is used by a mutating
         * postfix operator or when the caller requests it. */
        uint32_t close = paren_group_close(cf_token_pos);
        if (g_cf.tokens[cf_token_pos + 1].kind == TOK_LBRACE) {
            cf_token_pos++;
            synth_block(&ev);
            expect_tok(TOK_RPAREN, "')' after statement expression");
            if (ev.wire == WIRE_NONE) ev.wire = emit_const_int(0);
        } else if (close && g_cf.tokens[close + 1].kind == TOK_LBRACE && cf_is_type_start(cf_token_pos + 1)) {
            cf_token_pos++;
            CType type = cf_parse_type_name();
            expect_tok(TOK_RPAREN, "')' before compound literal initializer");
            lv = synth_compound_literal(type);
        } else if (close && paren_group_is_lvalue(cf_token_pos) &&
            (out_lv || g_cf.tokens[close + 1].kind == TOK_INC ||
             g_cf.tokens[close + 1].kind == TOK_DEC)) {
            ev = synth_paren_lvalue(&lv);
        } else {
            cf_token_pos++;
            ev = synth_expr();
            expect_tok(TOK_RPAREN, "')'");
        }
    } else if (t->kind == TOK_IDENT) {
        CfStr name = tok_name(t);
        uint32_t line = t->line;
        cf_token_pos++;

        int li = cf_synth_find_local(name);
        uint32_t bucket = li < 0 ? cf_str_hash(name) & (SYM_HASH_BUCKETS - 1) : 0;
        int gi = li < 0 ? find_symbol_in_bucket(SYM_GLOBAL, name, bucket) : -1;
        /* An `extern` *variable* of function-pointer type is not a function:
         * `colfunc()` must load the pointer and call through it (indirect),
         * not emit a direct call to the symbol.  In link mode the symbol
         * exists as a data symbol, so a direct call would jump into .data. */
        int xe = li < 0 && gi < 0 ? find_symbol_in_bucket(SYM_EXTERN, name, bucket) : -1;
        bool name_is_extern_var = (xe >= 0 && g_cf.externs[xe].is_var);
        if (li < 0 && gi < 0 && xe < 0 && s_cur_core_id >= 0 &&
            (cf_str_eq(name, CF_STR_LIT("__func__")) || cf_str_eq(name, CF_STR_LIT("__FUNCTION__")))) {
            lv = function_name_literal();
        } else if (peek_kind() == TOK_LPAREN && li < 0 && gi < 0 && !name_is_extern_var) {
            ev = synth_call_by_name(name, line, bucket);
        } else {
            if (li >= 0) {
                LocalVar *v = &s_locals[li];
                if (v->global_idx >= 0) {
                    GlobalVar *g = &g_cf.globals[v->global_idx];
                    lv.kind      = LV_MEM;
                    lv.addr_wire = emit_node(OP_GLOB_ADDR, FLAG_PURE, 0,
                                             WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)g->data_off);
                    lv.idx_wire  = WIRE_NONE;
                    lv.offset    = 0;
                    lv.scale     = 0;
                    lv.type      = g->type;
                } else if (v->on_stack) {
                    lv.kind      = LV_MEM;
                    lv.addr_wire = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                             WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)v->stack_off);
                    lv.idx_wire  = WIRE_NONE;
                    lv.offset    = 0;
                    lv.scale     = 0;
                    lv.type      = v->type;
                } else {
                    lv.kind = LV_FLOP;
                    lv.slot = v->slot;
                    lv.type = v->type;
                }
            } else if (gi >= 0) {
                GlobalVar *g = &g_cf.globals[gi];
                lv.kind      = LV_MEM;
                lv.addr_wire = g->thread_local
                    ? emit_node(OP_TLS_ADDR, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, gi)
                    : emit_node(OP_GLOB_ADDR, FLAG_PURE, 0,
                                WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)g->data_off);
                lv.idx_wire  = WIRE_NONE;
                lv.offset    = 0;
                lv.scale     = 0;
                lv.type      = g->type;
            } else {
                int ei = find_symbol_in_bucket(SYM_ENUM, name, bucket);
                if (ei >= 0) {
                    ev.wire = emit_const_int(s_enum_values[ei]);
                    ev.type = make_type(TY_I32);
                } else {
                    int cid = find_symbol_in_bucket(SYM_CORE, name, bucket);
                    if (cid >= 0) {
                        ev.wire = emit_node(OP_CORE_ADDR, FLAG_PURE, 0,
                                            WIRE_NONE, WIRE_NONE, WIRE_NONE, cid);
                        ev.type = fn_ptr_type_for_core(cid);
                    } else {
                        int xid = xe;
                        if (xid >= 0 && g_cf.externs[xid].is_var) {
                            /* extern object: its address comes from dlsym, and
                             * it is a real lvalue, so `x = 1` works too. */
                            CType vt = g_cf.externs[xid].ret_type;
                            lv.kind      = LV_MEM;
                            lv.addr_wire = g_cf.externs[xid].thread_local
                                ? emit_node(OP_TLS_ADDR, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, xid)
                                : emit_node(OP_CORE_ADDR, FLAG_PURE, 1,
                                            WIRE_NONE, WIRE_NONE, WIRE_NONE, xid);
                            lv.idx_wire  = WIRE_NONE;
                            lv.offset    = 0;
                            lv.scale     = 0;
                            lv.type      = vt;
                        } else if (xid >= 0) {
                            ev.wire = emit_node(OP_CORE_ADDR, FLAG_PURE, 1,
                                                WIRE_NONE, WIRE_NONE, WIRE_NONE, xid);
                            ev.type = fn_ptr_type_for_extern(xid);
                        } else {
                            cf_die((int)line, "undeclared identifier '%.*s'", CF_STR_FMT(name));
                        }
                    }
                }
            }
        }
    } else {
        cf_die((int)t->line, "unexpected token in expression");
    }

    return synth_postfix_tail(out_lv, lv, ev);
}

static ExprVal synth_postfix_tail(LVal *out_lv, LVal lv, ExprVal ev) {
    for (;;) {
        uint16_t k = peek_kind();
        if (k == TOK_LBRACK) {
            cf_token_pos++;
            ExprVal base_ev = (lv.kind != LV_NONE) ? lval_to_rval(lv) : ev;
            if (!ty_is_ptr_or_arr(base_ev.type)) {
                cf_die((int)cur_line(), "subscripted value is not a pointer or array");
            }
            CType elem_ty = cf_deref_type(base_ev.type);
            ExprVal idx_ev = synth_expr();
            expect_tok(TOK_RBRACK, "']'");
            uint16_t idx_w = (idx_ev.type.ptr_depth == 0 && !idx_ev.type.is_array &&
                              (idx_ev.type.base == TY_I32 || idx_ev.type.base == TY_I64))
                             ? idx_ev.wire
                             : coerce_wire(idx_ev.wire, idx_ev.type, word_int_type(true));

            uint32_t esz = cf_type_size(elem_ty);
            uint8_t sc = size_to_scale(esz);
            lv.kind   = LV_MEM;
            lv.offset = 0;
            lv.type   = elem_ty;
            if (sc != 0xFF) {
                lv.addr_wire = base_ev.wire;
                lv.idx_wire  = idx_w;
                lv.scale     = sc;
            } else {
                uint16_t sc_c = emit_const_int((int64_t)esz);
                uint16_t boff = emit_node(OP_MUL, FLAG_PURE, 0, idx_w, sc_c, WIRE_NONE, 0);
                lv.addr_wire = emit_node(OP_ADD, FLAG_PURE, 0, base_ev.wire, boff, WIRE_NONE, 0);
                lv.idx_wire  = WIRE_NONE;
                lv.scale     = 0;
            }
            ev.wire = WIRE_NONE;
            continue;
        }
        if (k == TOK_DOT || k == TOK_ARROW) {
            cf_token_pos++;
            uint16_t base_addr;
            CType st_ty;
            if (k == TOK_DOT) {
                if (lv.kind == LV_MEM) {
                    base_addr = lval_address(lv);
                    st_ty = lv.type;
                } else {
                    base_addr = ev.wire;
                    st_ty = ev.type;
                }
            } else {
                ExprVal pev = (lv.kind != LV_NONE) ? lval_to_rval(lv) : ev;
                base_addr = pev.wire;
                st_ty = cf_deref_type(pev.type);
            }
            if (!ty_is_struct(st_ty)) {
                cf_die((int)cur_line(), "member access on non-struct type");
            }
            if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected field name");
            CfStr fname = tok_name(cur_tok());
            cf_token_pos++;

            const StructDef *sd = type_record(st_ty);
            RecordMember member = require_field(sd, fname);
            lv = member_lval(member.field, base_addr);
            lv.offset = (int32_t)member.offset;
            if (cf_volatile_qualified(st_ty)) cf_qualify_volatile(&lv.type);
            ev.wire      = WIRE_NONE;
            continue;
        }
        if (k == TOK_INC || k == TOK_DEC) {
            cf_token_pos++;
            if (lv.kind == LV_NONE) cf_die((int)cur_line(), "lvalue required for postfix ++/--");
            if (atomic_object(lv.type)) {
                ev = atomic_update(lv, (ExprVal){emit_const_int(1), make_type(TY_I32)}, k == TOK_DEC, false);
                lv.kind = LV_NONE;
                continue;
            }
            if (ty_is_quad(lv.type)) {
                ev = quad_increment(lv, k == TOK_DEC, false);
                lv.kind = LV_NONE;
                continue;
            }
            if (ty_is_wide_int(lv.type)) {
                ev = wide_increment(lv, k == TOK_DEC, false);
                lv.kind = LV_NONE;
                continue;
            }
            ExprVal old_v = lval_to_rval(lv);
            uint16_t next_w;
            if (ty_is_float(lv.type)) {
                uint16_t one = ty_is_f32(lv.type) ? emit_const_f32(1.0f) : emit_const_f64(0x3FF0000000000000LL);
                next_w = emit_node(k == TOK_INC ? OP_FADD : OP_FSUB, FLAG_PURE | type_wire_flags(lv.type),
                                   0, old_v.wire, one, WIRE_NONE, 0);
            } else {
                int64_t step = (lv.type.ptr_depth > 0) ? (int64_t)cf_type_size(cf_deref_type(lv.type)) : 1;
                uint16_t one = emit_const_int(step);
                next_w = emit_node(k == TOK_INC ? OP_ADD : OP_SUB, FLAG_PURE, 0, old_v.wire, one, WIRE_NONE, 0);
                emit_overflow_check(k == TOK_INC ? OP_ADD : OP_SUB, old_v.wire, one, next_w, lv.type);
                if (lv.type.ptr_depth == 0 && lv.type.base != TY_I32 && lv.type.base != TY_I64 && lv.type.base != TY_U64) {
                    /* The addend is a native int, not a 64-bit object.  Coercing
                     * from TY_I64 is wrong where 64-bit integers are lowered as
                     * an address of a pair (IA-32): the result would be
                     * reinterpreted as a pointer to an 8-byte wide value. */
                    next_w = convert_value(next_w, word_int_type(false), lv.type);
                }
            }
            if (lv.kind == LV_FLOP) write_flop((uint16_t)lv.slot, next_w);
            else emit_mem_store(lv, next_w);
            lv.kind = LV_NONE;
            ev = old_v;
            continue;
        }
        if (k == TOK_LPAREN) {
            ExprVal fn_ev = (lv.kind != LV_NONE) ? lval_to_rval(lv) : ev;
            lv.kind = LV_NONE;
            ev = synth_indirect_call(fn_ev, cur_line());
            continue;
        }
        break;
    }

    if (out_lv && lv.kind != LV_NONE) {
        *out_lv = lv;
        ev.type = lv.type;
        return ev;
    }
    if (lv.kind != LV_NONE) {
        return lval_to_rval(lv);
    }
    return ev;
}

static LVal synth_operand_lvalue(void) {
    LVal lv;
    if (peek_kind() == TOK_STAR) {
        cf_token_pos++;
        ExprVal pointer = synth_unary();
        return (LVal){LV_MEM, 0, pointer.wire, WIRE_NONE, 0, 0, cf_deref_type(pointer.type)};
    }
    synth_postfix(&lv);
    return lv;
}

static void write_va_cursor(LVal list, uint16_t value) {
    if (list.kind == LV_FLOP) write_flop((uint16_t)list.slot, value);
    else emit_mem_store(list, value);
}

/* The va_list's record, where the platform's va_list is one (AAPCS64's
 * record, SysV x86-64's __va_list_tag[1]); otherwise WIRE_NONE, for a
 * va_list that is a cursor. */
static uint16_t va_list_record(LVal list) {
    if (uses_arm_va_record()) return lval_address(list);
    if (uses_sysv_va_record()) return lval_to_rval(list).wire;
    return WIRE_NONE;
}

static ExprVal synth_va_call(CfStr name, uint32_t line) {
    bool start = cf_str_eq(name, CF_STR_LIT("va_start"));
    if (start && (!s_cur_core || !s_cur_core->is_variadic))
        cf_die((int)line, "va_start used in a non-variadic function");
    if (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64 &&
        g_cf.target_arch != ARCH_X86)
        cf_die((int)line, "variadic definitions and va_list operations require ARM64, x86-64 or IA-32");

    LVal list = synth_operand_lvalue();
    if (list.kind == LV_NONE || !is_va_list(list.type))
        cf_die((int)line, "%.*s: first argument must be a va_list", CF_STR_FMT(name));
    if (start) {
        expect_tok(TOK_COMMA, "',' before last named parameter");
        expect_tok(TOK_IDENT, "last named parameter");
        uint16_t record = va_list_record(list);
        uint16_t value = cf_ir_va_start(s_cur_core, record, line);
        if (record == WIRE_NONE) write_va_cursor(list, value);
    } else if (cf_str_eq(name, CF_STR_LIT("va_copy"))) {
        expect_tok(TOK_COMMA, "',' before source va_list");
        LVal src = synth_operand_lvalue();
        if (src.kind == LV_NONE || !is_va_list(src.type))
            cf_die((int)line, "va_copy: second argument must be a va_list");
        uint16_t record = va_list_record(list);
        uint16_t value = cf_ir_va_copy(s_cur_core, record, lval_to_rval(src).wire, line);
        if (record == WIRE_NONE) write_va_cursor(list, value);
    } else if (cf_str_eq(name, CF_STR_LIT("va_arg"))) {
        expect_tok(TOK_COMMA, "',' before the va_arg type");
        CType type = cf_parse_type_name();
        reject_unsupported_long_double(type, "va_arg type");
        expect_tok(TOK_RPAREN, "')' after va_arg");
#ifdef CF_EMBED
        if (cf_abi_is_aggregate(type)) return embed_va_arg_aggregate(list, type, line);
#endif
        if (type.is_array || ty_is_struct(type) || (!type.ptr_depth && type.base == TY_VOID))
            cf_die((int)line, "va_arg requires a scalar type");
        uint16_t next;
        uint16_t cursor = uses_arm_va_record() ? lval_address(list) : lval_to_rval(list).wire;
        uint16_t addr = cf_ir_va_arg(cursor, type, &next, line);
        if (next != WIRE_NONE) write_va_cursor(list, next);
        LVal value = {LV_MEM, 0, addr, WIRE_NONE, 0, 0, type};
        return (ExprVal){emit_mem_load(value), type};
    }
    expect_tok(TOK_RPAREN, "')' after va_list operation");
    return (ExprVal){emit_const_int(0), make_type(TY_VOID)};
}

static int synth_atomic_order(uint8_t op, uint32_t line, int fallback) {
    ExprVal ordering = synth_assign();
    const Node *n = &g_cf.nodes[ordering.wire];
    if (n->op != OP_CONST || (n->flags & FLAG_FLOAT)) return fallback;
    int64_t order = g_cf.consts[n->imm];
    if (order < ATOMIC_RELAXED || order > ATOMIC_SEQ_CST ||
        (op == OP_ATOMIC_LD && (order == ATOMIC_RELEASE || order == ATOMIC_ACQ_REL)) ||
        (op == OP_ATOMIC_ST && order != ATOMIC_RELAXED && order != ATOMIC_RELEASE && order != ATOMIC_SEQ_CST))
        cf_die((int)line, "invalid atomic memory order");
    return (int)order;
}

static int parse_atomic_order(uint8_t op, uint32_t line, int fallback) {
    expect_tok(TOK_COMMA, "',' before atomic memory order");
    return synth_atomic_order(op, line, fallback);
}

static int strongest_failure_order(int success) {
    if (success == ATOMIC_RELEASE) return ATOMIC_RELAXED;
    if (success == ATOMIC_ACQ_REL) return ATOMIC_ACQUIRE;
    return success;
}

static CType atomic_builtin_type(CType pointer, uint32_t line) {
    CType type = cf_deref_type(pointer);
    if ((g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64 &&
         g_cf.target_arch != ARCH_X86 && g_cf.target_arch != ARCH_METAL) ||
        (g_cf.cli_flags & CLI_VERILOG) || type.is_array ||
        (!type.ptr_depth && (type.base == TY_VOID || type.base >= TY_F32)))
        cf_die((int)line, "atomic builtins require an integer or pointer object on ARM64, x86-64, IA-32 or Metal");
    if (g_cf.target_arch == ARCH_METAL && cf_mem_width(type_to_mem_kind(type)) != 4)
        cf_die((int)line, "GPU/Metal requires a 32-bit atomic object");
    type.atomic_level = 0;
    return type;
}

static void check_atomic_alignment(uint16_t address, CType type) {
    unsigned width = cf_mem_width(type_to_mem_kind(type));
    if ((g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) || width == 1) return;
    uint16_t misaligned = emit_node(OP_AND, FLAG_PURE, 0, address,
                                    emit_const_int(width - 1), WIRE_NONE, 0);
    emit_trap_guard(misaligned, "misaligned atomic address");
}

/* How an atomic builtin takes its memory order and what it returns. */
typedef enum {
    ATOMIC_FORM_FETCH,     /* __atomic_fetch_OP: the old value */
    ATOMIC_FORM_NEW,       /* __atomic_OP_fetch: the new value */
    ATOMIC_FORM_SYNC,      /* __sync_fetch_and_OP: the old value, sequentially consistent */
    ATOMIC_FORM_SYNC_NEW,  /* __sync_OP_and_fetch */
    ATOMIC_FORM_SYNC_LOCK, /* __sync_lock_test_and_set: acquire */
} AtomicForm;

static uint16_t atomic_new_value(enum AtomicRmw rmw, CType type, uint16_t old, uint16_t value) {
    uint8_t op = rmw == ATOMIC_RMW_AND ? OP_AND : rmw == ATOMIC_RMW_OR ? OP_OR : rmw == ATOMIC_RMW_XOR ? OP_XOR : OP_ADD;
    uint16_t wire = emit_node(op, FLAG_PURE, 0, old, value, WIRE_NONE, 0);
    return coerce_wire(wire, make_type(TY_I64), type);
}

static ExprVal synth_atomic_builtin_form(uint8_t op, enum AtomicRmw rmw, AtomicForm form, uint32_t line);

static ExprVal synth_atomic_builtin(uint8_t op, enum AtomicRmw rmw, uint32_t line) {
    return synth_atomic_builtin_form(op, rmw, ATOMIC_FORM_FETCH, line);
}

static ExprVal synth_atomic_builtin_form(uint8_t op, enum AtomicRmw rmw, AtomicForm form, uint32_t line) {
    ExprVal pointer = synth_assign();
    CType type = atomic_builtin_type(pointer.type, line);
    if ((op == OP_ATOMIC_ADD || (op == OP_ATOMIC_RMW && rmw != ATOMIC_RMW_EXCHANGE)) &&
         !type.ptr_depth && type.base == TY_BOOL)
        cf_die((int)line, "atomic fetch requires an integer other than _Bool or a pointer");
    uint16_t value = WIRE_NONE;
    if (op != OP_ATOMIC_LD) {
        expect_tok(TOK_COMMA, "',' before atomic value");
        ExprVal operand = synth_assign();
        if (rmw == ATOMIC_RMW_C11_ADD || rmw == ATOMIC_RMW_C11_SUB) {
            value = atomic_addend(type, operand, rmw == ATOMIC_RMW_C11_SUB);
        } else {
            value = coerce_wire(operand.wire, operand.type, type);
            if (rmw == ATOMIC_RMW_SUB) value = emit_node(OP_NEG, FLAG_PURE, 0, value, WIRE_NONE, WIRE_NONE, 0);
        }
    }
    int order = form == ATOMIC_FORM_SYNC_LOCK ? ATOMIC_ACQUIRE
              : form == ATOMIC_FORM_SYNC || form == ATOMIC_FORM_SYNC_NEW ? ATOMIC_SEQ_CST
              : parse_atomic_order(op, line, ATOMIC_SEQ_CST);
    expect_tok(TOK_RPAREN, "')' after atomic operation");
    check_atomic_alignment(pointer.wire, type);
    if (op == OP_ATOMIC_RMW) order |= (int)rmw << ATOMIC_ORDER_BITS;
    uint16_t wire = emit_atomic(op, type, pointer.wire, value, order);
    if (form == ATOMIC_FORM_NEW || form == ATOMIC_FORM_SYNC_NEW) wire = atomic_new_value(rmw, type, wire, value);
    return (ExprVal){wire, op == OP_ATOMIC_ST ? make_type(TY_VOID) : type};
}

/* __sync_val_compare_and_swap and __sync_bool_compare_and_swap. */
static ExprVal synth_sync_compare_and_swap(bool returns_value, uint32_t line) {
    ExprVal pointer = synth_assign();
    CType type = atomic_builtin_type(pointer.type, line);
    expect_tok(TOK_COMMA, "',' before the old value");
    ExprVal old = synth_assign();
    expect_tok(TOK_COMMA, "',' before the new value");
    ExprVal desired = synth_assign();
    expect_tok(TOK_RPAREN, "')' after compare and swap");
    uint16_t value = coerce_wire(desired.wire, desired.type, type);
    uint32_t offset = reserve_local_storage(type, 0);
    uint16_t slot = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)offset);
    LVal expected = {LV_MEM, 0, slot, WIRE_NONE, 0, 0, type};
    emit_mem_store(expected, coerce_wire(old.wire, old.type, type));
    check_atomic_alignment(pointer.wire, type);
    uint16_t swapped = emit_node(OP_ATOMIC_CAS, FLAG_BOOL, type_to_mem_kind(type), pointer.wire, slot, value,
                                 ATOMIC_SEQ_CST | (ATOMIC_SEQ_CST << ATOMIC_ORDER_BITS));
    if (!returns_value) return (ExprVal){swapped, make_type(TY_BOOL)};
    return (ExprVal){emit_mem_load(expected), type};
}

/* __atomic_test_and_set and __atomic_clear, on the byte at any pointer. */
static ExprVal synth_atomic_flag(bool set, uint32_t line) {
    ExprVal pointer = synth_assign();
    if (!ty_is_ptr_or_arr(pointer.type)) cf_die((int)line, "atomic flag operations require a pointer");
    CType type = atomic_builtin_type(cf_ptr_to(make_type(TY_U8)), line);
    int order = parse_atomic_order(set ? OP_ATOMIC_RMW : OP_ATOMIC_ST, line, ATOMIC_SEQ_CST);
    expect_tok(TOK_RPAREN, "')' after atomic flag operation");
    if (!set) {
        emit_atomic(OP_ATOMIC_ST, type, pointer.wire, emit_const_int(0), order);
        return (ExprVal){WIRE_NONE, make_type(TY_VOID)};
    }
    order |= ATOMIC_RMW_EXCHANGE << ATOMIC_ORDER_BITS;
    uint16_t old = emit_atomic(OP_ATOMIC_RMW, type, pointer.wire, emit_const_int(1), order);
    uint16_t was_set = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, old, emit_const_int(0), WIRE_NONE, 0);
    return (ExprVal){was_set, make_type(TY_BOOL)};
}

/* __atomic_always_lock_free and __atomic_is_lock_free: objects of 1, 2, 4
 * and 8 bytes are. */
static ExprVal synth_atomic_lock_free(void) {
    int64_t size = cf_parse_const_expr();
    expect_tok(TOK_COMMA, "',' before the object pointer");
    (void)synth_assign();
    expect_tok(TOK_RPAREN, "')' after lock-free query");
    bool lock_free = size == 1 || size == 2 || size == 4 || size == 8;
    return (ExprVal){emit_const_int(lock_free), make_type(TY_BOOL)};
}

static ExprVal synth_atomic_fence(bool thread, uint32_t line) {
    if ((g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64 &&
         g_cf.target_arch != ARCH_X86 && g_cf.target_arch != ARCH_METAL) ||
        (g_cf.cli_flags & CLI_VERILOG))
        cf_die((int)line, "atomic fences require ARM64, x86-64, IA-32 or Metal");
    int order = ATOMIC_SEQ_CST;
    if (peek_kind() != TOK_RPAREN) order = synth_atomic_order(OP_ATOMIC_FENCE, line, ATOMIC_SEQ_CST);
    expect_tok(TOK_RPAREN, "')' after atomic fence");
    if (order != ATOMIC_RELAXED) {
        if (thread) emit_node(OP_ATOMIC_FENCE, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, order);
        else emit_node(OP_COMPILER_BARRIER, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    }
    return (ExprVal){WIRE_NONE, make_type(TY_VOID)};
}

typedef struct {
    const char *name;
    uint8_t op;
    uint8_t rmw;
    uint8_t form;
} AtomicBuiltin;

/* ---- Pointer authentication builtins (arm64e) ---------------------------- */

static bool ptrauth_enabled(void) {
#ifdef CF_EMBED
    return g_cf.target_arch == ARCH_ARM64 && cf_embed_arm64_ptrauth();
#else
    return false;
#endif
}

static uint64_t siphash_rotate(uint64_t x, unsigned bits) {
    return (x << bits) | (x >> (64 - bits));
}

static void siphash_round(uint64_t v[4]) {
    v[0] += v[1]; v[1] = siphash_rotate(v[1], 13); v[1] ^= v[0]; v[0] = siphash_rotate(v[0], 32);
    v[2] += v[3]; v[3] = siphash_rotate(v[3], 16); v[3] ^= v[2];
    v[0] += v[3]; v[3] = siphash_rotate(v[3], 21); v[3] ^= v[0];
    v[2] += v[1]; v[1] = siphash_rotate(v[1], 17); v[1] ^= v[2]; v[2] = siphash_rotate(v[2], 32);
}

/* SipHash-2-4 of `bytes`, under the key LLVM uses for its stable
 * discriminators. */
static uint64_t ptrauth_siphash(const uint8_t *bytes, size_t length) {
    static const uint8_t key[16] = { 0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79,
                                     0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4 };
    uint64_t k0 = 0, k1 = 0;
    for (unsigned i = 0; i < 8; i++) {
        k0 |= (uint64_t)key[i] << (8 * i);
        k1 |= (uint64_t)key[8 + i] << (8 * i);
    }
    uint64_t v[4] = { k0 ^ UINT64_C(0x736f6d6570736575), k1 ^ UINT64_C(0x646f72616e646f6d),
                      k0 ^ UINT64_C(0x6c7967656e657261), k1 ^ UINT64_C(0x7465646279746573) };
    size_t whole = length & ~(size_t)7;
    for (size_t i = 0; i <= whole; i += 8) {
        uint64_t m = 0;
        if (i < whole) {
            for (unsigned j = 0; j < 8; j++) m |= (uint64_t)bytes[i + j] << (8 * j);
        } else {
            m = (uint64_t)(length & 0xFF) << 56;
            for (size_t j = 0; j < (length & 7); j++) m |= (uint64_t)bytes[i + j] << (8 * j);
        }
        v[3] ^= m;
        siphash_round(v);
        siphash_round(v);
        v[0] ^= m;
    }
    v[2] ^= 0xFF;
    for (unsigned i = 0; i < 4; i++) siphash_round(v);
    return v[0] ^ v[1] ^ v[2] ^ v[3];
}

/* As clang's __builtin_ptrauth_string_discriminator: never zero, and fits
 * a blend. */
static uint64_t ptrauth_string_discriminator(uint32_t line) {
    const Token *string = cur_tok();
    if (string->kind != TOK_STR) cf_die((int)line, "string discriminator requires a string literal");
    cf_token_pos++;
    uint64_t hash = ptrauth_siphash((const uint8_t *)g_cf.str_pool + string_pool_offset(string), string->len);
    return hash % 0xFFFF + 1;
}

static int ptrauth_key_argument(uint32_t line) {
    int64_t key = cf_parse_const_expr();
    if (key < 0 || key > 3) cf_die((int)line, "invalid pointer authentication key");
    return (int)key;
}

static ExprVal ptrauth_pointer(uint32_t line) {
    ExprVal value = synth_assign();
    if (!value.type.ptr_depth && !value.type.fn_sig)
        cf_die((int)line, "pointer authentication requires a pointer");
    return value;
}

/* A discriminator or other extra data: a pointer or an integer. */
static uint16_t ptrauth_extra_data(uint32_t line) {
    ExprVal value = synth_assign();
    if (value.type.is_array || ty_is_struct(value.type) || ty_is_float(value.type) || ty_is_quad(value.type))
        cf_die((int)line, "pointer authentication data must be a pointer or an integer");
    return coerce_wire(value.wire, value.type, make_type(TY_U64));
}

static uint16_t emit_ptrauth(enum PtrauthOperation operation, int key, uint16_t value, uint16_t modifier) {
    return emit_node(OP_ARM64_PTRAUTH, 0, 0, value, modifier, WIRE_NONE, (int32_t)operation | key << 4);
}

static ExprVal synth_ptrauth_builtin(CfStr name, uint32_t line) {
    if (!ptrauth_enabled()) cf_die((int)line, "'%.*s' requires pointer authentication", CF_STR_FMT(name));
    ExprVal result;
    if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_strip"))) {
        result = ptrauth_pointer(line);
        expect_tok(TOK_COMMA, "',' before the key");
        result.wire = emit_ptrauth(PTRAUTH_STRIP, ptrauth_key_argument(line), result.wire, WIRE_NONE);
    } else if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_sign_unauthenticated")) ||
               cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_sign_constant"))) {
        result = ptrauth_pointer(line);
        expect_tok(TOK_COMMA, "',' before the key");
        int key = ptrauth_key_argument(line);
        expect_tok(TOK_COMMA, "',' before the discriminator");
        result.wire = emit_ptrauth(PTRAUTH_SIGN, key, result.wire, ptrauth_extra_data(line));
    } else if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_auth"))) {
        result = ptrauth_pointer(line);
        expect_tok(TOK_COMMA, "',' before the key");
        int key = ptrauth_key_argument(line);
        expect_tok(TOK_COMMA, "',' before the discriminator");
        result.wire = emit_ptrauth(PTRAUTH_AUTH, key, result.wire, ptrauth_extra_data(line));
    } else if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_auth_and_resign"))) {
        result = ptrauth_pointer(line);
        expect_tok(TOK_COMMA, "',' before the old key");
        int old_key = ptrauth_key_argument(line);
        expect_tok(TOK_COMMA, "',' before the old discriminator");
        uint16_t old_data = ptrauth_extra_data(line);
        expect_tok(TOK_COMMA, "',' before the new key");
        int new_key = ptrauth_key_argument(line);
        expect_tok(TOK_COMMA, "',' before the new discriminator");
        uint16_t new_data = ptrauth_extra_data(line);
        uint16_t authenticated = emit_ptrauth(PTRAUTH_AUTH, old_key, result.wire, old_data);
        result.wire = emit_ptrauth(PTRAUTH_SIGN, new_key, authenticated, new_data);
    } else if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_blend_discriminator"))) {
        uint16_t pointer = ptrauth_extra_data(line);
        expect_tok(TOK_COMMA, "',' before the integer");
        uint16_t integer = ptrauth_extra_data(line);
        uint16_t low = emit_node(OP_AND, FLAG_PURE, 0, pointer, emit_const_int(INT64_C(0x0000FFFFFFFFFFFF)),
                                 WIRE_NONE, 0);
        uint16_t high = emit_node(OP_AND, FLAG_PURE, 0, integer, emit_const_int(0xFFFF), WIRE_NONE, 0);
        high = emit_node(OP_SHL, FLAG_PURE, 0, high, emit_const_int(48), WIRE_NONE, 0);
        result = (ExprVal){emit_node(OP_OR, FLAG_PURE, 0, low, high, WIRE_NONE, 0), make_type(TY_U64)};
    } else if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_sign_generic_data"))) {
        uint16_t value = ptrauth_extra_data(line);
        expect_tok(TOK_COMMA, "',' before the data");
        uint16_t data = ptrauth_extra_data(line);
        result = (ExprVal){emit_ptrauth(PTRAUTH_SIGN_GENERIC, 0, value, data), make_type(TY_U64)};
    } else if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_string_discriminator"))) {
        result = (ExprVal){emit_const_int((int64_t)ptrauth_string_discriminator(line)), make_type(TY_U64)};
    } else {
        cf_die((int)line, "unsupported pointer authentication builtin '%.*s'", CF_STR_FMT(name));
    }
    expect_tok(TOK_RPAREN, "')' after pointer authentication builtin");
    return result;
}

static const AtomicBuiltin s_atomic_builtins[] = {
    { "__atomic_add_fetch", OP_ATOMIC_ADD, ATOMIC_RMW_ADD, ATOMIC_FORM_NEW },
    { "__atomic_sub_fetch", OP_ATOMIC_ADD, ATOMIC_RMW_SUB, ATOMIC_FORM_NEW },
    { "__atomic_and_fetch", OP_ATOMIC_RMW, ATOMIC_RMW_AND, ATOMIC_FORM_NEW },
    { "__atomic_or_fetch", OP_ATOMIC_RMW, ATOMIC_RMW_OR, ATOMIC_FORM_NEW },
    { "__atomic_xor_fetch", OP_ATOMIC_RMW, ATOMIC_RMW_XOR, ATOMIC_FORM_NEW },
    { "__sync_fetch_and_add", OP_ATOMIC_ADD, ATOMIC_RMW_ADD, ATOMIC_FORM_SYNC },
    { "__sync_fetch_and_sub", OP_ATOMIC_ADD, ATOMIC_RMW_SUB, ATOMIC_FORM_SYNC },
    { "__sync_fetch_and_and", OP_ATOMIC_RMW, ATOMIC_RMW_AND, ATOMIC_FORM_SYNC },
    { "__sync_fetch_and_or", OP_ATOMIC_RMW, ATOMIC_RMW_OR, ATOMIC_FORM_SYNC },
    { "__sync_fetch_and_xor", OP_ATOMIC_RMW, ATOMIC_RMW_XOR, ATOMIC_FORM_SYNC },
    { "__sync_add_and_fetch", OP_ATOMIC_ADD, ATOMIC_RMW_ADD, ATOMIC_FORM_SYNC_NEW },
    { "__sync_sub_and_fetch", OP_ATOMIC_ADD, ATOMIC_RMW_SUB, ATOMIC_FORM_SYNC_NEW },
    { "__sync_and_and_fetch", OP_ATOMIC_RMW, ATOMIC_RMW_AND, ATOMIC_FORM_SYNC_NEW },
    { "__sync_or_and_fetch", OP_ATOMIC_RMW, ATOMIC_RMW_OR, ATOMIC_FORM_SYNC_NEW },
    { "__sync_xor_and_fetch", OP_ATOMIC_RMW, ATOMIC_RMW_XOR, ATOMIC_FORM_SYNC_NEW },
    { "__sync_lock_test_and_set", OP_ATOMIC_RMW, ATOMIC_RMW_EXCHANGE, ATOMIC_FORM_SYNC_LOCK },
};

/* The builtins above, the __sync ones that take no value, and the flag,
 * fence and lock-free ones; false if `name` is none of them. */
static bool synth_more_atomic_builtins(CfStr name, uint32_t line, ExprVal *result) {
    for (size_t i = 0; i < sizeof(s_atomic_builtins) / sizeof(s_atomic_builtins[0]); i++) {
        const AtomicBuiltin *b = &s_atomic_builtins[i];
        if (cf_str_eq(name, cf_str(b->name, strlen(b->name)))) {
            *result = synth_atomic_builtin_form(b->op, (enum AtomicRmw)b->rmw, (AtomicForm)b->form, line);
            return true;
        }
    }
    if (cf_str_eq(name, CF_STR_LIT("__sync_val_compare_and_swap"))) *result = synth_sync_compare_and_swap(true, line);
    else if (cf_str_eq(name, CF_STR_LIT("__sync_bool_compare_and_swap"))) *result = synth_sync_compare_and_swap(false, line);
    else if (cf_str_eq(name, CF_STR_LIT("__sync_lock_release"))) {
        ExprVal pointer = synth_assign();
        CType type = atomic_builtin_type(pointer.type, line);
        expect_tok(TOK_RPAREN, "')' after lock release");
        check_atomic_alignment(pointer.wire, type);
        emit_atomic(OP_ATOMIC_ST, type, pointer.wire, emit_const_int(0), ATOMIC_RELEASE);
        *result = (ExprVal){WIRE_NONE, make_type(TY_VOID)};
    }
    else if (cf_str_eq(name, CF_STR_LIT("__sync_synchronize"))) *result = synth_atomic_fence(true, line);
    else if (cf_str_eq(name, CF_STR_LIT("__atomic_signal_fence"))) *result = synth_atomic_fence(false, line);
    else if (cf_str_eq(name, CF_STR_LIT("__atomic_test_and_set"))) *result = synth_atomic_flag(true, line);
    else if (cf_str_eq(name, CF_STR_LIT("__atomic_clear"))) *result = synth_atomic_flag(false, line);
    else if (cf_str_eq(name, CF_STR_LIT("__atomic_always_lock_free")) ||
             cf_str_eq(name, CF_STR_LIT("__atomic_is_lock_free"))) *result = synth_atomic_lock_free();
    else return false;
    return true;
}

static ExprVal synth_atomic_compare_exchange(uint32_t line) {
    ExprVal pointer = synth_assign();
    CType type = atomic_builtin_type(pointer.type, line);
    expect_tok(TOK_COMMA, "',' before expected value pointer");
    ExprVal expected = synth_assign();
    CType expected_type = cf_deref_type(expected.type);
    if (expected_type.base != type.base || expected_type.ptr_depth != type.ptr_depth || expected_type.is_array ||
        atomic_object(expected_type))
        cf_die((int)line, "expected value must point to the atomic object's value type");
    expect_tok(TOK_COMMA, "',' before desired value");
    ExprVal desired = synth_assign();
    uint16_t value = coerce_wire(desired.wire, desired.type, type);
    expect_tok(TOK_COMMA, "',' before weak argument");
    (void)synth_assign(); /* A strong exchange also satisfies the weak operation. */
    int success = parse_atomic_order(OP_ATOMIC_CAS, line, ATOMIC_SEQ_CST);
    int limit = strongest_failure_order(success);
    int failure = parse_atomic_order(OP_ATOMIC_LD, line, limit);
    expect_tok(TOK_RPAREN, "')' after compare exchange");
    if (failure > limit)
        cf_die((int)line, "compare-exchange failure order exceeds the success order");
    check_atomic_alignment(pointer.wire, type);
    check_atomic_alignment(expected.wire, type);
    int orders = success | (failure << ATOMIC_ORDER_BITS);
    uint16_t wire = emit_node(OP_ATOMIC_CAS, FLAG_BOOL, type_to_mem_kind(type),
                              pointer.wire, expected.wire, value, orders);
    return (ExprVal){wire, make_type(TY_BOOL)};
}

enum FloatClassification { FLOAT_INFINITY, FLOAT_NAN, FLOAT_FINITE, FLOAT_SIGN };

static ExprVal synth_float_classification(enum FloatClassification kind) {
    ExprVal value = synth_assign();
    expect_tok(TOK_RPAREN, "')' after classification operand");
    bool quad = ty_is_quad(value.type);
    if (!quad && !ty_is_float(value.type))
        cf_die((int)cur_line(), "floating classification requires a floating operand");
    bool f32 = ty_is_f32(value.type);
    if (quad && cf_uses_x87_quad()) {
        /* x87 80-bit layout: [0..7] mantissa (bit 63 is the explicit integer
         * bit), [8..9] sign bit + 15-bit exponent. */
        LVal hi = {LV_MEM, 0, value.wire, WIRE_NONE, 8, 0, make_type(TY_U16)};
        uint16_t es = emit_mem_load(hi);
        if (kind == FLOAT_SIGN) {
            uint16_t sign = emit_node(OP_AND, FLAG_PURE, 0, es, emit_const_int(0x8000),
                                      WIRE_NONE, 0);
            return (ExprVal){emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE,
                                       sign, WIRE_NONE, WIRE_NONE, 0),
                             make_type(TY_I32)};
        }
        uint16_t exp = emit_node(OP_AND, FLAG_PURE, 0, es, emit_const_int(0x7fff),
                                 WIRE_NONE, 0);
        uint16_t is_max = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                    exp, WIRE_NONE, WIRE_NONE, 0x7fff);
        if (kind == FLOAT_FINITE)
            return (ExprVal){emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE,
                                       exp, WIRE_NONE, WIRE_NONE, 0x7fff),
                             make_type(TY_I32)};
        LVal lo = {LV_MEM, 0, value.wire, WIRE_NONE, 0, 0, make_type(TY_U64)};
        uint16_t mant = emit_mem_load(lo);
        uint16_t int_bit = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, mant,
                                     emit_const_int(INT64_MIN), WIRE_NONE, 0);
        uint16_t test = kind == FLOAT_INFINITY
                      ? int_bit
                      : emit_node(OP_XOR, FLAG_PURE, 0, int_bit, emit_const_int(1),
                                  WIRE_NONE, 0);
        return (ExprVal){emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, is_max, test,
                                   WIRE_NONE, 0), make_type(TY_I32)};
    }
    LVal object = {LV_MEM, 0, value.wire, WIRE_NONE, quad ? 8 : 0, 0, value.type};
    if (!quad) {
        uint32_t offset = reserve_local_storage(value.type, 0);
        object.addr_wire = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                                    WIRE_NONE, (int32_t)offset);
        emit_mem_store(object, value.wire);
    }
    object.type = make_type(f32 ? TY_U32 : TY_U64);
    uint16_t bits = emit_mem_load(object);
    uint16_t limit = emit_const_int(f32 ? INT32_MAX : INT64_MAX);
    if (kind != FLOAT_SIGN) {
        bits = emit_node(OP_AND, FLAG_PURE, 0, bits, limit, WIRE_NONE, 0);
        limit = emit_const_int(quad ? INT64_C(0x7fff000000000000) :
                              f32 ? 0x7f800000 : INT64_C(0x7ff0000000000000));
        if (quad) {
            /* A binary128 NaN may have nonzero fraction bits only in its low word. */
            object.offset = 0;
            uint16_t low = emit_mem_load(object);
            uint16_t nonzero = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                        low, emit_const_int(0), WIRE_NONE, 0);
            bits = emit_node(OP_OR, FLAG_PURE, 0, bits, nonzero, WIRE_NONE, 0);
        }
    }
    uint8_t comparison = kind == FLOAT_INFINITY ? CC_EQ : kind == FLOAT_FINITE ? CC_LO : CC_HI;
    uint16_t result = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, comparison, bits, limit, WIRE_NONE, 0);
    return (ExprVal){result, make_type(TY_I32)};
}

/* A string literal argument materialises as OP_STR_ADDR with the pool offset
 * in imm; the pool is NUL-terminated, so its text is recoverable here. */
static bool literal_text(uint16_t wire, const char **text) {
    if (wire == WIRE_NONE || wire >= g_cf.node_count) return false;
    const Node *n = &g_cf.nodes[wire];
    if (n->op != OP_STR_ADDR) return false;
    *text = g_cf.str_pool + n->imm;
    return true;
}

/* Constant-fold libc string calls whose result is fully specified.  strcmp and
 * friends are deliberately absent: only the sign of their result is defined, so
 * folding them could change programs that compare the exact value. */
static bool fold_string_builtin(CfStr name, const ExprVal *args, uint8_t nargs,
                                uint32_t bucket, ExprVal *out) {
    if (nargs != 1 || !cf_str_eq(name, CF_STR_LIT("strlen"))) return false;
    int eid = find_symbol_in_bucket(SYM_EXTERN, name, bucket);
    if (eid < 0 || g_cf.externs[eid].is_var ||
        find_symbol_in_bucket(SYM_CORE, name, bucket) >= 0) return false;
    const char *text;
    if (!literal_text(args[0].wire, &text)) return false;
    *out = (ExprVal){emit_const_int((int64_t)strlen(text)), g_cf.externs[eid].ret_type};
    return true;
}

static CF_NOINLINE ExprVal synth_call_by_name(CfStr name, uint32_t line, uint32_t bucket) {
    expect_tok(TOK_LPAREN, "'('");

    if (s_generated_source && cf_str_eq(name, CF_STR_LIT("__cf_i64_from_bits"))) {
        ExprVal bits = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        if (bits.type.base != TY_U64 || bits.type.ptr_depth || bits.type.is_array)
            cf_die((int)line, "__cf_i64_from_bits requires an unsigned 64-bit integer");
        /* Signedness is carried by uses of the wire. All 64 bits survive. */
        return (ExprVal){bits.wire, make_type(TY_I64)};
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_offsetof")))
        return (ExprVal){emit_const_int(parse_offsetof_args()), word_int_type(true)};
    if (cf_str_eq(name, CF_STR_LIT("__builtin_isinf"))) return synth_float_classification(FLOAT_INFINITY);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_isnan"))) return synth_float_classification(FLOAT_NAN);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_isfinite"))) return synth_float_classification(FLOAT_FINITE);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_signbit"))) return synth_float_classification(FLOAT_SIGN);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_expect"))) {
        ExprVal value = synth_assign();
        expect_tok(TOK_COMMA, "',' before the expected value");
        (void)cf_parse_const_expr();
        expect_tok(TOK_RPAREN, "')'");
        /* CFabric currently has no branch probability hints. */
        CType type = make_type(TY_I64);
        return (ExprVal){coerce_wire(value.wire, value.type, type), type};
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_return_address"))) {
        if (g_cf.target_arch != ARCH_X86 || (g_cf.cli_flags & CLI_VERILOG))
            cf_die((int)line, "__builtin_return_address requires the IA-32 emitter");
        int64_t level = cf_parse_const_expr();
        expect_tok(TOK_RPAREN, "')'");
        if (level != 0)
            cf_die((int)line, "__builtin_return_address only supports level 0");
        uint16_t address = emit_node(OP_RET_ADDR, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){address, addr_of_type(make_type(TY_VOID))};
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_alloca"))) {
        if ((g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) ||
            (g_cf.cli_flags & CLI_VERILOG))
            cf_die((int)line, "alloca requires the native ARM64 or x86-64 emitter");
        ExprVal count = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t size = coerce_wire(count.wire, count.type, make_type(TY_U64));
        s_cur_core->dynamic_stack = true;
        uint16_t address = emit_node(OP_ALLOCA, 0, 0, size, WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){address, addr_of_type(make_type(TY_VOID))};
    }

    if (name.len > 18 && !memcmp(name.ptr, "__builtin_ptrauth_", 18)) return synth_ptrauth_builtin(name, line);

    if (cf_str_eq(name, CF_STR_LIT("va_start")) || cf_str_eq(name, CF_STR_LIT("va_arg")) ||
        cf_str_eq(name, CF_STR_LIT("va_end")) || cf_str_eq(name, CF_STR_LIT("va_copy")))
        return synth_va_call(name, line);

    ExprVal atomic;
    if (synth_more_atomic_builtins(name, line, &atomic)) return atomic;
    if (cf_str_eq(name, CF_STR_LIT("__atomic_thread_fence"))) return synth_atomic_fence(true, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_fetch_add")))
        return synth_atomic_builtin(OP_ATOMIC_ADD, ATOMIC_RMW_ADD, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_fetch_sub")))
        return synth_atomic_builtin(OP_ATOMIC_ADD, ATOMIC_RMW_SUB, line);
    if (cf_str_eq(name, CF_STR_LIT("__cf_atomic_fetch_add")))
        return synth_atomic_builtin(OP_ATOMIC_ADD, ATOMIC_RMW_C11_ADD, line);
    if (cf_str_eq(name, CF_STR_LIT("__cf_atomic_fetch_sub")))
        return synth_atomic_builtin(OP_ATOMIC_ADD, ATOMIC_RMW_C11_SUB, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_fetch_and")))
        return synth_atomic_builtin(OP_ATOMIC_RMW, ATOMIC_RMW_AND, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_fetch_or")))
        return synth_atomic_builtin(OP_ATOMIC_RMW, ATOMIC_RMW_OR, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_fetch_xor")))
        return synth_atomic_builtin(OP_ATOMIC_RMW, ATOMIC_RMW_XOR, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_exchange_n")))
        return synth_atomic_builtin(OP_ATOMIC_RMW, ATOMIC_RMW_EXCHANGE, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_compare_exchange_n")))
        return synth_atomic_compare_exchange(line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_load_n")))
        return synth_atomic_builtin(OP_ATOMIC_LD, ATOMIC_RMW_ADD, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_store_n")))
        return synth_atomic_builtin(OP_ATOMIC_ST, ATOMIC_RMW_ADD, line);

    /* Hardware Math & Bare-Metal Built-in Intrinsics */
    if (cf_str_eq(name, CF_STR_LIT("sqrt")) || cf_str_eq(name, CF_STR_LIT("sqrtf"))) {
        bool f32 = name.len == sizeof("sqrtf") - 1;
        CType ty = make_type(f32 ? TY_F32 : TY_F64);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, ty);
        ExprVal r = { emit_node(OP_FSQRT, FLAG_PURE | type_wire_flags(ty), 0, w, WIRE_NONE, WIRE_NONE, 0), ty };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("fabs")) || cf_str_eq(name, CF_STR_LIT("fabsf"))) {
        bool f32 = name.len == sizeof("fabsf") - 1;
        CType ty = make_type(f32 ? TY_F32 : TY_F64);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, ty);
        ExprVal r = { emit_node(OP_FABS, FLAG_PURE | type_wire_flags(ty), 0, w, WIRE_NONE, WIRE_NONE, 0), ty };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("floor")) || cf_str_eq(name, CF_STR_LIT("floorf"))) {
        bool f32 = name.len == sizeof("floorf") - 1;
        CType ty = make_type(f32 ? TY_F32 : TY_F64);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, ty);
        ExprVal r = { emit_node(OP_FFLOOR, FLAG_PURE | type_wire_flags(ty), 0, w, WIRE_NONE, WIRE_NONE, 0), ty };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("fmin")) || cf_str_eq(name, CF_STR_LIT("fminf")) ||
        cf_str_eq(name, CF_STR_LIT("fmax")) || cf_str_eq(name, CF_STR_LIT("fmaxf"))) {
        bool f32 = name.len == sizeof("fminf") - 1;
        bool is_max = (name.ptr[2] == 'a');
        CType ty = make_type(f32 ? TY_F32 : TY_F64);
        ExprVal a = synth_assign(); expect_tok(TOK_COMMA, "','");
        ExprVal b = synth_assign(); expect_tok(TOK_RPAREN, "')'");
        uint16_t wa = coerce_wire(a.wire, a.type, ty);
        uint16_t wb = coerce_wire(b.wire, b.type, ty);
        ExprVal r = { emit_node(is_max ? OP_FMAX : OP_FMIN, FLAG_PURE | type_wire_flags(ty), 0,
                                wa, wb, WIRE_NONE, 0), ty };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_popcount")) || cf_str_eq(name, CF_STR_LIT("__builtin_popcountl")) ||
        cf_str_eq(name, CF_STR_LIT("__builtin_popcountll"))) {
        /* The parameter is unsigned int (suffix 0), unsigned long (1) or
         * unsigned long long (2); `long` is 32-bit on ILP32 and LLP64. */
        unsigned suffix = name.len - (sizeof("__builtin_popcount") - 1);
        bool is32 = suffix == 0 || (suffix == 1 && cf_long_size() == 4);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, make_type(is32 ? TY_U32 : TY_U64));
        if (is32) w = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        uint16_t count;
        if (!is32 && ty_is_wide_int(make_type(TY_U64))) {
            /* ILP32 IA-32: the 64-bit operand is a handle; the 64-bit count
             * is the sum of the two machine-word counts. */
            uint16_t plo = emit_node(OP_POPCNT, FLAG_PURE | FLAG_NONNEG, 0, wide_ld(w, 0), WIRE_NONE, WIRE_NONE, 0);
            uint16_t phi = emit_node(OP_POPCNT, FLAG_PURE | FLAG_NONNEG, 0, wide_ld(w, 4), WIRE_NONE, WIRE_NONE, 0);
            count = emit_node(OP_ADD, FLAG_PURE | FLAG_NONNEG, 0, plo, phi, WIRE_NONE, 0);
        } else {
            count = emit_node(OP_POPCNT, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        }
        return (ExprVal){count, make_type(TY_I32)};
    }
    bool leading = cf_str_eq(name, CF_STR_LIT("__builtin_clz")) || cf_str_eq(name, CF_STR_LIT("__builtin_clzl")) ||
                   cf_str_eq(name, CF_STR_LIT("__builtin_clzll"));
    if (leading || cf_str_eq(name, CF_STR_LIT("__builtin_ctz")) || cf_str_eq(name, CF_STR_LIT("__builtin_ctzl")) ||
        cf_str_eq(name, CF_STR_LIT("__builtin_ctzll"))) {
        /* The parameter is unsigned int (suffix 0), unsigned long (1) or
         * unsigned long long (2); `long` is 32-bit on ILP32 and LLP64. */
        unsigned suffix = name.len - (sizeof("__builtin_ctz") - 1);
        bool is32 = suffix == 0 || (suffix == 1 && cf_long_size() == 4);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, make_type(is32 ? TY_U32 : TY_U64));
        if (is32) w = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        uint16_t count;
        if (!is32 && ty_is_wide_int(make_type(TY_U64))) {
            /* ILP32 IA-32: the 64-bit operand is a handle; combine the
             * machine-word counts of the two halves.  The op contract is a
             * 64-bit count, so per half the backend yields clz32+32 (64 if
             * 0) and ctz32 (64 if 0). */
            uint16_t lo = wide_ld(w, 0), hi = wide_ld(w, 4);
            if (leading) {
                /* clz64 = hi ? clz32(hi) : 32 + clz32(lo) */
                uint16_t chi = emit_node(OP_CLZ, FLAG_PURE | FLAG_NONNEG, 0, hi, WIRE_NONE, WIRE_NONE, 0);
                chi = emit_node(OP_SUB_IMM, FLAG_PURE | FLAG_NONNEG, 0, chi, WIRE_NONE, WIRE_NONE, 32);
                uint16_t clo = emit_node(OP_CLZ, FLAG_PURE | FLAG_NONNEG, 0, lo, WIRE_NONE, WIRE_NONE, 0);
                uint16_t nz = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE, hi, WIRE_NONE, WIRE_NONE, 0);
                count = emit_node(OP_MUX, FLAG_PURE | FLAG_NONNEG, 0, chi, clo, nz, 0);
            } else {
                /* ctz64 = lo ? ctz32(lo) : 32 + ctz32(hi) */
                uint16_t tlo = emit_node(OP_CTZ, FLAG_PURE | FLAG_NONNEG, 0, lo, WIRE_NONE, WIRE_NONE, 0);
                uint16_t thi = emit_node(OP_CTZ, FLAG_PURE | FLAG_NONNEG, 0, hi, WIRE_NONE, WIRE_NONE, 0);
                uint16_t ahi = emit_node(OP_ADD_IMM, FLAG_PURE | FLAG_NONNEG, 0, thi, WIRE_NONE, WIRE_NONE, 32);
                uint16_t nzhi = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE, hi, WIRE_NONE, WIRE_NONE, 0);
                uint16_t alt = emit_node(OP_MUX, FLAG_PURE | FLAG_NONNEG, 0, ahi, emit_const_int(64), nzhi, 0);
                uint16_t nzlo = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE, lo, WIRE_NONE, WIRE_NONE, 0);
                count = emit_node(OP_MUX, FLAG_PURE | FLAG_NONNEG, 0, tlo, alt, nzlo, 0);
            }
        } else {
            count = emit_node(leading ? OP_CLZ : OP_CTZ, FLAG_PURE | FLAG_NONNEG, 0,
                              w, WIRE_NONE, WIRE_NONE, 0);
        }
        if (leading && is32)
            count = emit_node(OP_SUB_IMM, FLAG_PURE | FLAG_NONNEG, 0, count, WIRE_NONE, WIRE_NONE, 32);
        return (ExprVal){count, make_type(TY_I32)};
    }
    if (cf_str_eq(name, CF_STR_LIT("abs")) || cf_str_eq(name, CF_STR_LIT("llabs"))) {
        CType ty = make_type(name.ptr[0] == 'l' ? TY_I64 : TY_I32);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, ty);
        ExprVal r = { emit_node(OP_ABS, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0), ty };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("mmio_read8")) || cf_str_eq(name, CF_STR_LIT("mmio_read32")) || cf_str_eq(name, CF_STR_LIT("mmio_read64"))) {
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint8_t op = (name.ptr[9] == '8') ? OP_PEEK8 : (name.ptr[9] == '3' ? OP_PEEK32 : OP_PEEK64);
        CType ty   = make_type((name.ptr[9] == '8') ? TY_U8 : (name.ptr[9] == '3' ? TY_U32 : TY_U64));
        ExprVal r  = { emit_node(op, FLAG_NONNEG, 0, a.wire, WIRE_NONE, WIRE_NONE, 0), ty };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("mmio_write8")) || cf_str_eq(name, CF_STR_LIT("mmio_write32")) || cf_str_eq(name, CF_STR_LIT("mmio_write64"))) {
        ExprVal a = synth_assign(); expect_tok(TOK_COMMA, "','");
        ExprVal v = synth_assign(); expect_tok(TOK_RPAREN, "')'");
        uint8_t op = (name.ptr[10] == '8') ? OP_POKE8 : (name.ptr[10] == '3' ? OP_POKE32 : OP_POKE64);
        emit_node(op, 0, 0, a.wire, v.wire, WIRE_NONE, 0);
        ExprVal r = { emit_const_int(0), make_type(TY_VOID) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("io_inb"))) {
        ExprVal p = synth_assign(); expect_tok(TOK_RPAREN, "')'");
        ExprVal r = { emit_node(OP_INB, FLAG_NONNEG, 0, p.wire, WIRE_NONE, WIRE_NONE, 0), make_type(TY_U8) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("io_outb")) || cf_str_eq(name, CF_STR_LIT("io_outw"))) {
        ExprVal p = synth_assign(); expect_tok(TOK_COMMA, "','");
        ExprVal v = synth_assign(); expect_tok(TOK_RPAREN, "')'");
        emit_node(name.ptr[6] == 'b' ? OP_OUTB : OP_OUTW, 0, 0, p.wire, v.wire, WIRE_NONE, 0);
        ExprVal r = { emit_const_int(0), make_type(TY_VOID) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("timer_ticks"))) {
        expect_tok(TOK_RPAREN, "')'");
        ExprVal r = { emit_node(OP_TIMER_TICKS, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0), make_type(TY_U64) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("timer_freq"))) {
        expect_tok(TOK_RPAREN, "')'");
        ExprVal r = { emit_node(OP_TIMER_FREQ, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0), make_type(TY_U64) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("cpu_wfi"))) {
        expect_tok(TOK_RPAREN, "')'");
        emit_node(OP_WFI, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        ExprVal r = { emit_const_int(0), make_type(TY_VOID) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("cpu_poweroff"))) {
        expect_tok(TOK_RPAREN, "')'");
        emit_node(OP_POWEROFF, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        ExprVal r = { emit_const_int(0), make_type(TY_VOID) };
        return r;
    }

    /* Evaluate argument expressions first (so all OP_ARG nodes are contiguous!) */
    uint8_t nargs;
    uint32_t base = parse_call_args(line, &nargs);
    ExprVal result = finish_call_by_name(name, line, bucket, s_call_args + base, nargs);
    s_call_arg_count = base;
    return result;
}

static CF_NOINLINE ExprVal finish_call_by_name(CfStr name, uint32_t line, uint32_t bucket, const ExprVal *args,
                                               uint8_t nargs) {
    {
        ExprVal folded;
        if (fold_string_builtin(name, args, nargs, bucket, &folded)) return folded;
    }

    /* Check internal IP Core first, then Extern C FFI */
    int cid = find_symbol_in_bucket(SYM_CORE, name, bucket);
    if (cid >= 0) {
        IPCore *cal = &g_cf.cores[cid];
        check_call_arity((int)line, name, (unsigned)nargs,
                         cal->num_params, cal->is_variadic != 0);
        uint16_t coerced[MAX_CALL_ARGS];
        CType    ptys[MAX_CALL_ARGS];
        for (uint8_t i = 0; i < nargs; i++) {
            ptys[i] = i < cal->num_params ? g_cf.param_types[cal->param_offset + i] : variadic_arg_type(args[i].type);
            coerced[i] = convert_value(args[i].wire, args[i].type, ptys[i]);
        }
#ifdef CF_EMBED
        if (cal->is_variadic && embed_abi_wanted(cal->ret_type, ptys, nargs))
            return embed_abi_variadic_core_call((uint32_t)cid, ptys, coerced, nargs, line);
#endif
        uint16_t quad = quad_result_slot(cal->ret_type);
        uint16_t wide = wide_result_slot(cal->ret_type);
        uint16_t slot = quad != WIRE_NONE ? quad : wide;
        uint8_t int_idx = 0, fp_idx = 0;
        uint16_t vararg_cnt = 0;
        bool in_gprs = variadic_args_in_gprs(cal->is_variadic);
        for (uint8_t i = 0; i < nargs; i++) {
            bool is_va = cal->is_variadic && (i >= cal->num_params);
            uint16_t an = emit_typed_arg(ptys[i], coerced[i], &int_idx, in_gprs ? &int_idx : &fp_idx);
            g_cf.nodes[an].next = is_va ? vararg_cnt++ : in_gprs ? ARG_NAMED_IN_GPR : 0xFFFFu;
        }
        uint8_t rfl = type_wire_flags(cal->ret_type);
        uint16_t call_w = emit_node(OP_CORE_CALL, rfl, (uint8_t)nargs,
                                    WIRE_NONE, WIRE_NONE, slot, cid);
        g_cf.nodes[call_w].next = vararg_cnt;   /* nvarargs, not an operand */
        /* A wide integer result is an address.  On IA-32 the call writes the pair to
     * the hidden result slot and leaves nothing in a register, so the slot is
     * the value; elsewhere the call's own result wire already carries it. */
    ExprVal r = { (g_cf.target_arch == ARCH_X86 && wide != WIRE_NONE) ? wide
                   : quad != WIRE_NONE ? quad : normalize_incoming(call_w, cal->ret_type), cal->ret_type };
        if (ty_is_struct(cal->ret_type)) {
            /* The callee returns the address of its own frame object. Copy it into a
             * caller temp immediately: the next callee's prologue reuses that memory,
             * so passing the address straight through would read clobbered bytes
             * (e.g. f(g()) where both take/return a struct by value). */
            uint32_t al = cf_type_align(cal->ret_type);
            uint32_t sz = cf_type_size(cal->ret_type);
            s_cur_core->local_mem_bytes = (s_cur_core->local_mem_bytes + al - 1) & ~(al - 1);
            int32_t off = (int32_t)s_cur_core->local_mem_bytes;
            s_cur_core->local_mem_bytes += sz;
            uint16_t dst = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                     WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
            emit_struct_copy(dst, call_w, sz);
            r.wire = dst;
        }
        return r;
    }

    int eid = find_symbol_in_bucket(SYM_EXTERN, name, bucket);
    if (eid < 0) {
        /* Implicit declarations are invalid in C99 and cannot be lowered
         * correctly: the ABI needs the fixed/variadic split to know which
         * arguments go in registers and which on the stack. Guessing produced
         * a call whose callee read a garbage register and segfaulted. */
        cf_die((int)line, "implicit declaration of function '%.*s' "
                          "(add its header or a prototype)", CF_STR_FMT(name));
    }
    ExternFn *ef = &g_cf.externs[eid];
    if (ef->is_var) cf_die((int)line, "'%.*s' is a variable, not a function", CF_STR_FMT(name));
    check_call_arity((int)line, name, (unsigned)nargs,
                     ef->num_params, ef->is_variadic != 0);
    uint16_t coerced[MAX_CALL_ARGS];
    CType    ptys[MAX_CALL_ARGS];
    bool     is_vas[MAX_CALL_ARGS];
    for (uint8_t i = 0; i < nargs; i++) {
        is_vas[i] = ef->is_variadic && (i >= ef->num_params);
        if (!is_vas[i] && i < ef->num_params) {
            ptys[i] = g_cf.param_types[ef->param_offset + i];
        } else {
            ptys[i] = variadic_arg_type(args[i].type);
        }
        coerced[i] = external_arg(args[i], ptys[i]);
    }
#ifdef CF_EMBED
    if (embed_abi_wanted(ef->ret_type, ptys, nargs))
        return embed_abi_call(CF_ABI_TARGET_IMPORT, (uint32_t)eid, WIRE_NONE, ef->ret_type, ptys, coerced, nargs,
                              ef->is_variadic ? ef->num_params : nargs, ef->is_variadic, line);
#endif
    uint16_t quad = quad_result_slot(ef->ret_type);
    uint16_t wide = wide_result_slot(ef->ret_type);
    uint16_t slot = quad != WIRE_NONE ? quad : wide;
    uint8_t int_idx = 0, fp_idx = 0;
    uint16_t vararg_cnt = 0;
    bool in_gprs = variadic_args_in_gprs(ef->is_variadic);
    for (uint8_t i = 0; i < nargs; i++) {
        uint16_t an = emit_typed_arg(ptys[i], coerced[i], &int_idx, in_gprs ? &int_idx : &fp_idx);
        g_cf.nodes[an].next = is_vas[i] ? vararg_cnt++ : in_gprs ? ARG_NAMED_IN_GPR : 0xFFFFu;
    }
    uint8_t rfl = type_wire_flags(ef->ret_type);
    uint16_t call_w = emit_node(OP_EXTERN_CALL, rfl, (uint8_t)nargs,
                                WIRE_NONE, WIRE_NONE, slot, eid);
    g_cf.nodes[call_w].next = vararg_cnt;
    /* A wide integer result is an address.  On IA-32 the call writes the pair to
     * the hidden result slot and leaves nothing in a register, so the slot is
     * the value; elsewhere the call's own result wire already carries it. */
    ExprVal r = { (g_cf.target_arch == ARCH_X86 && wide != WIRE_NONE) ? wide
                   : quad != WIRE_NONE ? quad : normalize_incoming(call_w, ef->ret_type), ef->ret_type };
    return r;
}

static uint32_t parse_sizeof(void) {
    cf_token_pos++;
    bool compound = is_compound_literal(cf_token_pos);
    if (!compound && peek_kind() == TOK_LPAREN && cf_is_type_start(cf_token_pos + 1)) {
        cf_token_pos++;
        CType ty = cf_parse_type_name();
        expect_tok(TOK_RPAREN, "')' after sizeof");
        return cf_type_size(ty);
    }
    /* File-scope operands use the same expression parser, with scratch storage
     * for the frame bookkeeping of the discarded expression. */
    IPCore *core = s_cur_core;
    if (!core) {
        static IPCore scratch;
        cf_reset_core(&scratch);
        s_cur_core = &scratch;
    }
    unsigned parens = 0;
    if (peek_kind() == TOK_LPAREN && !compound) {
        uint32_t close = paren_group_close(cf_token_pos);
        cf_token_pos++;
        parens++;
        while (close && peek_kind() == TOK_LPAREN && !cf_is_type_start(cf_token_pos + 1) &&
               paren_group_close(cf_token_pos) == close - 1) {
            cf_token_pos++;
            parens++;
            close--;
        }
    }
    /* The operand is parsed speculatively and then discarded, so EVERYTHING
     * it allocated has to be rolled back -- not just the nodes.  Restoring
     * only node_count left s_var_wire[] pointing at a node id that the next
     * emit_node() reused, so `sizeof(a[i++])` made a later read of `i`
     * silently yield an unrelated value (the sizeof constant itself).
     * Same snapshot/restore shape as synth_assign(). */
    uint32_t saved_nodes   = g_cf.node_count;
    uint32_t saved_consts  = g_cf.const_count;
    uint32_t saved_labels  = g_cf.label_count;
    uint16_t saved_locals  = s_cur_core->num_locals;
    uint32_t saved_storage = s_cur_core->local_mem_bytes;
    uint32_t saved_vars = save_var_cache();
    CType ty;
    uint16_t operand = peek_kind();
    if (parens && !paren_group_is_lvalue(cf_token_pos - 1) && !is_compound_literal(cf_token_pos)) {
        ty = synth_expr().type;
    } else if (operand == TOK_STAR || operand == TOK_AMP || operand == TOK_LAND ||
               operand == TOK_PLUS || operand == TOK_MINUS || operand == TOK_BANG ||
               operand == TOK_TILDE || operand == TOK_INC || operand == TOK_DEC ||
               operand == TOK_KW_SIZEOF || operand == TOK_KW_ALIGNOF) {
        ty = synth_unary().type;
    } else {
        LVal lv;
        ExprVal ev = synth_postfix(&lv);
        if (lv.kind == LV_BITFIELD) cf_die((int)cur_line(), "sizeof applied to a bit-field");
        ty = (lv.kind != LV_NONE) ? lv.type : ev.type;
    }
    while (parens--) expect_tok(TOK_RPAREN, "')'");
    g_cf.node_count  = saved_nodes;   /* discard speculative nodes */
    g_cf.const_count = saved_consts;
    g_cf.label_count = saved_labels > s_user_lbl_highwater ? saved_labels : s_user_lbl_highwater;
    s_cur_core->num_locals = saved_locals;
    s_cur_core->local_mem_bytes = saved_storage;
    s_cur_core = core;
    drop_var_cache(saved_vars, true);
    return cf_type_size(ty);
}

static void skip_generic_assoc_expr(void) {
    int depth = 0;
    while (peek_kind() != TOK_EOF) {
        uint16_t tk = peek_kind();
        if (depth == 0 && (tk == TOK_COMMA || tk == TOK_RPAREN)) break;
        if (tk == TOK_LPAREN || tk == TOK_LBRACK || tk == TOK_LBRACE) depth++;
        else if (tk == TOK_RPAREN || tk == TOK_RBRACK || tk == TOK_RBRACE) {
            if (depth > 0) depth--;
        }
        cf_token_pos++;
    }
}

static bool generic_type_match(CType a, CType b) {
    return a.base == b.base && a.ptr_depth == b.ptr_depth && a.fn_sig == b.fn_sig;
}

static ExprVal synth_generic(void) {
    uint32_t line = cur_line();
    cf_token_pos++; /* _Generic */
    expect_tok(TOK_LPAREN, "'(' after _Generic");
    uint32_t saved_nodes = g_cf.node_count;
    ExprVal ctrl = synth_assign();
    g_cf.node_count = saved_nodes; /* controlling expression is not evaluated */
    CType ctype = ctrl.type;
    if (ctype.is_array) {
        ctype.is_array = 0;
        ctype = cf_ptr_to(ctype);
    }
    expect_tok(TOK_COMMA, "',' after _Generic controlling expression");

    int32_t match_pos = -1;
    int32_t default_pos = -1;
    while (peek_kind() != TOK_RPAREN && peek_kind() != TOK_EOF) {
        if (peek_kind() == TOK_KW_DEFAULT) {
            cf_token_pos++;
            expect_tok(TOK_COLON, "':' after default in _Generic");
            if (default_pos < 0) default_pos = (int32_t)cf_token_pos;
            skip_generic_assoc_expr();
        } else {
            CType assoc = cf_parse_type_name();
            expect_tok(TOK_COLON, "':' after type in _Generic");
            if (match_pos < 0 && generic_type_match(ctype, assoc))
                match_pos = (int32_t)cf_token_pos;
            skip_generic_assoc_expr();
        }
        if (peek_kind() == TOK_COMMA) cf_token_pos++;
        else break;
    }
    expect_tok(TOK_RPAREN, "')' after _Generic");
    int32_t chosen = (match_pos >= 0) ? match_pos : default_pos;
    if (chosen < 0) cf_die((int)line, "_Generic: no matching type and no default");
    uint32_t end_pos = cf_token_pos;
    cf_token_pos = (uint32_t)chosen;
    ExprVal res = synth_assign();
    cf_token_pos = end_pos;
    return res;
}

static ExprVal synth_unary(void) {
    CF_CHECK_STACK();
    uint16_t k = peek_kind();

    if (k == TOK_IDENT && tok_is_ident_eq(cur_tok(), CF_STR_LIT("_Generic"))) {
        return synth_generic();
    }

    if (k == TOK_LAND) {
        uint32_t label = parse_label_address();
        return (ExprVal){emit_node(OP_LABEL_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                                  WIRE_NONE, (int32_t)label), cf_ptr_to(make_type(TY_VOID))};
    }

    if (k == TOK_KW_ALIGNOF) {
        ExprVal r = { emit_const_int(parse_alignof()), word_int_type(true) };
        return r;
    }

    /* Cast: (Type)expr */
    if (k == TOK_LPAREN && cf_is_type_start(cf_token_pos + 1)) {
        cf_token_pos++;
        CType target = cf_parse_type_name();
        expect_tok(TOK_RPAREN, "')' after cast");
        if (peek_kind() == TOK_LBRACE)
            return synth_postfix_tail(NULL, synth_compound_literal(target), (ExprVal){0});
        ExprVal v = synth_unary();
        if (target.base == TY_VOID && target.ptr_depth == 0 && target.fn_sig == 0) {
            /* `(void)expr;` discards the value but keeps its side effects. */
            ExprVal r = { emit_const_int(0), make_type(TY_I32) };
            return r;
        }
        ExprVal r = { convert_value(v.wire, v.type, target), target };
        return r;
    }

    if (k == TOK_KW_SIZEOF) {
        ExprVal r = { emit_const_int(parse_sizeof()), word_int_type(true) };
        return r;
    }

    if (k == TOK_PLUS) {
        cf_token_pos++;
        return synth_unary();
    }
    if (k == TOK_MINUS) {
        cf_token_pos++;
        ExprVal v = synth_unary();
        if (ty_is_wide_int(v.type)) {
            uint16_t lo = wide_ld(v.wire, 0), hi = wide_ld(v.wire, 4);
            uint16_t zero = emit_const_int(0);
            uint16_t nlo = emit_node(OP_SUB, FLAG_PURE, 0, zero, lo, WIRE_NONE, 0);
            uint16_t nz  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, lo, zero, WIRE_NONE, 0);
            uint16_t nhi = emit_node(OP_SUB, FLAG_PURE, 0,
                                    emit_node(OP_SUB, FLAG_PURE, 0, zero, hi, WIRE_NONE, 0),
                                    nz, WIRE_NONE, 0);
            return (ExprVal){ wide_make(nlo, nhi), v.type };
        }
        if (ty_is_quad(v.type)) {
            if (cf_uses_x87_quad()) {
                uint16_t slot = quad_result_slot(v.type);
                v.wire = x87_node(X87_NEG, 0, v.wire, WIRE_NONE, slot);
            } else {
                v.wire = quad_libcall("__negtf2", v.type, &v, 1);
            }
            return v;
        }
        if (ty_is_float(v.type)) {
            ExprVal r = { emit_node(OP_FNEG, FLAG_PURE | type_wire_flags(v.type), 0,
                                    v.wire, WIRE_NONE, WIRE_NONE, 0), v.type };
            return r;
        }
        CType rt = (cf_type_size(v.type) < 4) ? make_type(TY_I32) : v.type;
        uint16_t w = emit_node(OP_NEG, FLAG_PURE, 0, v.wire, WIRE_NONE, WIRE_NONE, 0);
        emit_overflow_check(OP_NEG, v.wire, WIRE_NONE, w, rt);
        if (rt.base == TY_U32) w = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        else if (rt.base == TY_I32) w = emit_node(OP_SXTW, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
        ExprVal r = { w, rt };
        return r;
    }
    if (k == TOK_TILDE) {
        cf_token_pos++;
        ExprVal v = synth_unary();
        if (ty_is_quad(v.type)) cf_die((int)cur_line(), "invalid long double operator");
        if (ty_is_wide_int(v.type))
            return (ExprVal){ wide_make(
                emit_node(OP_BITNOT, FLAG_PURE, 0, wide_ld(v.wire, 0), WIRE_NONE, WIRE_NONE, 0),
                emit_node(OP_BITNOT, FLAG_PURE, 0, wide_ld(v.wire, 4), WIRE_NONE, WIRE_NONE, 0)), v.type };
        CType rt = (cf_type_size(v.type) < 4) ? make_type(TY_I32) : v.type;
        uint16_t w = emit_node(OP_BITNOT, FLAG_PURE, 0, v.wire, WIRE_NONE, WIRE_NONE, 0);
        if (rt.base == TY_U32) w = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        else if (rt.base == TY_I32) w = emit_node(OP_SXTW, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
        ExprVal r = { w, rt };
        return r;
    }
    if (k == TOK_BANG) {
        cf_token_pos++;
        ExprVal v = synth_unary();
        if (ty_is_quad(v.type)) v.wire = quad_truth(v.wire);
        if (ty_is_wide_int(v.type)) { v.wire = wide_truth(v.wire); v.type = make_type(TY_I32); }
        if (ty_is_float(v.type)) {
            uint16_t z = ty_is_f32(v.type) ? emit_const_f32(0.0f) : emit_const_f64(0);
            ExprVal r = { emit_node(OP_FCMP, FLAG_PURE | FLAG_BOOL | (ty_is_f32(v.type) ? FLAG_F32 : 0),
                                    CC_EQ, v.wire, z, WIRE_NONE, 0), make_type(TY_I32) };
            return r;
        }
        ExprVal r = { emit_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, v.wire, WIRE_NONE, WIRE_NONE, 0),
                      make_type(TY_I32) };
        return r;
    }
    if (k == TOK_AMP) {
        cf_token_pos++;
        if (peek_kind() == TOK_IDENT) {
            CfStr fname = tok_name(cur_tok());
            /* `&name` is the function's address; `&name(...)` is not -- that is
             * the address of a call result, e.g. Doom-style
             * `&cur_tok()->val`, which is an ordinary member lvalue. */
            bool followed_by_call = (g_cf.tokens[cf_token_pos + 1].kind == TOK_LPAREN);
            if (!followed_by_call && cf_synth_find_local(fname) < 0 && cf_synth_find_symbol(SYM_GLOBAL, fname) < 0) {
                int cid = cf_synth_find_symbol(SYM_CORE, fname);
                if (cid >= 0) {
                    cf_token_pos++;
                    ExprVal r = { emit_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cid),
                                  fn_ptr_type_for_core(cid) };
                    return r;
                }
                int xid = cf_synth_find_symbol(SYM_EXTERN, fname);
                if (xid >= 0 && !g_cf.externs[xid].is_var) {
                    cf_token_pos++;
                    ExprVal r = { emit_node(OP_CORE_ADDR, FLAG_PURE, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, xid),
                                  fn_ptr_type_for_extern(xid) };
                    return r;
                }
            }
        }
        LVal lv = synth_operand_lvalue();
        if (lv.kind == LV_NONE) cf_die((int)cur_line(), "cannot take address of non-lvalue");
        ExprVal r = { lval_address(lv), addr_of_type(lv.type) };
        return r;
    }
    if (k == TOK_STAR) {
        cf_token_pos++;
        ExprVal p = synth_unary();
        if (p.type.fn_sig > 0 && p.type.ptr_depth == 1 && !p.type.is_array) {
            return p; /* A function designator decays back to the same pointer. */
        }
        CType dt = cf_deref_type(p.type);
        if (dt.is_array && !dt.ptr_to_arr) {
            ExprVal r = { p.wire, dt };
            return r;
        }
        LVal lv = { LV_MEM, 0, p.wire, WIRE_NONE, 0, 0, dt };
        return lval_to_rval(lv);
    }
    if (k == TOK_INC || k == TOK_DEC) {
        cf_token_pos++;
        LVal lv = synth_operand_lvalue();
        if (lv.kind == LV_NONE) cf_die((int)cur_line(), "lvalue required for prefix ++/--");
        if (atomic_object(lv.type))
            return atomic_update(lv, (ExprVal){emit_const_int(1), make_type(TY_I32)}, k == TOK_DEC, true);
        if (ty_is_quad(lv.type)) return quad_increment(lv, k == TOK_DEC, true);
        if (ty_is_wide_int(lv.type)) return wide_increment(lv, k == TOK_DEC, true);
        ExprVal old_v = lval_to_rval(lv);
        uint16_t next_w;
        if (ty_is_float(lv.type)) {
            uint16_t one = ty_is_f32(lv.type) ? emit_const_f32(1.0f) : emit_const_f64(0x3FF0000000000000LL);
            next_w = emit_node(k == TOK_INC ? OP_FADD : OP_FSUB, FLAG_PURE | type_wire_flags(lv.type),
                               0, old_v.wire, one, WIRE_NONE, 0);
        } else {
            int64_t step = (lv.type.ptr_depth > 0) ? (int64_t)cf_type_size(cf_deref_type(lv.type)) : 1;
            uint16_t one = emit_const_int(step);
            next_w = emit_node(k == TOK_INC ? OP_ADD : OP_SUB, FLAG_PURE, 0, old_v.wire, one, WIRE_NONE, 0);
            emit_overflow_check(k == TOK_INC ? OP_ADD : OP_SUB, old_v.wire, one, next_w, lv.type);
            if (lv.type.ptr_depth == 0 && lv.type.base != TY_I32 && lv.type.base != TY_I64 && lv.type.base != TY_U64) {
                /* See synth_postfix_tail: the arithmetic result is a native
                 * int, so narrow/zero-extend it from the target word type. */
                next_w = convert_value(next_w, word_int_type(false), lv.type);
            }
        }
        if (lv.kind == LV_FLOP) write_flop((uint16_t)lv.slot, next_w);
        else emit_mem_store(lv, next_w);
        if (lv.kind == LV_BITFIELD) next_w = narrow_bitfield(lv, next_w);
        ExprVal r = { next_w, lv.type };
        return r;
    }

    return synth_postfix(NULL);
}

static ExprVal synth_binary_op(uint16_t op, ExprVal lhs, ExprVal rhs) {
    /* Pointer arithmetic first: on a 32-bit target `ptr + uint64_t` has a
     * wide-int operand, and falling into wide_binary would add the raw index
     * without the element-size scale (f + i became &f + i, not &f + i*4). */
    if ((op == TOK_PLUS || op == TOK_MINUS) && (ty_is_ptr_or_arr(lhs.type) || ty_is_ptr_or_arr(rhs.type))) {
        if (op == TOK_MINUS && ty_is_ptr_or_arr(lhs.type) && ty_is_ptr_or_arr(rhs.type)) {
            uint32_t esz = cf_type_size(cf_deref_type(lhs.type));
            uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, lhs.wire, rhs.wire, WIRE_NONE, 0);
            if (esz > 1) {
                uint16_t c = emit_const_int((int64_t)esz);
                diff = emit_node(OP_SDIV, FLAG_PURE, 0, diff, c, WIRE_NONE, 0);
            }
            ExprVal r = { diff, word_int_type(false) };
            return r;
        }
        ExprVal ptr = ty_is_ptr_or_arr(lhs.type) ? lhs : rhs;
        ExprVal idx = ty_is_ptr_or_arr(lhs.type) ? rhs : lhs;
        uint32_t esz = cf_type_size(cf_deref_type(ptr.type));
        uint16_t iw = coerce_wire(idx.wire, idx.type, word_int_type(true));
        if (esz > 1) {
            uint16_t c = emit_const_int((int64_t)esz);
            iw = emit_node(OP_MUL, FLAG_PURE, 0, iw, c, WIRE_NONE, 0);
        }
        uint16_t w = emit_node(op == TOK_PLUS ? OP_ADD : OP_SUB, FLAG_PURE, 0, ptr.wire, iw, WIRE_NONE, 0);
        ExprVal r = { w, ptr.type };
        return r;
    }
    if (ty_is_quad(lhs.type) || ty_is_quad(rhs.type))
        return quad_binary(op, lhs, rhs);
    if (ty_is_wide_int(lhs.type) || ty_is_wide_int(rhs.type))
        return wide_binary(op, lhs, rhs);

    /* Comparison operators */
    if (op == TOK_EQ || op == TOK_NE || op == TOK_LT || op == TOK_LE || op == TOK_GT || op == TOK_GE) {
        if (ty_is_float(lhs.type) || ty_is_float(rhs.type)) {
            CType ct = usual_arith_type(lhs.type, rhs.type);
            uint16_t lw = coerce_wire(lhs.wire, lhs.type, ct);
            uint16_t rw = coerce_wire(rhs.wire, rhs.type, ct);
            uint8_t cc = CC_EQ;
            if (op == TOK_EQ) cc = CC_EQ;
            else if (op == TOK_NE) cc = CC_NE;
            else if (op == TOK_LT) cc = CC_LT;
            else if (op == TOK_LE) cc = CC_LE;
            else if (op == TOK_GT) cc = CC_GT;
            else if (op == TOK_GE) cc = CC_GE;
            uint16_t w = emit_node(OP_FCMP, FLAG_PURE | FLAG_BOOL | (ty_is_f32(ct) ? FLAG_F32 : 0),
                                   cc, lw, rw, WIRE_NONE, 0);
            ExprVal r = { w, make_type(TY_I32) };
            return r;
        }
        /* Pointers compare in the target's word type: U64 on LP64, but U32 on
         * ILP32 (IA-32), where coercing to U64 turns each operand into an
         * 8-byte pair and the OP_CMP then compares the pair addresses instead
         * of the pointer values. */
        CType ct = (ty_is_ptr_or_arr(lhs.type) || ty_is_ptr_or_arr(rhs.type))
                   ? word_int_type(true) : usual_arith_type(lhs.type, rhs.type);
        uint16_t lw = coerce_wire(lhs.wire, lhs.type, ct);
        uint16_t rw = coerce_wire(rhs.wire, rhs.type, ct);
        bool u = ty_is_unsigned(ct);
        uint8_t cc = CC_EQ;
        if (op == TOK_EQ) cc = CC_EQ;
        else if (op == TOK_NE) cc = CC_NE;
        else if (op == TOK_LT) cc = u ? CC_LO : CC_LT;
        else if (op == TOK_LE) cc = u ? CC_LS : CC_LE;
        else if (op == TOK_GT) cc = u ? CC_HI : CC_GT;
        else if (op == TOK_GE) cc = u ? CC_HS : CC_GE;
        ExprVal r = { emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, lw, rw, WIRE_NONE, 0), make_type(TY_I32) };
        return r;
    }

    /* Arithmetic & Bitwise */
    bool shift = op == TOK_LSHIFT || op == TOK_RSHIFT;
    CType ct = usual_arith_type(lhs.type, rhs.type);
    if (shift) {
        if (s_check_overflow && (!integer_width(lhs.type) || !integer_width(rhs.type)))
            cf_die((int)cur_line(), "shift requires integer operands");
        /* C: shifts use integer promotion on the LEFT operand only; the right
         * (the count) never participates in the result type.  Folding both
         * sides together made `int64 >> uint64` unsigned and emitted a logical
         * shift (zero-fill) for a negative value, which is a miscompile the
         * existing test corpus never reached because its shifts are all
         * constant-folded (found by the shiftdiv fuzzer, seed 3). */
        ct = usual_arith_type(lhs.type, make_type(TY_I32));
    }
    uint16_t lw = coerce_wire(lhs.wire, lhs.type, ct);
    /* Retain the full count and sign-extend signed counts for the unsigned guard. */
    CType count_type = shift && s_check_overflow ? make_type(TY_U64) : ct;
    uint16_t rw = coerce_wire(rhs.wire, rhs.type, count_type);

    if (ty_is_float(ct)) {
        uint8_t nop = OP_FADD;
        if (op == TOK_PLUS)  nop = OP_FADD;
        else if (op == TOK_MINUS) nop = OP_FSUB;
        else if (op == TOK_STAR)  nop = OP_FMUL;
        else if (op == TOK_SLASH) nop = OP_FDIV;
        else cf_die((int)cur_line(), "invalid floating-point operator");
        ExprVal r = { emit_node(nop, FLAG_PURE | type_wire_flags(ct), 0, lw, rw, WIRE_NONE, 0), ct };
        return r;
    }

    bool u = ty_is_unsigned(ct);
    uint8_t nop = OP_ADD;
    switch (op) {
    case TOK_PLUS:    nop = OP_ADD; break;
    case TOK_MINUS:   nop = OP_SUB; break;
    case TOK_STAR:    nop = OP_MUL; break;
    case TOK_SLASH:   nop = u ? OP_UDIV : OP_SDIV; break;
    case TOK_PERCENT: nop = u ? OP_UMOD : OP_SMOD; break;
    case TOK_AMP:     nop = OP_AND; break;
    case TOK_PIPE:    nop = OP_OR;  break;
    case TOK_CARET:   nop = OP_XOR; break;
    case TOK_LSHIFT:  nop = OP_SHL; break;
    case TOK_RSHIFT:  nop = u ? OP_LSR : OP_ASR; break;
    default: cf_die((int)cur_line(), "invalid binary operator");
    }
    if (nop == OP_SDIV || nop == OP_SMOD) emit_div_overflow_check(lw, rw, ct);
    if (nop == OP_SDIV || nop == OP_SMOD || nop == OP_UDIV || nop == OP_UMOD)
        emit_div_zero_check(rw);
    if (shift) emit_shift_check(lw, rw, ct, nop == OP_SHL);
    uint16_t w = emit_node(nop, FLAG_PURE, 0, lw, rw, WIRE_NONE, 0);
    set_node_hls_type(w, ct);
    emit_overflow_check(nop, lw, rw, w, ct);
    if (ct.base == TY_U32 && (nop == OP_ADD || nop == OP_SUB || nop == OP_MUL || nop == OP_SHL)) {
        w = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
    } else if (ct.base == TY_I32 && (nop == OP_SHL)) {
        w = emit_node(OP_SXTW, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
    }
    ExprVal r = { w, ct };
    return r;
}

static int binop_prec(uint16_t k) {
    switch (k) {
    case TOK_STAR: case TOK_SLASH: case TOK_PERCENT: return 10;
    case TOK_PLUS: case TOK_MINUS: return 9;
    case TOK_LSHIFT: case TOK_RSHIFT: return 8;
    case TOK_LT: case TOK_LE: case TOK_GT: case TOK_GE: return 7;
    case TOK_EQ: case TOK_NE: return 6;
    case TOK_AMP: return 5;
    case TOK_CARET: return 4;
    case TOK_PIPE: return 3;
    case TOK_LAND: return 2;
    case TOK_LOR: return 1;
    default: return 0;
    }
}

static uint16_t to_bool_wire(ExprVal v) {
    if (ty_is_quad(v.type)) return quad_truth(v.wire);
    if (ty_is_wide_int(v.type)) return wide_truth(v.wire);
    if (ty_is_float(v.type)) {
        uint16_t z = ty_is_f32(v.type) ? emit_const_f32(0.0f) : emit_const_f64(0);
        return emit_node(OP_FCMP, FLAG_PURE | FLAG_BOOL | (ty_is_f32(v.type) ? FLAG_F32 : 0),
                         CC_NE, v.wire, z, WIRE_NONE, 0);
    }
    return v.wire;
}

static ExprVal synth_prec(int min_prec) {
    ExprVal lhs = synth_unary();
    for (;;) {
        uint16_t op = peek_kind();
        int prec = binop_prec(op);
        if (prec < min_prec) break;
        cf_token_pos++;

        if (op == TOK_LAND || op == TOK_LOR) {
            /* Short-circuit && / || */
            uint32_t lbl_short = alloc_label();
            uint32_t lbl_end   = alloc_label();
            /* Allocate a temporary Flip-Flop slot? Even cleaner: evaluate via local temp slot */
            if (s_cur_core->num_locals == MAX_LOCALS)
                cf_die((int)cur_line(), "too many locals for &&/||");
            uint16_t tmp_slot = cf_add_core_slot(s_cur_core, (FlopSlot){0});
            cf_flop_count(s_cur_core, 0);

            uint16_t lc = to_bool_wire(lhs);
            flush_dirty_flops();
            if (op == TOK_LAND) {
                emit_node(OP_BRZ, 0, 0, lc, WIRE_NONE, WIRE_NONE, (int32_t)lbl_short);
            } else {
                emit_node(OP_BRNZ, 0, 0, lc, WIRE_NONE, WIRE_NONE, (int32_t)lbl_short);
            }
            flush_and_invalidate_flops();
            ExprVal rhs = synth_prec(prec + 1);
            uint16_t rb = coerce_wire(rhs.wire, rhs.type, make_type(TY_BOOL));
            emit_node(OP_FFLOP_WR, 0, 0, rb, WIRE_NONE, WIRE_NONE, tmp_slot);
            flush_and_invalidate_flops();
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);

            emit_label(lbl_short);
            uint16_t sc = emit_const_int(op == TOK_LAND ? 0 : 1);
            emit_node(OP_FFLOP_WR, 0, 0, sc, WIRE_NONE, WIRE_NONE, tmp_slot);
            flush_and_invalidate_flops();

            emit_label(lbl_end);
            lhs.wire = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_BOOL, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, tmp_slot);
            lhs.type = make_type(TY_I32);
            continue;
        }

        ExprVal rhs = synth_prec(prec + 1);
        lhs = synth_binary_op(op, lhs, rhs);
    }
    return lhs;
}

static bool volatile_name(CfStr name) {
    int id = cf_synth_find_local(name);
    if (id >= 0) return s_locals[id].type.volatile_quals != 0;
    id = cf_synth_find_symbol(SYM_GLOBAL, name);
    if (id >= 0) return g_cf.globals[id].type.volatile_quals != 0;
    id = cf_synth_find_symbol(SYM_EXTERN, name);
    return id >= 0 && g_cf.externs[id].is_var && g_cf.externs[id].ret_type.volatile_quals != 0;
}

static bool expr_tokens_are_pure(uint32_t start, uint32_t end) {
    bool has_volatile_types = cf_decl_has_volatile_types();
    for (uint32_t i = start; i < end; i++) {
        uint16_t k = g_cf.tokens[i].kind;
        if (k == TOK_INC || k == TOK_DEC || k == TOK_ASSIGN ||
            (k >= TOK_PLUSEQ && k <= TOK_RSHIFTEQ) ||
            k == TOK_LAND || k == TOK_LOR || k == TOK_LBRACK || k == TOK_ARROW ||
            k == TOK_KW_VOLATILE || (k == TOK_DOT && has_volatile_types)) {
            return false;
        }
        if (k == TOK_STAR) {
            /* Allow binary multiply (preceded by value), reject unary pointer dereference *p */
            if (i == start) return false;
            uint16_t prev = g_cf.tokens[i - 1].kind;
            if (prev != TOK_IDENT && prev != TOK_INT && prev != TOK_FLOAT &&
                prev != TOK_CHAR && (prev != TOK_RPAREN || has_volatile_types)) {
                return false;
            }
        }
        if (k == TOK_IDENT && ((i + 1 < end && g_cf.tokens[i + 1].kind == TOK_LPAREN) ||
                               (has_volatile_types && volatile_name(tok_name(&g_cf.tokens[i]))))) {
            return false;
        }
    }
    return true;
}

static CType merge_volatile_pointee(CType type, CType other) {
    if (type.ptr_depth && type.ptr_depth == other.ptr_depth && other.volatile_quals &&
        cf_volatile_qualified(cf_deref_type(other))) {
        CType pointee = cf_deref_type(type);
        cf_qualify_volatile(&pointee);
        type.volatile_quals = pointee.volatile_quals;
    }
    return type;
}

static ExprVal synth_cond(void) {
    CF_CHECK_STACK();
    ExprVal c = synth_prec(1);
    if (peek_kind() != TOK_QUEST) return c;
    cf_token_pos++;

    /* Scan to find ':' and end of ternary to test if pure -> Branchless OP_MUX! */
    uint32_t t_start = cf_token_pos;
    int depth = 0, qdepth = 0;
    uint32_t colon_pos = 0;
    uint32_t p = cf_token_pos;
    while (g_cf.tokens[p].kind != TOK_EOF) {
        uint16_t k = g_cf.tokens[p].kind;
        if (k == TOK_LPAREN || k == TOK_LBRACK) depth++;
        else if (k == TOK_RPAREN || k == TOK_RBRACK) { if (depth == 0) break; depth--; }
        else if (k == TOK_QUEST && depth == 0) qdepth++;
        else if (k == TOK_COLON && depth == 0) {
            if (qdepth == 0) { colon_pos = p; break; }
            qdepth--;
        } else if ((k == TOK_SEMI || k == TOK_COMMA || k == TOK_RBRACE) && depth == 0) break;
        p++;
    }
    uint32_t f_start = colon_pos + 1;
    p = f_start; depth = 0;
    while (g_cf.tokens[p].kind != TOK_EOF) {
        uint16_t k = g_cf.tokens[p].kind;
        if (k == TOK_LPAREN || k == TOK_LBRACK) depth++;
        else if (k == TOK_RPAREN || k == TOK_RBRACK) { if (depth == 0) break; depth--; }
        else if ((k == TOK_SEMI || k == TOK_COMMA || k == TOK_RBRACE || k == TOK_COLON) && depth == 0) break;
        p++;
    }
    uint32_t f_end = p;

    if (colon_pos > t_start && expr_tokens_are_pure(t_start, colon_pos) && expr_tokens_are_pure(f_start, f_end)) {
        /* Pure branchless FPGA 2:1 MUX! */
        uint16_t cw = to_bool_wire(c);
        ExprVal tv = synth_expr();
        expect_tok(TOK_COLON, "':' in ternary");
        ExprVal fv = synth_cond();
        /* A struct value is an address, and OP_MUX produces one wire, so a
         * struct ternary cannot be branchless: copy whichever arm was taken
         * into one temp object in the frame.  Both arms are already
         * synthesised here (they are pure, so evaluating both is harmless).
         * Without this a struct CType reached coerce_wire(), which looked up a
         * bogus struct id and crashed the compiler on `S r = c ? x : y;`. */
        if (ty_is_struct(tv.type) || ty_is_struct(fv.type)) {
            CType    st    = ty_is_struct(tv.type) ? tv.type : fv.type;
            uint32_t al    = cf_type_align(st);
            uint32_t bytes = cf_type_size(st);
            s_cur_core->local_mem_bytes = (s_cur_core->local_mem_bytes + al - 1) & ~(al - 1);
            uint16_t tmp = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                                     WIRE_NONE, (int32_t)s_cur_core->local_mem_bytes);
            s_cur_core->local_mem_bytes += bytes;

            uint32_t lbl_else = alloc_label();
            uint32_t lbl_end  = alloc_label();
            emit_node(OP_BRZ, 0, 0, cw, WIRE_NONE, WIRE_NONE, (int32_t)lbl_else);
            emit_struct_copy(tmp, tv.wire, bytes);
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
            emit_label(lbl_else);
            emit_struct_copy(tmp, fv.wire, bytes);
            emit_label(lbl_end);

            ExprVal rs = { tmp, st };
            return rs;
        }
        CType rt = ty_is_ptr_or_arr(tv.type) ? merge_volatile_pointee(tv.type, fv.type)
                                             : usual_arith_type(tv.type, fv.type);
        uint16_t tw = coerce_wire(tv.wire, tv.type, rt);
        uint16_t fw = coerce_wire(fv.wire, fv.type, rt);
        g_cf.stat_mux_gates++;
        ExprVal r = { emit_node(OP_MUX, FLAG_PURE | type_wire_flags(rt), 0, tw, fw, cw, 0), rt };
        return r;
    }

    /* General branching ternary (supports calls / memory loads / side effects) */
    uint32_t lbl_else = alloc_label();
    uint32_t lbl_end  = alloc_label();
    uint16_t cw = to_bool_wire(c);
    flush_dirty_flops();
    emit_node(OP_BRZ, 0, 0, cw, WIRE_NONE, WIRE_NONE, (int32_t)lbl_else);
    flush_and_invalidate_flops();

    ExprVal tv = synth_expr();
    expect_tok(TOK_COLON, "':' in ternary");

    if (s_cur_core->num_locals == MAX_LOCALS)
        cf_die((int)cur_line(), "too many locals for ternary");
    bool is_fp = ty_is_float(tv.type);
    uint16_t tmp_slot = cf_add_core_slot(s_cur_core, (FlopSlot){
        .is_fp = is_fp, .is_f32 = ty_is_f32(tv.type),
    });
    cf_flop_count(s_cur_core, is_fp);

    emit_node(OP_FFLOP_WR, type_wire_flags(tv.type), 0, tv.wire, WIRE_NONE, WIRE_NONE, tmp_slot);
    flush_and_invalidate_flops();
    emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);

    emit_label(lbl_else);
    ExprVal fv = synth_cond();
    uint16_t fw = coerce_wire(fv.wire, fv.type, tv.type);
    emit_node(OP_FFLOP_WR, type_wire_flags(tv.type), 0, fw, WIRE_NONE, WIRE_NONE, tmp_slot);
    flush_and_invalidate_flops();

    emit_label(lbl_end);
    ExprVal r = { emit_node(OP_FFLOP_RD, FLAG_PURE | type_wire_flags(tv.type), 0,
                            WIRE_NONE, WIRE_NONE, WIRE_NONE, tmp_slot), merge_volatile_pointee(tv.type, fv.type) };
    return r;
}

static bool is_assign_op(uint16_t k) {
    return k == TOK_ASSIGN || (k >= TOK_PLUSEQ && k <= TOK_RSHIFTEQ);
}

static uint16_t compound_to_binop(uint16_t k) {
    switch (k) {
    case TOK_PLUSEQ:    return TOK_PLUS;
    case TOK_MINUSEQ:   return TOK_MINUS;
    case TOK_STAREQ:    return TOK_STAR;
    case TOK_SLASHEQ:   return TOK_SLASH;
    case TOK_PERCENTEQ: return TOK_PERCENT;
    case TOK_AMPEQ:     return TOK_AMP;
    case TOK_PIPEEQ:    return TOK_PIPE;
    case TOK_CARETEQ:   return TOK_CARET;
    case TOK_LSHIFTEQ:  return TOK_LSHIFT;
    case TOK_RSHIFTEQ:  return TOK_RSHIFT;
    default: return TOK_PLUS;
    }
}

/* An identifier can introduce a read or a call as well as an assignment.
 * Look past its postfix operators before taking the snapshot needed to parse
 * an lvalue. Nested call arguments and subscripts may contain assignments
 * of their own, which are handled by the ordinary expression parser. */
static bool identifier_starts_assignment(uint32_t position) {
    while (position < g_cf.tok_count) {
        uint16_t kind = g_cf.tokens[position].kind;
        switch (kind) {
        case TOK_DOT:
        case TOK_ARROW:
            if (g_cf.tokens[position + 1].kind != TOK_IDENT) return false;
            position += 2;
            break;
        case TOK_LPAREN:
        case TOK_LBRACK: {
            uint16_t close = kind == TOK_LPAREN ? TOK_RPAREN : TOK_RBRACK;
            uint32_t end = token_group_close(position, kind, close);
            if (!end) return false;
            position = end + 1;
            break;
        }
        case TOK_INC:
        case TOK_DEC:
            position++;
            break;
        default:
            return is_assign_op(kind);
        }
    }
    return false;
}

static ExprVal synth_assign(void) {
    CF_CHECK_STACK();
    uint16_t token = peek_kind();
    if (token == TOK_LPAREN) {
        uint32_t close = paren_group_close(cf_token_pos);
        if (!close) return synth_cond();
        uint16_t next = g_cf.tokens[close + 1].kind;
        if (cf_is_type_start(cf_token_pos + 1) ? next != TOK_LBRACE :
            !is_assign_op(next) && next != TOK_LBRACK && next != TOK_DOT &&
            next != TOK_ARROW && next != TOK_LPAREN)
            return synth_cond();
    } else if (token == TOK_IDENT) {
        if (!identifier_starts_assignment(cf_token_pos + 1)) return synth_cond();
    } else if (token != TOK_STAR) {
        return synth_cond();
    }
    /* Speculatively try parsing an lvalue if followed by assignment op */
    uint32_t save_pos   = cf_token_pos;
    uint32_t save_nodes = g_cf.node_count;
    uint32_t save_consts = g_cf.const_count;
    uint32_t save_storage = s_cur_core->local_mem_bytes;
    uint16_t save_locals = s_cur_core->num_locals;
    uint16_t save_int_flops = s_cur_core->num_int_flops;
    uint16_t save_fp_flops = s_cur_core->num_fp_flops;
    uint32_t saved_vars = save_var_cache();

    LVal lv;
    lv.kind = LV_NONE;
    if (token == TOK_STAR) {
        cf_token_pos++;
        ExprVal p = synth_unary();
        if (is_assign_op(peek_kind())) {
            lv.kind      = LV_MEM;
            lv.addr_wire = p.wire;
            lv.idx_wire  = WIRE_NONE;
            lv.offset    = 0;
            lv.scale     = 0;
            lv.type      = cf_deref_type(p.type);
        }
    } else {
        synth_postfix(&lv);
    }

    if (lv.kind != LV_NONE && is_assign_op(peek_kind())) {
        drop_var_cache(saved_vars, false);
        uint16_t aop = peek_kind();
        cf_token_pos++;
        ExprVal rhs = synth_assign();
        if (atomic_object(lv.type) && aop != TOK_ASSIGN) {
            if (aop == TOK_PLUSEQ || aop == TOK_MINUSEQ)
                return atomic_update(lv, rhs, aop == TOK_MINUSEQ, true);
            if (aop == TOK_AMPEQ || aop == TOK_PIPEEQ || aop == TOK_CARETEQ)
                return atomic_bitwise_update(lv, rhs, aop);
            cf_die((int)cur_line(), "unsupported atomic compound assignment");
        }
        if (aop == TOK_ASSIGN && ty_is_struct(lv.type)) {
            uint16_t address = lval_address(lv);
            uint8_t vaux = volatile_mem_aux(lv.type);
            emit_object_copy(address, rhs.wire, cf_type_size(lv.type), vaux, 0);
            ExprVal r = { vaux ? rhs.wire : address, lv.type };
            cf_unqualify_volatile(&r.type);
            return r;
        }
        uint16_t val_w;
        if (aop == TOK_ASSIGN) {
            val_w = convert_value(rhs.wire, rhs.type, lv.type);
        } else {
            ExprVal cur = lval_to_rval(lv);
            ExprVal res = synth_binary_op(compound_to_binop(aop), cur, rhs);
            val_w = convert_value(res.wire, res.type, lv.type);
        }
        if (lv.kind == LV_FLOP) write_flop((uint16_t)lv.slot, val_w);
        else emit_mem_store(lv, val_w);
        if (lv.kind == LV_BITFIELD) val_w = narrow_bitfield(lv, val_w);
        ExprVal r = { val_w, lv.type };
        return r;
    }

    /* Rollback and parse conditional expression */
    cf_token_pos            = save_pos;
    g_cf.node_count  = save_nodes;
    g_cf.const_count = save_consts;
    s_cur_core->local_mem_bytes = save_storage;
    s_cur_core->num_locals = save_locals;
    s_cur_core->num_int_flops = save_int_flops;
    s_cur_core->num_fp_flops = save_fp_flops;
    drop_var_cache(saved_vars, true);
    return synth_cond();
}

static ExprVal synth_expr(void) {
    ExprVal v = synth_assign();
    while (peek_kind() == TOK_COMMA) {
        cf_token_pos++;
        v = synth_assign();
    }
    return v;
}

/* ============================================================================
 * Automatic Branchless MUX Lookahead for `if (cond) { ... } else { ... }`
 * ============================================================================ */
static bool can_mux_branch(uint32_t *ppos) {
    uint32_t p = *ppos;
    bool braced = (g_cf.tokens[p].kind == TOK_LBRACE);
    if (braced) p++;
    int stmts = 0;
    for (;;) {
        if (braced && g_cf.tokens[p].kind == TOK_RBRACE) { p++; break; }
        if (!braced && stmts >= 1) break;
        if (stmts >= 4) return false;
        /* Must be simple `local = pure_expr;` or `local op= pure_expr;` */
        if (g_cf.tokens[p].kind != TOK_IDENT) return false;
        CfStr name = tok_name(&g_cf.tokens[p]);
        int li = cf_synth_find_local(name);
        if (li < 0 || s_locals[li].on_stack) return false;
        p++;
        if (!is_assign_op(g_cf.tokens[p].kind)) return false;
        p++;
        uint32_t estart = p;
        while (g_cf.tokens[p].kind != TOK_SEMI && g_cf.tokens[p].kind != TOK_EOF) {
            uint16_t k = g_cf.tokens[p].kind;
            if (k == TOK_LBRACE || k == TOK_RBRACE) return false;
            p++;
        }
        if (g_cf.tokens[p].kind != TOK_SEMI) return false;
        if (!expr_tokens_are_pure(estart, p)) return false;
        p++; /* skip ';' */
        stmts++;
    }
    if (stmts == 0) return false;
    *ppos = p;
    return true;
}
