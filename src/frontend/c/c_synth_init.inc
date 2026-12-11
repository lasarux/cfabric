
/* ============================================================================
 * Statement & Local Declaration Synthesis
 * ============================================================================ */
static uint32_t parse_glob_init_into(uint32_t data_off, CType *ty, bool standalone);

static void emit_zero_stack_bytes(uint32_t stack_off, uint32_t sz) {
    uint16_t base = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                              WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)stack_off);
    if (cf_bulk_mem_ok() && sz > 64) {
        emit_node(OP_MEM_BLOCK, 0, 0, base, WIRE_NONE, WIRE_NONE, (int32_t)sz);
        return;
    }
    if (cf_batches_object_ir() && sz > 4) {
        emit_node(OP_MEM_BLOCK, 0, 0, base, WIRE_NONE, WIRE_NONE, (int32_t)sz);
        return;
    }
    uint16_t z = emit_const_int(0);
    uint32_t off = 0;
    if (!cf_target_ilp32()) {
        while (off + 8 <= sz) {
            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), base, WIRE_NONE, z, (int32_t)off);
            off += 8;
        }
    }
    while (off + 4 <= sz) {
        emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I32, 0), base, WIRE_NONE, z, (int32_t)off);
        off += 4;
    }
    while (off < sz) {
        emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0), base, WIRE_NONE, z, (int32_t)off);
        off++;
    }
}


static bool is_init_array(CType type) {
    return type.is_array && !type.ptr_to_arr;
}

typedef struct {
    CType type;
    uint32_t offset;
    uint32_t next;
} InitFrame;

#define INIT_MAX_FRAMES 64

typedef struct {
    InitFrame *frames;   /* INIT_MAX_FRAMES of them */
    unsigned depth;
    uint32_t count;
    bool allow_flexible;
} InitCursor;

/* Frames for the cursors of the initializers being parsed, one block per
 * cursor, innermost first.  Nested initializers recurse, so the blocks are
 * kept off the stack, and spare ones are reused. */
typedef struct InitFrameBlock {
    struct InitFrameBlock *next;
    InitFrame frames[INIT_MAX_FRAMES];
} InitFrameBlock;

static InitFrameBlock *s_init_blocks, *s_spare_init_blocks;

static InitCursor open_init_cursor(CType type, uint32_t offset) {
    InitFrameBlock *block = s_spare_init_blocks;
    if (block) {
        s_spare_init_blocks = block->next;
    } else {
        block = malloc(sizeof(*block));
        if (!block) cf_die((int)cur_line(), "cannot allocate initializer state");
    }
    block->next = s_init_blocks;
    s_init_blocks = block;
    block->frames[0] = (InitFrame){type, offset, 0};
    return (InitCursor){.frames = block->frames, .depth = 1};
}

static void close_init_cursor(void) {
    InitFrameBlock *block = s_init_blocks;
    s_init_blocks = block->next;
    block->next = s_spare_init_blocks;
    s_spare_init_blocks = block;
}

static void close_all_init_cursors(void) {
    while (s_init_blocks) close_init_cursor();
}

typedef struct {
    CType type;
    uint32_t offset;
    uint32_t repeat;
    uint32_t stride;
    const StructField *field;
} InitSlot;

static InitSlot init_array_slot(InitCursor *cursor, uint32_t lo, uint32_t hi) {
    InitFrame *frame = &cursor->frames[cursor->depth - 1];
    if (!is_init_array(frame->type)) cf_die((int)cur_line(), "index designator requires an array");
    if (hi == UINT32_MAX || (frame->type.array_len && hi >= frame->type.array_len))
        cf_die((int)cur_line(), "excess elements in array initializer");
    CType type = cf_deref_type(frame->type);
    uint32_t size = cf_type_size(type);
    if ((uint64_t)(hi + 1) * size + frame->offset > UINT32_MAX)
        cf_die((int)cur_line(), "array initializer offset is too large");
    frame->next = hi + 1;
    if (cursor->depth == 1 && frame->next > cursor->count) cursor->count = frame->next;
    return (InitSlot){type, frame->offset + lo * size, hi - lo, size, NULL};
}

static InitSlot init_field_slot(InitCursor *cursor, const StructDef *record, uint32_t index) {
    InitFrame *frame = &cursor->frames[cursor->depth - 1];
    const StructField *field = &record->fields[index];
    frame->next = record->is_union ? record->num_fields : index + 1;
    if (is_init_array(field->type) && !field->type.array_len &&
        (!cursor->allow_flexible || cursor->depth != 1))
        cf_die((int)cur_line(), "cannot initialize a flexible array member");
    return (InitSlot){field->type, frame->offset + field->offset, 0, 0, field};
}

static void init_enter(InitCursor *cursor, InitSlot slot) {
    if (cursor->depth == INIT_MAX_FRAMES)
        cf_die((int)cur_line(), "too many nested initializer designators");
    cursor->frames[cursor->depth++] = (InitFrame){slot.type, slot.offset, 0};
}

static InitSlot init_field_designator(InitCursor *cursor, CfStr name) {
    for (;;) {
        InitFrame *frame = &cursor->frames[cursor->depth - 1];
        if (!ty_is_struct(frame->type)) cf_die((int)cur_line(), "field designator requires a struct or union");
        const StructDef *record = type_record(frame->type);
        RecordMember member = require_field(record, name);
        InitSlot slot = init_field_slot(cursor, record, member.index);
        if (slot.field == member.field) return slot;
        init_enter(cursor, slot);
    }
}

static InitSlot init_designated_slot(InitCursor *cursor) {
    cursor->depth = 1;
    for (;;) {
        InitSlot slot;
        if (peek_kind() == TOK_DOT) {
            cf_token_pos++;
            if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected field name after '.'");
            slot = init_field_designator(cursor, tok_name(cur_tok()));
            cf_token_pos++;
        } else {
            cf_token_pos++;
            int64_t lo = cf_parse_const_expr(), hi = lo;
            if (peek_kind() == TOK_ELLIPSIS) {
                cf_token_pos++;
                hi = cf_parse_const_expr();
            }
            expect_tok(TOK_RBRACK, "']' in array designator");
            if (lo < 0) cf_die((int)cur_line(), "negative array designator [%lld]", (long long)lo);
            if (hi < lo || hi >= UINT32_MAX)
                cf_die((int)cur_line(), "invalid array designator range [%lld ... %lld]",
                       (long long)lo, (long long)hi);
            slot = init_array_slot(cursor, (uint32_t)lo, (uint32_t)hi);
        }
        if (peek_kind() != TOK_DOT && peek_kind() != TOK_LBRACK) {
            expect_tok(TOK_ASSIGN, "'=' after initializer designator");
            return slot;
        }
        if (slot.repeat) cf_die((int)cur_line(), "an array range must end the initializer designator");
        init_enter(cursor, slot);
    }
}

