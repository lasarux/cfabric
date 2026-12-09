#include "direct.h"

#include <stdlib.h>

typedef struct {
    uint16_t parameter, value;
} TfArgument;

typedef struct {
    uint16_t first, count;
} TfArguments;

typedef struct {
    uint16_t first_op, end_op;
    TfArguments parameters, arguments;
    uint16_t target, otherwise, value;
    uint8_t terminator, predecessors;
    bool has_predecessor;
} TfBlock;

typedef struct {
    int64_t immediate;
    int line;
    uint16_t result, left, right, stored;
    uint16_t op;
    uint8_t aux;
    bool checked;
} TfOperation;

/* Compilation is serialized, like the rest of the TForth frontend. These
 * buffers can be reused after a diagnostic unwinds the parser. */
static struct {
    TfBlock blocks[MAX_NODES];
    TfOperation ops[MAX_NODES];
    TfArgument args[MAX_NODES];
    uint16_t layout[MAX_NODES];
    uint8_t types[MAX_LOCALS];
    uint16_t slots[MAX_LOCALS];
    uint16_t block_count, op_count, arg_count, first_arg, layout_count, current;
    IPCore *core;
    bool has_slice_reads;
} graph;

unsigned cf_tf_block(int line) {
    if (graph.block_count == MAX_NODES) cf_die(line, "tforth: too many scalar blocks");
    unsigned id = graph.block_count++;
    graph.blocks[id] = (TfBlock){0};
    return id;
}

void cf_tf_enter(unsigned block, int line) {
    if (graph.current != WIRE_NONE) cf_tf_jump(block, line);
    graph.current = block;
    graph.blocks[block].first_op = graph.op_count;
    graph.layout[graph.layout_count++] = block;
}

void cf_tf_start(IPCore *core) {
    graph.core = core;
    graph.has_slice_reads = false;
    graph.block_count = graph.op_count = graph.arg_count = graph.first_arg = graph.layout_count = 0;
    graph.current = WIRE_NONE;
    memset(graph.types, TY_VOID, sizeof(graph.types));
    memset(graph.slots, 0xff, sizeof(graph.slots));
    for (unsigned i = 0; i < core->num_params; i++) {
        CType type = g_cf.param_types[core->param_offset + i];
        graph.types[i] = type.ptr_depth ? TY_U64 : type.base;
    }
    cf_tf_enter(cf_tf_block(0), 0);
}

void cf_tf_pass(unsigned parameter, unsigned value, uint8_t type, int line) {
    if (graph.arg_count == MAX_NODES) cf_die(line, "tforth: too many scalar edge arguments");
    if (graph.types[value] != type || (graph.types[parameter] != TY_VOID && graph.types[parameter] != type))
        cf_die(line, "tforth: scalar edge argument type does not match its block parameter");
    graph.types[parameter] = type;
    graph.args[graph.arg_count++] = (TfArgument){parameter, value};
}

static void finish_block(uint8_t terminator, unsigned target, unsigned value) {
    TfBlock *block = &graph.blocks[graph.current];
    block->terminator = terminator;
    block->target = target;
    block->value = value;
    block->end_op = graph.op_count;
    graph.current = WIRE_NONE;
}

static void add_predecessor(unsigned block) {
    if (graph.blocks[block].predecessors < 3) graph.blocks[block].predecessors++;
}

void cf_tf_jump(unsigned block, int line) {
    TfArguments args = {graph.first_arg, graph.arg_count - graph.first_arg};
    graph.blocks[graph.current].arguments = args;
    graph.first_arg = graph.arg_count;
    TfBlock *target = &graph.blocks[block];
    if (!target->has_predecessor) {
        target->has_predecessor = true;
        target->parameters = args;
    } else {
        if (target->parameters.count != args.count)
            cf_die(line, "tforth: wrong number of scalar edge arguments");
        for (unsigned i = 0; i < args.count; i++) {
            if (graph.args[target->parameters.first + i].parameter != graph.args[args.first + i].parameter)
                cf_die(line, "tforth: scalar edge argument does not match its block parameter");
        }
    }
    add_predecessor(block);
    finish_block(OP_JMP, block, WIRE_NONE);
}

void cf_tf_branch(unsigned block, unsigned condition, bool when_zero, int line) {
    unsigned fallthrough = cf_tf_block(line);
    graph.blocks[graph.current].otherwise = fallthrough;
    add_predecessor(block);
    add_predecessor(fallthrough);
    finish_block(when_zero ? OP_BRZ : OP_BRNZ, block, condition);
    cf_tf_enter(fallthrough, line);
}

