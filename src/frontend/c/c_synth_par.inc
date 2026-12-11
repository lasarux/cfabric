
/* ============================================================================
 * Automatic Loop Parallelization (--parallel)
 *
 * A counted `for` loop whose body writes nothing shared is outlined into
 *     void __cf_par_N(int64 chunk, int64 nchunks, void *ctx)
 * and driven by cf_run_parallel(). Out-of-loop locals the body reads are
 * captured by value into a context struct on the CALLER's stack, so regions are
 * re-entrant and need no global state. The split is cyclic over CF_PAR_CHUNKS
 * chunks; per-chunk reduction partials are folded back in chunk order, which
 * keeps integer results bit-identical to the serial loop.
 *
 * Safety is enforced after synthesis (cf_opt_netlist): a parallel core may not
 * store to a global, call a non-pure core, or call an impure extern, and every
 * store must be indexed by the parallel induction variable or target its own
 * frame. Anything unproven is rejected, never silently raced.
 * ============================================================================ */
#define CF_PAR_MAX_SITES 16
#define CF_PAR_MAX_CAPS  12
#define CF_PAR_CHUNKS    32

typedef struct {
    CfStr    name;
    CType    type;
    uint32_t ctx_off;
    uint8_t  is_red;
} ParCap;

typedef struct {
    int      used;
    int      core_id;
    uint32_t body_pos, body_end;
    uint32_t scope;           /* type/enumerator scope enclosing the loop */
    CfStr    iv_name;
    CType    iv_type;
    int64_t  init_c, step_c;
    uint8_t  bound_is_const;
    int64_t  bound_c;
    CfStr    bound_name;
    uint32_t ncaps;
    ParCap   caps[CF_PAR_MAX_CAPS];
    uint32_t ctx_size;
    int32_t  red_cap;
    uint8_t  red_op;          /* OP_ADD / OP_XOR / OP_OR */
} ParSite;

static ParSite  s_par_sites[CF_PAR_MAX_SITES];
static uint32_t s_par_site_count;
static bool     s_in_par_synth;      /* synthesizing an outlined body: no nesting */

/* Calls that cannot appear in a parallel body: shared state, or a scheduler/
 * allocator the runtime must not enter from several threads at once. */
static const CfStr k_par_impure_call[] = {
    CF_STR_INIT("printf"), CF_STR_INIT("fprintf"), CF_STR_INIT("sprintf"), CF_STR_INIT("snprintf"),
    CF_STR_INIT("puts"), CF_STR_INIT("putchar"), CF_STR_INIT("fputc"), CF_STR_INIT("fputs"),
    CF_STR_INIT("fwrite"), CF_STR_INIT("fopen"), CF_STR_INIT("fclose"), CF_STR_INIT("fread"),
    CF_STR_INIT("fseek"), CF_STR_INIT("ftell"), CF_STR_INIT("fflush"), CF_STR_INIT("exit"),
    CF_STR_INIT("abort"), CF_STR_INIT("malloc"), CF_STR_INIT("calloc"), CF_STR_INIT("realloc"),
    CF_STR_INIT("free"), CF_STR_INIT("rand"), CF_STR_INIT("srand"), CF_STR_INIT("time"),
    CF_STR_INIT("clock"), CF_STR_INIT("getenv"), CF_STR_INIT("system"), CF_STR_INIT("strtok"),
    CF_STR_INIT("localtime"), CF_STR_INIT("scanf"), CF_STR_INIT("fscanf"), CF_STR_INIT("sscanf"),
};

static bool par_body_calls_impure(uint32_t s, uint32_t e) {
    for (uint32_t p = s; p + 1 < e; p++) {
        if (g_cf.tokens[p].kind != TOK_IDENT) continue;
        if (g_cf.tokens[p + 1].kind != TOK_LPAREN) continue;
        CfStr nm = tok_name(&g_cf.tokens[p]);
        for (size_t i = 0; i < sizeof(k_par_impure_call) / sizeof(k_par_impure_call[0]); i++) {
            if (cf_str_eq(nm, k_par_impure_call[i])) return true;
        }
    }
    return false;
}

/* Cheap pre-filter for "this body writes a global": skips a call site we would
 * have to abort on later. The netlist validator is still the authority (it also
 * catches writes through pointers); this only keeps the common case silent. */static bool par_body_writes_global(uint32_t s, uint32_t e) {
    for (uint32_t g = 0; g < g_cf.global_count; g++) {
        CfStr gname = symbol_name(SYM_GLOBAL, g);
        for (uint32_t p = s; p < e; p++) {
            if (!tok_is_ident_eq(&g_cf.tokens[p], gname)) continue;
            if (p > s) {
                uint16_t prev = g_cf.tokens[p - 1].kind;
                if (prev == TOK_DOT || prev == TOK_ARROW) continue;   /* field access */
            }
            uint32_t q = p + 1;
            for (;;) {                                  /* skip g[...] and g.f / g->f */
                if (q < e && g_cf.tokens[q].kind == TOK_LBRACK) {
                    int depth = 0;
                    while (q < e) {
                        if (g_cf.tokens[q].kind == TOK_LBRACK) depth++;
                        else if (g_cf.tokens[q].kind == TOK_RBRACK && --depth == 0) { q++; break; }
                        q++;
                    }
                } else if (q + 1 < e && (g_cf.tokens[q].kind == TOK_DOT ||
                                         g_cf.tokens[q].kind == TOK_ARROW) &&
                           g_cf.tokens[q + 1].kind == TOK_IDENT) {
                    q += 2;
                } else {
                    break;
                }
            }
            if (q >= e) continue;
            uint16_t nx = g_cf.tokens[q].kind;
            if (nx == TOK_ASSIGN || nx == TOK_INC || nx == TOK_DEC ||
                nx == TOK_PLUSEQ || nx == TOK_MINUSEQ || nx == TOK_STAREQ ||
                nx == TOK_SLASHEQ || nx == TOK_PERCENTEQ || nx == TOK_AMPEQ ||
                nx == TOK_PIPEEQ || nx == TOK_CARETEQ ||
                nx == TOK_LSHIFTEQ || nx == TOK_RSHIFTEQ) return true;
        }
    }
    return false;
}

static bool par_decls_name(uint32_t s, uint32_t e, CfStr name) {
    for (uint32_t p = s; p + 1 < e; p++) {
        uint16_t tk = g_cf.tokens[p].kind;
        bool is_ty = (tk == TOK_IDENT) || (tk >= TOK_KW_VOID && tk <= TOK_KW_VOLATILE);
        if (!is_ty) continue;
        uint32_t q = p + 1;
        while (q < e && g_cf.tokens[q].kind == TOK_STAR) q++;
        if (q >= e || g_cf.tokens[q].kind != TOK_IDENT) continue;
        uint16_t after = (q + 1 < e) ? g_cf.tokens[q + 1].kind : TOK_SEMI;
        if (after != TOK_ASSIGN && after != TOK_SEMI && after != TOK_COMMA &&
            after != TOK_LBRACK && after != TOK_RPAREN) continue;
        if (tok_is_ident_eq(&g_cf.tokens[q], name)) return true;
    }
    return false;
}

/* Every occurrence of `name` must be the target of the same compound
 * assignment, and only order-independent ops are supported. */
static bool par_reduction_only(uint32_t s, uint32_t e, CfStr name,
                               bool *seen, uint8_t *op_out) {
    *seen = false;
    uint16_t first = 0;
    for (uint32_t p = s; p < e; p++) {
        if (!tok_is_ident_eq(&g_cf.tokens[p], name)) continue;
        if (p > s) {
            uint16_t prev = g_cf.tokens[p - 1].kind;
            if (prev == TOK_INC || prev == TOK_DEC || prev == TOK_AMP) return false;
        }
        if (p + 1 >= e) return false;
        uint16_t next = g_cf.tokens[p + 1].kind;
        if (next != TOK_PLUSEQ && next != TOK_MINUSEQ && next != TOK_STAREQ &&
            next != TOK_PIPEEQ && next != TOK_AMPEQ && next != TOK_CARETEQ &&
            next != TOK_LSHIFTEQ && next != TOK_RSHIFTEQ) return false;
        if (!*seen) { first = next; *seen = true; }
        else if (next != first) return false;
    }
    /* Only ops whose neutral per-chunk accumulator is 0 fold correctly here. */
    if      (first == TOK_PLUSEQ)  *op_out = OP_ADD;
    else if (first == TOK_CARETEQ) *op_out = OP_XOR;
    else if (first == TOK_PIPEEQ)  *op_out = OP_OR;
    else return false;
    return true;
}

/* Reject control flow that would cross the parallel split. */
static bool par_body_has_escaping_flow(uint32_t s, uint32_t e) {
    int depth = 0;
    for (uint32_t p = s; p < e; p++) {
        uint16_t tk = g_cf.tokens[p].kind;
        if (tk == TOK_LBRACE) { depth++; continue; }
        if (tk == TOK_RBRACE) { depth--; continue; }
        if (tk == TOK_KW_RETURN || tk == TOK_KW_GOTO) return true;
        if ((tk == TOK_KW_BREAK || tk == TOK_KW_CONTINUE) && depth <= 1) return true;
    }
    return false;
}

static int par_get_extern_id(void) {
    CfStr name = CF_STR_LIT("cf_run_parallel");
    int eid = cf_synth_find_symbol(SYM_EXTERN, name);
    if (eid >= 0) return eid;
    if (g_cf.extern_count >= MAX_EXTERNS) cf_die(0, "too many externs for parallel runtime");
    eid = (int)g_cf.extern_count++;
    ExternFn *ef = &g_cf.externs[eid];
    memset(ef, 0, sizeof(*ef));
    cf_str_terminate(ef->name, name);
    sym_index_add(SYM_EXTERN, eid, name);
    ef->ret_type    = make_type(TY_VOID);
    ef->num_params  = 4;
    ef->is_variadic = 0;
    ef->param_offset = cf_reserve_param_types(ef->num_params);
    CType *params = g_cf.param_types + ef->param_offset;
    params[0] = make_type(TY_I64);            /* body code pointer */
    params[1] = make_type(TY_I32);            /* nchunks */
    params[2] = cf_ptr_to(make_type(TY_VOID));  /* ctx pointer */
    params[3] = make_type(TY_I64);            /* trip estimate */
    ef->resolved_addr  = NULL;
    return eid;
}

static uint8_t par_mem_kind(CType t) {
    if (t.ptr_depth > 0 || t.is_array) return cf_target_ilp32() ? MEM_U32 : MEM_I64;
    switch (t.base) {
    case TY_F64: return MEM_F64;
    case TY_I8:  return MEM_I8;
    case TY_U8:  return MEM_U8;
    case TY_I16: return MEM_I16;
    case TY_U16: return MEM_U16;
    case TY_I64:
    case TY_U64: return MEM_I64;
    default:     return MEM_I32;
    }
}

static bool par_cap_ok(CType t) {
    if (t.is_array || ty_is_struct(t)) return false;
    if (ty_is_f32(t)) return false;          /* keep 8-byte ctx slots exact */
    if (t.ptr_depth > 0) return true;
    return t.base == TY_I8 || t.base == TY_U8 || t.base == TY_I16 || t.base == TY_U16 ||
           t.base == TY_I32 || t.base == TY_U32 || t.base == TY_I64 || t.base == TY_U64 ||
           t.base == TY_F64;
}

static bool par_add_capture(ParSite *ps, CfStr name, CType ty, bool is_red) {
    for (uint32_t i = 0; i < ps->ncaps; i++) {
        if (cf_str_eq(ps->caps[i].name, name)) return true;
    }
    if (ps->ncaps >= CF_PAR_MAX_CAPS) return false;
    ParCap *c = &ps->caps[ps->ncaps];
    memset(c, 0, sizeof(*c));
    c->name = name;
    c->type    = ty;
    c->ctx_off = ps->ncaps * 8u;
    c->is_red  = is_red ? 1 : 0;
    ps->ncaps++;
    return true;
}

/* Store one capture / reduction partial slot. Helpers for the call site. */
static void par_ctx_store(uint16_t ctxp, uint32_t off, CType ty, uint16_t val) {
    uint8_t mk = par_mem_kind(ty);
    uint8_t fl = (mk == MEM_F64) ? FLAG_FLOAT : 0;
    emit_node(OP_MEM_ST, fl, MEM_AUX(mk, 0), ctxp, WIRE_NONE, val, (int32_t)off);
}

/* Is this already-synthesized core safe to call from a parallel region?
 * Forward-declared callees have no nodes yet: not provable, so rejected.
 * Recursion is handled co-inductively (assume pure on a back edge), matching
 * the greatest-fixpoint demotion in cf_opt_validate_parallel() -- otherwise a
 * self-recursive pure function like the raytracer's shade() is misclassified. */
static bool par_core_pure_rec(int cid, int depth, uint8_t *seen) {
    if (cid < 0 || (uint32_t)cid >= g_cf.core_count || depth > 16) return false;
    if (seen[cid]) return true;                          /* back edge: assume pure */
    seen[cid] = 1;
    IPCore *c = &g_cf.cores[cid];
    if (!c->is_defined) return false;
    if (strncmp(c->name, "__cf_par_", 9) == 0) return false;
    if (c->end_node <= c->start_node) return false;      /* not synthesized yet */
    for (uint32_t i = c->start_node; i < c->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (cf_par_op_stores(n->op) && cf_par_addr_shared(n->in0, 0)) return false;
        if (n->op == OP_EXTERN_CALL &&
            (n->imm < 0 || (uint32_t)n->imm >= g_cf.extern_count ||
             !cf_par_extern_pure(g_cf.externs[n->imm].name))) return false;
        if ((n->op == OP_CORE_CALL || n->op == OP_CORE_TAIL) &&
            !par_core_pure_rec(n->imm, depth + 1, seen)) return false;
    }
    return true;
}

static bool par_core_pure(int cid) {
    static uint8_t seen[MAX_CORES];
    memset(seen, 0, sizeof(seen));
    return par_core_pure_rec(cid, 0, seen);
}

/* Every core the body calls must already be provably pure. */
/* A call in the loop body that hands a global object (array, its address, or a
 * value read from one) to a callee may let that callee write shared memory.
 * Doom-style helpers are the common case: `assign_in(CAND, i, bit)` is "pure"
 * by par_core_pure because it only stores through its pointer parameter, yet
 * every parallel iteration would race on the global CAND.  Without
 * interprocedural alias analysis the safe rule is that no call in an outlined
 * body receives a global. */