static InitSlot init_next_slot(InitCursor *cursor) {
    if (peek_kind() == TOK_DOT || peek_kind() == TOK_LBRACK) return init_designated_slot(cursor);
    for (;;) {
        InitFrame *frame = &cursor->frames[cursor->depth - 1];
        if (is_init_array(frame->type)) {
            uint32_t len = frame->type.array_len;
            if (!len || frame->next < len) return init_array_slot(cursor, frame->next, frame->next);
            if (cursor->depth == 1) cf_die((int)cur_line(), "excess elements in array initializer");
        } else {
            const StructDef *record = type_record(frame->type);
            uint32_t index = frame->next;
            while (index < record->num_fields && record->fields[index].bit_size &&
                   !record->fields[index].name.len) index++;
            if (index < record->num_fields) return init_field_slot(cursor, record, index);
            if (cursor->depth == 1) cf_die((int)cur_line(), "excess elements in struct initializer");
        }
        cursor->depth--;
    }
}

/* A string literal initializing an array of its element size. */
static const Token *array_init_string(CType type) {
    const Token *string = cur_tok() + (peek_kind() == TOK_LBRACE);
    if (!is_init_array(type) || type.ptr_depth || type.inner_shape || !is_string_token(string)) return NULL;
    CType element = cf_array_element(type);
    if (ty_is_ptr_or_arr(element)) return NULL;
    switch (element.base) {
    case TY_I8: case TY_U8: case TY_I16: case TY_U16: case TY_I32: case TY_U32:
        return cf_type_size(element) == cf_type_size(string_element_type(string)) ? string : NULL;
    default:
        return NULL;
    }
}

static void consume_array_init_string(const Token *string) {
    bool braced = string != cur_tok();
    cf_token_pos += braced ? 2 : 1;
    if (braced) {
        if (peek_kind() == TOK_COMMA) cf_token_pos++;
        expect_tok(TOK_RBRACE, "'}' after string initializer");
    }
}

static InitSlot init_elide_braces(InitCursor *cursor, InitSlot slot, CType value) {
    while (is_init_array(slot.type) || ty_is_struct(slot.type)) {
        if (array_init_string(slot.type) || (ty_is_struct(value) && value.base == slot.type.base &&
                                        ty_is_struct(slot.type)))
            break;
        if (slot.repeat) cf_die((int)cur_line(), "an aggregate range initializer requires braces");
        init_enter(cursor, slot);
        slot = init_next_slot(cursor);
    }
    return slot;
}

static ExprVal synth_scalar_initializer(void) {
    bool braced = peek_kind() == TOK_LBRACE;
    if (braced) cf_token_pos++;
    ExprVal value = synth_assign();
    if (braced) {
        if (peek_kind() == TOK_COMMA) cf_token_pos++;
        expect_tok(TOK_RBRACE, "'}' after scalar initializer");
    }
    return value;
}

static void parse_local_aggregate(uint32_t off, CType type) {
    CF_CHECK_STACK();
    uint16_t base = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
    const Token *string = array_init_string(type);
    if (string) {
        consume_array_init_string(string);
        CType element = cf_array_element(type);
        uint32_t count = string->len + 1u, unit = cf_type_size(element);
        LVal lv = {LV_MEM, 0, base, WIRE_NONE, 0, 0, element};
        for (uint32_t i = 0; i < count && i < type.array_len; i++, lv.offset += (int32_t)unit)
            emit_mem_store(lv, emit_const_int(string_unit(string, i)));
        return;
    }
    InitCursor cursor = open_init_cursor(type, off);
    expect_tok(TOK_LBRACE, "'{' in aggregate initializer");
    while (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
        InitSlot slot = init_next_slot(&cursor);
        bool braces = peek_kind() == TOK_LBRACE;
        bool aggregate = is_init_array(slot.type) || ty_is_struct(slot.type);
        ExprVal value = {0};
        if (!braces && peek_kind() == TOK_STR) slot = init_elide_braces(&cursor, slot, make_type(TY_VOID));
        if (!array_init_string(slot.type) && !(braces && aggregate)) {
            value = synth_scalar_initializer();
            if (!braces) slot = init_elide_braces(&cursor, slot, value.type);
        }
        uint32_t size = cf_type_size(slot.type);
        LVal lv = slot.field ? member_lval(slot.field, base)
                             : (LVal){LV_MEM, 0, base, WIRE_NONE, 0, 0, slot.type};
        lv.offset = (int32_t)(slot.offset - off);
        if ((braces && aggregate) || array_init_string(slot.type)) {
            emit_zero_stack_bytes(slot.offset, size);
            parse_local_aggregate(slot.offset, slot.type);
        } else {
            if (ty_is_struct(slot.type)) emit_struct_copy(lval_address(lv), value.wire, size);
            else emit_mem_store(lv, convert_value(value.wire, value.type, slot.type));
        }
        if (slot.repeat) {
            uint16_t source = lval_address(lv);
            for (uint32_t i = 0; i < slot.repeat; i++) {
                lv.offset += (int32_t)slot.stride;
                emit_struct_copy(lval_address(lv), source, size);
            }
        }
        if (peek_kind() != TOK_COMMA) break;
        cf_token_pos++;
    }
    expect_tok(TOK_RBRACE, "'}'");
    close_init_cursor();
}

/* During array sizing, an unbraced expression may initialize a whole record
 * or its first scalar member. Parse its type and discard the generated IR. */
static CType initializer_value_type(void) {
    IPCore saved_core = *s_cur_core;
    uint32_t nodes = g_cf.node_count, constants = g_cf.const_count, labels = g_cf.label_count;
    uint32_t saved_vars = save_var_cache();
    CType result = synth_assign().type;
    /* The probe may have grown the slot buffer. Only its new slots are discarded. */
    saved_core.slots = s_cur_core->slots;
    saved_core.slot_capacity = s_cur_core->slot_capacity;
    *s_cur_core = saved_core;
    g_cf.node_count = nodes;
    g_cf.const_count = constants;
    g_cf.label_count = labels > s_user_lbl_highwater ? labels : s_user_lbl_highwater;
    drop_var_cache(saved_vars, true);
    return result;
}

/* Size an unsized array before reserving storage. The cursor accounts for
 * explicit indices and continuation within a designated nested subobject. */
static uint32_t count_brace_elements(CType type) {
    InitCursor cursor = open_init_cursor(type, 0);
    uint32_t saved = cf_token_pos++;
    while (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
        InitSlot slot = init_next_slot(&cursor);
        if (peek_kind() == TOK_STR) {
            init_elide_braces(&cursor, slot, make_type(TY_VOID));
        } else if (peek_kind() != TOK_LBRACE && (is_init_array(slot.type) || ty_is_struct(slot.type))) {
            CType value = initializer_value_type();
            init_elide_braces(&cursor, slot, value);
        }
        uint32_t depth = 0;
        while (peek_kind() != TOK_EOF) {
            uint16_t k = peek_kind();
            if (!depth && (k == TOK_COMMA || k == TOK_RBRACE)) break;
            if (k == TOK_LPAREN || k == TOK_LBRACK || k == TOK_LBRACE) depth++;
            else if (k == TOK_RPAREN || k == TOK_RBRACK || k == TOK_RBRACE) {
                if (!depth) cf_die((int)cur_line(), "unbalanced array initializer");
                depth--;
            }
            cf_token_pos++;
        }
        if (peek_kind() != TOK_COMMA) break;
        cf_token_pos++;
    }
    cf_token_pos = saved;
    close_init_cursor();
    return cursor.count;
}