void cf_tf_return(unsigned value) {
    finish_block(OP_RET, 0, value);
}

static void record_operation(TfOperation operation) {
    if (graph.op_count == MAX_NODES) cf_die(operation.line, "tforth: too many scalar operations");
    graph.ops[graph.op_count++] = operation;
}

void cf_tf_value(unsigned result, uint8_t type, uint16_t op, uint8_t aux,
                 unsigned left, unsigned right, int64_t immediate, bool checked, int line) {
    if (result != WIRE_NONE) graph.types[result] = type;
    graph.has_slice_reads |= op == TF_SLICE_GET;
    record_operation((TfOperation){.op = op, .result = result, .left = left, .right = right,
                                   .immediate = immediate, .aux = aux, .checked = checked, .line = line});
}

void cf_tf_slice_store(unsigned pointer, unsigned length, unsigned index, unsigned value, int line) {
    record_operation((TfOperation){.op = TF_SLICE_SET, .result = WIRE_NONE, .left = pointer, .right = index,
                                   .immediate = length, .stored = value, .line = line});
}

void cf_tf_slice_sub(unsigned result, unsigned pointer, unsigned length, unsigned start, unsigned count, int line) {
    graph.types[result] = TY_U64;
    record_operation((TfOperation){.op = TF_SLICE_SUB, .result = result, .left = pointer, .right = start,
                                   .immediate = length, .stored = count, .line = line});
}

static uint16_t node(uint8_t op, uint8_t flags, uint8_t aux, uint16_t left, uint16_t right, int32_t imm) {
    if (g_cf.node_count == MAX_NODES) cf_die(0, "tforth: scalar netlist node limit exceeded");
    return cf_ir_append(op, flags, aux, left, right, WIRE_NONE, imm);
}

static uint16_t constant(int64_t value) {
    return node(OP_CONST, FLAG_PURE | (value >= 0 ? FLAG_NONNEG : 0), 0,
                WIRE_NONE, WIRE_NONE, cf_add_const(value));
}

static void store_i64(uint16_t base, uint16_t index, uint16_t value, uint8_t scale) {
    uint16_t store = node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, scale), base, index, 0);
    g_cf.nodes[store].in2 = value;
}

static uint8_t value_flags(uint16_t value) {
    return value != WIRE_NONE && graph.types[value] == TY_BOOL ? FLAG_BOOL | FLAG_NONNEG : 0;
}

static uint16_t slot_for(uint16_t value) {
    if (graph.slots[value] == WIRE_NONE) {
        graph.slots[value] = cf_add_core_slot(graph.core, (FlopSlot){0});
        cf_flop_count(graph.core, false);
    }
    return graph.slots[value];
}

static unsigned runtime_symbol(const char *name, CType result, const CType *params, unsigned count) {
    for (unsigned i = 0; i < g_cf.extern_count; i++)
        if (!strcmp(g_cf.externs[i].name, name)) return i;
    if (g_cf.extern_count == MAX_EXTERNS) cf_die(0, "tforth: too many runtime symbols");
    unsigned id = g_cf.extern_count++;
    ExternFn *symbol = &g_cf.externs[id];
    *symbol = (ExternFn){.ret_type = result, .num_params = count, .param_offset = cf_reserve_param_types(count)};
    strcpy(symbol->name, name);
    if (count) memcpy(g_cf.param_types + symbol->param_offset, params, count * sizeof(*params));
    return id;
}

static uint16_t runtime_call(const char *name, CType result, const CType *params,
                             const uint16_t *args, unsigned count) {
    unsigned symbol = runtime_symbol(name, result, params, count);
    for (unsigned i = 0; i < count; i++)
        g_cf.nodes[node(OP_ARG, 0, i, args[i], WIRE_NONE, cf_type_size(params[i]))].next = UINT16_MAX;
    graph.core->has_calls = true;
    return node(OP_EXTERN_CALL, 0, count, WIRE_NONE, WIRE_NONE, symbol);
}

static void lower_guard(uint16_t condition, int line, const char *reason) {
    uint32_t ok = cf_new_label(line);
    node(OP_BRZ, 0, 0, condition, WIRE_NONE, ok);
    if (g_cf.target_arch != ARCH_WASM) {
        char message[CF_IDENT_SIZE + 96];
        int length = snprintf(message, sizeof(message), "cfabric: %s in %s at line %d\n",
                              reason, graph.core->name, line);
        uint16_t fd = constant(2);
        uint16_t text = node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                             cf_store_literal(message, (size_t)length));
        uint16_t args[] = {fd, text, constant(length)};
        const CType params[] = {{.base = TY_I32}, {.base = TY_VOID, .ptr_depth = 1}, {.base = TY_I64}};
        const char *name = g_cf.target_os == CF_OS_WINDOWS ? "_write" : "write";
        runtime_call(name, (CType){.base = TY_I64}, params, args, 3);
    }
    node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, 0);
    node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, ok);
}

