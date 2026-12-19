#include "internal.h"
#include "cfabric_ir.h"
#include "diag.h"
#include <limits.h>

/* Bindings use the lexical indices assigned in check.c. Immutable scalars
 * stay on wires. Mutable scalars and control-flow joins use flip-flops.
 * Slices and wide integers have two components. Records and fixed arrays
 * live in addressable storage owned by the caller or current frame. */
typedef uint16_t Wire;
typedef struct {
    RsTypeKind kind;
    int id;
    RsTypeKind elem;
    int elem_id;
    size_t len;
} Type;

typedef struct {
    Type type;
    Wire w, hi; /* hi also caches a packed word for immutable byte arrays */
} Value;

typedef struct {
    Value value;
    bool slots;
    Wire live;
    int drop;
} Binding;

typedef struct Loop {
    struct Loop *parent;
    const RsStmt *stmt;
    unsigned base, next, end;
} Loop;

typedef struct {
    uint32_t size, align;
    uint32_t *offsets;
    bool busy;
} Layout;

typedef struct {
    RsModule *mod;
    const RsFn *fn;
    IPCore *core;
    Layout *records, *tuples, *enums;
    int *drops;
    bool *evaluating;
    Binding locals[256];
    unsigned count;
    Loop *loop;
    Wire result;
    unsigned unroll;
    RsSpan span;
} Lower;

static Value expression(Lower *l, const RsExpr *e);
static Value block(Lower *l, const RsBlock *b, Type expected);
static void statement(Lower *l, const RsStmt *s);
static void return_value(Lower *l, Value v);

static bool named(const char *s, size_t n, const char *name) {
    return n == strlen(name) && !memcmp(s, name, n);
}

static Type type(RsTypeKind kind, int id) { return (Type){.kind = kind, .id = id}; }
static Type scalar(RsTypeKind kind) { return type(kind, -1); }
static Type expr_type(const RsExpr *e) {
    return (Type){e->type, e->struct_id, e->elem_type, e->elem_struct_id, e->array_len};
}
static Type field_type(const RsStructField *f) {
    return (Type){f->type, f->struct_id, f->elem_type, f->elem_struct_id, f->array_len};
}
static Type element(Lower *l, Type t) {
    if (t.kind == RS_TY_SLICE) {
        const RsSliceDef *s = &l->mod->slices[t.id];
        return type(s->elem_type, s->elem_struct_id);
    }
    if (t.kind == RS_TY_PTR) {
        const RsPtrDef *p = &l->mod->ptrs[t.id];
        return type(p->elem_type, p->elem_struct_id);
    }
    return type(t.elem, t.elem_id);
}
static Value value(Type t, Wire w) { return (Value){t, w, WIRE_NONE}; }
static Value unit(void) { return value(scalar(RS_TY_VOID), WIRE_NONE); }
static bool wide(Type t) { return t.kind == RS_TY_I128 || t.kind == RS_TY_U128; }
static bool pair(Type t) { return wide(t) || t.kind == RS_TY_SLICE; }
static bool fp(Type t) { return t.kind == RS_TY_F32 || t.kind == RS_TY_F64; }
static bool uns(Type t) {
    return (t.kind >= RS_TY_U8 && t.kind <= RS_TY_USIZE) || t.kind == RS_TY_U128 ||
           t.kind == RS_TY_BOOL || t.kind == RS_TY_PTR;
}
static bool record(Lower *l, Type t) {
    return t.kind == RS_TY_STRUCT || t.kind == RS_TY_TUPLE || t.kind == RS_TY_ARRAY ||
           (t.kind == RS_TY_ENUM && l->mod->enums[t.id].has_any_payload);
}
static CType abi_type(Type t) {
    static const uint8_t bases[] = {
        [RS_TY_VOID] = TY_VOID, [RS_TY_BOOL] = TY_BOOL, [RS_TY_I8] = TY_I8,
        [RS_TY_I16] = TY_I16, [RS_TY_I32] = TY_I32, [RS_TY_I64] = TY_I64,
        [RS_TY_U8] = TY_U8, [RS_TY_U16] = TY_U16, [RS_TY_U32] = TY_U32,
        [RS_TY_U64] = TY_U64, [RS_TY_F32] = TY_F32, [RS_TY_F64] = TY_F64,
        [RS_TY_ENUM] = TY_I32
    };
    if (t.kind == RS_TY_PTR) return (CType){.base = TY_U8, .ptr_depth = 1};
    if (t.kind == RS_TY_USIZE || t.kind == RS_TY_ISIZE) {
        int base = cf_ptr_size() == 8 ? TY_I64 : cf_ptr_size() == 4 ? TY_I32 : TY_I16;
        return (CType){.base = base + (t.kind == RS_TY_USIZE)};
    }
    if (t.kind >= sizeof(bases) / sizeof(bases[0]) || (t.kind != RS_TY_VOID && !bases[t.kind]))
        cf_die(0, "rust: expected a scalar ABI type");
    return (CType){.base = bases[t.kind]};
}
static unsigned width(Type t) {
    if (t.kind == RS_TY_BOOL) return 1;
    if (t.kind == RS_TY_VOID) return 0;
    return cf_type_size(abi_type(t)) * 8;
}
static Type part(Type t, int i) {
    if (wide(t)) return scalar(RS_TY_U64);
    if (t.kind == RS_TY_SLICE) return scalar(i ? RS_TY_USIZE : RS_TY_PTR);
    return t;
}