static uint32_t object_alignment(CType type, uint8_t requested) {
    uint32_t align = cf_type_align(type);
    return align > requested ? align : requested;
}

static uint32_t reserve_local_storage(CType type, uint8_t requested) {
    uint32_t align = object_alignment(type, requested);
    uint32_t off = (s_cur_core->local_mem_bytes + align - 1) & ~(align - 1);
    s_cur_core->local_mem_bytes = off + cf_type_size(type);
    return off;
}

/* Large arrays of constant scalars or flat records can be copied from one
 * literal. Keep the scan conservative so dynamic or nested initializers
 * retain the normal run-time evaluation and sequencing. */
static bool can_pack_array_initializer(void) {
    unsigned depth = 1;
    for (uint32_t i = cf_token_pos + 1; i < g_cf.tok_count; i++) {
        const Token *t = &g_cf.tokens[i];
        switch (t->kind) {
        case TOK_LBRACE:
            if (++depth > 2) return false;
            break;
        case TOK_RBRACE:
            if (!--depth) return true;
            break;
        case TOK_INT: case TOK_CHAR: case TOK_KW_TRUE: case TOK_KW_FALSE:
        case TOK_KW_INT: case TOK_KW_LONG: case TOK_KW_SHORT: case TOK_KW_CHAR:
        case TOK_KW_UNSIGNED: case TOK_KW_SIGNED:
        case TOK_PLUS: case TOK_MINUS: case TOK_COMMA: case TOK_LPAREN: case TOK_RPAREN:
            break;
        case TOK_DOT:
        case TOK_ASSIGN:
            if (depth != 2) return false;
            break;
        case TOK_IDENT: {
            if (g_cf.tokens[i - 1].kind == TOK_DOT) break;
            if (g_cf.tokens[i - 1].kind == TOK_LPAREN &&
                g_cf.tokens[i + 1].kind == TOK_RPAREN && cf_is_type_start(i)) break;
            CfStr name = tok_name(t);
            if (cf_synth_find_local(name) >= 0 || cf_synth_find_symbol(SYM_ENUM, name) < 0 ||
                g_cf.tokens[i + 1].kind == TOK_LPAREN) return false;
            break;
        }
        default:
            return false;
        }
    }
    return false;
}

static void init_local_aggregate(uint32_t off, CType type) {
    uint32_t size = cf_type_size(type);
    if (cf_batches_object_ir() && g_cf.allow_buffer_growth && is_init_array(type) &&
        size >= 512 && size <= DATA_ARENA_SIZE && peek_kind() == TOK_LBRACE &&
        can_pack_array_initializer()) {
        uint32_t first = g_cf.global_init_count;
        parse_glob_init_into(0, &type, false);
        uint32_t offset = cf_reserve_literal(size);
        unsigned char *data = (unsigned char *)g_cf.str_pool + offset;
        memset(data, 0, size);
        for (uint32_t i = first; i < g_cf.global_init_count; i++) {
            const GlobalInit *init = &g_cf.global_inits[i];
            uint32_t width = cf_mem_width(init->mem_kind);
            if (init->data_off > size || width > size - init->data_off ||
                (init->sym_kind != INIT_VALUE && init->sym_kind != INIT_MASKED_BYTE))
                cf_die((int)cur_line(), "invalid constant array initializer");
            unsigned char *bytes = data + init->data_off;
            if (init->sym_kind == INIT_MASKED_BYTE) {
                *bytes = (uint8_t)((*bytes & ~init->sym_id) | init->val);
            } else {
                for (uint32_t b = 0; b < width; b++)
                    bytes[b] = (uint8_t)((uint64_t)init->val >> (b * 8));
            }
        }
        g_cf.global_init_count = first;
        uint16_t dest = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                  WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
        uint16_t src = emit_node(OP_STR_ADDR, FLAG_PURE, 0,
                                 WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)offset);
        emit_struct_copy(dest, src, size);
        return;
    }
    emit_zero_stack_bytes(off, size);
    parse_local_aggregate(off, type);
}

static LVal synth_compound_literal(CType type) {
    if (is_init_array(type) && !type.array_len) {
        const Token *string = array_init_string(type);
        type.array_len = string ? (uint32_t)string->len + 1u : count_brace_elements(type);
    }
    uint32_t off = reserve_local_storage(type, 0);
    uint16_t addr = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                              WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
    LVal lv = { LV_MEM, 0, addr, WIRE_NONE, 0, 0, type };
    if (type.is_array || ty_is_struct(type)) {
        init_local_aggregate(off, type);
    } else {
        ExprVal value = synth_scalar_initializer();
        emit_mem_store(lv, convert_value(value.wire, value.type, type));
    }
    return lv;
}

static void add_local_var(CfStr name, CType ty, bool has_init, uint8_t alignment) {
    /* `T a[] = {...}` / `char a[] = "..."`: the declarator has no length, so
     * take it from the initializer before deciding how much stack to reserve. */
    if (has_init && ty.is_array && ty.array_len == 0) {
        const Token *string = array_init_string(ty);
        if (string) ty.array_len = (uint32_t)string->len + 1u;
        else if (peek_kind() == TOK_LBRACE) ty.array_len = count_brace_elements(ty);
    }

    LocalVar *v = push_local(name);
    v->type        = ty;
    v->global_idx  = -1;

    bool stack_needed = alignment || ty.is_array || ty_is_struct(ty) ||
                        atomic_object(ty) || cf_volatile_qualified(ty) || ty_is_quad(ty) ||
                        ty_is_wide_int(ty) || is_escaped_name(name);
    if (stack_needed) {
        v->on_stack  = 1;
        v->stack_off = reserve_local_storage(ty, alignment);
    } else {
        if (s_cur_core->num_locals == MAX_LOCALS) cf_die((int)cur_line(), "Flip-Flop slot overflow");
        bool is_fp = ty_is_float(ty);
        uint16_t slot = cf_add_core_slot(s_cur_core, (FlopSlot){
            .is_fp = is_fp, .is_f32 = ty_is_f32(ty),
        });
        cf_flop_count(s_cur_core, is_fp);
        v->on_stack = 0;
        v->slot     = slot;
        s_var_wire[slot]  = WIRE_NONE;
        s_var_dirty[slot] = 0;
    }

    if (has_init) {
        if ((peek_kind() == TOK_LBRACE && (ty.is_array || ty_is_struct(ty))) || array_init_string(ty)) {
            init_local_aggregate(v->stack_off, ty);
        } else {
            ExprVal iv = synth_scalar_initializer();
            if (v->on_stack) {
                uint16_t base = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                          WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)v->stack_off);
                if (ty_is_struct(ty)) {
                    emit_object_copy(base, iv.wire, cf_type_size(ty), volatile_mem_aux(ty), 0);
                } else {
                    uint16_t w = convert_value(iv.wire, iv.type, ty);
                    LVal lv = { LV_MEM, 0, base, WIRE_NONE, 0, 0, ty };
                    emit_mem_store(lv, w);
                }
            } else {
                uint16_t w = convert_value(iv.wire, iv.type, ty);
                write_flop(v->slot, w);
            }
        }
    }
}