static bool par_body_passes_shared(uint32_t s, uint32_t e) {
    for (uint32_t p = s; p + 1 < e; p++) {
        if (g_cf.tokens[p].kind != TOK_IDENT) continue;
        if (g_cf.tokens[p + 1].kind != TOK_LPAREN) continue;
        int depth = 0;
        for (uint32_t q = p + 1; q < e; q++) {
            uint16_t tk = g_cf.tokens[q].kind;
            if (tk == TOK_LPAREN) { depth++; continue; }
            if (tk == TOK_RPAREN) { if (--depth == 0) break; continue; }
            if (tk != TOK_IDENT) continue;
            if (q > p + 1) {
                uint16_t prev = g_cf.tokens[q - 1].kind;
                if (prev == TOK_DOT || prev == TOK_ARROW) continue;   /* field */
            }
            CfStr nm = tok_name(&g_cf.tokens[q]);
            if (cf_synth_find_symbol(SYM_GLOBAL, nm) >= 0) return true;
        }
    }
    return false;
}

static bool par_body_callees_pure(uint32_t s, uint32_t e) {
    for (uint32_t p = s; p + 1 < e; p++) {
        if (g_cf.tokens[p].kind != TOK_IDENT) continue;
        if (g_cf.tokens[p + 1].kind != TOK_LPAREN) continue;
        CfStr nm = tok_name(&g_cf.tokens[p]);
        int cid = cf_synth_find_symbol(SYM_CORE, nm);
        if (cid < 0) continue;                           /* extern: filtered earlier */
        if (!par_core_pure(cid)) return false;
    }
    return true;
}

static const char *s_par_reject = "ok";
#define PAR_REJECT(r) do { s_par_reject = (r); return false; } while (0)

static bool try_synth_parallel_for(uint32_t body_pos, uint32_t body_end,
                                   CfStr iv_name, const LocalVar *iv_loc,
                                   bool bound_is_const, int64_t bound_c,
                                   const LocalVar *bound_loc,
                                   int64_t init_c, int64_t step_c) {
    if (s_in_par_synth) PAR_REJECT("nested");                     /* no nested regions */
    if (strncmp(s_cur_core->name, "__cf_par_", 9) == 0) PAR_REJECT("in par core");
    if (s_par_site_count >= CF_PAR_MAX_SITES) PAR_REJECT("max sites");
    if (!par_cap_ok(iv_loc->type)) PAR_REJECT("iv type");
    if (par_body_calls_impure(body_pos, body_end)) PAR_REJECT("impure call");
    if (par_body_writes_global(body_pos, body_end)) PAR_REJECT("global write");
    if (!par_body_callees_pure(body_pos, body_end)) PAR_REJECT("impure callee");
    if (par_body_passes_shared(body_pos, body_end)) PAR_REJECT("shared arg");
    if (g_cf.node_count + 4096 >= MAX_NODES) return false;
    if (s_cur_core->local_mem_bytes > 8192) return false;
    if (par_body_has_escaping_flow(body_pos, body_end)) PAR_REJECT("escaping flow");
    /* Struct/union locals make the declaration scan unreliable: refuse. */
    for (uint32_t p = body_pos; p < body_end; p++) {
        uint16_t tk = g_cf.tokens[p].kind;
        if (tk == TOK_KW_STRUCT || tk == TOK_KW_UNION) PAR_REJECT("struct in body");
    }

    ParSite *ps = &s_par_sites[s_par_site_count];
    memset(ps, 0, sizeof(*ps));
    ps->body_pos = body_pos;
    ps->body_end = body_end;
    ps->scope = s_current_scope;
    ps->iv_name = iv_name;
    ps->iv_type        = iv_loc->type;
    ps->init_c         = init_c;
    ps->step_c         = step_c;
    ps->bound_is_const = bound_is_const ? 1 : 0;
    ps->bound_c        = bound_c;
    ps->red_cap        = -1;

    /* The bound is evaluated in the outlined core, so capture it if dynamic. */
    if (!bound_is_const) {
        if (!bound_loc || !par_cap_ok(bound_loc->type)) return false;
        ps->bound_name = s_local_names[bound_loc - s_locals];
        if (!par_add_capture(ps, ps->bound_name, bound_loc->type, false)) return false;
    }

    /* ---- Capture scan: every outer local the body touches must be captured
     *      read-only, or be a pure reduction target. ---- */
    for (uint32_t p = body_pos; p < body_end; p++) {
        if (g_cf.tokens[p].kind != TOK_IDENT) continue;
        CfStr nm = tok_name(&g_cf.tokens[p]);
        if (cf_str_eq(nm, iv_name)) continue;
        if (par_decls_name(body_pos, body_end, nm)) continue;   /* body-local */
        int li = cf_synth_find_local(nm);
        if (li < 0) continue;                                   /* global / function */
        LocalVar *lv = &s_locals[li];
        if (lv->on_stack || !par_cap_ok(lv->type)) PAR_REJECT("uncapturable local");

        bool seen = false;
        uint8_t rop = 0;
        bool red = par_reduction_only(body_pos, body_end, nm, &seen, &rop);
        if (!red) {
            /* read-only use: reject if the body writes it at all */
            if (ident_modified_in_tokens(body_pos, body_end, nm)) return false;
            if (!par_add_capture(ps, nm, lv->type, false)) return false;
        } else {
            if (ps->red_cap >= 0) return false;                 /* one reduction in v1 */
            /* Integer reductions are exactly associative, so folding per-chunk
             * partials is bit-identical to the serial loop. FP addition is not,
             * and changing a program's rounding is not an "optimization". */
            if (ty_is_float(lv->type)) return false;
            if (!par_add_capture(ps, nm, lv->type, true)) return false;
            ps->red_cap = (int32_t)(ps->ncaps - 1);
            ps->red_op  = rop;
        }
    }

    /* ---- Reserve the outlined core ---- */
    if (g_cf.core_count >= MAX_CORES) return false;
    int cid = (int)g_cf.core_count++;
    IPCore *pc = &g_cf.cores[cid];
    cf_reset_core(pc);
    snprintf(pc->name, sizeof(pc->name), "__cf_par_%u", s_par_site_count);
    sym_index_add(SYM_CORE, cid, cf_str_cstr(pc->name));
    pc->ret_type   = make_type(TY_I64);
    pc->num_params = 3;
    pc->param_offset = cf_reserve_param_types(pc->num_params);
    CType *params = g_cf.param_types + pc->param_offset;
    params[0] = make_type(TY_I64);
    params[1] = make_type(TY_I64);
    params[2] = cf_ptr_to(make_type(TY_VOID));
    pc->is_defined = 1;
    pc->state      = CF_CORE_SYNTHESIZED;
    pc->is_static  = 1;

    ps->core_id  = cid;
    ps->ctx_size = ps->ncaps * 8u + CF_PAR_CHUNKS * 8u;

    /* ---- Call site: ctx on the caller's stack ---- */
    uint32_t ctx_off = (s_cur_core->local_mem_bytes + 15u) & ~15u;
    s_cur_core->local_mem_bytes = ctx_off + ps->ctx_size;
    uint16_t ctxp = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                              (int32_t)ctx_off);

    for (uint32_t i = 0; i < ps->ncaps; i++) {
        ParCap *c = &ps->caps[i];
        if (c->is_red) continue;                    /* caller's value folded after join */
        int li = cf_synth_find_local(c->name);
        if (li < 0) return false;
        LocalVar *lv = &s_locals[li];
        uint16_t w = read_flop(lv->slot);
        par_ctx_store(ctxp, c->ctx_off, c->type, w);
    }

    uint16_t trips_w;
    if (bound_is_const) {
        trips_w = emit_const_int((bound_c - init_c) / step_c);
    } else {
        uint16_t bw = read_flop(bound_loc->slot);
        trips_w = emit_node(OP_SUB, FLAG_PURE, 0, bw, emit_const_int(init_c), WIRE_NONE, 0);
    }

    uint16_t body_ptr = emit_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cid);
    uint16_t nch_w    = emit_const_int(CF_PAR_CHUNKS);

    uint16_t argw[4] = { body_ptr, nch_w, ctxp, trips_w };
    for (uint8_t i = 0; i < 4; i++) {
        uint16_t an = emit_node(OP_ARG, 0, i, argw[i], WIRE_NONE, WIRE_NONE, 0);
        g_cf.nodes[an].next = 0xFFFFu;
    }
    int eid = par_get_extern_id();
    flush_dirty_flops();
    emit_node(OP_EXTERN_CALL, 0, 4, WIRE_NONE, WIRE_NONE, WIRE_NONE, eid);

    /* ---- Fold the per-chunk partials back into the reduction ---- */
    if (ps->red_cap >= 0) {
        ParCap *rc = &ps->caps[ps->red_cap];
        int li = cf_synth_find_local(rc->name);
        if (li < 0) return false;
        LocalVar *lv = &s_locals[li];
        uint8_t mk = par_mem_kind(rc->type);
        uint8_t fl = (mk == MEM_F64) ? FLAG_FLOAT : 0;
        uint16_t acc = emit_node(OP_MEM_LD, fl | FLAG_PURE, MEM_AUX(mk, 0), ctxp, WIRE_NONE, WIRE_NONE,
                                 (int32_t)(ps->ncaps * 8u));
        for (uint32_t c = 1; c < CF_PAR_CHUNKS; c++) {
            uint16_t part = emit_node(OP_MEM_LD, fl | FLAG_PURE, MEM_AUX(mk, 0), ctxp, WIRE_NONE, WIRE_NONE,
                                      (int32_t)(ps->ncaps * 8u + c * 8u));
            acc = emit_node(ps->red_op, FLAG_PURE | (fl ? FLAG_FLOAT : 0), 0, acc, part, WIRE_NONE, 0);
        }
        uint16_t prev = read_flop(lv->slot);
        uint16_t sum  = emit_node(ps->red_op, FLAG_PURE | (fl ? FLAG_FLOAT : 0), 0, prev, acc, WIRE_NONE, 0);
        write_flop(lv->slot, coerce_wire(sum, make_type(fl ? TY_F64 : TY_I64), lv->type));
    }

    s_par_site_count++;
    return true;
}

/* ============================================================================
 * Spatial unrolling (--verilog --parallel=N, --par-unroll=N)
 *
 * For RTL there are no threads: the same idea becomes N independent copies of
 * the body evaluated in one FSM state, i.e. N datapath lanes sharing a clock --
 * HLS `UNROLL`. Only straight-line, memory-free, call-free bodies qualify: the
 * module has a single external memory port, so two accesses cannot share a
 * cycle, and a call would need a second FSM instance wired to this one.
 *
 * The transformation is target-independent, so the same code path backs
 * --par-unroll=N on a native target, which is what makes it testable by
 * differential comparison against the serial build.
 * ============================================================================ */
static bool par_body_unrollable(uint32_t s, uint32_t e) {
    for (uint32_t p = s; p < e; p++) {
        uint16_t tk = g_cf.tokens[p].kind;
        if (tk == TOK_LBRACK) return false;                    /* memory access */
        if (tk == TOK_KW_IF || tk == TOK_KW_FOR || tk == TOK_KW_WHILE ||
            tk == TOK_KW_DO || tk == TOK_KW_SWITCH || tk == TOK_QUEST ||
            tk == TOK_KW_BREAK || tk == TOK_KW_CONTINUE || tk == TOK_KW_GOTO ||
            tk == TOK_KW_RETURN) return false;                 /* not straight-line */
        if (tk == TOK_IDENT && p + 1 < e && g_cf.tokens[p + 1].kind == TOK_LPAREN) {
            CfStr nm = tok_name(&g_cf.tokens[p]);
            /* only intrinsics that become pure ops, never a real call */
            if (!cf_str_eq(nm, CF_STR_LIT("sqrt")) && !cf_str_eq(nm, CF_STR_LIT("fabs")) && !cf_str_eq(nm, CF_STR_LIT("floor")) &&
                !cf_str_eq(nm, CF_STR_LIT("abs"))) return false;
        }
    }
    return true;
}

/* Emit: group loop of N lanes, then a serial tail loop. */
static bool try_synth_unroll_for(uint32_t body_pos, uint32_t body_end,
                                 const LocalVar *iv_loc,
                                 bool bound_is_const, int64_t bound_c,
                                 const LocalVar *bound_loc, int64_t step_c,
                                 int nlanes) {
    if (nlanes < 2 || nlanes > 8) return false;
    if (!par_body_unrollable(body_pos, body_end)) return false;
    if (!bound_is_const && !bound_loc) return false;
    if (g_cf.node_count + 2048 >= MAX_NODES) return false;

    uint16_t iv_slot = iv_loc->slot;
    int64_t  span    = (int64_t)(nlanes - 1) * step_c;
    uint32_t node_lo = g_cf.node_count;

    uint32_t lbl_top  = alloc_label();
    uint32_t lbl_tail = alloc_label();
    uint32_t lbl_end  = alloc_label();

    /* helper: bound wire */
    #define PAR_BOUND_W() (bound_is_const ? emit_const_int(bound_c) \
                                          : read_flop(bound_loc->slot))

    /* entry guard: if !(i + span < bound) -> tail */
    {
        uint16_t iv = read_flop(iv_slot);
        uint16_t hi = emit_node(OP_ADD, FLAG_PURE, 0, iv, emit_const_int(span), WIRE_NONE, 0);
        uint16_t bw = PAR_BOUND_W();
        uint16_t c  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, hi, bw, WIRE_NONE, 0);
        flush_dirty_flops();
        emit_node(OP_BRZ, 0, 0, c, WIRE_NONE, WIRE_NONE, (int32_t)lbl_tail);
    }
    /* The loop head must re-read its operands from the flip-flops: the wire
     * cache describes this basic block only. */
    flush_and_invalidate_flops();
    emit_label(lbl_top);

    /* N independent lanes: all see their own value of the induction variable */
    for (int k = 0; k < nlanes; k++) {
        uint16_t saved_nloc = s_cur_core->num_locals;
        uint16_t saved_nif  = s_cur_core->num_int_flops;
        uint16_t saved_nff  = s_cur_core->num_fp_flops;
        uint32_t saved_lmem = s_cur_core->local_mem_bytes;

        uint16_t base = read_flop(iv_slot);
        uint16_t ivk  = (k == 0) ? base
                                 : emit_node(OP_ADD, FLAG_PURE, 0, base,
                                             emit_const_int((int64_t)k * step_c), WIRE_NONE, 0);
        write_flop(iv_slot, coerce_wire(ivk, word_int_type(false), iv_loc->type));
        cf_token_pos = body_pos;
        synth_stmt();

        /* release per-lane block locals so the next lane starts clean */
        if (s_cur_core->local_mem_bytes == saved_lmem) {
            for (uint16_t q = saved_nloc; q < s_cur_core->num_locals; q++) {
                s_var_wire[q]  = WIRE_NONE;
                s_var_dirty[q] = 0;
            }
            s_cur_core->num_locals    = saved_nloc;
            s_cur_core->num_int_flops = saved_nif;
            s_cur_core->num_fp_flops  = saved_nff;
        }
        /* restore the lane's base so the next lane starts from the same i */
        if (k + 1 < nlanes) write_flop(iv_slot, base);
    }

    /* i += step (last lane held i + span), then close the group */
    {
        uint16_t cur = read_flop(iv_slot);
        uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, cur, emit_const_int(step_c), WIRE_NONE, 0);
        write_flop(iv_slot, coerce_wire(nxt, word_int_type(false), iv_loc->type));

        uint16_t hi = emit_node(OP_ADD, FLAG_PURE, 0, read_flop(iv_slot),
                                emit_const_int(span), WIRE_NONE, 0);
        uint16_t bw = PAR_BOUND_W();
        uint16_t c  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, hi, bw, WIRE_NONE, 0);
        flush_dirty_flops();
        emit_node(OP_BRNZ, 0, 0, c, WIRE_NONE, WIRE_NONE, (int32_t)lbl_top);
        flush_and_invalidate_flops();
    }
    #undef PAR_BOUND_W

    /* serial tail: handles the remainder when the trip count is not a multiple */
    emit_label(lbl_tail);
    {
        uint16_t iv = read_flop(iv_slot);
        uint16_t bw = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
        uint16_t c  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv, bw, WIRE_NONE, 0);
        flush_dirty_flops();
        emit_node(OP_BRZ, 0, 0, c, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
    }
    {
        uint16_t saved_nloc = s_cur_core->num_locals;
        uint16_t saved_nif  = s_cur_core->num_int_flops;
        uint16_t saved_nff  = s_cur_core->num_fp_flops;
        uint32_t saved_lmem = s_cur_core->local_mem_bytes;
        (void)saved_nloc; (void)saved_nif; (void)saved_nff; (void)saved_lmem;
        cf_token_pos = body_pos;
        synth_stmt();
    }
    {
        uint16_t cur = read_flop(iv_slot);
        uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, cur, emit_const_int(step_c), WIRE_NONE, 0);
        write_flop(iv_slot, coerce_wire(nxt, word_int_type(false), iv_loc->type));
        flush_dirty_flops();
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_tail);
    }
    emit_label(lbl_end);
    flush_and_invalidate_flops();

    s_cur_core->par_unrolled    = (uint8_t)nlanes;
    s_cur_core->par_unroll_start = node_lo;
    s_cur_core->par_unroll_end   = g_cf.node_count;
    cf_token_pos = body_end;
    return true;
}