static uint32_t aligned(Lower *l, uint64_t n, unsigned a) {
    if (n > INT32_MAX - a)
        cf_micro_diag_error_at(l->span.line, l->span.col, "object too large");
    return (n + a - 1) & ~(a - 1);
}

/* Compute each concrete record layout once. A tagged enum has a 32-bit
 * discriminant followed by space for its largest aligned payload. */
static Layout layout(Lower *l, Type t) {
    const RsModule *m = l->mod;
    if (t.kind == RS_TY_ARRAY) {
        Layout el = layout(l, element(l, t));
        if (el.size && t.len > INT32_MAX / el.size)
            cf_micro_diag_error_at(l->span.line, l->span.col, "array too large");
        return (Layout){.size = el.size * t.len, .align = el.align};
    }
    if (!record(l, t)) {
        uint32_t n = cf_type_size(abi_type(part(t, 0)));
        return (Layout){.size = pair(t) ? 2 * n : n, .align = n};
    }
    Layout *r = t.kind == RS_TY_STRUCT ? &l->records[t.id] :
                t.kind == RS_TY_ENUM ? &l->enums[t.id] : &l->tuples[t.id];
    if (r->busy) cf_micro_diag_error_at(l->span.line, l->span.col, "recursive value type");
    if (r->align) return *r;
    r->busy = true;
    r->align = 1;
    if (t.kind == RS_TY_ENUM) {
        const RsEnumDef *ed = &m->enums[t.id];
        for (size_t i = 0; i < ed->variant_count; i++) {
            const RsEnumVariant *v = &ed->variants[i];
            if (!v->has_payload) continue;
            Layout item = layout(l, type(v->payload_type, v->payload_struct_id));
            if (item.align > r->align) r->align = item.align;
            if (item.size > r->size) r->size = item.size;
        }
        r->offsets = rs_alloc(&l->mod->arena, sizeof(uint32_t));
        r->offsets[0] = aligned(l, 4, r->align);
        if (r->align < 4) r->align = 4;
        r->size = aligned(l, r->offsets[0] + (uint64_t)r->size, r->align);
    } else {
        const RsTupleDef *td = t.kind == RS_TY_TUPLE ? &m->tuples[t.id] : NULL;
        size_t n = td ? td->count : m->structs[t.id].field_count;
        r->offsets = rs_alloc(&l->mod->arena, n * sizeof(uint32_t));
        for (size_t i = 0; i < n; i++) {
            Type ft = td ? type(td->types[i], td->struct_ids[i]) :
                           field_type(&m->structs[t.id].fields[i]);
            Layout item = layout(l, ft);
            if (item.align > r->align) r->align = item.align;
            r->offsets[i] = aligned(l, r->size, item.align);
            r->size = aligned(l, r->offsets[i] + (uint64_t)item.size, 1);
        }
        r->size = aligned(l, r->size ? r->size : 1, r->align);
    }
    r->busy = false;
    return *r;
}