static void merge_function_nullability(FnNullability *dst, const FnNullability *src) {
    for (unsigned i = 0; i < CF_PARAM_WORDS; i++)
        dst->nonnull_params[i] |= src->nonnull_params[i];
    dst->returns_nonnull |= src->returns_nonnull;
}

static FnNullability function_nullability(FnSig sig, const DeclAttributes *attrs) {
    FnNullability result = {
        .returns_nonnull = sig.ret_type.ptr_depth && attrs->nullability.returns_nonnull,
    };
    bool has_param_contract = attrs->nonnull_all;
    for (unsigned w = 0; w < CF_PARAM_WORDS; w++)
        has_param_contract |= attrs->nullability.nonnull_params[w] != 0;
    if (!has_param_contract) return result;
    for (unsigned i = 0; i < sig.num_params; i++) {
        if (!g_cf.param_types[sig.param_offset + i].ptr_depth) continue;
        uint64_t bit = UINT64_C(1) << (i % 64);
        if (attrs->nonnull_all || (attrs->nullability.nonnull_params[i / 64] & bit))
            result.nonnull_params[i / 64] |= bit;
    }
    return result;
}

/* Register (or refresh) an extern *object*: `extern int x;`.  Its address
 * comes from dlsym at run time (or from the link symbol table), and uses of the
 * name load/store at the object's real type. */
static void register_extern_var(CfStr name, CType ty, DeclAttributes attrs) {
    int eid = cf_synth_find_symbol(SYM_EXTERN, name);
    bool seen = eid >= 0;
    if (!seen) {
        if (g_cf.extern_count >= MAX_EXTERNS) cf_die((int)cur_line(), "too many externs");
        eid = (int)g_cf.extern_count++;
        memset(&g_cf.externs[eid], 0, sizeof(g_cf.externs[eid]));
        cf_str_terminate(g_cf.externs[eid].name, name);
        sym_index_add(SYM_EXTERN, eid, name);
    }
    ExternFn *symbol = &g_cf.externs[eid];
    int gid = cf_synth_find_symbol(SYM_GLOBAL, name);
    if (seen && !symbol->is_var)
        cf_die((int)cur_line(), "redefinition of '%.*s' as a different kind of symbol",
               CF_STR_FMT(name));
    /* Virtual-header declarations are deliberately overridable, so only a
     * real object definition is checked for a conflicting type. */
    if (gid >= 0 && !cf_type_compatible(g_cf.globals[gid].type, ty))
        cf_die((int)cur_line(), "conflicting types for '%.*s'", CF_STR_FMT(name));
    if ((symbol->is_var && symbol->thread_local != attrs.thread_local) ||
        (gid >= 0 && g_cf.globals[gid].thread_local != attrs.thread_local))
        cf_die((int)cur_line(), "conflicting thread storage for '%.*s'", CF_STR_FMT(name));
    symbol->is_var = 1;
    symbol->ret_type = ty;
    symbol->weak |= attrs.weak;
    symbol->thread_local = attrs.thread_local;
    symbol->visibility = cf_merge_visibility(symbol->visibility, attrs.visibility);
    if (gid >= 0) g_cf.globals[gid].weak |= attrs.weak;
}

static void synth_local_decl(void) {
    bool is_stat = false;
    bool is_ext  = false;
    DeclAttributes common = {0};
    CType base = cf_parse_type_spec_attrs(&is_ext, &is_stat, &common);
    if (common.thread_local && !is_ext)
        cf_die((int)cur_line(), "local thread-local definitions are unsupported");
    if (peek_kind() == TOK_SEMI) {
        cf_token_pos++;   /* enum { ... }; / struct S { ... }; declares no object */
        return;
    }
    for (;;) {
        DeclAttributes attrs = common;
        CType ty = base;
        cf_parse_pointer_stars(&ty);
        CfStr name;
        if (is_fn_ptr_declarator()) {
            CType fpt;
            cf_try_parse_fn_ptr_decl(ty, &name, &fpt, NULL);
            ty = fpt;
            if (!name.len) cf_die((int)cur_line(), "expected variable name");
        } else {
            if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected variable name");
            name = tok_name(cur_tok());
            cf_token_pos++;
            parse_attributes(&attrs);
            if (is_ext && peek_kind() != TOK_LPAREN && !is_function_type(ty)) {
                /* `extern int x;` at block scope declares an object that lives
                 * somewhere else.  It must NOT become a fresh local: Doom's
                 * `RunTic` has `extern boolean advancedemo;` and an
                 * uninitialised local there restarted the demo every tic.
                 * Arrays are common here too (`extern int forwardmove[2];`). */
                for (;;) {
                    cf_parse_array_dimensions(&ty, false);
                    parse_attributes(&attrs);
                    register_extern_var(name, ty, attrs);
                    if (peek_kind() != TOK_COMMA) break;
                    cf_token_pos++;
                    ty = base;
                    attrs = common;
                    cf_parse_pointer_stars(&ty);
                    if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected extern name");
                    name = tok_name(cur_tok());
                    cf_token_pos++;
                }
                expect_tok(TOK_SEMI, "';' after extern declaration");
                return;
            }
        }
        /* Block-scope function prototype: `extern void f(void);` or a
         * plain `void f(void);`. A declaration, not an object -- register
         * it in the extern table so calls resolve by name. */
        if (peek_kind() == TOK_LPAREN || is_function_type(ty)) {
            if (s_check_span_declarations) s_object_span_mutates_decls = true;
            FnSig sig = cf_parse_fn_parameters(ty, NULL);
            parse_attributes(&attrs);
            expect_tok(TOK_SEMI, "';' after extern declaration");
            int eid = cf_synth_find_symbol(SYM_EXTERN, name);
            if (eid < 0) {
                if (g_cf.extern_count >= MAX_EXTERNS) cf_die((int)cur_line(), "too many externs");
                eid = (int)g_cf.extern_count++;
                memset(&g_cf.externs[eid], 0, sizeof(g_cf.externs[eid]));
                cf_str_terminate(g_cf.externs[eid].name, name);
                sym_index_add(SYM_EXTERN, eid, name);
            }
            if (attrs.thread_local)
                cf_die((int)cur_line(), "_Thread_local requires an object declaration");
            g_cf.externs[eid].weak |= attrs.weak;
            g_cf.externs[eid].ret_type   = sig.ret_type;
            g_cf.externs[eid].param_offset = sig.param_offset;
            g_cf.externs[eid].num_params = sig.num_params;
            g_cf.externs[eid].is_variadic = sig.is_variadic;
            g_cf.externs[eid].visibility = cf_merge_visibility(g_cf.externs[eid].visibility, attrs.visibility);
            FnNullability nullability = function_nullability(sig, &attrs);
            merge_function_nullability(&g_cf.externs[eid].nullability, &nullability);
            if (attrs.no_inline) {
                int cid = cf_synth_find_symbol(SYM_CORE, name);
                if (cid >= 0) g_cf.cores[cid].no_inline = true;
            }
            return;
        }
        cf_parse_array_dimensions(&ty, false);
        /* A binding declared in this block may not be declared again;
         * a binding from an enclosing block may be shadowed. */
        if (local_redefined_in_scope(name))
            cf_die((int)cur_line(), "redefinition of '%.*s'", CF_STR_FMT(name));
        parse_attributes(&attrs);
        if (attrs.packed)
            cf_die((int)cur_line(), "packed attribute must be applied to a struct, union or field");
        bool has_init = false;
        if (peek_kind() == TOK_ASSIGN) {
            cf_token_pos++;
            has_init = true;
        }
        if (is_stat) {
            if (g_cf.global_count >= MAX_GLOBALS) cf_die((int)cur_line(), "too many static/global variables");
            int gi = (int)g_cf.global_count++;
            GlobalVar *gv = &g_cf.globals[gi];
            memset(gv, 0, sizeof(*gv));
            gv->is_static = 1;
            gv->has_init = has_init;
            snprintf(gv->name, sizeof(gv->name), "__sl_%u_%.*s",
                     s_static_local_seq++, CF_STR_FMT(name));
            sym_index_add(SYM_GLOBAL, gi, cf_str_cstr(gv->name));
            uint32_t al = object_alignment(ty, attrs.alignment);
            gv->alignment = (uint8_t)al;
            g_cf.data_used = (g_cf.data_used + al - 1) & ~(al - 1);
            gv->data_off = g_cf.data_used;
            LocalVar *lv = push_local(name);
            memset(lv, 0, sizeof(*lv));
            lv->type        = ty;
            lv->global_idx  = (int16_t)gi;
            gv->type = ty;
            gv->byte_size = has_init ? parse_glob_init_into(gv->data_off, &ty, true) : cf_type_size(ty);
            lv->type = gv->type = ty;
            if (gv->byte_size > DATA_ARENA_SIZE - g_cf.data_used)
                cf_die((int)cur_line(), "global data arena overflow");
            g_cf.data_used += gv->byte_size;
        } else {
            add_local_var(name, ty, has_init, attrs.alignment);
        }
        if (peek_kind() == TOK_COMMA) { cf_token_pos++; continue; }
        break;
    }
    expect_tok(TOK_SEMI, "';' after declaration");
}

