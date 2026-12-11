/* Embedded build: calls that may pass aggregates across the image boundary
 * go through call adapters (embed/abi.h).  Included by c_synth.c. */
#include "embed/abi.h"
#include "embed/embed.h"

typedef struct {
    CType   *params;
    CType    ret;
    uint8_t  count, fixed;
    bool     variadic;
    uint8_t  target_kind;
    uint32_t target;
    uint32_t extern_id;
} EmbedAbiCall;

static EmbedAbiCall *s_abi_calls;
static uint32_t s_abi_call_count, s_abi_call_capacity;

void cf_embed_abi_reset(void) {
    for (uint32_t i = 0; i < s_abi_call_count; i++) free(s_abi_calls[i].params);
    free(s_abi_calls);
    s_abi_calls = NULL;
    s_abi_call_count = s_abi_call_capacity = 0;
}

uint32_t cf_embed_abi_call_count(void) {
    return s_abi_call_count;
}

uint32_t cf_embed_abi_call(uint32_t index, CfAbiSig *sig, uint8_t *target_kind, uint32_t *target) {
    const EmbedAbiCall *call = &s_abi_calls[index];
    sig->ret = call->ret;
    sig->params = call->params;
    sig->count = call->count;
    sig->fixed = call->fixed;
    sig->variadic = call->variadic;
    *target_kind = call->target_kind;
    *target = call->target;
    return call->extern_id;
}

static bool embed_abi_wanted(CType ret, const CType *ptys, uint8_t nargs) {
    CfAbiSig sig = {ret, ptys, nargs, nargs, false};
    return cf_abi_sig_has_aggregate(&sig);
}

/* Emits a call through a call adapter: the arguments keep cfabric's
 * convention (aggregates by address), an indirect target travels as an extra
 * last argument, and an aggregate result comes back as the address of the
 * adapter's copy, which is copied out right away. */
static ExprVal embed_abi_call(uint8_t target_kind, uint32_t target, uint16_t fn_wire, CType ret,
                              const CType *ptys, const uint16_t *wires, uint8_t nargs, uint8_t fixed,
                              bool variadic, uint32_t line) {
    CfAbiSig sig = {ret, ptys, nargs, fixed, variadic};
    cf_abi_validate(&sig, (int)line, "call");
    bool indirect = target_kind == CF_ABI_TARGET_INDIRECT;
    if (nargs + (indirect ? 1u : 0u) > MAX_CALL_ARGS) cf_die((int)line, "too many call arguments");
    if (g_cf.extern_count >= MAX_EXTERNS) cf_die((int)line, "too many externs");

    if (s_abi_call_count == s_abi_call_capacity) {
        uint32_t next = s_abi_call_capacity ? s_abi_call_capacity * 2u : 16u;
        EmbedAbiCall *grown = realloc(s_abi_calls, next * sizeof(*grown));
        if (!grown) cf_die((int)line, "out of memory");
        s_abi_calls = grown;
        s_abi_call_capacity = next;
    }
    EmbedAbiCall *call = &s_abi_calls[s_abi_call_count];
    call->params = malloc((nargs ? nargs : 1u) * sizeof(CType));
    if (!call->params) cf_die((int)line, "out of memory");
    memcpy(call->params, ptys, nargs * sizeof(CType));
    call->ret = ret;
    call->count = nargs;
    call->fixed = fixed;
    call->variadic = variadic;
    call->target_kind = target_kind;
    call->target = target;
    uint32_t index = s_abi_call_count++;

    CType pointer = addr_of_type(make_type(TY_VOID));
    uint32_t eid = g_cf.extern_count++;
    ExternFn *fn = &g_cf.externs[eid];
    memset(fn, 0, sizeof(*fn));
    snprintf(fn->name, sizeof(fn->name), "__cf_abi_call_%u", index);
    fn->ret_type = cf_abi_is_aggregate(ret) ? pointer : ret;
    fn->num_params = (uint8_t)(nargs + (indirect ? 1u : 0u));
    fn->param_offset = cf_reserve_param_types(fn->num_params);
    for (uint8_t i = 0; i < nargs; i++)
        g_cf.param_types[fn->param_offset + i] = cf_abi_is_aggregate(ptys[i]) ? pointer : ptys[i];
    if (indirect) g_cf.param_types[fn->param_offset + nargs] = pointer;
    call->extern_id = eid;

    uint8_t gp = 0, fp = 0;
    for (uint8_t i = 0; i < nargs; i++) {
        uint16_t an = emit_typed_arg(g_cf.param_types[fn->param_offset + i], wires[i], &gp, &fp);
        g_cf.nodes[an].next = 0xFFFFu;
    }
    if (indirect) {
        uint16_t an = emit_typed_arg(pointer, fn_wire, &gp, &fp);
        g_cf.nodes[an].next = 0xFFFFu;
    }
    uint16_t call_w = emit_node(OP_EXTERN_CALL, type_wire_flags(fn->ret_type), fn->num_params,
                                WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)eid);
    g_cf.nodes[call_w].next = 0;
    if (!cf_abi_is_aggregate(ret)) return (ExprVal){normalize_incoming(call_w, ret), ret};

    uint32_t al = cf_type_align(ret);
    uint32_t sz = cf_type_size(ret);
    s_cur_core->local_mem_bytes = (s_cur_core->local_mem_bytes + al - 1) & ~(al - 1);
    int32_t off = (int32_t)s_cur_core->local_mem_bytes;
    s_cur_core->local_mem_bytes += sz;
    uint16_t dst = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
    emit_struct_copy(dst, call_w, sz);
    return (ExprVal){dst, ret};
}