static Wire node(uint8_t op, uint8_t flags, uint8_t aux, Wire a, Wire b, Wire c, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES) cf_die(0, "rust: netlist node limit exceeded");
    return cf_ir_append(op, flags, aux, a, b, c, imm);
}
static Wire num(int64_t x) {
    return node(OP_CONST, FLAG_PURE | (x >= 0 ? FLAG_NONNEG : 0), 0,
                WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(x));
}
static uint8_t flags(Type t) {
    if (fp(t)) return FLAG_FLOAT | (t.kind == RS_TY_F32 ? FLAG_F32 : 0);
    if (t.kind == RS_TY_BOOL) return FLAG_BOOL | FLAG_NONNEG;
    return uns(t) && width(t) < 64 ? FLAG_NONNEG : 0;
}
static Wire op2(uint8_t op, Wire a, Wire b) {
    return node(op, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
}
static Wire op1(uint8_t op, Wire a) { return op2(op, a, WIRE_NONE); }
static Wire shift(uint8_t op, Wire w, unsigned n) {
    return n ? node(op, FLAG_PURE, n, w, WIRE_NONE, WIRE_NONE, 0) : w;
}
static Wire cmp(uint8_t cc, Wire a, Wire b) {
    return node(OP_CMP, FLAG_PURE | FLAG_BOOL | FLAG_NONNEG, cc, a, b, WIRE_NONE, 0);
}
static Wire mux(Wire cond, Wire a, Wire b) {
    return node(OP_MUX, FLAG_PURE | (g_cf.nodes[a].flags & (FLAG_FLOAT | FLAG_F32)),
                0, a, b, cond, 0);
}
static unsigned label(void) { return cf_new_label(0); }
static void branch(uint8_t op, Wire cond, unsigned dest) {
    node(op, 0, 0, cond, WIRE_NONE, WIRE_NONE, dest);
}
static void jump(unsigned dest) { branch(OP_JMP, WIRE_NONE, dest); }
static void mark(unsigned dest) { branch(OP_LABEL, WIRE_NONE, dest); }

static Wire new_slot(Lower *l, Type t) {
    if (l->core->num_locals >= MAX_LOCALS)
        cf_micro_diag_error_at(l->span.line, l->span.col, "too many local slots");
    cf_flop_count(l->core, fp(t));
    return cf_add_core_slot(l->core, (FlopSlot){.is_fp = fp(t), .is_f32 = t.kind == RS_TY_F32});
}
static Wire read_slot(Type t, Wire slot) {
    Wire w = node(OP_FFLOP_RD, FLAG_PURE | flags(t), 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, slot);
    cf_ir_set_node_bits(w, width(t), uns(t));
    return w;
}
static void write_slot(Wire slot, Wire w) {
    node(OP_FFLOP_WR, g_cf.nodes[w].flags & (FLAG_FLOAT | FLAG_F32), 0, w, WIRE_NONE, WIRE_NONE, slot);
}
static Wire frame(Lower *l, Type t) {
    Layout r = layout(l, t);
    uint32_t off = aligned(l, l->core->local_mem_bytes, r.align);
    uint32_t n = r.size ? r.size : 1;
    l->core->local_mem_bytes = aligned(l, off + (uint64_t)n, 1);
    cf_record_local_object(l->core, off, n);
    return node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
}
static Wire offset(Wire base, unsigned off) {
    if (!off) return base;
    if (g_cf.nodes[base].op == OP_STACK_ADDR)
        return node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                    g_cf.nodes[base].imm + off);
    return op2(OP_ADD, base, num(off));
}
static Wire indexed(Lower *l, Wire base, Type t, Wire i) {
    unsigned size = layout(l, t).size;
    if (!size) return base;
    if (g_cf.nodes[i].op == OP_CONST) {
        uint64_t index = g_cf.consts[g_cf.nodes[i].imm];
        if (index <= INT32_MAX / size) return offset(base, index * size);
    }
    return op2(OP_ADD, base, size == 1 ? i : op2(OP_MUL, i, num(size)));
}
static uint8_t mem_kind(Type t) {
    if (fp(t)) return t.kind == RS_TY_F32 ? MEM_F32 : MEM_F64;
    unsigned bits = width(t);
    return bits <= 8 ? MEM_I8 + uns(t) : bits == 16 ? MEM_I16 + uns(t) :
           bits == 32 ? MEM_I32 + uns(t) : MEM_I64;
}
static Wire load(Type t, Wire addr, int off) {
    Wire w = node(OP_MEM_LD, FLAG_PURE | flags(t), mem_kind(t), addr, WIRE_NONE, WIRE_NONE, off);
    cf_ir_set_node_bits(w, width(t), uns(t));
    return w;
}
static void store(Type t, Wire addr, int off, Wire w) {
    node(OP_MEM_ST, flags(t) & (FLAG_FLOAT | FLAG_F32), mem_kind(t), addr, WIRE_NONE, w, off);
}
static Value fetch(Lower *l, Type t, Wire addr, int off) {
    if (record(l, t)) return value(t, offset(addr, off));
    Type low = part(t, 0);
    Value v = value(t, load(low, addr, off));
    if (pair(t)) v.hi = load(part(t, 1), addr, off + width(low) / 8);
    return v;
}
static void copy_bytes(Wire dest, Wire src, unsigned n) {
    if (dest == src || !n) return;
    if (n >= 32 && cf_bulk_mem_ok()) {
        node(OP_MEM_BLOCK, 0, 0, dest, src, WIRE_NONE, n);
        return;
    }
    for (unsigned off = 0; off < n;) {
        unsigned left = n - off;
        Type t = scalar(left >= 8 ? RS_TY_U64 : left >= 4 ? RS_TY_U32 : left >= 2 ? RS_TY_U16 : RS_TY_U8);
        store(t, dest, off, src == WIRE_NONE ? num(0) : load(t, src, off));
        off += width(t) / 8;
    }
}
static void put(Lower *l, Wire addr, int off, Value v) {
    if (record(l, v.type)) {
        Layout r = layout(l, v.type);
        if (v.type.kind == RS_TY_ENUM && r.size == 8) {
            /* Keep tag and payload accesses disjoint, even through returns.
             * The scalar replacement pass can then promote both fields. */
            Type word = scalar(RS_TY_U32);
            store(word, addr, off, load(word, v.w, 0));
            store(word, addr, off + 4, load(word, v.w, 4));
        } else copy_bytes(offset(addr, off), v.w, r.size);
    } else {
        Type low = part(v.type, 0);
        store(low, addr, off, v.w);
        if (pair(v.type)) store(part(v.type, 1), addr, off + width(low) / 8, v.hi);
    }
}
static Binding temporary(Lower *l, Type t) {
    Binding b = {.value = value(t, WIRE_NONE), .live = WIRE_NONE, .drop = -1};
    if (record(l, t)) b.value.w = frame(l, t);
    else if (t.kind != RS_TY_VOID) {
        b.slots = true;
        b.value.w = new_slot(l, part(t, 0));
        if (pair(t)) b.value.hi = new_slot(l, part(t, 1));
    }
    return b;
}
static Value get(Binding b) {
    Value v = b.value;
    if (b.slots) {
        v.w = read_slot(part(v.type, 0), v.w);
        if (pair(v.type)) v.hi = read_slot(part(v.type, 1), v.hi);
    }
    return v;
}
static void set(Lower *l, Binding b, Value v) {
    if (b.slots) {
        write_slot(b.value.w, v.w);
        if (pair(v.type)) write_slot(b.value.hi, v.hi);
    } else if (v.type.kind != RS_TY_VOID) put(l, b.value.w, 0, v);
    if (b.live != WIRE_NONE) write_slot(b.live, num(1));
}