static void synth_block_in_scope(ExprVal *value, bool same_scope) {
    expect_tok(TOK_LBRACE, "'{'");
    uint32_t prev_locals = s_local_count;
    uint32_t prev_scope = s_scope_current;
    uint32_t prev_type_scope = cf_synth_scope_enter();
    if (!same_scope) s_scope_current = ++s_scope_next;
    ExprVal empty = {WIRE_NONE, make_type(TY_VOID)};
    if (value) *value = empty;
    while (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
        if (value) *value = empty;
        if (cf_is_static_assert()) {
            cf_parse_static_assert();
        } else if (peek_kind() == TOK_KW_TYPEDEF) {
            cf_parse_typedef_decl();
        } else if (cf_is_type_start(cf_token_pos)) {
            synth_local_decl();
        } else {
            synth_stmt_value(value);
        }
    }
    expect_tok(TOK_RBRACE, "'}'");
    flush_dirty_flops();
    s_local_count = prev_locals;
    s_scope_current = prev_scope;
    cf_synth_scope_leave(prev_type_scope);
}

static void synth_block(ExprVal *value) {
    synth_block_in_scope(value, false);
}

/* ============================================================================
 * General Counted `for`-Loop Unroller Helpers
 * Supports:
 *   A. Full unrolling for tiny constant-trip loops (1..4 trips, e.g. 3D/4D loops)
 *   B. 2x unrolling for constant even-trip inner loops (e.g. for (i=0; i<64; i++))
 *   C. 4x unrolling + 1x remainder for tight branch-free strided inner loops
 * ============================================================================ */
static uint32_t skip_for_body_stmt(uint32_t pos) {
    uint16_t k = g_cf.tokens[pos].kind;
    if (k == TOK_LBRACE) {
        int depth = 0;
        uint32_t p = pos;
        while (g_cf.tokens[p].kind != TOK_EOF) {
            if (g_cf.tokens[p].kind == TOK_LBRACE) depth++;
            else if (g_cf.tokens[p].kind == TOK_RBRACE) {
                depth--;
                if (depth == 0) return p + 1;
            }
            p++;
        }
        return 0;
    }
    if (k == TOK_KW_IF || k == TOK_KW_FOR || k == TOK_KW_WHILE ||
        k == TOK_KW_DO || k == TOK_KW_SWITCH || k == TOK_EOF) {
        return 0;
    }
    int pdepth = 0;
    uint32_t p = pos;
    while (g_cf.tokens[p].kind != TOK_EOF) {
        uint16_t tk = g_cf.tokens[p].kind;
        if (tk == TOK_LPAREN || tk == TOK_LBRACK) pdepth++;
        else if (tk == TOK_RPAREN || tk == TOK_RBRACK) { if (pdepth > 0) pdepth--; }
        else if (tk == TOK_SEMI && pdepth == 0) return p + 1;
        else if (tk == TOK_LBRACE || tk == TOK_RBRACE) return 0;
        p++;
    }
    return 0;
}

static bool ident_modified_in_tokens(uint32_t start, uint32_t end, CfStr name) {
    for (uint32_t p = start; p < end; p++) {
        if (!tok_is_ident_eq(&g_cf.tokens[p], name)) continue;
        if (p > start) {
            uint16_t prev = g_cf.tokens[p - 1].kind;
            if (prev == TOK_INC || prev == TOK_DEC || prev == TOK_AMP) return true;
        }
        if (p + 1 < end) {
            uint16_t next = g_cf.tokens[p + 1].kind;
            if (next == TOK_ASSIGN || (next >= TOK_PLUSEQ && next <= TOK_RSHIFTEQ) ||
                next == TOK_INC || next == TOK_DEC) return true;
        }
    }
    return false;
}

static void scan_for_body_features(uint32_t start, uint32_t end,
                                   bool *has_nested, bool *has_ctrl, bool *has_cont,
                                   bool *has_branch, bool *has_call, bool *has_decl, bool *has_jump) {
    *has_nested = *has_ctrl = *has_cont = *has_branch = *has_call = *has_decl = false;
    *has_jump = false;
    for (uint32_t p = start; p < end; p++) {
        uint16_t tk = g_cf.tokens[p].kind;
        if (tk == TOK_KW_FOR || tk == TOK_KW_WHILE || tk == TOK_KW_DO || tk == TOK_KW_SWITCH) {
            *has_nested = true;
        } else if (tk == TOK_KW_GOTO || tk == TOK_KW_CASE || tk == TOK_KW_DEFAULT ||
                   (tk == TOK_IDENT && g_cf.tokens[p + 1].kind == TOK_COLON)) {
            /* An enclosing switch can jump directly to a label in the loop. */
            *has_jump = true;
        } else if (tk == TOK_KW_BREAK || tk == TOK_KW_RETURN) {
            *has_ctrl = true;
        } else if (tk == TOK_KW_CONTINUE) {
            *has_ctrl = true;
            *has_cont = true;
        } else if (tk == TOK_KW_IF || tk == TOK_KW_ELSE || tk == TOK_QUEST ||
                   tk == TOK_LAND || tk == TOK_LOR) {
            *has_branch = true;
        } else if (tk == TOK_IDENT && p + 1 < end && g_cf.tokens[p + 1].kind == TOK_LPAREN) {
            /* Hardware math builtins (sqrt/fabs/floor/abs) are 1-insn pure ops, not calls */
            if (!tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("sqrt")) &&
                !tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("sqrtf")) &&
                !tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("fabs")) &&
                !tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("fabsf")) &&
                !tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("floor")) &&
                !tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("floorf")) &&
                !tok_is_ident_eq(&g_cf.tokens[p], CF_STR_LIT("abs"))) {
                *has_call = true;
            }
        } else if (cf_is_type_start(p)) {
            *has_decl = true;
        }
    }
}