static void abort_if(uint16_t condition, int line) {
    uint32_t ok = cf_new_label(line);
    node(OP_BRZ, 0, 0, condition, WIRE_NONE, ok);
    runtime_call("abort", (CType){.base = TY_VOID}, NULL, NULL, 0);
    node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, 0);
    node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, ok);
}

static void check_slice_length(uint16_t length, int line) {
    uint16_t too_large = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HI, length, constant(INT64_MAX / 8), 0);
    abort_if(too_large, line);
}

static void check_slice_index(uint16_t index, uint16_t length, int line) {
    /* A valid descriptor is nonnull whenever its length is positive.
     * The unsigned comparison also rejects negative indices. */
    uint16_t bad = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, index, length, 0);
    abort_if(bad, line);
}

static void check_slice_parameter(uint16_t address, uint16_t length) {
    check_slice_length(length, 0);
    uint16_t zero = constant(0);
    uint16_t align = node(OP_AND, FLAG_PURE, 0, address, constant(7), 0);
    abort_if(align, 0);
    uint16_t missing = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, address, zero, 0);
    uint16_t nonempty = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, length, zero, 0);
    abort_if(node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, missing, nonempty, 0), 0);
    uint16_t bytes = node(OP_SHL_IMM, FLAG_PURE, 3, length, WIRE_NONE, 0);
    uint16_t end = node(OP_ADD, FLAG_PURE, 0, address, bytes, 0);
    abort_if(node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, end, address, 0), 0);
}

static uint16_t lower_slice_new(const TfOperation *op, uint16_t length) {
    const CType pointer = {.base = TY_VOID, .ptr_depth = 1};
    const CType sizes[] = {{.base = TY_U64}, {.base = TY_U64}};
    check_slice_length(length, op->line);

    uint32_t done = cf_new_label(op->line);
    uint16_t slot = slot_for(op->result);
    uint16_t zero = constant(0);
    node(OP_FFLOP_WR, 0, 0, zero, WIRE_NONE, slot);
    node(OP_BRZ, 0, 0, length, WIRE_NONE, done);
    uint16_t args[] = {length, constant(8)};
    uint16_t address = runtime_call("calloc", pointer, sizes, args, 2);
    uint16_t failed = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, address, zero, 0);
    abort_if(failed, op->line);
    node(OP_FFLOP_WR, 0, 0, address, WIRE_NONE, slot);
    node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, done);
    return node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, slot);
}

static uint16_t wire_for(const uint16_t *wires, uint16_t value) {
    if (value == WIRE_NONE) return WIRE_NONE;
    if (wires[value] == WIRE_NONE) cf_die(0, "tforth: undefined scalar value in direct lowering");
    return wires[value];
}