/* Escaped-local prescan for an outlined body. Conservative: any `&ident` makes
 * that local stack-resident, which is always correct (only slower). Pass B's
 * prescan_escaped_locals() is bounded by the function braces, which do not exist
 * around an arbitrary loop body, so the range is explicit here. */
static void par_prescan_escaped(uint32_t s, uint32_t e) {
    reset_escaped_names();
    for (uint32_t p = s; p + 1 < e; p++) {
        if (g_cf.tokens[p].kind != TOK_AMP) continue;
        /* `&x` and the macro-friendly `&(x)` / `&((x))`.  A false positive
         * here only forces the local to stack storage, so no cast/binary
         * disambiguation is needed. */
        uint32_t q = p + 1, open = 0;
        while (q < e && g_cf.tokens[q].kind == TOK_LPAREN) { open++; q++; }
        if (q >= e || g_cf.tokens[q].kind != TOK_IDENT) continue;
        bool wrapped = true;
        for (uint32_t k = 0; k < open; k++) {
            if (q + 1 + k >= e || g_cf.tokens[q + 1 + k].kind != TOK_RPAREN) {
                wrapped = false;
                break;
            }
        }
        if (wrapped) record_escaped_name(tok_name(&g_cf.tokens[q]));
    }
}

/* Append one local to the outlined core (params and captures are locals here). */
static LocalVar *par_new_local(CfStr name, CType ty) {
    if (s_cur_core->num_locals >= MAX_LOCALS) cf_die(0, "parallel region: too many flip-flops");
    bool is_fp = ty_is_float(ty);
    uint16_t slot = cf_add_core_slot(s_cur_core, (FlopSlot){
        .is_fp = is_fp, .is_f32 = ty_is_f32(ty),
    });
    cf_flop_count(s_cur_core, is_fp);
    LocalVar *lv = push_local(name);
    memset(lv, 0, sizeof(*lv));
    lv->type       = ty;
    lv->slot       = slot;
    lv->on_stack   = 0;
    lv->global_idx = -1;
    s_var_wire[slot]  = WIRE_NONE;
    s_var_dirty[slot] = 0;
    return lv;
}

/* Synthesize every recorded parallel region, after all function cores. */
static void synth_parallel_sites(void) {
    for (uint32_t si = 0; si < s_par_site_count; si++) {
        ParSite *ps = &s_par_sites[si];
        IPCore *core = &g_cf.cores[ps->core_id];

        s_cur_core_id = ps->core_id;
        s_cur_core    = core;
        core->start_node      = g_cf.node_count;
        core->num_locals      = 0;
        core->num_int_flops   = 0;
        core->num_fp_flops    = 0;
        core->local_mem_bytes = 0;
        s_local_count    = 0;
        s_scope_next     = 0;
        s_scope_current  = 0;
        s_loop_sp        = 0;
        s_user_lbl_count = s_user_lbl_highwater = 0;
        for (uint32_t i = 0; i < MAX_LOCALS; i++) {
            s_var_wire[i]  = WIRE_NONE;
            s_var_dirty[i] = 0;
        }

        par_prescan_escaped(ps->body_pos, ps->body_end);

        par_new_local(CF_STR_LIT("__cf_chunk"),   make_type(TY_I64));
        par_new_local(CF_STR_LIT("__cf_nchunks"), make_type(TY_I64));
        LocalVar *lv_ctx = par_new_local(CF_STR_LIT("__cf_ctx"), make_type(TY_VOID));
        lv_ctx->type.ptr_depth = 1;
        uint16_t ctx_slot = lv_ctx->slot;

        /* Seed captures from the caller's context block. */
        for (uint32_t i = 0; i < ps->ncaps; i++) {
            ParCap *c = &ps->caps[i];
            LocalVar *lv = par_new_local(c->name, c->type);
            if (c->is_red) {
                uint16_t z = ty_is_float(c->type) ? emit_const_f64(0) : emit_const_int(0);
                write_flop(lv->slot, coerce_wire(z, ty_is_float(c->type) ? make_type(TY_F64)
                                                                         : make_type(TY_I64), c->type));
                continue;
            }
            uint8_t mk = par_mem_kind(c->type);
            uint8_t fl = (mk == MEM_F64) ? (FLAG_FLOAT | FLAG_PURE) : FLAG_PURE;
            uint16_t v = emit_node(OP_MEM_LD, fl, MEM_AUX(mk, 0), read_flop(ctx_slot),
                                   WIRE_NONE, WIRE_NONE, (int32_t)c->ctx_off);
            write_flop(lv->slot, v);
        }
        flush_and_invalidate_flops();

        LocalVar *lv_iv = par_new_local(ps->iv_name, ps->iv_type);
        uint16_t iv_slot = lv_iv->slot;

        /* i = init + chunk * step */
        uint16_t ch = read_flop(0);
        uint16_t m  = emit_node(OP_MUL, FLAG_PURE, 0, ch, emit_const_int(ps->step_c), WIRE_NONE, 0);
        uint16_t i0 = emit_node(OP_ADD, FLAG_PURE, 0, m, emit_const_int(ps->init_c), WIRE_NONE, 0);
        write_flop(iv_slot, coerce_wire(i0, word_int_type(false), ps->iv_type));
        flush_and_invalidate_flops();

        /* bound wire: constant, or the captured local */
        int bi = ps->bound_is_const ? -1 : cf_synth_find_local(ps->bound_name);

        uint32_t lbl_top  = alloc_label();
        uint32_t lbl_step = alloc_label();
        uint32_t lbl_end  = alloc_label();

        uint16_t iv0, bw0;
        iv0 = read_flop(iv_slot);
        bw0 = ps->bound_is_const ? emit_const_int(ps->bound_c) : read_flop(s_locals[bi].slot);
        uint16_t c0 = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, bw0, WIRE_NONE, 0);
        flush_dirty_flops();
        emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
        flush_and_invalidate_flops();
        emit_label(lbl_top);

        uint32_t prev_locals = s_local_count;
        s_break_lbl[s_loop_sp]      = lbl_end;
        s_cont_lbl[s_loop_sp]       = lbl_step;
        s_loop_is_switch[s_loop_sp] = 0;
        s_loop_sp++;
        cf_token_pos = ps->body_pos;
        uint32_t prev_type_scope = s_current_scope;
        s_current_scope = ps->scope;
        s_in_par_synth = true;
        synth_stmt();
        s_in_par_synth = false;
        s_current_scope = prev_type_scope;
        s_local_count = prev_locals;
        s_loop_sp--;

        flush_dirty_flops();
        emit_label(lbl_step);
        flush_and_invalidate_flops();

        /* i += nchunks * step */
        uint16_t ivc = read_flop(iv_slot);
        uint16_t nch = read_flop(1);
        uint16_t str = emit_node(OP_MUL, FLAG_PURE, 0, nch, emit_const_int(ps->step_c), WIRE_NONE, 0);
        uint16_t ivn = emit_node(OP_ADD, FLAG_PURE, 0, ivc, str, WIRE_NONE, 0);
        write_flop(iv_slot, coerce_wire(ivn, word_int_type(false), ps->iv_type));
        flush_dirty_flops();
        /* if (i < bound) goto top */
        uint16_t ivc2 = read_flop(iv_slot);
        uint16_t bw2  = ps->bound_is_const ? emit_const_int(ps->bound_c) : read_flop(s_locals[bi].slot);
        uint16_t c2   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, ivc2, bw2, WIRE_NONE, 0);
        flush_dirty_flops();
        emit_node(OP_BRNZ, 0, 0, c2, WIRE_NONE, WIRE_NONE, (int32_t)lbl_top);
        flush_and_invalidate_flops();
        emit_label(lbl_end);

        /* Write this chunk's reduction partial (or zero) into ctx->partial[chunk]. */
        uint32_t part_off = ps->ncaps * 8u;
        {
            uint16_t cw = read_flop(0);
            uint16_t st; CType st_ty;
            if (ps->red_cap >= 0) {
                ParCap *rc = &ps->caps[ps->red_cap];
                int li = cf_synth_find_local(rc->name);
                st = read_flop(s_locals[li].slot);
                st_ty = rc->type;
            } else {
                st = emit_const_int(0);
                st_ty = make_type(TY_I64);
            }
            uint8_t mk = par_mem_kind(st_ty);
            uint8_t fl = (mk == MEM_F64) ? FLAG_FLOAT : 0;
            uint16_t offs = emit_node(OP_MUL, FLAG_PURE, 0, cw, emit_const_int(8), WIRE_NONE, 0);
            uint16_t addr = emit_node(OP_ADD, FLAG_PURE, 0, read_flop(ctx_slot), offs, WIRE_NONE, 0);
            flush_dirty_flops();
            emit_node(OP_MEM_ST, fl, MEM_AUX(mk, 0), addr, WIRE_NONE, st, (int32_t)part_off);
        }
        flush_and_invalidate_flops();
        emit_node(OP_RET, FLAG_PURE, 0, emit_const_int(0), WIRE_NONE, WIRE_NONE, 0);

        core->local_mem_bytes = (core->local_mem_bytes + 15u) & ~15u;
        core->end_node = g_cf.node_count;
    }
}

/* Split a two-statement body at the first top-level ';'.  Returns the start of
 * the second statement, or 0 when the body is not exactly two statements. */
static uint32_t simd_split_pair2(uint32_t in_s, uint32_t in_e) {
    int depth = 0;
    for (uint32_t k = in_s; k < in_e; k++) {
        uint16_t kind = g_cf.tokens[k].kind;
        if (kind == TOK_LPAREN || kind == TOK_LBRACE || kind == TOK_LBRACK) depth++;
        else if (kind == TOK_RPAREN || kind == TOK_RBRACE || kind == TOK_RBRACK) depth--;
        else if (kind == TOK_SEMI && depth == 0) {
            if (k + 1 < in_e && g_cf.tokens[in_e - 1].kind == TOK_SEMI)
                return k + 1;
            return 0;
        }
    }
    return 0;
}