static bool is_unroll_int_var(const LocalVar *lv) {
    return lv && !lv->on_stack && lv->type.ptr_depth == 0 && !lv->type.is_array &&
           (lv->type.base == TY_I32 || lv->type.base == TY_I64);
}

/* Current compile-time value of a local, when its Flip-Flop wire is already a
 * folded OP_CONST.  This is what makes `for (j = i + 1; j < 3; j++)` unrollable:
 * while the enclosing loop is being unrolled, `i` is a literal, so the inner
 * loop has a constant trip count too -- and only then do the `px[j]` indices
 * become constants, which is the precondition for pass_sroa to promote the
 * array to Flip-Flops instead of leaving it in the stack frame. */
static bool slot_const_value(uint16_t slot, int64_t *out) {
    if (slot >= MAX_LOCALS) return false;
    uint16_t w = s_var_wire[slot];
    if (w == WIRE_NONE || w >= g_cf.node_count) return false;
    const Node *n = &g_cf.nodes[w];
    if (n->op != OP_CONST || (n->flags & FLAG_FLOAT) || n->imm < 0) return false;
    *out = g_cf.consts[n->imm];
    return true;
}

static int alloc_temp_int_slot(void) {
    if (s_cur_core->num_locals == MAX_LOCALS) cf_die((int)cur_line(), "too many locals");
    uint16_t sl = cf_add_core_slot(s_cur_core, (FlopSlot){0});
    cf_flop_count(s_cur_core, 0);
    return sl;
}

static int alloc_temp_vec_slot(void) {
    if (s_cur_core->num_locals == MAX_LOCALS) cf_die((int)cur_line(), "too many locals");
    uint16_t sl = cf_add_core_slot(s_cur_core, (FlopSlot){.is_fp = 1, .is_vec = 1});
    cf_flop_count(s_cur_core, 1);
    return sl;
}

/* ============================================================================
 * General 128-bit SIMD Auto-Vectorizer (NEON on ARM64 / SSE2+SSE4.1 on x86-64)
 * Vectorizes unit-stride counted loops (local pointers, stack & global arrays):
 *   V1. 64B/iter SIMD fill:            dst[i] = val;
 *   V2. 64B/iter SIMD array copy:      dst[i] = src[i];
 *   V3. 64B/iter SIMD in-place op:     dst[i] |= / &= / ^= / += / -= / *= src[i];
 *   V4. 32B/iter SIMD SAXPY & binop:   y[i] += a * x[i];  dst[i] = a[i] op b[i];
 *   V5. 32B/iter SIMD sum & dot:       acc += a[i];  acc += a[i] * b[i];
 *   V7. 16B/32B-per-iter 2-term FMA:   dst[i] += x[i]*s1 (+|-) y[i]*s2;
 *                                      dst[i] += (x[i] (+|-) y[i]) * s;
 *   V6b. 32B/iter shifted max/min:     dst[i] = max(c + src[i-k], cmp[i]);
 *                                      c and k are loop-invariant scalars.
 * Includes runtime overlap checks and exact 1x scalar remainder loops.
 *
 * Step width is chosen by simd_step_elems(): long and runtime bounds keep the
 * 32B/64B step, while a short constant trip count shrinks to one 16-byte vector
 * so the loop enters the vector body at all and the scalar tail covers the odd
 * element.  Note that this does *not* pay for the 3-element arrays of an N-body
 * integrator: a 3-trip loop only yields 1.5 vector iterations, and because
 * addressing is already folded into each scalar load/store, the saved accesses
 * are outweighed by the pointer and induction-variable setup.  Closing that gap
 * needs the arrays register-resident in paired vector slots, not a wider step.
 * ============================================================================ */
typedef struct {
    bool    is_glob;
    bool    on_stack;
    int     id;       /* local slot, stack offset, or global idx */
    uint16_t base_ty;
    uint8_t elem_sz;
    uint8_t elem_sh;
    uint8_t vec_kind;
    uint8_t lanes;
} SimdArr;

static bool resolve_simd_arr(CfStr name, const LocalVar *iv_loc,
                             const LocalVar *bound_loc, SimdArr *out) {
    CType ty;
    int li = cf_synth_find_local(name);
    if (li >= 0) {
        LocalVar *lv = &s_locals[li];
        if (lv == iv_loc || lv == bound_loc) return false;
        ty = lv->type;
        if (!lv->on_stack && ty.ptr_depth == 1 && !ty.is_array) {
            out->is_glob = false; out->on_stack = false; out->id = lv->slot;
        } else if (lv->on_stack && ty.is_array && ty.ptr_depth == 0 && ty.inner_shape == 0) {
            out->is_glob = false; out->on_stack = true; out->id = (int)lv->stack_off;
        } else {
            return false;
        }
    } else {
        int gi = cf_synth_find_symbol(SYM_GLOBAL, name);
        if (gi < 0) return false;
        ty = g_cf.globals[gi].type;
        if (!ty.is_array || ty.ptr_depth != 0 || ty.inner_shape != 0) return false;
        out->is_glob = true; out->on_stack = false; out->id = gi;
    }
    if (ty.volatile_quals) return false;
    out->base_ty = ty.base;
    switch (ty.base) {
    case TY_U8:  case TY_I8:  out->elem_sz = 1; out->elem_sh = 0; out->vec_kind = VEC_I8x16; out->lanes = 16; return true;
    case TY_I32: case TY_U32: out->elem_sz = 4; out->elem_sh = 2; out->vec_kind = VEC_I32x4; out->lanes = 4;  return true;
    case TY_I64: case TY_U64: out->elem_sz = 8; out->elem_sh = 3; out->vec_kind = VEC_I64x2; out->lanes = 2;  return true;
    case TY_F32:              out->elem_sz = 4; out->elem_sh = 2; out->vec_kind = VEC_F32x4; out->lanes = 4;  return true;
    case TY_F64:              out->elem_sz = 8; out->elem_sh = 3; out->vec_kind = VEC_F64x2; out->lanes = 2;  return true;
    default: return false;
    }
}

static uint16_t emit_simd_arr_base(const SimdArr *a) {
    if (a->is_glob)  return emit_node(OP_GLOB_ADDR,  FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)g_cf.globals[a->id].data_off);
    if (a->on_stack) return emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)a->id);
    return read_flop(a->id);
}