#include "lower_numeric.inc"
#include "lower_calls.inc"
#include "lower_expr.inc"

/* Stage all RHS reads before replacing any fields, including swaps such as
 * p = Point { x: p.y, y: p.x }. This keeps the stores visible to SROA. */
static bool replace_fields(Lower *l, Binding b, const RsExpr *e) {
    Type t = b.value.type;
    if (e->kind != RS_EXPR_STRUCT_LIT || t.kind != RS_TY_STRUCT ||
        t.id != e->struct_id || b.drop >= 0) return false;
    const RsStructDef *sd = &l->mod->structs[t.id];
    if (sd->field_count != e->u.struct_lit.field_count) return false;
    for (size_t i = 0; i < sd->field_count; i++)
        if (record(l, field_type(&sd->fields[i]))) return false;
    Value *items = rs_alloc(&l->mod->arena, sizeof(Value) * sd->field_count);
    Layout r = layout(l, t);
    for (size_t i = 0; i < sd->field_count; i++) {
        const RsFieldInit *f = &e->u.struct_lit.fields[i];
        items[i] = typed_expr(l, f->value, field_type(&sd->fields[f->index]));
    }
    for (size_t i = 0; i < sd->field_count; i++)
        put(l, b.value.w, r.offsets[e->u.struct_lit.fields[i].index], items[i]);
    return true;
}