static bool try_synth_simd_for_impl(uint32_t in_s, uint32_t in_e, uint32_t body_pos,
                               CfStr iv_name, LocalVar *iv_loc,
                               bool bound_is_const, int64_t bound_c, LocalVar *bound_loc) {
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    /* The SIMD templates emit their own arithmetic, which would bypass the
     * per-operation overflow checks; keep those loops scalar when enabled. */
    if (s_check_overflow) return false;
    if (g_cf.target_arch == ARCH_RV64) return false; /* RV64IMAFD baseline: scalar/unrolled path */
    if (g_cf.target_arch == ARCH_XTENSA || g_cf.target_arch == ARCH_Z80 ||
        g_cf.target_arch == ARCH_6502 || g_cf.target_arch == ARCH_M68K ||
        g_cf.target_arch == ARCH_I8086 || g_cf.target_arch == ARCH_PDP11 ||
        g_cf.target_arch == ARCH_X86)
        return false; /* no 128-bit SIMD on these targets */
    if (g_cf.target_arch == ARCH_WASM) return false; /* scalar MVP; Wasm SIMD is a later phase */
    if (g_cf.target_arch == ARCH_X64 && (g_cf.cli_flags & CLI_BARE_METAL)) return false;
    if (s_cur_core->num_locals + 10 >= MAX_LOCALS) return false;
    uint32_t in_len = (in_e > in_s) ? (in_e - in_s) : 0;
    if (in_len < 6 || g_cf.tokens[in_e - 1].kind != TOK_SEMI) return false;

    CfStr n0, n1, n2;

    /* --- V1: 64B/iter SIMD Fill: dst[iv] = const_or_var; --- */
    if ((in_len == 6 || in_len == 7) &&
        tok_is_arr_iv(in_s, iv_name, &n0) &&
        g_cf.tokens[in_s + 4].kind == TOK_ASSIGN) {
        SimdArr dst;
        if (resolve_simd_arr(n0, iv_loc, bound_loc, &dst)) {
            uint16_t scalar_w = WIRE_NONE;
            bool is_fp_arr = (dst.base_ty == TY_F32 || dst.base_ty == TY_F64);
            bool ok_val = false;
            int64_t iv_c = 0; double fp_c = 0.0;
            LocalVar *vloc = NULL;
            if (in_len == 7 && g_cf.tokens[in_s + 5].kind == TOK_INT) {
                iv_c = g_cf.tokens[in_s + 5].val; fp_c = (double)iv_c; ok_val = true;
            } else if (in_len == 7 && g_cf.tokens[in_s + 5].kind == TOK_MINUS &&
                       g_cf.tokens[in_s + 6].kind == TOK_INT) {
                iv_c = -g_cf.tokens[in_s + 6].val; fp_c = (double)iv_c; ok_val = true;
            } else if (in_len == 7 && g_cf.tokens[in_s + 5].kind == TOK_FLOAT && is_fp_arr) {
                memcpy(&fp_c, &g_cf.tokens[in_s + 5].val, 8); ok_val = true;
            } else if (in_len == 7 && g_cf.tokens[in_s + 5].kind == TOK_IDENT) {
                n1 = tok_name(&g_cf.tokens[in_s + 5]);
                int vi = cf_synth_find_local(n1);
                if (vi >= 0 && !s_locals[vi].on_stack && s_locals[vi].type.ptr_depth == 0 &&
                    !s_locals[vi].type.is_array && &s_locals[vi] != iv_loc && &s_locals[vi] != bound_loc) {
                    vloc = &s_locals[vi];
                    if (is_fp_arr == ty_is_float(vloc->type)) ok_val = true;
                }
            }
            if (ok_val) {
                int step_e = simd_step_elems(bound_is_const, bound_c, dst.lanes, 4);
                int chunks = step_e / dst.lanes;
                int cur_slot = alloc_temp_int_slot();
                int end_slot = alloc_temp_int_slot();
                int vec_slot = alloc_temp_vec_slot();
                uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

                uint16_t bw0   = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                uint16_t kst   = emit_const_int(step_e - 1);
                uint16_t lim   = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
                uint16_t iv0   = read_flop(iv_loc->slot);
                uint16_t c0    = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
                flush_dirty_flops();
                emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                if (vloc) {
                    scalar_w = coerce_wire(read_flop(vloc->slot), vloc->type, make_type(dst.base_ty));
                } else if (is_fp_arr) {
                    if (dst.base_ty == TY_F32) {
                        scalar_w = emit_const_f32((float)fp_c);
                    } else {
                        int64_t fbits = 0; memcpy(&fbits, &fp_c, 8);
                        scalar_w = emit_const_f64(fbits);
                    }
                } else {
                    scalar_w = emit_const_int(iv_c);
                }
                uint16_t vs   = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, scalar_w, WIRE_NONE, WIRE_NONE, 0);
                uint16_t base = emit_simd_arr_base(&dst);
                uint16_t cur0 = emit_node(OP_ADD, FLAG_PURE, 0, base, emit_simd_scaled_iv(iv0, dst.elem_sh), WIRE_NONE, 0);
                uint16_t end0 = emit_node(OP_ADD, FLAG_PURE, 0, base, emit_simd_scaled_iv(lim, dst.elem_sh), WIRE_NONE, 0);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vs, WIRE_NONE, WIRE_NONE, vec_slot);
                emit_node(OP_FFLOP_WR, 0, 0, cur0, WIRE_NONE, WIRE_NONE, cur_slot);
                emit_node(OP_FFLOP_WR, 0, 0, end0, WIRE_NONE, WIRE_NONE, end_slot);
                flush_and_invalidate_flops();

                emit_label(lbl_vec);
                {
                    uint16_t cp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                    uint16_t vv = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vec_slot);
                    for (int u = 0; u < chunks; u++) {
                        emit_node(OP_VSTORE, 0, dst.vec_kind, cp, WIRE_NONE, vv, u * 16);
                    }
                    uint16_t kstp = emit_const_int(chunks * 16);
                    uint16_t np  = emit_node(OP_ADD, FLAG_PURE, 0, cp, kstp, WIRE_NONE, 0);
                    uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, end_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, np, WIRE_NONE, WIRE_NONE, cur_slot);
                    uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, np, ep, WIRE_NONE, 0);
                    emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
                }
                flush_and_invalidate_flops();
                {
                    uint16_t cp   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                    uint16_t base2 = emit_simd_arr_base(&dst);
                    uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, cp, base2, WIRE_NONE, 0);
                    uint16_t niv  = dst.elem_sh ? emit_node(OP_LSR_IMM, FLAG_PURE, dst.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0) : diff;
                    write_flop(iv_loc->slot, niv);
                    flush_dirty_flops();
                }
                flush_and_invalidate_flops();
                emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
                return true;
            }
        }
    }

    /* --- V2 & V3: 64B/iter SIMD Copy (`dst[iv] = src[iv]`) or In-Place Op (`dst[iv] op= src[iv]`) --- */
    if (in_len == 10 &&
        tok_is_arr_iv(in_s, iv_name, &n0) &&
        tok_is_arr_iv(in_s + 5, iv_name, &n1)) {
        uint16_t aop = g_cf.tokens[in_s + 4].kind;
        SimdArr dst, src;
        if (resolve_simd_arr(n0, iv_loc, bound_loc, &dst) &&
            resolve_simd_arr(n1, iv_loc, bound_loc, &src) &&
            dst.elem_sz == src.elem_sz &&
            (aop == TOK_ASSIGN ||
             ((aop == TOK_PIPEEQ || aop == TOK_AMPEQ || aop == TOK_CARETEQ) &&
              dst.base_ty != TY_F32 && dst.base_ty != TY_F64) ||
             ((aop == TOK_PLUSEQ || aop == TOK_MINUSEQ) && dst.vec_kind != VEC_I8x16 && dst.base_ty == src.base_ty) ||
             (aop == TOK_STAREQ && (dst.vec_kind == VEC_I32x4 || dst.vec_kind == VEC_F32x4 || dst.vec_kind == VEC_F64x2) &&
              dst.base_ty == src.base_ty))) {
            int step_e = simd_step_elems(bound_is_const, bound_c, dst.lanes, 4);
            int chunks = step_e / dst.lanes;
            int d_slot = alloc_temp_int_slot();
            int s_slot = alloc_temp_int_slot();
            int e_slot = alloc_temp_int_slot();
            uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

            uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
            uint16_t kst = emit_const_int(step_e - 1);
            uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
            uint16_t iv0 = read_flop(iv_loc->slot);
            uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
            flush_dirty_flops();
            emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

            uint16_t db = emit_simd_arr_base(&dst);
            uint16_t sb = emit_simd_arr_base(&src);
            if (!(dst.is_glob && src.is_glob && dst.id != src.id)) {
                emit_simd_alias_guard(db, sb, chunks * 16, lbl_rem_check);
            }
            uint16_t scaled_iv  = emit_simd_scaled_iv(iv0, dst.elem_sh);
            uint16_t scaled_lim = emit_simd_scaled_iv(lim, dst.elem_sh);
            uint16_t d0 = emit_node(OP_ADD, FLAG_PURE, 0, db, scaled_iv, WIRE_NONE, 0);
            uint16_t s0 = emit_node(OP_ADD, FLAG_PURE, 0, sb, scaled_iv, WIRE_NONE, 0);
            uint16_t e0 = emit_node(OP_ADD, FLAG_PURE, 0, sb, scaled_lim, WIRE_NONE, 0);
            emit_node(OP_FFLOP_WR, 0, 0, d0, WIRE_NONE, WIRE_NONE, d_slot);
            emit_node(OP_FFLOP_WR, 0, 0, s0, WIRE_NONE, WIRE_NONE, s_slot);
            emit_node(OP_FFLOP_WR, 0, 0, e0, WIRE_NONE, WIRE_NONE, e_slot);
            flush_and_invalidate_flops();

            emit_label(lbl_vec);
            {
                uint16_t dp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
                uint16_t sp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
                for (int u = 0; u < chunks; u++) {
                    int32_t off = u * 16;
                    uint16_t vs = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, sp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vo = vs;
                    if (aop != TOK_ASSIGN) {
                        uint16_t vd = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, dp, WIRE_NONE, WIRE_NONE, off);
                        if (aop == TOK_AMPEQ || aop == TOK_PIPEEQ || aop == TOK_CARETEQ) {
                            uint8_t bkind = (aop == TOK_AMPEQ) ? 0 : (aop == TOK_PIPEEQ ? 1 : 2);
                            vo = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, bkind, vd, vs, WIRE_NONE, 0);
                        } else {
                            uint8_t vop = (aop == TOK_PLUSEQ) ? OP_VADD : (aop == TOK_MINUSEQ ? OP_VSUB : OP_VMUL);
                            vo = emit_node(vop, FLAG_PURE | FLAG_FLOAT, dst.vec_kind, vd, vs, WIRE_NONE, 0);
                        }
                    }
                    emit_node(OP_VSTORE, 0, dst.vec_kind, dp, WIRE_NONE, vo, off);
                }
                uint16_t kstp = emit_const_int(chunks * 16);
                uint16_t ndp = emit_node(OP_ADD, FLAG_PURE, 0, dp, kstp, WIRE_NONE, 0);
                uint16_t nsp = emit_node(OP_ADD, FLAG_PURE, 0, sp, kstp, WIRE_NONE, 0);
                uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                emit_node(OP_FFLOP_WR, 0, 0, ndp, WIRE_NONE, WIRE_NONE, d_slot);
                emit_node(OP_FFLOP_WR, 0, 0, nsp, WIRE_NONE, WIRE_NONE, s_slot);
                uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, nsp, ep, WIRE_NONE, 0);
                emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
            }
            flush_and_invalidate_flops();
            {
                uint16_t sp   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
                uint16_t sb2  = emit_simd_arr_base(&src);
                uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, sp, sb2, WIRE_NONE, 0);
                uint16_t niv  = dst.elem_sh ? emit_node(OP_LSR_IMM, FLAG_PURE, dst.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0) : diff;
                write_flop(iv_loc->slot, niv);
                flush_dirty_flops();
            }
            flush_and_invalidate_flops();
            emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
            return true;
        }
    }

    /* --- V4a: 32B/iter SIMD SAXPY: y[iv] += a * x[iv]; --- */
    if (in_len == 12 &&
        tok_is_arr_iv(in_s, iv_name, &n0) &&
        g_cf.tokens[in_s + 4].kind == TOK_PLUSEQ &&
        g_cf.tokens[in_s + 5].kind == TOK_IDENT &&
        g_cf.tokens[in_s + 6].kind == TOK_STAR &&
        tok_is_arr_iv(in_s + 7, iv_name, &n1)) {
        n2 = tok_name(&g_cf.tokens[in_s + 5]);
        SimdArr y_arr, x_arr;
        int ai = cf_synth_find_local(n2);
        if (ai >= 0 && !s_locals[ai].on_stack && ty_is_float(s_locals[ai].type) &&
            resolve_simd_arr(n0, iv_loc, bound_loc, &y_arr) &&
            resolve_simd_arr(n1, iv_loc, bound_loc, &x_arr) &&
            y_arr.base_ty == x_arr.base_ty &&
            (y_arr.base_ty == TY_F32 || y_arr.base_ty == TY_F64)) {
            int step_e = simd_step_elems(bound_is_const, bound_c, y_arr.lanes, 2);
            int chunks = step_e / y_arr.lanes;
            int y_slot = alloc_temp_int_slot();
            int x_slot = alloc_temp_int_slot();
            int e_slot = alloc_temp_int_slot();
            int a_slot = alloc_temp_vec_slot();
            uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

            uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
            uint16_t kst = emit_const_int(step_e - 1);
            uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
            uint16_t iv0 = read_flop(iv_loc->slot);
            uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
            flush_dirty_flops();
            emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

            uint16_t yb = emit_simd_arr_base(&y_arr);
            uint16_t xb = emit_simd_arr_base(&x_arr);
            if (!(y_arr.is_glob && x_arr.is_glob && y_arr.id != x_arr.id)) {
                emit_simd_alias_guard(yb, xb, chunks * 16, lbl_rem_check);
            }
            uint16_t aw  = coerce_wire(read_flop(s_locals[ai].slot), s_locals[ai].type, make_type(y_arr.base_ty));
            uint16_t va  = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, y_arr.vec_kind, aw, WIRE_NONE, WIRE_NONE, 0);
            uint16_t siv = emit_simd_scaled_iv(iv0, y_arr.elem_sh);
            uint16_t slm = emit_simd_scaled_iv(lim, y_arr.elem_sh);
            emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, va, WIRE_NONE, WIRE_NONE, a_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, yb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, y_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, xb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, x_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, xb, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
            flush_and_invalidate_flops();

            emit_label(lbl_vec);
            {
                uint16_t yp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, y_slot);
                uint16_t xp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, x_slot);
                uint16_t vav = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, a_slot);
                for (int u = 0; u < chunks; u++) {
                    int32_t off = u * 16;
                    uint16_t vx = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, y_arr.vec_kind, xp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vy = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, y_arr.vec_kind, yp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vr = emit_node(OP_VFMA,  FLAG_PURE | FLAG_FLOAT, y_arr.vec_kind, vav, vx, vy, 0);
                    emit_node(OP_VSTORE, 0, y_arr.vec_kind, yp, WIRE_NONE, vr, off);
                }
                uint16_t k32 = emit_const_int(chunks * 16);
                uint16_t nyp = emit_node(OP_ADD, FLAG_PURE, 0, yp, k32, WIRE_NONE, 0);
                uint16_t nxp = emit_node(OP_ADD, FLAG_PURE, 0, xp, k32, WIRE_NONE, 0);
                uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                emit_node(OP_FFLOP_WR, 0, 0, nyp, WIRE_NONE, WIRE_NONE, y_slot);
                emit_node(OP_FFLOP_WR, 0, 0, nxp, WIRE_NONE, WIRE_NONE, x_slot);
                uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, nxp, ep, WIRE_NONE, 0);
                emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
            }
            flush_and_invalidate_flops();
            {
                uint16_t xp   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, x_slot);
                uint16_t xb2  = emit_simd_arr_base(&x_arr);
                uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, xp, xb2, WIRE_NONE, 0);
                write_flop(iv_loc->slot, emit_node(OP_LSR_IMM, FLAG_PURE, y_arr.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0));
                flush_dirty_flops();
            }
            flush_and_invalidate_flops();
            emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
            return true;
        }
    }

    /* --- V5: 32B/iter SIMD Reduction: acc += a[iv]; or acc += a[iv] * b[iv]; --- */
    if ((in_len == 7 || in_len == 12) &&
        g_cf.tokens[in_s].kind == TOK_IDENT &&
        g_cf.tokens[in_s + 1].kind == TOK_PLUSEQ &&
        tok_is_arr_iv(in_s + 2, iv_name, &n0)) {
        bool is_dot = (in_len == 12 && g_cf.tokens[in_s + 6].kind == TOK_STAR &&
                       tok_is_arr_iv(in_s + 7, iv_name, &n1));
        if (in_len == 7 || is_dot) {
            n2 = tok_name(&g_cf.tokens[in_s]);
            int ai = cf_synth_find_local(n2);
            SimdArr a_arr, b_arr;
            if (ai >= 0 && !s_locals[ai].on_stack && s_locals[ai].type.ptr_depth == 0 &&
                !s_locals[ai].type.is_array && &s_locals[ai] != iv_loc && &s_locals[ai] != bound_loc &&
                resolve_simd_arr(n0, iv_loc, bound_loc, &a_arr) &&
                (!is_dot || (resolve_simd_arr(n1, iv_loc, bound_loc, &b_arr) && b_arr.base_ty == a_arr.base_ty))) {
                LocalVar *acc_loc = &s_locals[ai];
                bool ok_red = false;
                if (a_arr.base_ty == TY_F64 && acc_loc->type.base == TY_F64) ok_red = true;
                else if (a_arr.base_ty == TY_F32 && acc_loc->type.base == TY_F32) ok_red = true;
                else if (a_arr.base_ty == TY_I32 && acc_loc->type.base == TY_I32) ok_red = true;
                else if (a_arr.base_ty == TY_I64 && acc_loc->type.base == TY_I64 && !is_dot) ok_red = true;
                /* u8 sums widen each 16-byte load into u32 lanes (OP_VPADAL),
                 * so a byte lane never overflows.  The x64 SWAR path is kept:
                 * its allocator has no register outside every pool to use as
                 * scratch, unlike ARM64's v8-v15. */
                else if (a_arr.base_ty == TY_U8 && !is_dot &&
                         g_cf.target_arch == ARCH_ARM64 && !(g_cf.cli_flags & CLI_VERILOG) &&
                         (acc_loc->type.base == TY_I32 || acc_loc->type.base == TY_U32 ||
                          acc_loc->type.base == TY_I64 || acc_loc->type.base == TY_U64))
                    ok_red = true;

                if (ok_red) {
                    int step_e = a_arr.lanes * 2; /* 32 bytes/iter */
                    int p0_slot = alloc_temp_int_slot();
                    int p1_slot = is_dot ? alloc_temp_int_slot() : -1;
                    int e_slot  = alloc_temp_int_slot();
                    int va0_sl  = alloc_temp_vec_slot();
                    int va1_sl  = alloc_temp_vec_slot();
                    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

                    uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                    uint16_t kst = emit_const_int(step_e - 1);
                    uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
                    uint16_t iv0 = read_flop(iv_loc->slot);
                    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                    bool is_fp = (a_arr.base_ty == TY_F32 || a_arr.base_ty == TY_F64);
                    bool u8_sum = (a_arr.base_ty == TY_U8);
                    /* Byte sums accumulate in 32-bit lanes after widening. */
                    uint8_t acc_kind = u8_sum ? VEC_I32x4 : a_arr.vec_kind;
                    uint16_t z_sc = is_fp ? (a_arr.base_ty == TY_F32 ? emit_const_f32(0.0f) : emit_const_f64(0))
                                          : emit_const_int(0);
                    uint16_t vz   = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, acc_kind, z_sc, WIRE_NONE, WIRE_NONE, 0);
                    uint16_t ab   = emit_simd_arr_base(&a_arr);
                    uint16_t siv  = emit_simd_scaled_iv(iv0, a_arr.elem_sh);
                    uint16_t slm  = emit_simd_scaled_iv(lim, a_arr.elem_sh);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vz, WIRE_NONE, WIRE_NONE, va0_sl);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vz, WIRE_NONE, WIRE_NONE, va1_sl);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ab, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p0_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ab, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
                    if (is_dot) {
                        uint16_t bb = emit_simd_arr_base(&b_arr);
                        emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, bb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p1_slot);
                    }
                    flush_and_invalidate_flops();

                    emit_label(lbl_vec);
                    {
                        uint16_t p0  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                        uint16_t p1  = is_dot ? emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p1_slot) : WIRE_NONE;
                        uint16_t ac0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va0_sl);
                        uint16_t ac1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va1_sl);
                        uint16_t a0  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, p0, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t a1  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, p0, WIRE_NONE, WIRE_NONE, 16);
                        if (is_dot) {
                            uint16_t b0 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, p1, WIRE_NONE, WIRE_NONE, 0);
                            uint16_t b1 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, p1, WIRE_NONE, WIRE_NONE, 16);
                            if (is_fp) {
                                ac0 = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, a0, b0, ac0, 0);
                                ac1 = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, a1, b1, ac1, 0);
                            } else {
                                uint16_t m0 = emit_node(OP_VMUL, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, a0, b0, WIRE_NONE, 0);
                                uint16_t m1 = emit_node(OP_VMUL, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, a1, b1, WIRE_NONE, 0);
                                ac0 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, ac0, m0, WIRE_NONE, 0);
                                ac1 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, ac1, m1, WIRE_NONE, 0);
                            }
                        } else if (u8_sum) {
                            ac0 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, ac0, a0, WIRE_NONE, 0);
                            ac1 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, ac1, a1, WIRE_NONE, 0);
                        } else {
                            ac0 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, ac0, a0, WIRE_NONE, 0);
                            ac1 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, a_arr.vec_kind, ac1, a1, WIRE_NONE, 0);
                        }
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac0, WIRE_NONE, WIRE_NONE, va0_sl);
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac1, WIRE_NONE, WIRE_NONE, va1_sl);
                        uint16_t k32 = emit_const_int(32);
                        uint16_t np0 = emit_node(OP_ADD, FLAG_PURE, 0, p0, k32, WIRE_NONE, 0);
                        emit_node(OP_FFLOP_WR, 0, 0, np0, WIRE_NONE, WIRE_NONE, p0_slot);
                        if (is_dot) {
                            uint16_t np1 = emit_node(OP_ADD, FLAG_PURE, 0, p1, k32, WIRE_NONE, 0);
                            emit_node(OP_FFLOP_WR, 0, 0, np1, WIRE_NONE, WIRE_NONE, p1_slot);
                        }
                        uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                        uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, np0, ep, WIRE_NONE, 0);
                        emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
                    }
                    flush_and_invalidate_flops();
                    /* Horizontal reduction -> acc += hsum(va0 + va1); restore iv */
                    {
                        uint16_t ac0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va0_sl);
                        uint16_t ac1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va1_sl);
                        uint16_t vsm = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, acc_kind, ac0, ac1, WIRE_NONE, 0);
                        uint8_t  hfl = FLAG_PURE | (is_fp ? (FLAG_FLOAT | (a_arr.base_ty == TY_F32 ? FLAG_F32 : 0)) : 0);
                        uint16_t hsm = emit_node(OP_VHSUM, hfl, acc_kind, vsm, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t cur_acc = read_flop(acc_loc->slot);
                        uint16_t new_acc = emit_node(is_fp ? OP_FADD : OP_ADD, hfl, 0, cur_acc, hsm, WIRE_NONE, 0);
                        if (acc_loc->type.base == TY_I32) {
                            new_acc = emit_node(OP_SXTW, FLAG_PURE, 0, new_acc, WIRE_NONE, WIRE_NONE, 0);
                        }
                        write_flop(acc_loc->slot, new_acc);
                        uint16_t p0   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                        uint16_t ab2  = emit_simd_arr_base(&a_arr);
                        uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, p0, ab2, WIRE_NONE, 0);
                        write_flop(iv_loc->slot, emit_node(OP_LSR_IMM, FLAG_PURE, a_arr.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0));
                        flush_dirty_flops();
                    }
                    flush_and_invalidate_flops();
                    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
                    return true;
                }
            }
        }
    }

    /* --- V9: 32B/iter byte scan: sum += a[iv]; hits += (a[iv] == K); --------
     * Two reductions share one loaded 16-byte vector:
     *   sum  widens the bytes with OP_VPADAL (u8 -> u32 lanes, no overflow);
     *   hits turns the bytes into an all-ones mask (xor with the splatted key,
     *        compare to zero) and widens that too.  A mask byte is 0xFF, so the
     *        accumulated total counts 255 per match and one exact /255 at the
     *        end recovers the hit count.
     * ARM64 only, since OP_VPADAL lowers there. */
    if (g_cf.target_arch == ARCH_ARM64 && in_len == 18 &&
        g_cf.tokens[in_s].kind == TOK_IDENT &&
        g_cf.tokens[in_s + 1].kind == TOK_PLUSEQ &&
        tok_is_arr_iv(in_s + 2, iv_name, &n0) &&
        g_cf.tokens[in_s + 7].kind == TOK_IDENT &&
        g_cf.tokens[in_s + 8].kind == TOK_PLUSEQ &&
        g_cf.tokens[in_s + 9].kind == TOK_LPAREN &&
        tok_is_arr_iv(in_s + 10, iv_name, &n1) && cf_str_eq(n0, n1) &&
        g_cf.tokens[in_s + 14].kind == TOK_EQ &&
        (g_cf.tokens[in_s + 15].kind == TOK_INT || g_cf.tokens[in_s + 15].kind == TOK_CHAR) &&
        g_cf.tokens[in_s + 16].kind == TOK_RPAREN &&
        g_cf.tokens[in_s + 17].kind == TOK_SEMI) {
        CfStr sum_name = tok_name(&g_cf.tokens[in_s]);
        CfStr cnt_name = tok_name(&g_cf.tokens[in_s + 7]);
        int64_t key = g_cf.tokens[in_s + 15].val;
        int ai = cf_synth_find_local(sum_name);
        int ci = cf_synth_find_local(cnt_name);
        SimdArr a_arr;
        if (key >= 0 && key <= 255 && ai >= 0 && ci >= 0 && ai != ci &&
            resolve_simd_arr(n0, iv_loc, bound_loc, &a_arr) && a_arr.base_ty == TY_U8) {
            LocalVar *sum_loc = &s_locals[ai], *cnt_loc = &s_locals[ci];
            bool sum_int = sum_loc->type.ptr_depth == 0 && !sum_loc->type.is_array &&
                           (sum_loc->type.base == TY_I32 || sum_loc->type.base == TY_U32 ||
                            sum_loc->type.base == TY_I64 || sum_loc->type.base == TY_U64);
            bool cnt_int = cnt_loc->type.ptr_depth == 0 && !cnt_loc->type.is_array &&
                           (cnt_loc->type.base == TY_I32 || cnt_loc->type.base == TY_U32 ||
                            cnt_loc->type.base == TY_I64 || cnt_loc->type.base == TY_U64);
            if (!sum_loc->on_stack && !cnt_loc->on_stack && sum_int && cnt_int &&
                sum_loc != iv_loc && sum_loc != bound_loc &&
                cnt_loc != iv_loc && cnt_loc != bound_loc) {
                int step_e = a_arr.lanes * 2; /* 32 bytes/iter */
                int p0_slot = alloc_temp_int_slot();
                int e_slot  = alloc_temp_int_slot();
                int va0_sl = alloc_temp_vec_slot(), va1_sl = alloc_temp_vec_slot();
                int vc0_sl = alloc_temp_vec_slot(), vk_sl  = alloc_temp_vec_slot();
                uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

                uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                uint16_t kst = emit_const_int(step_e - 1);
                uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
                uint16_t iv0 = read_flop(iv_loc->slot);
                uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
                flush_dirty_flops();
                emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                uint16_t z32 = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_I32x4,
                                         emit_const_int(0), WIRE_NONE, WIRE_NONE, 0);
                uint16_t kv  = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_I8x16,
                                         emit_const_int(key), WIRE_NONE, WIRE_NONE, 0);
                uint16_t ab  = emit_simd_arr_base(&a_arr);
                uint16_t siv = emit_simd_scaled_iv(iv0, a_arr.elem_sh);
                uint16_t slm = emit_simd_scaled_iv(lim, a_arr.elem_sh);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, z32, WIRE_NONE, WIRE_NONE, va0_sl);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, z32, WIRE_NONE, WIRE_NONE, va1_sl);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, z32, WIRE_NONE, WIRE_NONE, vc0_sl);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, kv,  WIRE_NONE, WIRE_NONE, vk_sl);
                emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ab, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p0_slot);
                emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, ab, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
                flush_and_invalidate_flops();

                emit_label(lbl_vec);
                {
                    uint16_t p0  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                    uint16_t ac0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va0_sl);
                    uint16_t ac1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va1_sl);
                    uint16_t cc0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vc0_sl);
                    uint16_t ksv = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vk_sl);
                    uint16_t a0  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, p0, WIRE_NONE, WIRE_NONE, 0);
                    uint16_t a1  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, p0, WIRE_NONE, WIRE_NONE, 16);
                    ac0 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, ac0, a0, WIRE_NONE, 0);
                    ac1 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, ac1, a1, WIRE_NONE, 0);
                    uint16_t x0 = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 2, a0, ksv, WIRE_NONE, 0);
                    uint16_t x1 = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 2, a1, ksv, WIRE_NONE, 0);
                    uint16_t m0 = emit_node(OP_VCMPEQZ, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, x0, WIRE_NONE, WIRE_NONE, 0);
                    uint16_t m1 = emit_node(OP_VCMPEQZ, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, x1, WIRE_NONE, WIRE_NONE, 0);
                    cc0 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, cc0, m0, WIRE_NONE, 0);
                    cc0 = emit_node(OP_VPADAL, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, cc0, m1, WIRE_NONE, 0);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac0, WIRE_NONE, WIRE_NONE, va0_sl);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac1, WIRE_NONE, WIRE_NONE, va1_sl);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, cc0, WIRE_NONE, WIRE_NONE, vc0_sl);
                    uint16_t k32 = emit_const_int(32);
                    uint16_t np0 = emit_node(OP_ADD, FLAG_PURE, 0, p0, k32, WIRE_NONE, 0);
                    emit_node(OP_FFLOP_WR, 0, 0, np0, WIRE_NONE, WIRE_NONE, p0_slot);
                    uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                    uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, np0, ep, WIRE_NONE, 0);
                    emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
                }
                flush_and_invalidate_flops();
                {
                    uint16_t ac0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va0_sl);
                    uint16_t ac1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, va1_sl);
                    uint16_t vsm = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, VEC_I32x4, ac0, ac1, WIRE_NONE, 0);
                    uint16_t hsm = emit_node(OP_VHSUM, FLAG_PURE, VEC_I32x4, vsm, WIRE_NONE, WIRE_NONE, 0);
                    uint16_t cur = read_flop(sum_loc->slot);
                    uint16_t na  = emit_node(OP_ADD, FLAG_PURE, 0, cur, hsm, WIRE_NONE, 0);
                    if (sum_loc->type.base == TY_I32)
                        na = emit_node(OP_SXTW, FLAG_PURE, 0, na, WIRE_NONE, WIRE_NONE, 0);
                    write_flop(sum_loc->slot, na);

                    uint16_t cc0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vc0_sl);
                    uint16_t hc  = emit_node(OP_VHSUM, FLAG_PURE, VEC_I32x4, cc0, WIRE_NONE, WIRE_NONE, 0);
                    /* Each match contributed 0xFF per byte; the total is 255x. */
                    uint16_t hits = emit_node(OP_UDIV, FLAG_PURE | FLAG_NONNEG, 0, hc,
                                              emit_const_int(255), WIRE_NONE, 0);
                    uint16_t curc = read_flop(cnt_loc->slot);
                    uint16_t nc   = emit_node(OP_ADD, FLAG_PURE, 0, curc, hits, WIRE_NONE, 0);
                    if (cnt_loc->type.base == TY_I32)
                        nc = emit_node(OP_SXTW, FLAG_PURE, 0, nc, WIRE_NONE, WIRE_NONE, 0);
                    write_flop(cnt_loc->slot, nc);

                    uint16_t p0   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                    uint16_t ab2  = emit_simd_arr_base(&a_arr);
                    uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, p0, ab2, WIRE_NONE, 0);
                    write_flop(iv_loc->slot, emit_node(OP_LSR_IMM, FLAG_PURE, a_arr.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0));
                    flush_dirty_flops();
                }
                flush_and_invalidate_flops();
                emit_simd_tail_loop_stmts(body_pos, 2, iv_loc, bound_is_const, bound_c, bound_loc,
                                          lbl_rem_check, lbl_end);
                return true;
            }
        }
    }

    /* --- V8: SIMD complex dot accumulation (DFT butterfly shape) -----------
     * Matches a PAIR of scalar accumulations sharing one loaded element pair:
     *
     *   sr += A[iv] * x - B[iv] * y;    (16 tokens)
     *   si += A[iv] * y + B[iv] * x;
     *
     * x, y are loop-invariant scalars (splat once); A, B same-type FP arrays.
     * Matched TOGETHER so the (A,B) pair loads once: two accumulators, two
     * VFMA per lane per chunk, same 32-byte skeleton as V5.
     *
     * NOTE: an array-factor variant (x/y as same-iv arrays, for fissioned
     * twiddle tables) was implemented and measured: 1.29ms vs 1.16ms scalar
     * per-iter on the DFT accumulation loop. The 4-load form has no ALU
     * advantage over scalar once pointer traffic is counted. Removed. */
    if (bound_is_const && in_len == 32) {
        uint32_t s2 = simd_split_pair2(in_s, in_e);
        if (s2 == in_s + 16 &&
            g_cf.tokens[in_s].kind == TOK_IDENT &&
            g_cf.tokens[in_s + 1].kind == TOK_PLUSEQ &&
            g_cf.tokens[s2].kind == TOK_IDENT &&
            g_cf.tokens[s2 + 1].kind == TOK_PLUSEQ &&
            tok_is_arr_iv(in_s + 2, iv_name, &n0) &&
            g_cf.tokens[in_s + 6].kind == TOK_STAR &&
            g_cf.tokens[in_s + 7].kind == TOK_IDENT &&
            g_cf.tokens[in_s + 8].kind == TOK_MINUS &&
            tok_is_arr_iv(in_s + 9, iv_name, &n1) &&
            g_cf.tokens[in_s + 13].kind == TOK_STAR &&
            g_cf.tokens[in_s + 14].kind == TOK_IDENT &&
            g_cf.tokens[in_s + 15].kind == TOK_SEMI &&
            tok_is_arr_iv(s2 + 2, iv_name, &n2) &&
            g_cf.tokens[s2 + 6].kind == TOK_STAR &&
            g_cf.tokens[s2 + 7].kind == TOK_IDENT &&
            g_cf.tokens[s2 + 8].kind == TOK_PLUS &&
            tok_is_arr_iv(s2 + 9, iv_name, &n1) &&
            g_cf.tokens[s2 + 13].kind == TOK_STAR &&
            g_cf.tokens[s2 + 14].kind == TOK_IDENT &&
            g_cf.tokens[s2 + 15].kind == TOK_SEMI) {
            CfStr acc0 = tok_name(&g_cf.tokens[in_s]);
            CfStr acc1 = tok_name(&g_cf.tokens[s2]);
            CfStr xa = tok_name(&g_cf.tokens[in_s + 7]);
            CfStr xb = tok_name(&g_cf.tokens[in_s + 14]);
            CfStr ya = tok_name(&g_cf.tokens[s2 + 7]);
            CfStr yb = tok_name(&g_cf.tokens[s2 + 14]);
            CfStr an0 = tok_name(&g_cf.tokens[in_s + 2]);
            CfStr an1 = tok_name(&g_cf.tokens[in_s + 9]);
            CfStr bn0 = tok_name(&g_cf.tokens[s2 + 2]);
            CfStr bn1 = tok_name(&g_cf.tokens[s2 + 9]);
            if (!cf_str_eq(acc0, acc1) &&
                cf_str_eq(an0, bn0) && cf_str_eq(an1, bn1) &&
                cf_str_eq(xa, yb) && cf_str_eq(xb, ya)) {
                SimdArr x_arr, y_arr;
                LocalVar *sx_loc = NULL, *sy_loc = NULL;
                LocalVar *a0_loc = NULL, *a1_loc = NULL;
                int ai0 = cf_synth_find_local(acc0), ai1 = cf_synth_find_local(acc1);
                if (ai0 >= 0) a0_loc = &s_locals[ai0];
                if (ai1 >= 0) a1_loc = &s_locals[ai1];
                if (a0_loc && a1_loc && a0_loc != iv_loc && a1_loc != iv_loc &&
                    a0_loc != bound_loc && a1_loc != bound_loc &&
                    !a0_loc->on_stack && !a1_loc->on_stack &&
                    a0_loc->type.ptr_depth == 0 && a1_loc->type.ptr_depth == 0 &&
                    !a0_loc->type.is_array && !a1_loc->type.is_array &&
                    resolve_simd_arr(an0, iv_loc, bound_loc, &x_arr) &&
                    resolve_simd_arr(an1, iv_loc, bound_loc, &y_arr) &&
                    x_arr.base_ty == y_arr.base_ty &&
                    (x_arr.base_ty == TY_F32 || x_arr.base_ty == TY_F64) &&
                    a0_loc->type.base == x_arr.base_ty && a1_loc->type.base == x_arr.base_ty &&
                    simd_scalar_local(xa, iv_loc, bound_loc, x_arr.base_ty, &sx_loc) &&
                    simd_scalar_local(xb, iv_loc, bound_loc, x_arr.base_ty, &sy_loc)) {
                    /* V8EMIT-1: prologue: bounds, splats, pointers. */
                    int step_e = x_arr.lanes * 2;
                    int p0_slot = alloc_temp_int_slot();
                    int p1_slot = alloc_temp_int_slot();
                    int e_slot  = alloc_temp_int_slot();
                    int vr_sl = alloc_temp_vec_slot();
                    int vi_sl = alloc_temp_vec_slot();
                    int vx_sl = alloc_temp_vec_slot();
                    int vy_sl = alloc_temp_vec_slot();
                    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();
                    uint16_t bw0 = emit_const_int(bound_c);
                    uint16_t kst = emit_const_int(step_e - 1);
                    uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
                    uint16_t iv0 = read_flop(iv_loc->slot);
                    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);
                    uint8_t f32f = (x_arr.base_ty == TY_F32) ? FLAG_F32 : 0;
                    uint16_t vz = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT | f32f, x_arr.vec_kind,
                                            x_arr.base_ty == TY_F32 ? emit_const_f32(0.0f) : emit_const_f64(0),
                                            WIRE_NONE, WIRE_NONE, 0);
                    uint16_t xb = emit_simd_arr_base(&x_arr);
                    uint16_t yb = emit_simd_arr_base(&y_arr);
                    uint16_t siv = emit_simd_scaled_iv(iv0, x_arr.elem_sh);
                    uint16_t slm = emit_simd_scaled_iv(lim, x_arr.elem_sh);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vz, WIRE_NONE, WIRE_NONE, vr_sl);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vz, WIRE_NONE, WIRE_NONE, vi_sl);
                    {
                        uint16_t sxw = coerce_wire(read_flop(sx_loc->slot), sx_loc->type, make_type(x_arr.base_ty));
                        uint16_t syw = coerce_wire(read_flop(sy_loc->slot), sy_loc->type, make_type(x_arr.base_ty));
                        uint16_t vvx = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT | f32f, x_arr.vec_kind, sxw, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t vvy = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT | f32f, x_arr.vec_kind, syw, WIRE_NONE, WIRE_NONE, 0);
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vvx, WIRE_NONE, WIRE_NONE, vx_sl);
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vvy, WIRE_NONE, WIRE_NONE, vy_sl);
                    }
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, xb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p0_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, yb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p1_slot);
                    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, xb, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
                    flush_and_invalidate_flops();
                    emit_label(lbl_vec);
                    {
                        uint16_t p0 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                        uint16_t p1 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p1_slot);
                        uint16_t ac0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vr_sl);
                        uint16_t ac1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vi_sl);
                        uint16_t vx = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vx_sl);
                        uint16_t vy = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vy_sl);
                        uint16_t xr = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, p0, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t yr = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, p1, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t t0 = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, xr, vx, ac0, 0);
                        uint16_t m0 = emit_node(OP_VMUL, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, yr, vy, WIRE_NONE, 0);
                        ac0 = emit_node(OP_VSUB, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, t0, m0, WIRE_NONE, 0);
                        uint16_t s0 = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, xr, vy, ac1, 0);
                        ac1 = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, x_arr.vec_kind, yr, vx, s0, 0);
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac0, WIRE_NONE, WIRE_NONE, vr_sl);
                        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, ac1, WIRE_NONE, WIRE_NONE, vi_sl);
                        uint16_t k16 = emit_const_int(16);
                        emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, p0, k16, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p0_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, p1, k16, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, p1_slot);
                        uint16_t ep = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                        uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, p0, ep, WIRE_NONE, 0);
                        emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
                    }
                    flush_and_invalidate_flops();
                    {
                        uint8_t hfl = FLAG_PURE | FLAG_FLOAT | f32f;
                        uint16_t ac0 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vr_sl);
                        uint16_t ac1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vi_sl);
                        uint16_t h0 = emit_node(OP_VHSUM, hfl, x_arr.vec_kind, ac0, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t h1 = emit_node(OP_VHSUM, hfl, x_arr.vec_kind, ac1, WIRE_NONE, WIRE_NONE, 0);
                        write_flop(a0_loc->slot, emit_node(OP_FADD, hfl, 0, read_flop(a0_loc->slot), h0, WIRE_NONE, 0));
                        write_flop(a1_loc->slot, emit_node(OP_FADD, hfl, 0, read_flop(a1_loc->slot), h1, WIRE_NONE, 0));
                        uint16_t p0 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p0_slot);
                        uint16_t xb2 = emit_simd_arr_base(&x_arr);
                        uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, p0, xb2, WIRE_NONE, 0);
                        write_flop(iv_loc->slot, emit_node(OP_LSR_IMM, FLAG_PURE, x_arr.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0));
                        flush_dirty_flops();
                    }
                    flush_and_invalidate_flops();
                    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
                    return true;
                }
            }
        }
    }

    /* --- V7: SIMD two-term FMA update (integrator shape) -------------------
     * Matches a floating-point array update whose right-hand side is a sum of
     * two scaled terms - the body of a symplectic/velocity integrator:
     *
     *   (a) dst[iv] += x[iv] * s1 (+|-) y[iv] * s2;    (19 tokens)
     *   (b) dst[iv] += (x[iv] (+|-) y[iv]) * s;        (19 tokens)
     *
     * s / s1 / s2 are loop-invariant scalars broadcast once before the vector
     * loop, so the body is two fused multiply-adds.  Combined with the 16-byte
     * step above, a 3-element loop (which could never reach a 32B step) now
     * emits one vector iteration plus the exact scalar tail.
     * float and double arrays; `-=` on the destination stays scalar. */
    if (in_len == 19 && tok_is_arr_iv(in_s, iv_name, &n0) &&
        g_cf.tokens[in_s + 4].kind == TOK_PLUSEQ) {
        bool form_b = (g_cf.tokens[in_s + 5].kind == TOK_LPAREN);
        CfStr xa = {0}, ya = {0}, sa = {0}, sb = {0};
        bool sub_term = false, shape_ok = false;
        if (form_b) {
            shape_ok = tok_is_arr_iv(in_s + 6, iv_name, &xa) &&
                       (g_cf.tokens[in_s + 10].kind == TOK_PLUS ||
                        g_cf.tokens[in_s + 10].kind == TOK_MINUS) &&
                       tok_is_arr_iv(in_s + 11, iv_name, &ya) &&
                       g_cf.tokens[in_s + 15].kind == TOK_RPAREN &&
                       g_cf.tokens[in_s + 16].kind == TOK_STAR &&
                       g_cf.tokens[in_s + 17].kind == TOK_IDENT &&
                       g_cf.tokens[in_s + 18].kind == TOK_SEMI;
            if (shape_ok) {
                sub_term = (g_cf.tokens[in_s + 10].kind == TOK_MINUS);
                sa = tok_name(&g_cf.tokens[in_s + 17]);
            }
        } else {
            shape_ok = tok_is_arr_iv(in_s + 5, iv_name, &xa) &&
                       g_cf.tokens[in_s + 9].kind == TOK_STAR &&
                       g_cf.tokens[in_s + 10].kind == TOK_IDENT &&
                       (g_cf.tokens[in_s + 11].kind == TOK_PLUS ||
                        g_cf.tokens[in_s + 11].kind == TOK_MINUS) &&
                       tok_is_arr_iv(in_s + 12, iv_name, &ya) &&
                       g_cf.tokens[in_s + 16].kind == TOK_STAR &&
                       g_cf.tokens[in_s + 17].kind == TOK_IDENT &&
                       g_cf.tokens[in_s + 18].kind == TOK_SEMI;
            if (shape_ok) {
                sub_term = (g_cf.tokens[in_s + 11].kind == TOK_MINUS);
                sa = tok_name(&g_cf.tokens[in_s + 10]);
                sb = tok_name(&g_cf.tokens[in_s + 17]);
            }
        }
        SimdArr d_arr, x_arr, y_arr;
        LocalVar *s1_loc = NULL, *s2_loc = NULL;
        if (shape_ok &&
            resolve_simd_arr(n0, iv_loc, bound_loc, &d_arr) &&
            resolve_simd_arr(xa, iv_loc, bound_loc, &x_arr) &&
            resolve_simd_arr(ya, iv_loc, bound_loc, &y_arr) &&
            d_arr.base_ty == x_arr.base_ty && d_arr.base_ty == y_arr.base_ty &&
            (d_arr.base_ty == TY_F32 || d_arr.base_ty == TY_F64) &&
            simd_scalar_local(sa, iv_loc, bound_loc, d_arr.base_ty, &s1_loc) &&
            (form_b || simd_scalar_local(sb, iv_loc, bound_loc, d_arr.base_ty, &s2_loc))) {
            int step_e = simd_step_elems(bound_is_const, bound_c, d_arr.lanes, 2);
            int chunks = step_e / d_arr.lanes;
            int d_slot = alloc_temp_int_slot();
            int x_slot = alloc_temp_int_slot();
            int y_slot = alloc_temp_int_slot();
            int e_slot = alloc_temp_int_slot();
            int vs1_sl = alloc_temp_vec_slot();
            int vs2_sl = form_b ? -1 : alloc_temp_vec_slot();
            uint8_t f32f = (d_arr.base_ty == TY_F32) ? FLAG_F32 : 0;
            uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();
            uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
            uint16_t kst = emit_const_int(step_e - 1);
            uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
            uint16_t iv0 = read_flop(iv_loc->slot);
            uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
            flush_dirty_flops();
            emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

            uint16_t db = emit_simd_arr_base(&d_arr);
            uint16_t xb = emit_simd_arr_base(&x_arr);
            uint16_t yb = emit_simd_arr_base(&y_arr);
            if (!(d_arr.is_glob && x_arr.is_glob && d_arr.id != x_arr.id)) {
                emit_simd_alias_guard(db, xb, chunks * 16, lbl_rem_check);
            }
            if (!(d_arr.is_glob && y_arr.is_glob && d_arr.id != y_arr.id)) {
                emit_simd_alias_guard(db, yb, chunks * 16, lbl_rem_check);
            }
            {
                uint16_t s1w = coerce_wire(read_flop(s1_loc->slot), s1_loc->type, make_type(d_arr.base_ty));
                uint16_t v1  = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT | f32f, d_arr.vec_kind,
                                         s1w, WIRE_NONE, WIRE_NONE, 0);
                emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, v1, WIRE_NONE, WIRE_NONE, vs1_sl);
                if (!form_b) {
                    uint16_t s2w = coerce_wire(read_flop(s2_loc->slot), s2_loc->type, make_type(d_arr.base_ty));
                    if (sub_term) {
                        s2w = emit_node(OP_FNEG, FLAG_PURE | FLAG_FLOAT | f32f, 0, s2w, WIRE_NONE, WIRE_NONE, 0);
                    }
                    uint16_t v2 = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT | f32f, d_arr.vec_kind,
                                            s2w, WIRE_NONE, WIRE_NONE, 0);
                    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, v2, WIRE_NONE, WIRE_NONE, vs2_sl);
                }
            }
            uint16_t siv = emit_simd_scaled_iv(iv0, d_arr.elem_sh);
            uint16_t slm = emit_simd_scaled_iv(lim, d_arr.elem_sh);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, db, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, d_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, xb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, x_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, yb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, y_slot);
            emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, xb, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
            flush_and_invalidate_flops();
            emit_label(lbl_vec);
            {
                uint16_t dp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
                uint16_t xp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, x_slot);
                uint16_t yp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, y_slot);
                uint16_t vs1 = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vs1_sl);
                uint16_t vs2 = form_b ? WIRE_NONE
                             : emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, vs2_sl);
                for (int u = 0; u < chunks; u++) {
                    int32_t off = u * 16;
                    uint16_t vd = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, dp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vx = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, xp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vy = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, yp, WIRE_NONE, WIRE_NONE, off);
                    uint16_t vr;
                    if (form_b) {
                        uint16_t sum = emit_node(sub_term ? OP_VSUB : OP_VADD,
                                                 FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, vx, vy, WIRE_NONE, 0);
                        vr = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, sum, vs1, vd, 0);
                    } else {
                        /* vd + x*s1, then + y*s2 (s2 pre-negated for '-') */
                        uint16_t t = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, vx, vs1, vd, 0);
                        vr = emit_node(OP_VFMA, FLAG_PURE | FLAG_FLOAT, d_arr.vec_kind, vy, vs2, t, 0);
                    }
                    emit_node(OP_VSTORE, 0, d_arr.vec_kind, dp, WIRE_NONE, vr, off);
                }
                uint16_t kstp = emit_const_int(chunks * 16);
                uint16_t ndp = emit_node(OP_ADD, FLAG_PURE, 0, dp, kstp, WIRE_NONE, 0);
                uint16_t nxp = emit_node(OP_ADD, FLAG_PURE, 0, xp, kstp, WIRE_NONE, 0);
                uint16_t nyp = emit_node(OP_ADD, FLAG_PURE, 0, yp, kstp, WIRE_NONE, 0);
                uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
                emit_node(OP_FFLOP_WR, 0, 0, ndp, WIRE_NONE, WIRE_NONE, d_slot);
                emit_node(OP_FFLOP_WR, 0, 0, nxp, WIRE_NONE, WIRE_NONE, x_slot);
                emit_node(OP_FFLOP_WR, 0, 0, nyp, WIRE_NONE, WIRE_NONE, y_slot);
                uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, nxp, ep, WIRE_NONE, 0);
                emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
            }
            flush_and_invalidate_flops();
            {
                uint16_t xp   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, x_slot);
                uint16_t xb2  = emit_simd_arr_base(&x_arr);
                uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, xp, xb2, WIRE_NONE, 0);
                write_flop(iv_loc->slot, emit_node(OP_LSR_IMM, FLAG_PURE, d_arr.elem_sh, diff, WIRE_NONE, WIRE_NONE, 0));
                flush_dirty_flops();
            }
            flush_and_invalidate_flops();
            emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
            return true;
        }
    }

    return false;
}