static void lower_operation(const TfOperation *op, uint16_t *wires, bool bounds_proven) {
    uint16_t left = wire_for(wires, op->left), right = wire_for(wires, op->right);
    uint8_t flags = value_flags(op->result);
    uint16_t wire;
    bool check_result = op->checked;
    switch (op->op) {
    case TF_ALIAS:
        wire = left;
        break;
    case TF_RESULT_SLOT:
        wire = node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, graph.core->local_mem_bytes);
        graph.core->local_mem_bytes += 8;
        break;
    case TF_SLICE_NEW:
        wire = lower_slice_new(op, left);
        break;
    case TF_SLICE_DROP:
        runtime_call("free", (CType){.base = TY_VOID}, &(CType){.base = TY_VOID, .ptr_depth = 1}, &left, 1);
        return;
    case TF_SLICE_GET:
        if (!bounds_proven) check_slice_index(right, wire_for(wires, op->immediate), op->line);
        wire = node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_I64, 3), left, right, 0);
        break;
    case TF_SLICE_SET:
        check_slice_index(right, wire_for(wires, op->immediate), op->line);
        store_i64(left, right, wire_for(wires, op->stored), 3);
        return;
    case TF_SLICE_SUB: {
        uint16_t length = wire_for(wires, op->immediate), count = wire_for(wires, op->stored);
        uint16_t bad_start = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HI, right, length, 0);
        abort_if(bad_start, op->line);
        uint16_t remaining = node(OP_SUB, FLAG_PURE, 0, length, right, 0);
        uint16_t bad_count = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HI, count, remaining, 0);
        abort_if(bad_count, op->line);
        uint16_t offset = node(OP_SHL_IMM, FLAG_PURE, 3, right, WIRE_NONE, 0);
        wire = node(OP_ADD, FLAG_PURE, 0, left, offset, 0);
        break;
    }
    case OP_CONST:
        wire = node(OP_CONST, FLAG_PURE | flags | (op->immediate >= 0 ? FLAG_NONNEG : 0), 0,
                    WIRE_NONE, WIRE_NONE, cf_add_const(op->immediate));
        break;
    case OP_MEM_ST:
        store_i64(left, WIRE_NONE, right, 0);
        return;
    case OP_ARG:
        wire = node(OP_ARG, 0, op->aux, left, WIRE_NONE, (int32_t)op->immediate);
        g_cf.nodes[wire].next = UINT16_MAX;
        break;
    case OP_CORE_CALL:
        wire = node(OP_CORE_CALL, flags, op->aux, WIRE_NONE, WIRE_NONE, (int32_t)op->immediate);
        graph.core->has_calls = true;
        if (op->result != WIRE_NONE && graph.types[op->result] == TY_I32)
            wire = node(OP_SXTW, FLAG_PURE, 0, wire, WIRE_NONE, 0);
        break;
    case OP_SDIV:
    case OP_SMOD:
        /* Hardware division can fault before a result is available. */
        if (op->checked) {
            lower_guard(cf_ir_div_overflow(left, right, INT64_MIN), op->line, "signed integer overflow");
            uint16_t zero = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, right, constant(0), 0);
            lower_guard(zero, op->line, "division by zero");
        }
        wire = node(op->op, FLAG_PURE, 0, left, right, 0);
        check_result = false;
        break;
    case OP_SHL:
    case OP_LSR:
        if (op->checked) {
            uint16_t bad = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, right, constant(64), 0);
            if (g_cf.target_arch == ARCH_WASM) lower_guard(bad, op->line, "shift count out of range");
            else abort_if(bad, op->line);
        }
        wire = node(op->op, FLAG_PURE, 0, left, right, 0);
        check_result = false;
        break;
    default:
        wire = node(op->op, FLAG_PURE | flags, op->aux, left, right, (int32_t)op->immediate);
        break;
    }
    if (check_result) {
        uint16_t overflow = op->op == OP_SXTW ?
            node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, left, wire, 0) :
            cf_ir_i64_overflow(op->op, left, right, wire);
        const char *reason = op->op == OP_SXTW ? "integer conversion out of range" : "signed integer overflow";
        lower_guard(overflow, op->line, reason);
    }
    if (op->result != WIRE_NONE) wires[op->result] = wire;
}

typedef struct {
    uint16_t root[MAX_LOCALS], definition[MAX_LOCALS];
} TfOrigins;

static void collect_origins(TfOrigins *origins) {
    memset(origins->definition, 0xff, sizeof(origins->definition));
    for (unsigned value = 0; value < MAX_LOCALS; value++) origins->root[value] = value;
    for (unsigned i = 0; i < graph.op_count; i++) {
        const TfOperation *op = &graph.ops[i];
        if (op->result == WIRE_NONE) continue;
        if (op->op == TF_ALIAS) origins->root[op->result] = origins->root[op->left];
        else origins->definition[op->result] = i;
    }
}

static unsigned origin(const TfOrigins *origins, unsigned value) {
    return value == WIRE_NONE ? WIRE_NONE : origins->root[value];
}

static const TfOperation *definition(const TfOrigins *origins, unsigned value) {
    if (value == WIRE_NONE) return NULL;
    unsigned def = origins->definition[origins->root[value]];
    return def == WIRE_NONE ? NULL : &graph.ops[def];
}

static bool is_constant(const TfOrigins *origins, unsigned value, int64_t constant_value) {
    const TfOperation *op = definition(origins, value);
    return op && op->op == OP_CONST && op->immediate == constant_value;
}

static unsigned incoming_value(const TfOrigins *origins, const TfBlock *from, unsigned parameter) {
    for (unsigned i = 0; i < from->arguments.count; i++) {
        TfArgument arg = graph.args[from->arguments.first + i];
        if (arg.parameter == parameter) return origin(origins, arg.value);
    }
    return WIRE_NONE;
}