static void assignment(Lower *l, const RsStmt *s) {
    Binding b = l->locals[s->binding];
    Type t = b.value.type;
    bool indirect = s->u.assign_s.is_deref || s->u.assign_s.field || s->u.assign_s.index;
    Wire addr = WIRE_NONE;
    unsigned off = 0;
    if (s->u.assign_s.is_deref) {
        Value ptr = expression(l, s->u.assign_s.deref_target);
        if (ptr.type.kind != RS_TY_PTR) cf_micro_diag_error_at(s->span.line, s->span.col, "expected pointer");
        t = element(l, ptr.type);
        addr = ptr.w;
    } else if (indirect) {
        addr = get(b).w;
        if (s->u.assign_s.field) {
            unsigned index = s->u.assign_s.field_index;
            off = layout(l, t).offsets[index];
            t = field_type(&l->mod->structs[t.id].fields[index]);
        }
        if (s->u.assign_s.index) {
            t = element(l, t);
            addr = indexed(l, offset(addr, off), t, expression(l, s->u.assign_s.index).w);
            off = 0;
        }
    }
    Value v;
    if (s->u.assign_s.op == RS_ASSIGN_EQ) {
        if (!indirect && replace_fields(l, b, s->u.assign_s.value)) return;
        v = typed_expr(l, s->u.assign_s.value, t);
        if (!indirect) drop_one(l, b);
    } else {
        Value rhs = expression(l, s->u.assign_s.value);
        Value lhs = indirect ? fetch(l, t, addr, off) : get(b);
        RsBinaryOp op = s->u.assign_s.op - RS_ASSIGN_ADD;
        v = convert(l, t, binary(l, op, lhs, rhs));
    }
    if (indirect) put(l, addr, off, v);
    else set(l, b, v);
}

/* Immutable integer tables can be addressed directly in the literal pool.
 * Encode in target byte order and keep the backing storage naturally aligned. */
static Wire constant_array(Lower *l, Type t, const RsExpr *e) {
    if (e->kind != RS_EXPR_ARRAY_LIT || t.kind != RS_TY_ARRAY || t.len < 8 ||
        t.len != e->array_len || t.elem < RS_TY_I8 || t.elem > RS_TY_USIZE ||
        (g_cf.cli_flags & CLI_VERILOG)) return WIRE_NONE;
    const RsExprList *items = &e->u.array_lit.elems;
    for (size_t i = 0; i < t.len; i++)
        if (items->items[i]->kind != RS_EXPR_INT) return WIRE_NONE;
    unsigned bytes = layout(l, element(l, t)).size;
    unsigned pad = (0u - g_cf.str_used) & (bytes - 1);
    uint32_t start = cf_reserve_literal(pad + (size_t)bytes * t.len);
    char *buf = g_cf.str_pool + start;
    memset(buf, 0, pad);
    for (size_t i = 0; i < t.len; i++) {
        uint64_t x = items->items[i]->u.int_lit.val;
        for (unsigned j = 0; j < bytes; j++) {
            unsigned k = cf_target_big_endian() ? bytes - j - 1 : j;
            buf[pad + i * bytes + j] = x >> (8 * k);
        }
    }
    return node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, start + pad);
}

static void let_statement(Lower *l, const RsStmt *s) {
    Type t = {s->u.let_s.type, s->u.let_s.struct_id, s->u.let_s.elem_type,
              s->u.let_s.elem_struct_id, s->u.let_s.array_len};
    const RsExpr *e = s->u.let_s.init;
    Binding b;
    if (!e) b = temporary(l, t);
    else if (e->type == RS_TY_VOID && named(s->u.let_s.name, s->u.let_s.name_len, "_")) {
        expression(l, e);
        b = direct(unit());
    } else {
        Wire table = s->u.let_s.is_mut ? WIRE_NONE : constant_array(l, t, e);
        Wire word = s->u.let_s.is_mut ? WIRE_NONE : contiguous_bytes(l, t, e);
        Value init;
        if (word != WIRE_NONE) {
            init = (Value){t, frame(l, t), word};
            store(scalar(t.len == 4 ? RS_TY_U32 : RS_TY_U64), init.w, 0, word);
        } else init = table == WIRE_NONE ? typed_expr(l, e, t) : value(t, table);
        /* Fresh aggregate constructors already own their frame storage.
         * Copy an existing object so reinitialization cannot alias a move. */
        bool existing = e->kind == RS_EXPR_VAR || e->kind == RS_EXPR_FIELD ||
                        e->kind == RS_EXPR_TUPLE_INDEX || e->kind == RS_EXPR_INDEX ||
                        e->kind == RS_EXPR_TRY || e->kind == RS_EXPR_UNARY;
        if (record(l, t) ? existing : s->u.let_s.is_mut) {
            b = temporary(l, t);
            set(l, b, init);
        } else b = direct(init);
    }
    bind(l, b, true, e != NULL);
}