/* --- V6: 32B/iter SIMD Conditional Min/Max Relaxation ---
 * Matches:
 *   1) T tmp = scalar + src[iv]; if (tmp < dst[iv]) dst[iv] = tmp;   (also src[iv]+scalar, >)
 *   2) if (src[iv] < dst[iv]) dst[iv] = src[iv];                     (also >)
 * Supports int32_t (VEC_I32x4), float (VEC_F32x4), double (VEC_F64x2). */
/* CF_SIMD_DEBUG=1 reports every loop the vectoriser is offered, and whether a
 * template claimed it.  The templates match on token count and shape, so the
 * only useful question is "why did this loop not match" - and a loop that does
 * not match is otherwise completely invisible.  This is the tool that answers
 * it: run it over a benchmark and read off the shapes that were rejected. */
static bool try_synth_simd_for(uint32_t in_s, uint32_t in_e, uint32_t body_pos,
                               CfStr iv_name, LocalVar *iv_loc,
                               bool bound_is_const, int64_t bound_c, LocalVar *bound_loc) {
    static int dbg = -1;
    if (dbg < 0) dbg = getenv("CF_SIMD_DEBUG") ? 1 : 0;
    /* CF_NO_SIMD=1 disables vectorisation entirely, so the value of the SIMD
     * templates can be measured instead of assumed. */
    static int no_simd = -1;
    if (no_simd < 0) no_simd = getenv("CF_NO_SIMD") ? 1 : 0;
    if (no_simd) return false;
    bool ok = try_synth_simd_for_impl(in_s, in_e, body_pos, iv_name, iv_loc,
                                      bound_is_const, bound_c, bound_loc);
    if (dbg) {
        uint32_t in_len = (in_e > in_s) ? (in_e - in_s) : 0;
        uint32_t line = (in_s < g_cf.tok_count) ? g_cf.tokens[in_s].line : 0u;
        fprintf(stderr, "[simd] %-8s L%-4u in_len=%-3u arch=%d bound_const=%d | ",
                ok ? "MATCH" : "no match", line, in_len, (int)g_cf.target_arch,
                (int)bound_is_const);
        for (uint32_t k = in_s; k < in_e && k < in_s + 14u; k++) {
            const Token *t = &g_cf.tokens[k];
            if (t->kind == TOK_IDENT || t->kind == TOK_INT)
                fprintf(stderr, "%.*s ", CF_STR_FMT(tok_text(t)));
            else
                fprintf(stderr, "<k%u> ", (unsigned)t->kind);
        }
        fprintf(stderr, "\n");
    }
    return ok;
}