static uint16_t emit_simd_scaled_iv(uint16_t iv_w, uint8_t sh) {
    if (sh == 0) return iv_w;
    return emit_node(OP_SHL_IMM, FLAG_PURE, sh, iv_w, WIRE_NONE, WIRE_NONE, 0);
}

/* Elements consumed per vector iteration.  The SIMD templates default to
 * 2 chunks of 16 bytes (32B/iter) or 4 chunks (64B/iter) so that long trips
 * amortise the loop overhead.  A short counted loop - e.g. the 3-element
 * position/velocity updates of an N-body integrator - can never satisfy
 * `iv < bound - (step-1)` at those widths, so it falls straight through to the
 * scalar remainder and is never vectorised at all.  When the trip count is a
 * small known constant, shrink the step to a single 16-byte vector (one
 * VEC_F64x2 / VEC_F32x4 register) so one vector iteration runs and the exact
 * scalar tail covers the odd element.  Long and runtime bounds are unchanged. */
static int simd_step_elems(bool bound_is_const, int64_t bound_c, uint8_t lanes, int chunks) {
    if (bound_is_const && bound_c > 0 && bound_c < (int64_t)lanes * chunks) return (int)lanes;
    return (int)lanes * chunks;
}

/* Loop-invariant scalar that may be broadcast into a vector: a plain local of
 * exactly the array's element type (no widening/narrowing), not the loop
 * induction variable or its bound. */
static bool simd_scalar_local(CfStr name, const LocalVar *iv_loc, const LocalVar *bound_loc,
                              uint16_t want_base, LocalVar **out) {
    int i = cf_synth_find_local(name);
    if (i < 0) return false;
    LocalVar *lv = &s_locals[i];
    if (lv->on_stack || lv->type.ptr_depth != 0 || lv->type.is_array) return false;
    if (lv == iv_loc || lv == bound_loc) return false;
    if (lv->type.base != want_base) return false;
    *out = lv;
    return true;
}

static void emit_simd_alias_guard(uint16_t dst_b, uint16_t src_b, int64_t min_gap, uint32_t lbl_fallback) {
    /* Fall back to scalar if dst != src AND (uintptr_t)(dst - src) < min_gap (overlapping forward copy!) */
    uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, dst_b, src_b, WIRE_NONE, 0);
    uint16_t k0   = emit_const_int(0);
    uint16_t kgap = emit_const_int(min_gap);
    uint16_t is_eq  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, diff, k0, WIRE_NONE, 0);
    uint16_t is_far = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, diff, kgap, WIRE_NONE, 0);
    uint16_t safe   = emit_node(OP_OR,  FLAG_PURE | FLAG_BOOL, 0, is_eq, is_far, WIRE_NONE, 0);
    flush_dirty_flops();
    emit_node(OP_BRZ, 0, 0, safe, WIRE_NONE, WIRE_NONE, (int32_t)lbl_fallback);
}

static void emit_simd_tail_loop_stmts(uint32_t body_pos, int stmts, LocalVar *iv_loc,
                                bool bound_is_const, int64_t bound_c, LocalVar *bound_loc,
                                uint32_t lbl_rem_check, uint32_t lbl_end) {
    uint32_t lbl_rem = alloc_label();
    emit_label(lbl_rem_check);
    {
        uint16_t iv_r = read_flop(iv_loc->slot);
        uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
        uint16_t cr   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv_r, bw_r, WIRE_NONE, 0);
        flush_dirty_flops();
        emit_node(OP_BRZ, 0, 0, cr, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
    }
    flush_and_invalidate_flops();
    emit_label(lbl_rem);
    cf_token_pos = body_pos;
    for (int st = 0; st < stmts; st++) synth_stmt();
    {
        uint16_t cur  = read_flop(iv_loc->slot);
        uint16_t k1   = emit_const_int(1);
        uint16_t nxt  = emit_node(OP_ADD, FLAG_PURE, 0, cur, k1, WIRE_NONE, 0);
        write_flop(iv_loc->slot, nxt);
        uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
        uint16_t cr2  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nxt, bw_r, WIRE_NONE, 0);
        flush_dirty_flops();
        emit_node(OP_BRNZ, 0, 0, cr2, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem);
        flush_and_invalidate_flops();
    }
    emit_label(lbl_end);
}

static void emit_simd_tail_loop(uint32_t body_pos, LocalVar *iv_loc,
                                bool bound_is_const, int64_t bound_c, LocalVar *bound_loc,
                                uint32_t lbl_rem_check, uint32_t lbl_end) {
    emit_simd_tail_loop_stmts(body_pos, 1, iv_loc, bound_is_const, bound_c, bound_loc,
                             lbl_rem_check, lbl_end);
}

/* --- V8: 16B/iter SIMD masked blit ----------------------------------------
 *   *dst = *src ? *src : *dst;   (or  ? mask :)
 *   src += ss;  dst += sd;
 * Both pointers walk with runtime steps; the vector body runs only while the
 * steps are exactly +1 (hflip's -1 falls back to the scalar tail) and while
 * dst does not overlap src from above.  The ternary becomes a lane mask:
 *   m = (src == 0) per byte,  out = m ? dst : src   (or  m ? dst : maskvec)
 * which is VCEQ + a couple of bitwise selects. */
static bool blit_tok(uint32_t *p, uint32_t end, uint16_t kind) {
    if (*p >= end || g_cf.tokens[*p].kind != kind) return false;
    (*p)++;
    return true;
}
static bool blit_ident(uint32_t *p, uint32_t end, CfStr *out) {
    if (*p >= end || g_cf.tokens[*p].kind != TOK_IDENT) return false;
    *out = tok_name(&g_cf.tokens[*p]);
    (*p)++;
    return true;
}