static void for_loop(Lower *l, const RsStmt *s, Loop *loop) {
    Type t = scalar(RS_TY_I64);
    Value start = typed_expr(l, s->u.for_s.start, t);
    Value end = typed_expr(l, s->u.for_s.end, t);
    Binding i = temporary(l, t);
    set(l, i, start);
    bind(l, i, false, true);
    unsigned head = label();
    unsigned lanes = l->unroll;
    l->unroll = 1;
    mark(head);
    for (unsigned lane = 0; lane < lanes; lane++) {
        Wire stop = cmp(s->u.for_s.inclusive ? CC_GT : CC_GE, get(i).w, end.w);
        branch(OP_BRNZ, stop, loop->end);
        loop->next = label();
        block(l, &s->u.for_s.body, scalar(RS_TY_VOID));
        mark(loop->next);
        Wire current = get(i).w;
        if (s->u.for_s.inclusive) branch(OP_BRNZ, cmp(CC_EQ, current, end.w), loop->end);
        write_slot(i.value.w, op2(OP_ADD, current, num(1)));
    }
    jump(head);
    l->count = loop->base;
}

static void statement(Lower *l, const RsStmt *s) {
    l->span = s->span;
    if (CF_DEBUG) CF_DEBUG->current.line = s->span.line;
    Type void_type = scalar(RS_TY_VOID);
    switch (s->kind) {
    case RS_STMT_LET: let_statement(l, s); break;
    case RS_STMT_ASSIGN: assignment(l, s); break;
    case RS_STMT_EXPR: expression(l, s->u.expr); break;
    case RS_STMT_RETURN: {
        Type ret = type(l->fn->ret_type, l->fn->ret_struct_id);
        return_value(l, s->u.ret_expr ? typed_expr(l, s->u.ret_expr, ret) : unit());
        break;
    }
    case RS_STMT_BLOCK: block(l, &s->u.block_s, void_type); break;
    case RS_STMT_IF: {
        unsigned otherwise = label();
        branch(OP_BRZ, expression(l, s->u.if_s.cond).w, otherwise);
        block(l, &s->u.if_s.then_blk, void_type);
        if (s->u.if_s.has_else) {
            unsigned end = label();
            jump(end);
            mark(otherwise);
            block(l, &s->u.if_s.else_blk, void_type);
            mark(end);
        } else mark(otherwise);
        break;
    }
    case RS_STMT_FOR:
    case RS_STMT_WHILE:
    case RS_STMT_LOOP: {
        Loop loop = {.parent = l->loop, .stmt = s, .base = l->count, .end = label()};
        l->loop = &loop;
        l->core->inline_hint = false;
        if (s->kind == RS_STMT_FOR) for_loop(l, s, &loop);
        else {
            loop.next = label();
            mark(loop.next);
            if (s->kind == RS_STMT_WHILE) {
                branch(OP_BRZ, expression(l, s->u.while_s.cond).w, loop.end);
                block(l, &s->u.while_s.body, void_type);
            } else block(l, &s->u.loop_s.body, void_type);
            jump(loop.next);
        }
        mark(loop.end);
        l->loop = loop.parent;
        break;
    }
    case RS_STMT_BREAK:
    case RS_STMT_CONTINUE: {
        Loop *to = l->loop;
        while (to && s->label && (to->stmt->label_len != s->label_len ||
               memcmp(to->stmt->label, s->label, s->label_len))) to = to->parent;
        if (!to) cf_micro_diag_error_at(s->span.line, s->span.col, "no matching loop");
        cleanup(l, to->base);
        jump(s->kind == RS_STMT_BREAK ? to->end : to->next);
        break;
    }
    }
}