/* A variadic function of this image, called with struct or union variadic
 * arguments: those follow the platform convention, through an adapter that
 * calls the function by address. */
static ExprVal embed_abi_variadic_core_call(uint32_t cid, const CType *ptys, const uint16_t *wires, uint8_t nargs,
                                            uint32_t line) {
    const IPCore *core = &g_cf.cores[cid];
    CfAbiSig fixed = {core->ret_type, ptys, core->num_params, core->num_params, false};
    if (cf_abi_sig_has_aggregate(&fixed))
        cf_die((int)line, "'%s': struct or union variadic arguments to a variadic function with a struct or "
                          "union parameter or result are not supported", core->name);
    uint16_t fn = emit_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cid);
    return embed_abi_call(CF_ABI_TARGET_INDIRECT, 0, fn, core->ret_type, ptys, wires, nargs, core->num_params,
                          true, line);
}

/* ---- va_arg of a struct or union -------------------------------------------- */

static LVal va_member(uint16_t list, uint32_t off, uint8_t type) {
    return (LVal){LV_MEM, 0, list, WIRE_NONE, (int32_t)off, 0, make_type(type)};
}

static uint16_t arm_va_arg_address(LVal lv, CType type, uint32_t line) {
    uint16_t next;
    return cf_ir_va_arg(lval_address(lv), type, &next, (int)line);
}

static uint16_t embed_add(uint16_t wire, int64_t k) {
    return emit_node(OP_ADD, FLAG_PURE, 0, wire, emit_const_int(k), WIRE_NONE, 0);
}

static uint16_t embed_mux(uint16_t yes, uint16_t no, uint16_t cond) {
    return emit_node(OP_MUX, FLAG_PURE, 0, yes, no, cond, 0);
}

static uint16_t embed_le(uint16_t wire, int64_t k) {
    return emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE, wire, emit_const_int(k), WIRE_NONE, 0);
}

static uint16_t embed_align_stack(uint16_t wire, const CfAbiVaLayout *l) {
    if (l->stack_align <= 8) return wire;
    return emit_node(OP_AND, FLAG_PURE, 0, embed_add(wire, 15), emit_const_int(-16), WIRE_NONE, 0);
}

/* Copies the pieces of T into dst: from the register save area when
 * `fits`, else from consecutive bytes of the stack area at `stack`. */
static void embed_va_copy_pieces(const CfAbiVaLayout *l, uint16_t dst, uint16_t fits, uint16_t stack,
                                 uint16_t gpr_base, unsigned gpr_step, uint16_t fpr_base, unsigned fpr_step) {
    unsigned gi = 0, fi = 0;
    for (uint8_t k = 0; k < l->count; k++) {
        uint16_t reg = l->piece_fpr[k] ? embed_add(fpr_base, (int64_t)(fpr_step * fi++))
                                       : embed_add(gpr_base, (int64_t)(gpr_step * gi++));
        uint16_t src = embed_mux(reg, embed_add(stack, l->piece_off[k]), fits);
        emit_struct_copy(embed_add(dst, l->piece_off[k]), src, l->piece_size[k]);
    }
}