static bool try_synth_simd_minmax_for(uint32_t in_s, uint32_t in_e, uint32_t body_pos,
                                      CfStr iv_name, LocalVar *iv_loc,
                                      bool bound_is_const, int64_t bound_c, LocalVar *bound_loc) {
    if (getenv("CF_NO_SIMD")) return false;   /* CF_NO_SIMD must cover EVERY vector path,
                                               * not just try_synth_simd_for, or the tool
                                               * reports "identical code" for benchmarks
                                               * whose vector ops come from here. */
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    if (g_cf.target_arch == ARCH_RV64 || g_cf.target_arch == ARCH_XTENSA ||
        g_cf.target_arch == ARCH_WASM) return false;
    if (g_cf.target_arch == ARCH_X64 && (g_cf.cli_flags & CLI_BARE_METAL)) return false;
    if (s_cur_core->num_locals + 10 >= MAX_LOCALS) return false;
    uint32_t in_len = (in_e > in_s) ? (in_e - in_s) : 0;

    CfStr dst_name = {0}, src_name = {0}, sc_name = {0};
    bool has_scalar = false;
    bool is_max = false;
    bool matched = false;

    /* Shape 1: T tmp = scalar + src[iv]; if (tmp <| > dst[iv]) dst[iv] = tmp; (26 tokens) */
    if (in_len == 26 &&
        g_cf.tokens[in_s + 1].kind == TOK_IDENT &&
        g_cf.tokens[in_s + 2].kind == TOK_ASSIGN &&
        g_cf.tokens[in_s + 9].kind == TOK_SEMI &&
        g_cf.tokens[in_s + 10].kind == TOK_KW_IF &&
        g_cf.tokens[in_s + 11].kind == TOK_LPAREN) {
        CfStr tmp_name = tok_name(&g_cf.tokens[in_s + 1]);
        bool lhs_sc = (g_cf.tokens[in_s + 3].kind == TOK_IDENT &&
                       g_cf.tokens[in_s + 4].kind == TOK_PLUS &&
                       tok_is_arr_iv(in_s + 5, iv_name, &src_name));
        bool rhs_sc = (!lhs_sc && tok_is_arr_iv(in_s + 3, iv_name, &src_name) &&
                       g_cf.tokens[in_s + 7].kind == TOK_PLUS &&
                       g_cf.tokens[in_s + 8].kind == TOK_IDENT);
        if (lhs_sc || rhs_sc) {
            sc_name = tok_name(&g_cf.tokens[lhs_sc ? (in_s + 3) : (in_s + 8)]);
            uint16_t cmpk = g_cf.tokens[in_s + 13].kind;
            CfStr dst2 = {0};
            if (tok_is_ident_eq(&g_cf.tokens[in_s + 12], tmp_name) &&
                (cmpk == TOK_LT || cmpk == TOK_GT) &&
                tok_is_arr_iv(in_s + 14, iv_name, &dst_name) &&
                g_cf.tokens[in_s + 18].kind == TOK_RPAREN &&
                tok_is_arr_iv(in_s + 19, iv_name, &dst2) &&
                cf_str_eq(dst_name, dst2) &&
                g_cf.tokens[in_s + 23].kind == TOK_ASSIGN &&
                tok_is_ident_eq(&g_cf.tokens[in_s + 24], tmp_name) &&
                g_cf.tokens[in_s + 25].kind == TOK_SEMI) {
                has_scalar = true;
                is_max = (cmpk == TOK_GT);
                matched = true;
            }
        }
    }
    /* Shape 2: if (src[iv] <|> dst[iv]) dst[iv] = src[iv]; (22 tokens) */
    if (!matched && in_len == 22 &&
        g_cf.tokens[in_s].kind == TOK_KW_IF &&
        g_cf.tokens[in_s + 1].kind == TOK_LPAREN &&
        tok_is_arr_iv(in_s + 2, iv_name, &src_name) &&
        (g_cf.tokens[in_s + 6].kind == TOK_LT || g_cf.tokens[in_s + 6].kind == TOK_GT) &&
        tok_is_arr_iv(in_s + 7, iv_name, &dst_name) &&
        g_cf.tokens[in_s + 11].kind == TOK_RPAREN) {
        CfStr dst2 = {0}, src2 = {0};
        if (tok_is_arr_iv(in_s + 12, iv_name, &dst2) && cf_str_eq(dst_name, dst2) &&
            g_cf.tokens[in_s + 16].kind == TOK_ASSIGN &&
            tok_is_arr_iv(in_s + 17, iv_name, &src2) && cf_str_eq(src_name, src2) &&
            g_cf.tokens[in_s + 21].kind == TOK_SEMI) {
            is_max = (g_cf.tokens[in_s + 6].kind == TOK_GT);
            matched = true;
        }
    }
    if (!matched) return false;

    SimdArr dst_arr, src_arr;
    if (!resolve_simd_arr(dst_name, iv_loc, bound_loc, &dst_arr) ||
        !resolve_simd_arr(src_name, iv_loc, bound_loc, &src_arr)) return false;
    if (dst_arr.base_ty != src_arr.base_ty) return false;
    if (dst_arr.base_ty != TY_I32 && dst_arr.base_ty != TY_F32 && dst_arr.base_ty != TY_F64) return false;

    LocalVar *sc_loc = NULL;
    if (has_scalar) {
        int si = cf_synth_find_local(sc_name);
        if (si < 0 || s_locals[si].on_stack || s_locals[si].type.ptr_depth != 0 ||
            s_locals[si].type.is_array || &s_locals[si] == iv_loc || &s_locals[si] == bound_loc)
            return false;
        bool is_fp = (dst_arr.base_ty == TY_F32 || dst_arr.base_ty == TY_F64);
        if (is_fp != ty_is_float(s_locals[si].type)) return false;
        sc_loc = &s_locals[si];
    }

    int step_e = dst_arr.lanes * 2; /* 32 bytes/iter */
    int d_slot = alloc_temp_int_slot();
    int s_slot = alloc_temp_int_slot();
    int e_slot = alloc_temp_int_slot();
    int v_slot = has_scalar ? alloc_temp_vec_slot() : -1;
    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

    uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
    uint16_t kst = emit_const_int(step_e - 1);
    uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
    uint16_t iv0 = read_flop(iv_loc->slot);
    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
    flush_dirty_flops();
    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

    uint16_t db = emit_simd_arr_base(&dst_arr);
    uint16_t sb = emit_simd_arr_base(&src_arr);
    if (!(dst_arr.is_glob && src_arr.is_glob && dst_arr.id != src_arr.id)) {
        emit_simd_alias_guard(db, sb, 32, lbl_rem_check);
    }
    if (has_scalar) {
        uint16_t sw = coerce_wire(read_flop(sc_loc->slot), sc_loc->type, make_type(dst_arr.base_ty));
        uint16_t vs = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sw, WIRE_NONE, WIRE_NONE, 0);
        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vs, WIRE_NONE, WIRE_NONE, v_slot);
    }
    uint16_t siv = emit_simd_scaled_iv(iv0, dst_arr.elem_sh);
    uint16_t slm = emit_simd_scaled_iv(lim, dst_arr.elem_sh);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, db, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, d_slot);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, sb, siv, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, s_slot);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, sb, slm, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, e_slot);
    flush_and_invalidate_flops();

    emit_label(lbl_vec);
    uint16_t dp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
    uint16_t sp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
    uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
    uint16_t v0  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sp, WIRE_NONE, WIRE_NONE, 0);
    uint16_t v1  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sp, WIRE_NONE, WIRE_NONE, 16);
    if (has_scalar) {
        uint16_t vs = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, v_slot);
        v0 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, v0, vs, WIRE_NONE, 0);
        v1 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, v1, vs, WIRE_NONE, 0);
    }
    uint16_t d0  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, dp, WIRE_NONE, WIRE_NONE, 0);
    uint16_t d1  = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, dp, WIRE_NONE, WIRE_NONE, 16);
    uint8_t  mop = is_max ? OP_VMAX : OP_VMIN;
    d0 = emit_node(mop, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, v0, d0, WIRE_NONE, 0);
    d1 = emit_node(mop, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, v1, d1, WIRE_NONE, 0);
    emit_node(OP_VSTORE, 0, dst_arr.vec_kind, dp, WIRE_NONE, d0, 0);
    emit_node(OP_VSTORE, 0, dst_arr.vec_kind, dp, WIRE_NONE, d1, 16);
    uint16_t k32 = emit_const_int(32);
    uint16_t dpn = emit_node(OP_ADD, FLAG_PURE, 0, dp, k32, WIRE_NONE, 0);
    uint16_t spn = emit_node(OP_ADD, FLAG_PURE, 0, sp, k32, WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, 0, 0, dpn, WIRE_NONE, WIRE_NONE, d_slot);
    emit_node(OP_FFLOP_WR, 0, 0, spn, WIRE_NONE, WIRE_NONE, s_slot);
    uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, spn, ep, WIRE_NONE, 0);
    emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
    /* Recover final scalar iv = (spn - sb) >> elem_sh */
    uint16_t sb2 = emit_simd_arr_base(&src_arr);
    uint16_t df  = emit_node(OP_SUB, FLAG_PURE, 0, spn, sb2, WIRE_NONE, 0);
    uint16_t fiv = (dst_arr.elem_sh > 0)
                 ? emit_node(OP_LSR_IMM, FLAG_PURE, 0, df, WIRE_NONE, WIRE_NONE, dst_arr.elem_sh)
                 : df;
    write_flop(iv_loc->slot, fiv);
    flush_dirty_flops();
    flush_and_invalidate_flops();
    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
    return true;
}