static Value block(Lower *l, const RsBlock *b, Type expected) {
    unsigned base = l->count;
    for (size_t i = 0; i < b->count; i++) statement(l, b->items[i]);
    Value result = unit();
    if (b->tail) result = typed_expr(l, b->tail, expected);
    RsStmtKind last = b->count ? b->items[b->count - 1]->kind : RS_STMT_BLOCK;
    if (b->tail || (last != RS_STMT_RETURN && last != RS_STMT_BREAK && last != RS_STMT_CONTINUE)) {
        if (!b->tail && expected.kind != RS_TY_VOID)
            cf_micro_diag_error_at(l->span.line, l->span.col, "expected a value from block");
        cleanup(l, base);
    }
    l->count = base;
    return result;
}

static void lower_function(Lower *l, unsigned id) {
    const RsFn *fn = &l->mod->fns[id];
    IPCore *c = &g_cf.cores[id];
    l->fn = fn;
    l->core = c;
    l->span = fn->span;
    l->count = 0;
    l->unroll = 1;
    for (const RsAttr *a = fn->attrs; a; a = a->next)
        if (a->kind == RS_ATTR_UNROLL && (g_cf.cli_flags & CLI_VERILOG))
            l->unroll = a->arg < 2 ? 2 : a->arg > 16 ? 16 : a->arg;
    if (CF_DEBUG) CF_DEBUG->current.line = fn->span.line;
    c->start_node = g_cf.node_count;
    Type ret = type(fn->ret_type, fn->ret_struct_id);
    unsigned slot = 0;
    l->result = indirect_result(l, ret) ? read_slot(scalar(RS_TY_PTR), slot++) : WIRE_NONE;
    for (size_t j = 0; j < fn->param_count; j++) {
        const RsParam *p = &fn->params[j];
        Type t = type(p->type, p->struct_id);
        Binding b;
        if (record(l, t) || p->is_ref) {
            Wire addr = read_slot(scalar(RS_TY_PTR), slot++);
            b = direct(fetch(l, t, addr, 0));
        } else {
            b = direct(value(t, slot++));
            if (pair(t)) b.value.hi = slot++;
            b.slots = true;
            if (!p->is_mut) b = direct(get(b));
        }
        bind(l, b, !p->is_ref, true);
    }
    for (size_t i = 0; i < fn->body.count; i++) statement(l, fn->body.items[i]);
    if (fn->body.tail) {
        Value v = typed_expr(l, fn->body.tail, ret);
        return_value(l, v);
    } else if (!fn->body.count || fn->body.items[fn->body.count - 1]->kind != RS_STMT_RETURN) {
        if (ret.kind == RS_TY_VOID) return_value(l, unit());
        else if (!indirect_result(l, ret)) return_value(l, value(scalar(RS_TY_I64), num(0)));
        else node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    }
    c->end_node = g_cf.node_count;
}

void rs_lower_module(RsModule *mod, const char *path) {
    if (mod->fn_count > MAX_CORES) cf_die(0, "rust: too many functions");
    Lower l = {.mod = mod};
    l.records = rs_alloc(&mod->arena, mod->struct_count * sizeof(Layout));
    l.tuples = rs_alloc(&mod->arena, mod->tuple_count * sizeof(Layout));
    l.enums = rs_alloc(&mod->arena, mod->enum_count * sizeof(Layout));
    l.drops = rs_alloc(&mod->arena, mod->struct_count * sizeof(int));
    l.evaluating = rs_alloc(&mod->arena, mod->const_count * sizeof(bool));
    for (size_t i = 0; i < mod->struct_count; i++) l.drops[i] = -1;
    if (CF_DEBUG) {
        CF_DEBUG->generated = false;
        cf_debug_location(path, 1);
    }
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        declare_function(&l, fn, path);
        if (fn->name_len > 6 && !memcmp(fn->name + fn->name_len - 6, "__drop", 6) &&
            fn->param_count == 1 && fn->params[0].is_ref && fn->params[0].type == RS_TY_STRUCT)
            l.drops[fn->params[0].struct_id] = i;
    }
    for (size_t i = 0; i < mod->fn_count; i++) lower_function(&l, i);
}