/* Darwin arm64 and Windows: va_list points at 8-byte argument slots. */
static uint16_t embed_va_bump(LVal lv, uint32_t bytes) {
    uint16_t ap = lval_to_rval(lv).wire;
    uint16_t next = embed_add(ap, bytes);
    if (lv.kind == LV_FLOP) write_flop((uint16_t)lv.slot, next);
    else emit_mem_store(lv, next);
    return ap;
}

static ExprVal embed_va_arg_aggregate(LVal lv, CType type, uint32_t line) {
    CfAbiSig sig = {type, NULL, 0, 0, false};
    cf_abi_validate(&sig, (int)line, "va_arg");
    CfAbiVaLayout l;
    cf_abi_va_layout(type, &l);
    uint16_t dst = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                             (int32_t)reserve_local_storage(type, 0));
    uint16_t src;
    if (l.kind == CF_ABI_VA_REF) {
        CType pointer = addr_of_type(make_type(TY_VOID));
        uint16_t slot = uses_arm_va_record() ? arm_va_arg_address(lv, pointer, line) : embed_va_bump(lv, 8);
        src = emit_mem_load(va_member(slot, 0, TY_U64));
    } else if ((g_cf.target_arch == ARCH_ARM64 && !uses_arm_va_record()) || cf_target_windows()) {
        src = embed_va_bump(lv, l.stack_size);
    } else if (g_cf.target_arch == ARCH_ARM64) {
        bool fp = l.fprs != 0;
        uint16_t list = lval_address(lv);
        LVal off_l = va_member(list, fp ? offsetof(ArmVaList, vr_offs) : offsetof(ArmVaList, gr_offs), TY_I32);
        LVal top_l = va_member(list, fp ? offsetof(ArmVaList, vr_top) : offsetof(ArmVaList, gr_top), TY_U64);
        LVal stack_l = va_member(list, offsetof(ArmVaList, stack), TY_U64);
        unsigned step = fp ? 16u : 8u;
        uint16_t off = emit_mem_load(off_l);
        uint16_t next = embed_add(off, (int64_t)(step * l.count));
        uint16_t fits = embed_le(next, 0);
        emit_mem_store(off_l, next);
        uint16_t stack = embed_align_stack(emit_mem_load(stack_l), &l);
        emit_mem_store(stack_l, embed_mux(emit_mem_load(stack_l), embed_add(stack, l.stack_size), fits));
        uint16_t base = emit_node(OP_ADD, FLAG_PURE, 0, emit_mem_load(top_l), off, WIRE_NONE, 0);
        embed_va_copy_pieces(&l, dst, fits, stack, base, step, base, step);
        return (ExprVal){dst, type};
    } else {
        uint16_t list = lval_to_rval(lv).wire;
        LVal gp_l = va_member(list, 0, TY_U32);
        LVal fp_l = va_member(list, 4, TY_U32);
        LVal ov_l = va_member(list, 8, TY_U64);
        LVal rs_l = va_member(list, 16, TY_U64);
        uint16_t stack = embed_align_stack(emit_mem_load(ov_l), &l);
        if (l.kind == CF_ABI_VA_STACK) {
            emit_mem_store(ov_l, embed_add(stack, l.stack_size));
            src = stack;
        } else {
            uint16_t gp = emit_mem_load(gp_l);
            uint16_t fp = emit_mem_load(fp_l);
            uint16_t fits = emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, embed_le(gp, 48 - 8 * l.gprs),
                                      embed_le(fp, 176 - 16 * l.fprs), WIRE_NONE, 0);
            emit_mem_store(gp_l, embed_mux(embed_add(gp, 8 * l.gprs), gp, fits));
            emit_mem_store(fp_l, embed_mux(embed_add(fp, 16 * l.fprs), fp, fits));
            emit_mem_store(ov_l, embed_mux(emit_mem_load(ov_l), embed_add(stack, l.stack_size), fits));
            uint16_t rs = emit_mem_load(rs_l);
            uint16_t gpr_base = emit_node(OP_ADD, FLAG_PURE, 0, rs, gp, WIRE_NONE, 0);
            uint16_t fpr_base = emit_node(OP_ADD, FLAG_PURE, 0, rs, fp, WIRE_NONE, 0);
            embed_va_copy_pieces(&l, dst, fits, stack, gpr_base, 8, fpr_base, 16);
            return (ExprVal){dst, type};
        }
    }
    emit_struct_copy(dst, src, l.size);
    return (ExprVal){dst, type};
}