/* --- V6b: 32B/iter shifted-index max/min relaxation ------------------------
 * Matches the DP/update shape
 *     dst[iv] = max_int(c + src[iv - k], dst[iv]);
 * where c and k are scalar locals that the loop body does not modify and
 * src/dst are unit-stride int32/f32/f64 arrays.  Both the shift and the
 * broadcast addend are loop-invariant, so a 16-byte load from src + (iv - k)
 * is the lane-for-lane counterpart of the scalar access; the vector loop
 * stops at bound - (step-1), keeping every shifted lane in bounds. */
static bool try_synth_simd_shift_max_for(uint32_t in_s, uint32_t in_e, uint32_t body_pos,
                                         CfStr iv_name, LocalVar *iv_loc,
                                         bool bound_is_const, int64_t bound_c, LocalVar *bound_loc) {
    if (getenv("CF_NO_SIMD")) return false;
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    if (g_cf.target_arch == ARCH_RV64 || g_cf.target_arch == ARCH_XTENSA ||
        g_cf.target_arch == ARCH_WASM) return false;
    if (g_cf.target_arch == ARCH_X64 && (g_cf.cli_flags & CLI_BARE_METAL)) return false;
    if (s_cur_core->num_locals + 10 >= MAX_LOCALS) return false;
    if (in_e <= in_s || in_e - in_s > 24) return false;

    const Token *t = g_cf.tokens;
    CfStr dst_name = {0}, src_name = {0}, cmp_name = {0}, c_name = {0}, k_name = {0};
    bool is_max = false;
    uint32_t p = in_s;

    /* dst[iv] = name( ... ) ; */
    if (t[p].kind == TOK_IDENT) dst_name = tok_name(&t[p]); else return false;
    p++;
    if (t[p].kind != TOK_LBRACK || !tok_is_ident_eq(&t[p + 1], iv_name) ||
        t[p + 2].kind != TOK_RBRACK) return false;
    p += 3;
    if (t[p++].kind != TOK_ASSIGN) return false;
    if (t[p].kind != TOK_IDENT) return false;
    CfStr fn = tok_name(&t[p]);
    is_max = cf_str_eq(fn, CF_STR_LIT("max")) || cf_str_eq(fn, CF_STR_LIT("max_int")) ||
             cf_str_eq(fn, CF_STR_LIT("max_i32"));
    bool is_min = cf_str_eq(fn, CF_STR_LIT("min")) || cf_str_eq(fn, CF_STR_LIT("min_int"));
    if (!is_max && !is_min) return false;
    p++;
    if (t[p++].kind != TOK_LPAREN) return false;

    /* c + src[iv - k], or the commutative src[iv - k] + c */
    bool sc_first = (t[p].kind == TOK_IDENT && t[p + 1].kind == TOK_PLUS);
    if (sc_first) {
        c_name = tok_name(&t[p]);
        p += 2;
    }
    if (t[p].kind != TOK_IDENT || t[p + 1].kind != TOK_LBRACK ||
        !tok_is_ident_eq(&t[p + 2], iv_name) || t[p + 3].kind != TOK_MINUS ||
        t[p + 4].kind != TOK_IDENT || t[p + 5].kind != TOK_RBRACK) return false;
    src_name = tok_name(&t[p]);
    k_name = tok_name(&t[p + 4]);
    p += 6;
    if (sc_first) {
        if (t[p++].kind != TOK_COMMA) return false;
    } else {
        if (t[p++].kind != TOK_PLUS) return false;
        c_name = tok_name(&t[p++]);
        if (t[p++].kind != TOK_COMMA) return false;
    }
    /* The compared array need not be the stored-to array: knapsack writes
     * row[w] but takes max(..., prev[w]). */
    if (t[p].kind != TOK_IDENT) return false;
    cmp_name = tok_name(&t[p]);
    p++;
    if (t[p].kind != TOK_LBRACK || !tok_is_ident_eq(&t[p + 1], iv_name) ||
        t[p + 2].kind != TOK_RBRACK) return false;
    p += 3;
    if (t[p++].kind != TOK_RPAREN || t[p++].kind != TOK_SEMI || p != in_e) return false;

    SimdArr dst_arr, src_arr, cmp_arr;
    if (!resolve_simd_arr(dst_name, iv_loc, bound_loc, &dst_arr) ||
        !resolve_simd_arr(src_name, iv_loc, bound_loc, &src_arr) ||
        !resolve_simd_arr(cmp_name, iv_loc, bound_loc, &cmp_arr)) return false;
    if (dst_arr.base_ty != src_arr.base_ty || dst_arr.base_ty != cmp_arr.base_ty) return false;
    if (dst_arr.base_ty != TY_I32 && dst_arr.base_ty != TY_F32 && dst_arr.base_ty != TY_F64) return false;

    int ci = cf_synth_find_local(c_name), ki = cf_synth_find_local(k_name);
    if (ci < 0 || ki < 0) return false;
    LocalVar *c_loc = &s_locals[ci], *k_loc = &s_locals[ki];
    if (c_loc->on_stack || c_loc->type.ptr_depth != 0 || c_loc->type.is_array ||
        c_loc == iv_loc || c_loc == bound_loc) return false;
    if (k_loc->on_stack || k_loc->type.ptr_depth != 0 || k_loc->type.is_array ||
        k_loc == iv_loc || k_loc == bound_loc || ty_is_float(k_loc->type)) return false;
    bool is_fp = (dst_arr.base_ty == TY_F32 || dst_arr.base_ty == TY_F64);
    if (is_fp != ty_is_float(c_loc->type)) return false;
    if (ident_modified_in_tokens(in_s, in_e, c_name) ||
        ident_modified_in_tokens(in_s, in_e, k_name)) return false;

    int step_e = dst_arr.lanes * 2; /* 32 bytes/iter */
    int d_slot = alloc_temp_int_slot(), s_slot = alloc_temp_int_slot();
    int e_slot = alloc_temp_int_slot(), c_slot = alloc_temp_int_slot();
    int v_slot = alloc_temp_vec_slot();
    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

    uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
    uint16_t kst = emit_const_int(step_e - 1);
    uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, kst, WIRE_NONE, 0);
    uint16_t iv0 = read_flop(iv_loc->slot);
    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
    flush_dirty_flops();
    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

    uint16_t db = emit_simd_arr_base(&dst_arr);
    uint16_t sb = emit_simd_arr_base(&src_arr);
    uint16_t cb = emit_simd_arr_base(&cmp_arr);
    if (!(dst_arr.is_glob && src_arr.is_glob && dst_arr.id != src_arr.id)) {
        emit_simd_alias_guard(db, sb, 32, lbl_rem_check);
    }
    if (!(dst_arr.is_glob && cmp_arr.is_glob && dst_arr.id != cmp_arr.id)) {
        emit_simd_alias_guard(db, cb, 32, lbl_rem_check);
    }
    uint16_t sw = coerce_wire(read_flop(c_loc->slot), c_loc->type, make_type(dst_arr.base_ty));
    uint16_t vs = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sw, WIRE_NONE, WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, vs, WIRE_NONE, WIRE_NONE, v_slot);

    uint16_t kv  = read_flop(k_loc->slot);
    uint16_t siv = emit_simd_scaled_iv(iv0, dst_arr.elem_sh);
    uint16_t slm = emit_simd_scaled_iv(lim, dst_arr.elem_sh);
    uint16_t skv = emit_simd_scaled_iv(kv, dst_arr.elem_sh);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, db, siv, WIRE_NONE, 0),
              WIRE_NONE, WIRE_NONE, d_slot);
    uint16_t sbase = emit_node(OP_ADD, FLAG_PURE, 0, sb, siv, WIRE_NONE, 0);
    uint16_t ebase = emit_node(OP_ADD, FLAG_PURE, 0, sb, slm, WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_SUB, FLAG_PURE, 0, sbase, skv, WIRE_NONE, 0),
              WIRE_NONE, WIRE_NONE, s_slot);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_SUB, FLAG_PURE, 0, ebase, skv, WIRE_NONE, 0),
              WIRE_NONE, WIRE_NONE, e_slot);
    emit_node(OP_FFLOP_WR, 0, 0, emit_node(OP_ADD, FLAG_PURE, 0, cb, siv, WIRE_NONE, 0),
              WIRE_NONE, WIRE_NONE, c_slot);
    flush_and_invalidate_flops();

    emit_label(lbl_vec);
    uint16_t dp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, d_slot);
    uint16_t sp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s_slot);
    uint16_t ep = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, e_slot);
    uint16_t cp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, c_slot);
    uint16_t a0 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sp, WIRE_NONE, WIRE_NONE, 0);
    uint16_t a1 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, sp, WIRE_NONE, WIRE_NONE, 16);
    uint16_t bc = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, v_slot);
    a0 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, a0, bc, WIRE_NONE, 0);
    a1 = emit_node(OP_VADD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, a1, bc, WIRE_NONE, 0);
    uint16_t d0 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, cp, WIRE_NONE, WIRE_NONE, 0);
    uint16_t d1 = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, cp, WIRE_NONE, WIRE_NONE, 16);
    uint8_t mop = is_max ? OP_VMAX : OP_VMIN;
    d0 = emit_node(mop, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, a0, d0, WIRE_NONE, 0);
    d1 = emit_node(mop, FLAG_PURE | FLAG_FLOAT, dst_arr.vec_kind, a1, d1, WIRE_NONE, 0);
    emit_node(OP_VSTORE, 0, dst_arr.vec_kind, dp, WIRE_NONE, d0, 0);
    emit_node(OP_VSTORE, 0, dst_arr.vec_kind, dp, WIRE_NONE, d1, 16);
    uint16_t k32 = emit_const_int(32);
    uint16_t dpn = emit_node(OP_ADD, FLAG_PURE, 0, dp, k32, WIRE_NONE, 0);
    uint16_t spn = emit_node(OP_ADD, FLAG_PURE, 0, sp, k32, WIRE_NONE, 0);
    uint16_t cpn = emit_node(OP_ADD, FLAG_PURE, 0, cp, k32, WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, 0, 0, dpn, WIRE_NONE, WIRE_NONE, d_slot);
    emit_node(OP_FFLOP_WR, 0, 0, spn, WIRE_NONE, WIRE_NONE, s_slot);
    emit_node(OP_FFLOP_WR, 0, 0, cpn, WIRE_NONE, WIRE_NONE, c_slot);
    uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, spn, ep, WIRE_NONE, 0);
    /* Advance the induction variable inside the loop body, before the back edge,
     * so the scalar tail starts at the first element the vector loop did not do. */
    uint16_t ivr = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, iv_loc->slot);
    uint16_t kstep = emit_const_int(step_e);
    uint16_t niv = emit_node(OP_ADD, FLAG_PURE, 0, ivr, kstep, WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, 0, 0, niv, WIRE_NONE, WIRE_NONE, iv_loc->slot);
    emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
    flush_and_invalidate_flops();
    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc, lbl_rem_check, lbl_end);
    if (getenv("CF_SIMD_DEBUG")) {
        fprintf(stderr, "[simd] V6b MATCH L%u: %.*s[%.*s - k] max\n",
                g_cf.tokens[in_s].line, CF_STR_FMT(dst_name), CF_STR_FMT(src_name));
    }
    return true;
}

