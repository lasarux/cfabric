/* Embedded build: calls that may pass aggregates across the image boundary
 * go through call adapters (embed/abi.h).  Included by c_synth.c. */
#include "embed/abi.h"
#include "embed/embed.h"

typedef struct {
    CType   *params;
    CType    ret;
    uint8_t  count, fixed;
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
    *target_kind = call->target_kind;
    *target = call->target;
    return call->extern_id;
}

static bool embed_abi_wanted(CType ret, const CType *ptys, uint8_t nargs) {
    CfAbiSig sig = {ret, ptys, nargs, nargs};
    return cf_abi_sig_has_aggregate(&sig);
}

/* Emits a call through a call adapter: the arguments keep cfabric's
 * convention (aggregates by address), an indirect target travels as an extra
 * last argument, and an aggregate result comes back as the address of the
 * adapter's copy, which is copied out right away. */
static ExprVal embed_abi_call(uint8_t target_kind, uint32_t target, uint16_t fn_wire, CType ret,
                              const CType *ptys, const uint16_t *wires, uint8_t nargs, uint8_t fixed,
                              uint32_t line) {
    CfAbiSig sig = {ret, ptys, nargs, fixed};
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
    if (!cf_abi_is_aggregate(ret)) return (ExprVal){normalize_call_result(call_w, ret), ret};

    uint32_t al = cf_type_align(ret);
    uint32_t sz = cf_type_size(ret);
    s_cur_core->local_mem_bytes = (s_cur_core->local_mem_bytes + al - 1) & ~(al - 1);
    int32_t off = (int32_t)s_cur_core->local_mem_bytes;
    s_cur_core->local_mem_bytes += sz;
    uint16_t dst = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
    emit_struct_copy(dst, call_w, sz);
    return (ExprVal){dst, ret};
}