static bool try_synth_simd_blit(uint32_t in_s, uint32_t in_e, uint32_t body_pos,
                               LocalVar *iv_loc,
                               bool bound_is_const, int64_t bound_c, LocalVar *bound_loc) {
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    if (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) return false;
    if (g_cf.target_arch == ARCH_X64 && (g_cf.cli_flags & CLI_BARE_METAL)) return false;
    if (s_cur_core->num_locals + 10 >= MAX_LOCALS) return false;
    if (g_cf.node_count + 1024 >= MAX_NODES) return false;

    uint32_t p = in_s;
    CfStr pd_name, ps_name, val_name = {0}, ss_name, sd_name;
    bool mask_mode = false;

    if (!blit_tok(&p, in_e, TOK_STAR) || !blit_ident(&p, in_e, &pd_name) ||
        !blit_tok(&p, in_e, TOK_ASSIGN) || !blit_tok(&p, in_e, TOK_STAR) ||
        !blit_ident(&p, in_e, &ps_name) || !blit_tok(&p, in_e, TOK_QUEST))
        return false;
    if (p < in_e && g_cf.tokens[p].kind == TOK_STAR) {
        /* *src ? *src : *dst */
        CfStr again;
        p++;
        if (!blit_ident(&p, in_e, &again) || !cf_str_eq(again, ps_name)) return false;
    } else {
        /* *src ? mask : *dst */
        if (!blit_ident(&p, in_e, &val_name)) return false;
        mask_mode = true;
    }
    CfStr pd_again;
    if (!blit_tok(&p, in_e, TOK_COLON) || !blit_tok(&p, in_e, TOK_STAR) ||
        !blit_ident(&p, in_e, &pd_again) || !cf_str_eq(pd_again, pd_name) ||
        !blit_tok(&p, in_e, TOK_SEMI))
        return false;

    CfStr ps_again;
    if (!blit_ident(&p, in_e, &ps_again) || !cf_str_eq(ps_again, ps_name) ||
        !blit_tok(&p, in_e, TOK_PLUSEQ) || !blit_ident(&p, in_e, &ss_name) ||
        !blit_tok(&p, in_e, TOK_SEMI))
        return false;
    CfStr pd_again2;
    if (!blit_ident(&p, in_e, &pd_again2) || !cf_str_eq(pd_again2, pd_name) ||
        !blit_tok(&p, in_e, TOK_PLUSEQ) || !blit_ident(&p, in_e, &sd_name) ||
        !blit_tok(&p, in_e, TOK_SEMI))
        return false;
    if (p != in_e) return false;

    SimdArr dst, src;
    if (!resolve_simd_arr(pd_name, iv_loc, bound_loc, &dst) ||
        !resolve_simd_arr(ps_name, iv_loc, bound_loc, &src))
        return false;
    if (dst.is_glob || src.is_glob || dst.on_stack || src.on_stack) return false;
    if (dst.vec_kind != VEC_I8x16 || src.vec_kind != VEC_I8x16) return false;

    int ssi = cf_synth_find_local(ss_name), sdi = cf_synth_find_local(sd_name);
    if (ssi < 0 || sdi < 0) return false;
    LocalVar *ssl = &s_locals[ssi], *sdl = &s_locals[sdi];
    if (ssl->on_stack || ssl->type.ptr_depth != 0 || ssl->type.is_array) return false;
    if (sdl->on_stack || sdl->type.ptr_depth != 0 || sdl->type.is_array) return false;

    uint16_t mask_slot = 0;
    if (mask_mode) {
        int mi = cf_synth_find_local(val_name);
        if (mi < 0) return false;
        LocalVar *ml = &s_locals[mi];
        if (ml->on_stack || ml->type.ptr_depth != 0 || ml->type.is_array) return false;
        mask_slot = ml->slot;
    }

    int cur_end = alloc_temp_int_slot();
    int vec_slot = mask_mode ? alloc_temp_vec_slot() : 0;
    uint32_t lbl_vec = alloc_label(), lbl_rem_check = alloc_label(), lbl_end = alloc_label();

    flush_dirty_flops();

    uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
    uint16_t k15 = emit_const_int(15);
    uint16_t lim = emit_node(OP_SUB, FLAG_PURE, 0, bw0, k15, WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, 0, 0, lim, WIRE_NONE, WIRE_NONE, (int32_t)cur_end);
    if (mask_mode) {
        uint16_t mw = read_flop(mask_slot);
        uint16_t mv = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_I8x16,
                                mw, WIRE_NONE, WIRE_NONE, 0);
        emit_node(OP_FFLOP_WR, FLAG_FLOAT, 0, mv, WIRE_NONE, WIRE_NONE, (int32_t)vec_slot);
    }

    /* Steps must be exactly +1: the vector body walks forward by 16. */
    uint16_t ss = read_flop(ssl->slot);
    uint16_t sd = read_flop(sdl->slot);
    uint16_t k1 = emit_const_int(1);
    uint16_t cs = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, ss, k1, WIRE_NONE, 0);
    uint16_t cd = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, sd, k1, WIRE_NONE, 0);
    uint16_t bad = emit_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, cs, cd, WIRE_NONE, 0);
    flush_dirty_flops();
    emit_node(OP_BRNZ, 0, 0, bad, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

    emit_simd_alias_guard(read_flop(dst.id), read_flop(src.id), 16, lbl_rem_check);

    uint16_t iv0 = read_flop(iv_loc->slot);
    uint16_t c0 = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim, WIRE_NONE, 0);
    flush_dirty_flops();
    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

    flush_and_invalidate_flops();
    emit_label(lbl_vec);
    {
        uint16_t sp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)src.id);
        uint16_t dp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)dst.id);
        uint16_t vs = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, sp, WIRE_NONE, WIRE_NONE, 0);
        uint16_t vd = emit_node(OP_VLOAD, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, dp, WIRE_NONE, WIRE_NONE, 0);
        uint16_t m  = emit_node(OP_VCMPEQZ, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, vs, WIRE_NONE, WIRE_NONE, 0);
        uint16_t sel;
        if (mask_mode) {
            uint16_t mv = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)vec_slot);
            uint16_t t0 = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 2, vd, mv, WIRE_NONE, 0);
            uint16_t t1 = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 0, t0, m, WIRE_NONE, 0);
            sel = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 2, mv, t1, WIRE_NONE, 0);
        } else {
            uint16_t t0 = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 0, m, vd, WIRE_NONE, 0);
            sel = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 1, vs, t0, WIRE_NONE, 0);
        }
        emit_node(OP_VSTORE, 0, VEC_I8x16, dp, WIRE_NONE, sel, 0);

        uint16_t k16 = emit_const_int(16);
        uint16_t nsp = emit_node(OP_ADD, FLAG_PURE, 0, sp, k16, WIRE_NONE, 0);
        uint16_t ndp = emit_node(OP_ADD, FLAG_PURE, 0, dp, k16, WIRE_NONE, 0);
        emit_node(OP_FFLOP_WR, 0, 0, nsp, WIRE_NONE, WIRE_NONE, (int32_t)src.id);
        emit_node(OP_FFLOP_WR, 0, 0, ndp, WIRE_NONE, WIRE_NONE, (int32_t)dst.id);

        uint16_t ivr = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)iv_loc->slot);
        uint16_t niv = emit_node(OP_ADD, FLAG_PURE, 0, ivr, k16, WIRE_NONE, 0);
        emit_node(OP_FFLOP_WR, 0, 0, niv, WIRE_NONE, WIRE_NONE, (int32_t)iv_loc->slot);
        uint16_t ep = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cur_end);
        uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, niv, ep, WIRE_NONE, 0);
        emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_vec);
    }
    flush_and_invalidate_flops();
    emit_simd_tail_loop(body_pos, iv_loc, bound_is_const, bound_c, bound_loc,
                        lbl_rem_check, lbl_end);
    return true;
}

static bool tok_is_arr_iv(uint32_t pos, CfStr iv_name, CfStr *out_name) {
    if (g_cf.tokens[pos].kind != TOK_IDENT ||
        g_cf.tokens[pos + 1].kind != TOK_LBRACK ||
        !tok_is_ident_eq(&g_cf.tokens[pos + 2], iv_name) ||
        g_cf.tokens[pos + 3].kind != TOK_RBRACK) return false;
    *out_name = tok_name(&g_cf.tokens[pos]);
    return true;
}