static bool expr_has_short_circuit(uint32_t pos, uint16_t end_tok) {
    int depth = 0;
    bool found = false;
    while (g_cf.tokens[pos].kind != TOK_EOF) {
        uint16_t tk = g_cf.tokens[pos].kind;
        if (tk == TOK_LPAREN || tk == TOK_LBRACK) {
            depth++;
        } else if (tk == TOK_RPAREN || tk == TOK_RBRACK) {
            if (depth == 0) {
                if (tk == end_tok) break;
                return false;
            }
            depth--;
        } else if (depth == 0) {
            if (tk == end_tok) break;
            if (tk == TOK_LAND || tk == TOK_LOR) found = true;
            else if (tk == TOK_COMMA || tk == TOK_QUEST || tk == TOK_COLON ||
                     tk == TOK_ASSIGN || (tk >= TOK_PLUSEQ && tk <= TOK_RSHIFTEQ)) {
                return false;
            }
        }
        pos++;
    }
    return found;
}

static bool scan_next_top_op(uint32_t pos, uint16_t stop_tok, uint16_t target_op) {
    int depth = 0;
    while (g_cf.tokens[pos].kind != TOK_EOF) {
        uint16_t tk = g_cf.tokens[pos].kind;
        if (tk == TOK_LPAREN || tk == TOK_LBRACK) depth++;
        else if (tk == TOK_RPAREN || tk == TOK_RBRACK) {
            if (depth == 0) return false;
            depth--;
        } else if (depth == 0) {
            if (tk == target_op) return true;
            if (tk == stop_tok || tk == TOK_SEMI) return false;
        }
        pos++;
    }
    return false;
}