static bool countdown_bounds(const TfOrigins *origins, unsigned layout, const TfOperation *load) {
    /* Prove the invariant for a two-edge loop with a single body block.
     * The entry passes length as the counter. The back-edge keeps length
     * and passes counter - 1. The body is entered only on counter > 0,
     * so its decremented index satisfies 0 <= index < length. */
    if (layout < 2) return false;
    unsigned header_id = graph.layout[layout - 1], body_id = graph.layout[layout];
    const TfBlock *entry = &graph.blocks[graph.layout[layout - 2]];
    const TfBlock *header = &graph.blocks[header_id], *body = &graph.blocks[body_id];
    if (header->predecessors != 2 || header->terminator != OP_BRZ || header->otherwise != body_id ||
        body->predecessors != 1 || body->terminator != OP_JMP || body->target != header_id ||
        entry->terminator != OP_JMP || entry->target != header_id) return false;

    const TfOperation *test = definition(origins, header->value);
    const TfOperation *index = definition(origins, load->right);
    if (!test || test->op != OP_CMP || test->aux != CC_GT || !is_constant(origins, test->right, 0) ||
        !index || index->op != OP_SUB || !is_constant(origins, index->right, 1)) return false;
    unsigned counter = origin(origins, test->left), length = origin(origins, load->immediate);
    unsigned initial = incoming_value(origins, entry, length);
    return initial != WIRE_NONE && incoming_value(origins, entry, counter) == initial &&
           origin(origins, index->left) == counter &&
           incoming_value(origins, body, counter) == origin(origins, load->right) &&
           incoming_value(origins, body, length) == length;
}

void cf_tf_lower(void) {
    uint16_t wires[MAX_LOCALS];
    memset(wires, 0xff, sizeof(wires));
    TfOrigins origins;
    bool optimize_bounds = graph.has_slice_reads && !g_cf.no_opt && !getenv("CF_NO_OPT");
    if (optimize_bounds) collect_origins(&origins);
    const uint32_t label_base = g_cf.label_count;
    if (graph.block_count > cf_label_limit() - label_base) cf_die(0, "tforth: too many scalar labels");
    g_cf.label_count += graph.block_count;
    graph.core->start_node = g_cf.node_count;
    for (unsigned i = 0; i < graph.core->num_params; i++) {
        uint16_t wire = node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, slot_for(i));
        if (graph.types[i] == TY_I32) wire = node(OP_SXTW, FLAG_PURE, 0, wire, WIRE_NONE, 0);
        if (graph.types[i] == TY_BOOL) {
            if (g_cf.target_arch != ARCH_WASM)
                wire = node(OP_UXTB, FLAG_PURE | FLAG_NONNEG, 0, wire, WIRE_NONE, 0);
            wire = node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, wire, constant(0), 0);
        }
        wires[i] = wire;
    }
    for (unsigned i = graph.core->private_abi; i < graph.core->num_params; i++) {
        if (g_cf.param_types[graph.core->param_offset + i].ptr_depth)
            check_slice_parameter(wires[i], wires[i + 1]);
    }
    for (unsigned i = 0; i < graph.layout_count; i++) {
        unsigned id = graph.layout[i];
        const TfBlock *block = &graph.blocks[id];
        unsigned next = i + 1 < graph.layout_count ? graph.layout[i + 1] : WIRE_NONE;
        if (id) node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, label_base + id);
        for (unsigned a = 0; a < block->parameters.count; a++) {
            uint16_t param = graph.args[block->parameters.first + a].parameter;
            wires[param] = node(OP_FFLOP_RD, FLAG_PURE | value_flags(param), 0,
                                WIRE_NONE, WIRE_NONE, slot_for(param));
        }
        for (unsigned op = block->first_op; op < block->end_op; op++) {
            const TfOperation *operation = &graph.ops[op];
            bool proven = optimize_bounds && operation->op == TF_SLICE_GET && countdown_bounds(&origins, i, operation);
            lower_operation(operation, wires, proven);
        }
        /* Operands are the incoming SSA wires, so each read precedes all
         * writes of the edge, including when two parameters trade places. */
        for (unsigned a = 0; a < block->arguments.count; a++) {
            TfArgument arg = graph.args[block->arguments.first + a];
            node(OP_FFLOP_WR, value_flags(arg.parameter), 0, wire_for(wires, arg.value), WIRE_NONE,
                 slot_for(arg.parameter));
        }
        if (block->terminator != OP_JMP || block->target != next)
            node(block->terminator, 0, 0, wire_for(wires, block->value), WIRE_NONE,
                 block->terminator == OP_RET ? 0 : label_base + block->target);
        if ((block->terminator == OP_BRZ || block->terminator == OP_BRNZ) && block->otherwise != next)
            node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, label_base + block->otherwise);
    }
    graph.core->end_node = g_cf.node_count;
}
