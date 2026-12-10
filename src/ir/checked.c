#include "checked.h"
#include "liveness.h"

#include <stdlib.h>
#include <string.h>

enum { UNREACHED, QUEUED, PROCESSED };

#define THREAD_LOAN_WORDS ((CF_CHECKED_MAX_BLOCKS + 63) / 64)

typedef struct {
    /* Each shared spawn edge originates one loan tied to its handle. */
    uint64_t bits[THREAD_LOAN_WORDS];
} ThreadLoans;

typedef struct {
    uint64_t owners[CF_CHECKED_PLACE_WORDS];
    uint64_t threads[CF_CHECKED_PLACE_WORDS];
    uint64_t possible[CF_CHECKED_MAX_BLOCKS][CF_CHECKED_PLACE_WORDS];
    uint64_t conditional[CF_CHECKED_PLACE_WORDS];
    uint16_t flags[MAX_LOCALS];
    ThreadLoans thread_loans[CF_CHECKED_MAX_BLOCKS];
    bool has_heap;
    bool has_slices;
    bool has_threads;
    bool has_thread_loans;
    bool has_strong;
} CleanupFacts;

typedef struct {
    uint64_t live, ended;
    bool input;
} ReferenceLoans;

typedef struct {
    uint64_t active;
    uint64_t dead_storage[CF_CHECKED_PLACE_WORDS];
    ReferenceLoans references[CF_CHECKED_MAX_REFERENCES];
} BorrowState;

typedef struct {
    uint64_t at_term[CF_CHECKED_MAX_BLOCKS];
    uint64_t *at_op;
} ReferenceLiveness;

typedef struct {
    BorrowState *inputs;
    BorrowState working;
    const ReferenceLiveness *liveness;
    const CfCheckedOp *origins[CF_CHECKED_MAX_LOANS];
    uint64_t shared[MAX_LOCALS], exclusive[MAX_LOCALS];
    uint8_t reference_index[MAX_LOCALS], reference_count;
} BorrowFacts;

static bool reject(CfCheckedError *error, CfCheckedSpan span, const char *message, CfStr place) {
    if (error) *error = (CfCheckedError){.span = span, .message = message, .place = place};
    return false;
}

static bool scalar_type(CfCheckedType type) {
    return type == CF_CHECKED_BOOL || type == CF_CHECKED_I64;
}

static bool borrowed_result(const CfCheckedFunction *fn) {
    return fn->result == CF_CHECKED_SHARED_I64;
}

static bool reference_type(CfCheckedType type) {
    return (type >= CF_CHECKED_SHARED_BOOL && type <= CF_CHECKED_EXCLUSIVE_I64) ||
           type == CF_CHECKED_SHARED_SLICE_I64 || type == CF_CHECKED_EXCLUSIVE_SLICE_I64 ||
           type == CF_CHECKED_ATOMIC_SLICE_I64;
}

static bool slice_type(CfCheckedType type) {
    return (type >= CF_CHECKED_OWNED_SLICE_I64 && type <= CF_CHECKED_EXCLUSIVE_SLICE_I64) ||
           type == CF_CHECKED_OWNED_ATOMIC_SLICE_I64 || type == CF_CHECKED_ATOMIC_SLICE_I64;
}

static bool slice_owner(CfCheckedType type) {
    return type == CF_CHECKED_OWNED_SLICE_I64 || type == CF_CHECKED_OWNED_ATOMIC_SLICE_I64;
}

static uint8_t worker_mode(CfCheckedType view) {
    if (view == CF_CHECKED_ATOMIC_SLICE_I64) return CF_CHECKED_WORKER_ATOMIC;
    return view == CF_CHECKED_SHARED_SLICE_I64 ? CF_CHECKED_WORKER_SHARED : CF_CHECKED_WORKER_EXCLUSIVE;
}

static bool thread_type(CfCheckedType type) {
    return type == CF_CHECKED_THREAD_I64 || type == CF_CHECKED_SHARED_THREAD_I64;
}

static bool heap_type(CfCheckedType type) {
    return type == CF_CHECKED_OWNED_I64 || slice_owner(type) || type == CF_CHECKED_STRONG_I64;
}

static bool indexed_access(const CfCheckedOp *op) {
    return op->opcode == CF_CHECKED_LOAD_INDEX || op->opcode == CF_CHECKED_STORE_INDEX ||
           op->opcode == CF_CHECKED_BORROW_INDEX;
}

static bool starts_loan(const CfCheckedOp *op) {
    return op->opcode == CF_CHECKED_BORROW || op->opcode == CF_CHECKED_BORROW_INDEX;
}

static uint16_t loan_id(const CfCheckedOp *op) {
    return op->opcode == CF_CHECKED_BORROW_INDEX ? op->value.indexed.loan : op->value.borrow.loan;
}

static bool indirect_store(const CfCheckedOp *op) {
    return op->opcode == CF_CHECKED_STORE || op->opcode == CF_CHECKED_STORE_INDEX;
}

static bool creates_owner(CfCheckedTermKind kind) {
    return kind == CF_CHECKED_ALLOC || kind == CF_CHECKED_ALLOC_SLICE || kind == CF_CHECKED_ALLOC_STRONG;
}

static bool has_two_edges(CfCheckedTermKind kind) {
    return kind == CF_CHECKED_BRANCH || creates_owner(kind) || kind == CF_CHECKED_RESIZE_SLICE ||
           kind == CF_CHECKED_SPAWN_THREAD;
}

static bool exclusive_reference(CfCheckedType type) {
    return type == CF_CHECKED_EXCLUSIVE_BOOL || type == CF_CHECKED_EXCLUSIVE_I64 ||
           type == CF_CHECKED_EXCLUSIVE_SLICE_I64;
}

static CfCheckedType pointee_type(CfCheckedType type) {
    return type == CF_CHECKED_SHARED_BOOL || type == CF_CHECKED_EXCLUSIVE_BOOL ? CF_CHECKED_BOOL : CF_CHECKED_I64;
}

static void clear_place(uint64_t *facts, uint16_t place) {
    facts[place / 64] &= ~(UINT64_C(1) << (place % 64));
}

static void initialize_place(uint64_t *facts, uint16_t place) {
    facts[place / 64] |= UINT64_C(1) << (place % 64);
}

static bool is_initialized(const uint64_t *facts, uint16_t place) {
    return (facts[place / 64] & (UINT64_C(1) << (place % 64))) != 0;
}

static bool expand_field_moves(const CfCheckedFunction *fn, CfCheckedFunction *flat,
                               CfCheckedBlock *blocks, CfCheckedOp **ops, CfCheckedError *error) {
    const CfCheckedSpan no_span = {0};
    const CfStr no_place = {0};
    if (!fn->aggregates || fn->aggregate_count > fn->place_count || !fn->places ||
        fn->place_count > MAX_LOCALS || !fn->blocks || !fn->block_count ||
        fn->block_count > CF_CHECKED_MAX_BLOCKS || fn->op_count > MAX_NODES / 2 ||
        (fn->op_count && !fn->ops))
        return reject(error, no_span, "invalid aggregate function tables", no_place);
    uint64_t fields[CF_CHECKED_PLACE_WORDS] = {0};
    for (uint16_t i = 0; i < fn->aggregate_count; i++) {
        const CfCheckedAggregate *aggregate = &fn->aggregates[i];
        uint32_t end = (uint32_t)aggregate->first_field + aggregate->field_count;
        if (!aggregate->field_count || aggregate->first_field < fn->param_count || end > fn->place_count)
            return reject(error, no_span, "invalid aggregate field range", aggregate->name);
        for (uint16_t p = aggregate->first_field; p < end; p++) {
            CfCheckedType type = fn->places[p].type;
            if (is_initialized(fields, p) || (!scalar_type(type) && !heap_type(type)))
                return reject(error, no_span, "aggregate fields must be disjoint value places", fn->places[p].name);
            initialize_place(fields, p);
        }
    }

    uint32_t count = 0, next = 0;
    for (uint16_t b = 0; b < fn->block_count; b++) {
        const CfCheckedBlock *block = &fn->blocks[b];
        if (block->first_op != next || block->op_count > fn->op_count - next)
            return reject(error, block->term.span, "invalid block operation range", no_place);
        next += block->op_count;
        blocks[b] = (CfCheckedBlock){.first_op = count, .term = block->term};
        for (uint32_t i = block->first_op; i < next; i++) {
            const CfCheckedOp *op = &fn->ops[i];
            uint16_t width = 1;
            if (op->opcode == CF_CHECKED_MOVE_FIELDS) {
                if (op->dest >= fn->aggregate_count || op->value.source >= fn->aggregate_count ||
                    op->dest == op->value.source)
                    return reject(error, op->span, "invalid aggregate move operand", no_place);
                const CfCheckedAggregate *dest = &fn->aggregates[op->dest];
                const CfCheckedAggregate *source = &fn->aggregates[op->value.source];
                width = dest->field_count;
                if (width != source->field_count)
                    return reject(error, op->span, "aggregate move requires matching fields", dest->name);
                for (uint16_t f = 0; f < width; f++)
                    if (fn->places[dest->first_field + f].type != fn->places[source->first_field + f].type)
                        return reject(error, op->span, "aggregate move requires matching fields", dest->name);
            }
            if (width > MAX_NODES / 2 - count)
                return reject(error, op->span, "expanded aggregate moves exceed IR capacity", no_place);
            count += width;
        }
        blocks[b].op_count = count - blocks[b].first_op;
    }
    if (next != fn->op_count)
        return reject(error, no_span, "operation table has entries outside blocks", no_place);
    *ops = count ? malloc(count * sizeof(**ops)) : NULL;
    if (count && !*ops) return reject(error, no_span, "cannot allocate aggregate operations", no_place);
    CfCheckedOp *out = *ops;
    for (uint32_t i = 0; i < fn->op_count; i++) {
        const CfCheckedOp *op = &fn->ops[i];
        if (op->opcode != CF_CHECKED_MOVE_FIELDS) {
            *out++ = *op;
            continue;
        }
        const CfCheckedAggregate *dest = &fn->aggregates[op->dest];
        const CfCheckedAggregate *source = &fn->aggregates[op->value.source];
        for (uint16_t f = 0; f < dest->field_count; f++)
            *out++ = (CfCheckedOp){.span = op->span, .opcode = CF_CHECKED_MOVE,
                                  .dest = dest->first_field + f, .value.source = source->first_field + f};
    }
    *flat = *fn;
    flat->blocks = blocks;
    flat->ops = *ops;
    flat->op_count = count;
    flat->aggregate_count = 0;
    return true;
}

static bool process_aggregate_fields(const CfCheckedFunction *fn, CfCheckedScratch *scratch,
                                     const CfCheckedDropHook *hook, bool lower, CfCheckedError *error) {
    /* A whole move is a sequence of ordinary moves between disjoint fields. */
    CfCheckedFunction flat;
    CfCheckedBlock blocks[CF_CHECKED_MAX_BLOCKS];
    CfCheckedOp *ops;
    if (!expand_field_moves(fn, &flat, blocks, &ops, error)) return false;
    bool valid = lower ? cf_checked_lower_with_cleanup(&flat, scratch, hook, error) :
                         cf_checked_verify(&flat, scratch, error);
    free(ops);
    return valid;
}

static bool verify_structure(const CfCheckedFunction *fn, CleanupFacts *cleanup, BorrowFacts *borrows,
                             CfCheckedError *error) {
    const CfCheckedSpan no_span = {0};
    const CfStr no_place = {0};
    if (!fn->name || !*fn->name || strlen(fn->name) >= CF_IDENT_SIZE ||
        (!scalar_type(fn->result) && !borrowed_result(fn)))
        return reject(error, no_span, "invalid function signature", no_place);
    if (fn->block_count > CF_CHECKED_MAX_BLOCKS || fn->place_count > MAX_LOCALS ||
        fn->param_count > MAX_CALL_ARGS || fn->op_count > MAX_NODES / 2 ||
        fn->loan_count > CF_CHECKED_MAX_LOANS)
        return reject(error, no_span, "checked function exceeds IR capacity", no_place);
    if (!fn->block_count || !fn->blocks || fn->param_count > fn->place_count ||
        (fn->place_count && !fn->places) || (fn->op_count && !fn->ops))
        return reject(error, no_span, "invalid function tables", no_place);
    if (borrowed_result(fn) &&
        (fn->param_count != 1 || fn->places[0].type != CF_CHECKED_SHARED_I64))
        return reject(error, no_span, "borrowed result requires one shared i64 reference parameter", no_place);
    if (fn->thread_entry && (fn->param_count != 2 || fn->result != CF_CHECKED_I64 ||
                            (fn->places[0].type != CF_CHECKED_EXCLUSIVE_SLICE_I64 &&
                             fn->places[0].type != CF_CHECKED_SHARED_SLICE_I64 &&
                             fn->places[0].type != CF_CHECKED_ATOMIC_SLICE_I64) ||
                            fn->places[1].type != CF_CHECKED_I64 || fn->drop_count))
        return reject(error, no_span, "thread worker requires a slice view and its signed length", no_place);
    if (fn->task_entry &&
        (fn->thread_entry || fn->result != CF_CHECKED_I64 || !fn->drop_count ||
         fn->param_count != 1 || fn->places[0].type != CF_CHECKED_I64))
        return reject(error, no_span, "checked coroutine requires one i64 input, an owned slice, and an i64 result",
                      no_place);
    if (cleanup) {
        if (!fn->drop_order || fn->drop_count > fn->place_count)
            return reject(error, no_span, "invalid cleanup order", no_place);
        memset(cleanup->owners, 0, sizeof(cleanup->owners));
        memset(cleanup->threads, 0, sizeof(cleanup->threads));
        memset(cleanup->conditional, 0, sizeof(cleanup->conditional));
        cleanup->has_heap = false;
        cleanup->has_slices = false;
        cleanup->has_threads = false;
        cleanup->has_thread_loans = false;
        cleanup->has_strong = false;
        for (uint16_t i = 0; i < fn->drop_count; i++) {
            uint16_t place = fn->drop_order[i];
            if (place >= fn->place_count || is_initialized(cleanup->owners, place))
                return reject(error, no_span, "invalid cleanup order", no_place);
            CfCheckedType type = fn->places[place].type;
            if (!scalar_type(type) && !heap_type(type))
                return reject(error, no_span, "invalid cleanup order", no_place);
            cleanup->has_heap |= type == CF_CHECKED_OWNED_I64;
            cleanup->has_slices |= slice_owner(type);
            cleanup->has_strong |= type == CF_CHECKED_STRONG_I64;
            initialize_place(cleanup->owners, place);
        }
    }
    for (uint16_t p = 0; p < fn->place_count; p++) {
        const CfCheckedPlace *place = &fn->places[p];
        if (scalar_type(place->type)) continue;
        if (fn->task_entry && place->type != CF_CHECKED_OWNED_SLICE_I64 &&
            place->type != CF_CHECKED_SHARED_SLICE_I64 && place->type != CF_CHECKED_EXCLUSIVE_SLICE_I64)
            return reject(error, no_span, "checked coroutine requires scalars and owned or borrowed slices", place->name);
        if (thread_type(place->type)) {
            if (!cleanup || p < fn->param_count)
                return reject(error, no_span, "thread handle requires a local in a checked owner function", place->name);
            initialize_place(cleanup->owners, p);
            initialize_place(cleanup->threads, p);
            cleanup->has_threads = true;
            continue;
        }
        if (heap_type(place->type)) {
            if (p < fn->param_count || !cleanup || !is_initialized(cleanup->owners, p))
                return reject(error, no_span, "heap owner must be a local listed for cleanup", place->name);
            continue;
        }
        if (!borrows || !reference_type(place->type) ||
            (slice_type(place->type) && !fn->thread_entry && (!cleanup || !cleanup->has_slices)))
            return reject(error, no_span, "invalid place type", fn->places[p].name);
        if (p < fn->param_count && !borrowed_result(fn) && !fn->thread_entry)
            return reject(error, no_span, "reference parameters are unsupported", place->name);
        if (borrows->reference_count == CF_CHECKED_MAX_REFERENCES)
            return reject(error, no_span, "checked function exceeds reference capacity", place->name);
        borrows->reference_index[p] = borrows->reference_count++;
    }

    uint32_t next_op = 0;
    for (uint16_t b = 0; b < fn->block_count; b++) {
        const CfCheckedBlock *block = &fn->blocks[b];
        const CfCheckedTerm *term = &block->term;
        if (block->first_op != next_op || block->op_count > fn->op_count - next_op)
            return reject(error, term->span, "invalid block operation range", no_place);
        next_op += block->op_count;
        for (uint32_t i = block->first_op; i < next_op; i++) {
            const CfCheckedOp *op = &fn->ops[i];
            if (op->opcode == CF_CHECKED_END_LOAN) {
                if (op->value.loan >= fn->loan_count)
                    return reject(error, op->span, "invalid loan to end", no_place);
                continue;
            }
            if (op->opcode == CF_CHECKED_JOIN_THREAD && op->dest == WIRE_NONE) {
                if (op->value.source >= fn->place_count ||
                    fn->places[op->value.source].type != CF_CHECKED_SHARED_THREAD_I64)
                    return reject(error, op->span, "join without a destination requires a shared thread handle",
                                  no_place);
                continue;
            }
            if (op->dest >= fn->place_count)
                return reject(error, op->span, "invalid destination place", no_place);
            const CfCheckedPlace *dest = &fn->places[op->dest];
            CfCheckedType type = dest->type;
            if (thread_type(type))
                return reject(error, op->span, "a thread handle can only be initialized by spawn", dest->name);
            switch (op->opcode) {
            case CF_CHECKED_CONST:
                if (heap_type(type))
                    return reject(error, op->span, "cannot construct a heap owner from a constant", dest->name);
                if (!scalar_type(type))
                    return reject(error, op->span, "cannot construct a reference from a constant", dest->name);
                if (type == CF_CHECKED_BOOL && op->value.constant != 0 && op->value.constant != 1)
                    return reject(error, op->span, "invalid boolean constant", fn->places[op->dest].name);
                break;
            case CF_CHECKED_MOVE:
                if (op->value.source == op->dest)
                    return reject(error, op->span, "cannot move a place to itself", fn->places[op->dest].name);
                /* Fall through. */
            case CF_CHECKED_COPY:
                if (op->value.source >= fn->place_count || fn->places[op->value.source].type != type)
                    return reject(error, op->span,
                                  op->opcode == CF_CHECKED_MOVE ? "invalid move operand" : "invalid copy operand",
                                  fn->places[op->dest].name);
                if (exclusive_reference(type) && op->opcode == CF_CHECKED_COPY)
                    return reject(error, op->span, "cannot copy an exclusive reference", dest->name);
                if (cleanup) {
                    bool source_owner = is_initialized(cleanup->owners, op->value.source);
                    bool dest_owner = is_initialized(cleanup->owners, op->dest);
                    if (source_owner != dest_owner || (source_owner && op->opcode == CF_CHECKED_COPY))
                        return reject(error, op->span, "owning places require a move between owners",
                                      fn->places[op->value.source].name);
                }
                break;
            case CF_CHECKED_RETAIN:
                if (type != CF_CHECKED_STRONG_I64 || op->value.source >= fn->place_count ||
                    fn->places[op->value.source].type != type)
                    return reject(error, op->span, "retain requires two strong handle places", dest->name);
                break;
            case CF_CHECKED_BORROW: case CF_CHECKED_BORROW_INDEX: {
                bool entry = op->opcode == CF_CHECKED_BORROW_INDEX;
                uint16_t place = entry ? op->value.indexed.place : op->value.borrow.place;
                uint16_t loan = loan_id(op);
                if (!borrows || loan >= fn->loan_count || borrows->origins[loan] ||
                    !reference_type(type) || place >= fn->place_count)
                    return reject(error, op->span, "invalid loan definition", dest->name);
                CfCheckedType referent = fn->places[place].type;
                bool heap = heap_type(referent);
                if ((referent == CF_CHECKED_OWNED_ATOMIC_SLICE_I64) != (type == CF_CHECKED_ATOMIC_SLICE_I64))
                    return reject(error, op->span, "atomic slices require atomic views", dest->name);
                if (referent == CF_CHECKED_STRONG_I64 && type != CF_CHECKED_SHARED_I64)
                    return reject(error, op->span, "a strong handle permits only shared borrows", dest->name);
                if (entry ? (referent != CF_CHECKED_OWNED_SLICE_I64 || type != CF_CHECKED_SHARED_I64) :
                    (slice_type(referent) != slice_type(type) ||
                     (heap ? CF_CHECKED_I64 : referent) != pointee_type(type)))
                    return reject(error, op->span, "invalid loan definition", dest->name);
                if (!heap && cleanup && is_initialized(cleanup->owners, place))
                    return reject(error, op->span, "cannot borrow a place scheduled for cleanup",
                                  fn->places[place].name);
                borrows->origins[loan] = op;
                uint64_t *mask = exclusive_reference(type) ? borrows->exclusive : borrows->shared;
                mask[place] |= UINT64_C(1) << loan;
                break;
            }
            case CF_CHECKED_LOAD: case CF_CHECKED_STORE:
            case CF_CHECKED_LOAD_INDEX: case CF_CHECKED_STORE_INDEX: {
                bool indexed = indexed_access(op);
                uint16_t source = indexed ? op->value.indexed.place : op->value.source;
                if (source >= fn->place_count)
                    return reject(error, op->span, "invalid indirect access", dest->name);
                bool load = op->opcode == CF_CHECKED_LOAD || op->opcode == CF_CHECKED_LOAD_INDEX;
                const CfCheckedPlace *ref = load ? &fn->places[source] : dest;
                uint16_t scalar = load ? op->dest : source;
                if (!load && reference_type(ref->type) && !exclusive_reference(ref->type) &&
                    ref->type != CF_CHECKED_ATOMIC_SLICE_I64)
                    return reject(error, op->span, "cannot write through a shared reference", ref->name);
                if (!reference_type(ref->type) || indexed != slice_type(ref->type) ||
                    fn->places[scalar].type != pointee_type(ref->type) ||
                    (cleanup && is_initialized(cleanup->owners, scalar)))
                    return reject(error, op->span, "invalid indirect access", ref->name);
                break;
            }
            case CF_CHECKED_STORAGE_LIVE:
            case CF_CHECKED_STORAGE_DEAD:
                if (!borrows || !scalar_type(type) || (cleanup && is_initialized(cleanup->owners, op->dest)))
                    return reject(error, op->span, "invalid storage lifetime operand", dest->name);
                break;
            case CF_CHECKED_RELEASE:
                if (!heap_type(type))
                    return reject(error, op->span, "release requires a heap owner", dest->name);
                break;
            case CF_CHECKED_JOIN_THREAD:
                if (type != CF_CHECKED_OWNED_SLICE_I64 || op->value.source >= fn->place_count ||
                    fn->places[op->value.source].type != CF_CHECKED_THREAD_I64)
                    return reject(error, op->span, "join requires a thread handle and an owned slice destination",
                                  dest->name);
                break;
            case CF_CHECKED_CALL_BORROW: {
                uint16_t core = op->value.call.core, arg = op->value.call.argument;
                if (core >= g_cf.core_count || !g_cf.cores[core].checked_borrow_result ||
                    !cf_core_has_body(&g_cf.cores[core]))
                    return reject(error, op->span, "borrowed call requires a verified callee", dest->name);
                if (type != CF_CHECKED_SHARED_I64 || arg >= fn->place_count ||
                    fn->places[arg].type != CF_CHECKED_SHARED_I64)
                    return reject(error, op->span, "borrowed call requires a shared i64 reference", dest->name);
                break;
            }
            default:
                return reject(error, op->span, "unknown checked operation", no_place);
            }
            if (indexed_access(op) && (op->value.indexed.index >= fn->place_count ||
                                      fn->places[op->value.indexed.index].type != CF_CHECKED_I64 ||
                                      (cleanup && is_initialized(cleanup->owners, op->value.indexed.index))))
                return reject(error, op->span, "slice index must be a signed 64-bit scalar", dest->name);
        }

        switch (term->kind) {
        case CF_CHECKED_GOTO:
            if (term->target >= fn->block_count)
                return reject(error, term->span, "invalid jump target", no_place);
            break;
        case CF_CHECKED_YIELD:
            if (!fn->task_entry || term->target >= fn->block_count)
                return reject(error, term->span, "invalid checked coroutine suspension edge", no_place);
            break;
        case CF_CHECKED_BRANCH:
            if (term->value >= fn->place_count || fn->places[term->value].type != CF_CHECKED_BOOL)
                return reject(error, term->span, "branch requires a boolean place", no_place);
            if (term->target >= fn->block_count || term->otherwise >= fn->block_count)
                return reject(error, term->span, "invalid branch target", no_place);
            break;
        case CF_CHECKED_ALLOC: case CF_CHECKED_ALLOC_STRONG:
        case CF_CHECKED_ALLOC_SLICE: case CF_CHECKED_RESIZE_SLICE: {
            CfCheckedType owner_type = term->kind == CF_CHECKED_ALLOC ? CF_CHECKED_OWNED_I64 :
                term->kind == CF_CHECKED_ALLOC_STRONG ? CF_CHECKED_STRONG_I64 : CF_CHECKED_OWNED_SLICE_I64;
            bool slice = owner_type == CF_CHECKED_OWNED_SLICE_I64;
            if (term->value >= fn->place_count ||
                (slice ? !slice_owner(fn->places[term->value].type) : fn->places[term->value].type != owner_type))
                return reject(error, term->span, "allocation requires a heap owner destination", no_place);
            if (term->kind != CF_CHECKED_ALLOC &&
                (term->length >= fn->place_count || fn->places[term->length].type != CF_CHECKED_I64 ||
                 is_initialized(cleanup->owners, term->length)))
                return reject(error, term->span, term->kind == CF_CHECKED_ALLOC_STRONG ?
                              "initial value must be a signed 64-bit scalar" :
                              "slice length must be a signed 64-bit scalar", no_place);
            if (term->target >= fn->block_count || term->otherwise >= fn->block_count ||
                term->target == term->otherwise)
                return reject(error, term->span, "invalid allocation edges", no_place);
            break;
        }
        case CF_CHECKED_SPAWN_THREAD: {
            if (term->value >= fn->place_count || !thread_type(fn->places[term->value].type) ||
                term->length >= fn->place_count || !slice_owner(fn->places[term->length].type))
                return reject(error, term->span, "spawn requires a thread handle and an owned slice", no_place);
            if (fn->thread_worker_core >= g_cf.core_count ||
                !g_cf.cores[fn->thread_worker_core].checked_thread_worker ||
                !cf_core_has_body(&g_cf.cores[fn->thread_worker_core]))
                return reject(error, term->span, "spawn requires a verified thread worker", no_place);
            bool shared = fn->places[term->value].type == CF_CHECKED_SHARED_THREAD_I64;
            bool atomic = fn->places[term->length].type == CF_CHECKED_OWNED_ATOMIC_SLICE_I64;
            if (atomic && !shared)
                return reject(error, term->span, "an atomic worker requires a shared thread handle", no_place);
            uint8_t mode = atomic ? CF_CHECKED_WORKER_ATOMIC :
                           shared ? CF_CHECKED_WORKER_SHARED : CF_CHECKED_WORKER_EXCLUSIVE;
            if (g_cf.cores[fn->thread_worker_core].checked_thread_worker != mode)
                return reject(error, term->span, "thread handle and worker must agree on slice access", no_place);
            cleanup->has_thread_loans |= shared;
            if (term->target >= fn->block_count || term->otherwise >= fn->block_count ||
                term->target == term->otherwise)
                return reject(error, term->span, "invalid spawn edges", no_place);
            break;
        }
        case CF_CHECKED_RETURN:
            if (!borrowed_result(fn) && term->value < fn->place_count && reference_type(fn->places[term->value].type))
                return reject(error, term->span, "cannot return a local reference", fn->places[term->value].name);
            if (term->value < fn->place_count && heap_type(fn->places[term->value].type))
                return reject(error, term->span, "cannot return a local heap owner", fn->places[term->value].name);
            if (term->value >= fn->place_count || fn->places[term->value].type != fn->result)
                return reject(error, term->span, "return place has the wrong type", no_place);
            if (cleanup && is_initialized(cleanup->owners, term->value))
                return reject(error, term->span, "cannot return a place scheduled for cleanup",
                              fn->places[term->value].name);
            break;
        default:
            return reject(error, term->span, "unknown block terminator", no_place);
        }
    }
    if (next_op != fn->op_count)
        return reject(error, no_span, "operation table has entries outside blocks", no_place);
    for (uint16_t loan = 0; loan < fn->loan_count; loan++)
        if (!borrows->origins[loan])
            return reject(error, no_span, "missing loan definition", no_place);
    return true;
}

static uint16_t source_place(const CfCheckedOp *op) {
    switch (op->opcode) {
    case CF_CHECKED_COPY: case CF_CHECKED_MOVE: case CF_CHECKED_LOAD: case CF_CHECKED_STORE:
    case CF_CHECKED_JOIN_THREAD: case CF_CHECKED_RETAIN:
        return op->value.source;
    case CF_CHECKED_LOAD_INDEX: case CF_CHECKED_STORE_INDEX: case CF_CHECKED_BORROW_INDEX:
        return op->value.indexed.place;
    case CF_CHECKED_CALL_BORROW:
        return op->value.call.argument;
    case CF_CHECKED_BORROW:
        return op->value.borrow.place;
    case CF_CHECKED_RELEASE:
        return op->dest;
    default:
        return WIRE_NONE;
    }
}

static bool writes_value(const CfCheckedOp *op) {
    switch (op->opcode) {
    case CF_CHECKED_CONST: case CF_CHECKED_COPY: case CF_CHECKED_MOVE: case CF_CHECKED_BORROW:
    case CF_CHECKED_LOAD: case CF_CHECKED_LOAD_INDEX: case CF_CHECKED_CALL_BORROW: case CF_CHECKED_BORROW_INDEX:
    case CF_CHECKED_JOIN_THREAD:
        return op->dest != WIRE_NONE;
    case CF_CHECKED_RETAIN:
        return true;
    default:
        return false;
    }
}

static bool changes_lifetime(const CfCheckedOp *op) {
    return op->opcode == CF_CHECKED_STORAGE_LIVE || op->opcode == CF_CHECKED_STORAGE_DEAD;
}

static uint64_t reference_bit(const CfCheckedFunction *fn, const BorrowFacts *borrows, uint16_t place) {
    if (place == WIRE_NONE || !reference_type(fn->places[place].type)) return 0;
    return UINT64_C(1) << borrows->reference_index[place];
}

static void reference_use_def(const CfCheckedFunction *fn, const BorrowFacts *borrows,
                              const CfCheckedOp *op, uint64_t *uses, uint64_t *defs) {
    *uses = reference_bit(fn, borrows, source_place(op));
    if (indirect_store(op)) *uses |= reference_bit(fn, borrows, op->dest);
    *defs = writes_value(op) ? reference_bit(fn, borrows, op->dest) : 0;
    if (op->opcode == CF_CHECKED_MOVE) *defs |= *uses;
}

static uint64_t term_liveness(const CfCheckedFunction *fn, const BorrowFacts *borrows,
                              const CfCheckedTerm *term, const uint64_t *entry) {
    if (term->kind == CF_CHECKED_RETURN) return reference_bit(fn, borrows, term->value);
    uint64_t live = entry[term->target];
    if (has_two_edges(term->kind)) live |= entry[term->otherwise];
    return live;
}

typedef struct {
    const CfCheckedFunction *fn;
    const BorrowFacts *borrows;
    uint64_t entry[CF_CHECKED_MAX_BLOCKS], use[CF_CHECKED_MAX_BLOCKS], def[CF_CHECKED_MAX_BLOCKS];
} ReferenceFlow;

static bool update_reference_entry(void *context, unsigned block) {
    ReferenceFlow *flow = context;
    const CfCheckedTerm *term = &flow->fn->blocks[block].term;
    uint64_t out = term_liveness(flow->fn, flow->borrows, term, flow->entry);
    uint64_t in = (out & ~flow->def[block]) | flow->use[block];
    bool changed = in != flow->entry[block];
    flow->entry[block] = in;
    return changed;
}

static void solve_reference_liveness(const CfCheckedFunction *fn, const BorrowFacts *borrows,
                                     ReferenceLiveness *liveness) {
    /* A reference needed on any successor path is live before the branch. */
    ReferenceFlow flow = {.fn = fn, .borrows = borrows};
    for (uint16_t b = 0; b < fn->block_count; b++) {
        const CfCheckedBlock *block = &fn->blocks[b];
        for (uint32_t i = block->first_op; i < block->first_op + block->op_count; i++) {
            uint64_t reads, writes;
            reference_use_def(fn, borrows, &fn->ops[i], &reads, &writes);
            flow.use[b] |= reads & ~flow.def[b];
            flow.def[b] |= writes;
        }
    }

    cf_liveness_solve(fn->block_count, update_reference_entry, &flow);

    for (uint16_t b = 0; b < fn->block_count; b++) {
        const CfCheckedBlock *block = &fn->blocks[b];
        uint64_t live = term_liveness(fn, borrows, &block->term, flow.entry);
        liveness->at_term[b] = live;
        for (uint32_t i = block->first_op + block->op_count; i > block->first_op;) {
            uint64_t reads, writes;
            reference_use_def(fn, borrows, &fn->ops[--i], &reads, &writes);
            live = (live & ~writes) | reads;
            liveness->at_op[i] = live;
        }
    }
}

static uint64_t needed_loans(const BorrowState *state, uint64_t references) {
    /* Forward provenance includes all copies, including those explicitly ended.
     * Only future uses of still-valid references keep their loans active. */
    uint64_t loans = 0;
    while (references) {
        loans |= state->references[__builtin_ctzll(references)].live;
        references &= references - 1;
    }
    return loans;
}

static void transfer_availability(uint64_t *facts, const CfCheckedOp *op) {
    if (op->opcode == CF_CHECKED_MOVE || op->opcode == CF_CHECKED_JOIN_THREAD)
        clear_place(facts, op->value.source);
    if (writes_value(op)) initialize_place(facts, op->dest);
    else if (changes_lifetime(op) || op->opcode == CF_CHECKED_RELEASE) clear_place(facts, op->dest);
}

static bool updates_owner(const CfCheckedOp *op, const CleanupFacts *cleanup) {
    return op->opcode == CF_CHECKED_JOIN_THREAD ||
           ((writes_value(op) || op->opcode == CF_CHECKED_RELEASE) && is_initialized(cleanup->owners, op->dest));
}

static void transfer_borrows(const CfCheckedFunction *fn, const CfCheckedOp *op,
                             const BorrowFacts *borrows, BorrowState *state) {
    switch (op->opcode) {
    case CF_CHECKED_BORROW: case CF_CHECKED_BORROW_INDEX: {
        uint64_t bit = UINT64_C(1) << loan_id(op);
        state->active |= bit;
        state->references[borrows->reference_index[op->dest]] = (ReferenceLoans){.live = bit};
        break;
    }
    case CF_CHECKED_END_LOAN: {
        uint64_t bit = UINT64_C(1) << op->value.loan;
        state->active &= ~bit;
        /* A later execution of the same borrow cannot revive earlier aliases. */
        for (uint8_t i = 0; i < borrows->reference_count; i++) {
            ReferenceLoans *ref = &state->references[i];
            ref->ended |= ref->live & bit;
            ref->live &= ~bit;
        }
        break;
    }
    case CF_CHECKED_COPY: case CF_CHECKED_MOVE: case CF_CHECKED_CALL_BORROW:
        if (reference_type(fn->places[op->dest].type)) {
            ReferenceLoans *source = &state->references[borrows->reference_index[source_place(op)]];
            state->references[borrows->reference_index[op->dest]] = *source;
            if (op->opcode == CF_CHECKED_MOVE) *source = (ReferenceLoans){0};
        }
        break;
    case CF_CHECKED_STORAGE_LIVE:
        clear_place(state->dead_storage, op->dest);
        break;
    case CF_CHECKED_STORAGE_DEAD:
        initialize_place(state->dead_storage, op->dest);
        break;
    default:
        break;
    }
}

static bool consumes_place(const CfCheckedOp *op, uint16_t place) {
    return ((op->opcode == CF_CHECKED_MOVE || op->opcode == CF_CHECKED_JOIN_THREAD) && op->value.source == place) ||
           (op->opcode == CF_CHECKED_RELEASE && op->dest == place);
}

static const CfCheckedOp *last_place_change(const CfCheckedFunction *fn, uint32_t first,
                                            uint32_t end, uint16_t place) {
    while (end > first) {
        const CfCheckedOp *op = &fn->ops[--end];
        if (((writes_value(op) || changes_lifetime(op)) && op->dest == place) ||
            consumes_place(op, place))
            return op;
    }
    return NULL;
}

/* Find one move or release that reaches the failed read without a reinitialization.
 * The solver needs only availability bits. Diagnostic tracking starts here. */
static const CfCheckedOp *unavailable_origin(const CfCheckedFunction *fn, const CfCheckedScratch *scratch,
                                             uint16_t block, uint32_t read_op, uint16_t place) {
    const CfCheckedOp *change = last_place_change(fn, fn->blocks[block].first_op, read_op, place);
    if (change) return consumes_place(change, place) ? change : NULL;
    if (fn->block_count == 1 && fn->blocks[0].term.kind == CF_CHECKED_RETURN) return NULL;

    uint16_t pending[CF_CHECKED_MAX_BLOCKS] = {block};
    bool visited[CF_CHECKED_MAX_BLOCKS] = {false};
    unsigned count = 1;
    while (count) {
        uint16_t target = pending[--count];
        for (uint16_t b = 0; b < fn->block_count; b++) {
            if (visited[b] || scratch->status[b] == UNREACHED) continue;
            const CfCheckedBlock *pred = &fn->blocks[b];
            const CfCheckedTerm *term = &pred->term;
            if (term->kind == CF_CHECKED_RETURN ||
                (term->target != target && (!has_two_edges(term->kind) || term->otherwise != target)))
                continue;
            if (creates_owner(term->kind) && term->value == place && term->target == target)
                continue;
            visited[b] = true;
            change = last_place_change(fn, pred->first_op, pred->first_op + pred->op_count, place);
            if (change && consumes_place(change, place)) return change;
            if (!change) pending[count++] = b;
        }
    }
    return NULL;
}

static bool reject_read(const CfCheckedFunction *fn, const CfCheckedScratch *scratch,
                        uint16_t block, uint32_t read_op, uint16_t place, CfCheckedSpan span,
                        CfCheckedError *error) {
    if (!error) return false;
    const CfCheckedOp *origin = unavailable_origin(fn, scratch, block, read_op, place);
    if (origin && origin->opcode == CF_CHECKED_RELEASE) {
        reject(error, span, "read of possibly released owner", fn->places[place].name);
        error->release_span = origin->span;
        return false;
    }
    if (origin) {
        reject(error, span, "read of possibly moved-from place", fn->places[place].name);
        error->move_span = origin->span;
        return false;
    }
    return reject(error, span, "read of possibly uninitialized place", fn->places[place].name);
}

static bool reject_loan(CfCheckedError *error, CfCheckedSpan span, const char *message, CfStr place,
                        const BorrowFacts *borrows, uint64_t loans) {
    reject(error, span, message, place);
    if (error && loans) error->loan_span = borrows->origins[__builtin_ctzll(loans)]->span;
    return false;
}

static bool check_access(const CfCheckedPlace *places, uint16_t place, CfCheckedSpan span,
                         bool write, bool starts_storage, const BorrowFacts *borrows,
                         const BorrowState *state, uint64_t active, CfCheckedError *error) {
    if (!starts_storage && is_initialized(state->dead_storage, place))
        return reject(error, span, "access to storage outside its lifetime", places[place].name);
    uint64_t loans = active & borrows->exclusive[place];
    if (write) loans |= active & borrows->shared[place];
    if (loans)
        return reject_loan(error, span, "access conflicts with an active loan", places[place].name,
                           borrows, loans);
    return true;
}

static bool check_reference(const CfCheckedPlace *places, uint16_t place, CfCheckedSpan span,
                            const BorrowFacts *borrows, const BorrowState *state, CfCheckedError *error) {
    ReferenceLoans ref = state->references[borrows->reference_index[place]];
    if (ref.ended)
        return reject_loan(error, span, "use of a reference after its loan ended", places[place].name,
                           borrows, ref.ended);
    if (!ref.live && !ref.input)
        return reject(error, span, "reference has no live loan", places[place].name);
    return true;
}

static bool exclusive_source_access(const CfCheckedFunction *fn, const CfCheckedOp *op) {
    return op->opcode == CF_CHECKED_MOVE || op->opcode == CF_CHECKED_RELEASE ||
           (op->opcode == CF_CHECKED_BORROW && exclusive_reference(fn->places[op->dest].type));
}

static bool check_borrow_accesses(const CfCheckedFunction *fn, const CfCheckedOp *op, uint16_t source,
                                  const BorrowFacts *borrows, const BorrowState *state, uint64_t active,
                                  CfCheckedError *error) {
    const CfCheckedPlace *places = fn->places;
    if (starts_loan(op)) {
        uint64_t loan = UINT64_C(1) << loan_id(op);
        if (active & loan)
            return reject_loan(error, op->span, "borrow site already has an active loan", places[source].name,
                               borrows, loan);
    }
    if (source != WIRE_NONE) {
        bool write = exclusive_source_access(fn, op);
        if (reference_type(places[source].type)) {
            if (!check_reference(places, source, op->span, borrows, state, error)) return false;
        } else if (!check_access(places, source, op->span, write, false, borrows, state, active, error)) {
            return false;
        }
    }
    if (indirect_store(op))
        return check_reference(places, op->dest, op->span, borrows, state, error);
    if ((writes_value(op) || changes_lifetime(op)) && !reference_type(places[op->dest].type))
        return check_access(places, op->dest, op->span, true, op->opcode == CF_CHECKED_STORAGE_LIVE,
                            borrows, state, active, error);
    return true;
}

static void end_thread_loans(const CfCheckedFunction *fn, ThreadLoans *loans, uint16_t handle) {
    unsigned words = (fn->block_count + 63u) / 64u;
    for (unsigned w = 0; w < words; w++) {
        for (uint64_t bits = loans->bits[w]; bits; bits &= bits - 1) {
            unsigned origin = w * 64 + __builtin_ctzll(bits);
            if (fn->blocks[origin].term.value == handle)
                clear_place(loans->bits, origin);
        }
    }
}

static bool check_thread_loan(const CfCheckedFunction *fn, const CleanupFacts *cleanup,
                              uint16_t block, uint16_t owner, CfCheckedSpan span, CfCheckedError *error) {
    if (!cleanup || !cleanup->has_thread_loans) return true;
    const ThreadLoans *loans = &cleanup->thread_loans[block];
    unsigned words = (fn->block_count + 63u) / 64u;
    for (unsigned w = 0; w < words; w++) {
        for (uint64_t bits = loans->bits[w]; bits; bits &= bits - 1) {
            unsigned origin = w * 64 + __builtin_ctzll(bits);
            if (fn->blocks[origin].term.length == owner)
                return reject(error, span, "access conflicts with an unjoined shared worker",
                              fn->places[owner].name);
        }
    }
    return true;
}

static bool verify_block_reads(const CfCheckedFunction *fn, const CfCheckedScratch *scratch,
                               uint16_t b, uint64_t *facts, CleanupFacts *cleanup,
                               const BorrowFacts *borrows, BorrowState *state, CfCheckedError *error) {
    const CfCheckedBlock *block = &fn->blocks[b];
    const ReferenceLiveness *liveness = borrows ? borrows->liveness : NULL;
    uint32_t end = block->first_op + block->op_count;
    for (uint32_t i = block->first_op; i < end; i++) {
        const CfCheckedOp *op = &fn->ops[i];
        uint16_t source = source_place(op);
        if (source != WIRE_NONE && !is_initialized(facts, source)) {
            if (op->opcode == CF_CHECKED_JOIN_THREAD)
                return reject(error, op->span, "join requires a live thread handle", fn->places[source].name);
            return reject_read(fn, scratch, b, i, source, op->span, error);
        }
        if (source != WIRE_NONE && exclusive_source_access(fn, op) &&
            !check_thread_loan(fn, cleanup, b, source, op->span, error)) return false;
        if (borrows) {
            uint64_t active = liveness ? needed_loans(state, liveness->at_op[i]) : state->active;
            if (indirect_store(op) && !is_initialized(facts, op->dest))
                return reject_read(fn, scratch, b, i, op->dest, op->span, error);
            if (indexed_access(op)) {
                uint16_t index = op->value.indexed.index;
                if (!is_initialized(facts, index))
                    return reject_read(fn, scratch, b, i, index, op->span, error);
                if (!check_access(fn->places, index, op->span, false, false, borrows, state, active, error))
                    return false;
            }
            if (!check_borrow_accesses(fn, op, source, borrows, state, active, error)) return false;
            transfer_borrows(fn, op, borrows, state);
        }
        if (cleanup && cleanup->has_thread_loans && op->opcode == CF_CHECKED_JOIN_THREAD)
            end_thread_loans(fn, &cleanup->thread_loans[b], source);
        if (cleanup && updates_owner(op, cleanup)) {
            if (writes_value(op) && is_initialized(cleanup->possible[b], op->dest))
                return reject(error, op->span, "write would replace a possibly live owner",
                              fn->places[op->dest].name);
            transfer_availability(cleanup->possible[b], op);
        }
        transfer_availability(facts, op);
    }
    const CfCheckedTerm *term = &block->term;
    if (term->kind == CF_CHECKED_GOTO) return true;
    uint64_t active = liveness ? needed_loans(state, liveness->at_term[b]) : state ? state->active : 0;
    if (term->kind == CF_CHECKED_YIELD) {
        if (active) return reject_loan(error, term->span, "borrow is live across coroutine suspension",
                                       (CfStr){0}, borrows, active);
        return true;
    }
    if (term->kind == CF_CHECKED_SPAWN_THREAD) {
        uint16_t owner = term->length, handle = term->value;
        if (!is_initialized(facts, owner))
            return reject_read(fn, scratch, b, end, owner, term->span, error);
        if (is_initialized(cleanup->possible[b], handle))
            return reject(error, term->span, "spawn would replace a possibly live thread handle",
                          fn->places[handle].name);
        bool exclusive = fn->places[handle].type == CF_CHECKED_THREAD_I64;
        if (exclusive && !check_thread_loan(fn, cleanup, b, owner, term->span, error)) return false;
        return !borrows || check_access(fn->places, owner, term->span, exclusive, false,
                                        borrows, state, active, error);
    }
    if (creates_owner(term->kind) || term->kind == CF_CHECKED_RESIZE_SLICE) {
        if (term->kind != CF_CHECKED_ALLOC) {
            if (!is_initialized(facts, term->length))
                return reject_read(fn, scratch, b, end, term->length, term->span, error);
            if (borrows && !check_access(fn->places, term->length, term->span, false, false,
                                         borrows, state, active, error))
                return false;
        }
        if (borrows && !check_access(fn->places, term->value, term->span, true, false,
                                     borrows, state, active, error))
            return false;
        if (term->kind == CF_CHECKED_RESIZE_SLICE) {
            if (!check_thread_loan(fn, cleanup, b, term->value, term->span, error)) return false;
            if (!is_initialized(facts, term->value))
                return reject_read(fn, scratch, b, end, term->value, term->span, error);
            return true;
        }
        if (is_initialized(cleanup->possible[b], term->value))
            return reject(error, term->span, "allocation would replace a possibly live owner",
                          fn->places[term->value].name);
        return true;
    }
    if (!is_initialized(facts, term->value))
        return reject_read(fn, scratch, b, end, term->value, term->span, error);
    if (term->kind == CF_CHECKED_RETURN && borrowed_result(fn)) {
        ReferenceLoans ref = state->references[borrows->reference_index[term->value]];
        if (!ref.input || ref.live || ref.ended)
            return reject_loan(error, term->span, "returned borrow must come from the reference parameter",
                               fn->places[term->value].name, borrows, ref.live | ref.ended);
    }
    if (term->kind == CF_CHECKED_RETURN && cleanup && cleanup->has_threads) {
        for (size_t w = 0; w < CF_CHECKED_PLACE_WORDS; w++) {
            uint64_t live = cleanup->threads[w] & cleanup->possible[b][w];
            if (live)
                return reject(error, term->span, "return with a possibly unjoined thread",
                              fn->places[w * 64 + __builtin_ctzll(live)].name);
        }
    }
    if (term->kind == CF_CHECKED_RETURN && borrows && cleanup) {
        for (uint16_t i = 0; i < fn->drop_count; i++) {
            uint16_t owner = fn->drop_order[i];
            if (heap_type(fn->places[owner].type) &&
                !check_access(fn->places, owner, term->span, true, false, borrows, state, active, error))
                return false;
        }
    }
    return !borrows || check_access(fn->places, term->value, term->span, false, false,
                                    borrows, state, active, error);
}

static bool merge_possible(uint64_t *input, const uint64_t *from, unsigned words) {
    bool changed = false;
    for (unsigned w = 0; w < words; w++) {
        uint64_t joined = input[w] | from[w];
        changed |= joined != input[w];
        input[w] = joined;
    }
    return changed;
}

static bool merge_borrows(BorrowState *input, const BorrowState *state, unsigned words, unsigned references) {
    bool changed = merge_possible(&input->active, &state->active, 1);
    changed |= merge_possible(input->dead_storage, state->dead_storage, words);
    for (unsigned i = 0; i < references; i++) {
        ReferenceLoans *ref = &input->references[i];
        changed |= merge_possible(&ref->live, &state->references[i].live, 1);
        changed |= merge_possible(&ref->ended, &state->references[i].ended, 1);
        changed |= !ref->input && state->references[i].input;
        ref->input |= state->references[i].input;
    }
    return changed;
}

static void merge_predecessor(CfCheckedScratch *scratch, unsigned *pending,
                              unsigned words, uint16_t target, const uint64_t *facts,
                              CleanupFacts *cleanup, const uint64_t *possible, const ThreadLoans *scoped,
                              BorrowFacts *borrows, const BorrowState *state) {
    uint64_t *input = scratch->initialized[target];
    bool changed = scratch->status[target] == UNREACHED;
    if (changed) {
        memcpy(input, facts, words * sizeof(*facts));
        if (cleanup) memcpy(cleanup->possible[target], possible, words * sizeof(*possible));
        if (scoped) cleanup->thread_loans[target] = *scoped;
        if (borrows) borrows->inputs[target] = *state;
    } else {
        for (unsigned w = 0; w < words; w++) {
            uint64_t joined = input[w] & facts[w];
            changed |= joined != input[w];
            input[w] = joined;
        }
        if (cleanup) changed |= merge_possible(cleanup->possible[target], possible, words);
        if (scoped) changed |= merge_possible(cleanup->thread_loans[target].bits, scoped->bits, THREAD_LOAN_WORDS);
        if (borrows) changed |= merge_borrows(&borrows->inputs[target], state, words, borrows->reference_count);
    }
    if (changed && scratch->status[target] != QUEUED) {
        scratch->status[target] = QUEUED;
        scratch->pending[(*pending)++] = target;
    }
}

static bool verify_flow(const CfCheckedFunction *fn, CfCheckedScratch *scratch,
                        CleanupFacts *cleanup, BorrowFacts *borrows, CfCheckedError *error) {
    unsigned words = (fn->place_count + 63u) / 64u;
    uint64_t facts[CF_CHECKED_PLACE_WORDS] = {0};
    for (uint16_t p = 0; p < fn->param_count; p++) initialize_place(facts, p);
    BorrowState *state = borrows ? &borrows->working : NULL;
    if (borrowed_result(fn) || fn->thread_entry)
        state->references[borrows->reference_index[0]].input = true;
    if (!cleanup && fn->block_count == 1 && fn->blocks[0].term.kind == CF_CHECKED_RETURN)
        return verify_block_reads(fn, scratch, 0, facts, NULL, borrows, state, error);

    uint64_t possible[CF_CHECKED_PLACE_WORDS];
    if (cleanup) {
        for (unsigned w = 0; w < words; w++) possible[w] = facts[w] & cleanup->owners[w];
    }
    memset(scratch->status, UNREACHED, fn->block_count * sizeof(scratch->status[0]));
    unsigned pending = 0;
    ThreadLoans loans = {0};
    ThreadLoans *scoped = cleanup && cleanup->has_thread_loans ? &loans : NULL;
    merge_predecessor(scratch, &pending, words, 0, facts, cleanup, possible, scoped, borrows, state);
    while (pending) {
        uint16_t b = scratch->pending[--pending];
        const CfCheckedBlock *block = &fn->blocks[b];
        scratch->status[b] = PROCESSED;
        memcpy(facts, scratch->initialized[b], words * sizeof(*facts));
        if (cleanup) memcpy(possible, cleanup->possible[b], words * sizeof(*possible));
        if (scoped) *scoped = cleanup->thread_loans[b];
        if (borrows) *state = borrows->inputs[b];
        for (uint32_t i = block->first_op; i < block->first_op + block->op_count; i++) {
            const CfCheckedOp *op = &fn->ops[i];
            transfer_availability(facts, op);
            if (cleanup && updates_owner(op, cleanup))
                transfer_availability(possible, op);
            if (borrows) transfer_borrows(fn, op, borrows, state);
            if (scoped && op->opcode == CF_CHECKED_JOIN_THREAD)
                end_thread_loans(fn, scoped, op->value.source);
        }
        const CfCheckedTerm *term = &block->term;
        if (creates_owner(term->kind) || term->kind == CF_CHECKED_SPAWN_THREAD) {
            merge_predecessor(scratch, &pending, words, term->otherwise, facts, cleanup, possible, scoped, borrows, state);
            if (term->kind == CF_CHECKED_SPAWN_THREAD) {
                if (fn->places[term->value].type == CF_CHECKED_THREAD_I64) {
                    clear_place(facts, term->length);
                    clear_place(possible, term->length);
                } else {
                    initialize_place(scoped->bits, b);
                }
            }
            initialize_place(facts, term->value);
            initialize_place(possible, term->value);
        }
        if (term->kind != CF_CHECKED_RETURN)
            merge_predecessor(scratch, &pending, words, term->target, facts, cleanup, possible, scoped, borrows, state);
        if (term->kind == CF_CHECKED_BRANCH || term->kind == CF_CHECKED_RESIZE_SLICE)
            merge_predecessor(scratch, &pending, words, term->otherwise, facts, cleanup, possible, scoped, borrows, state);
    }

    /* Check every reachable read with the converged input facts. Solving
     * assumes transfers succeed. This pass proves their source reads. */
    for (uint16_t b = 0; b < fn->block_count; b++) {
        if (scratch->status[b] == UNREACHED) continue;
        memcpy(facts, scratch->initialized[b], words * sizeof(*facts));
        if (borrows) *state = borrows->inputs[b];
        if (!verify_block_reads(fn, scratch, b, facts, cleanup, borrows, state, error)) return false;
        if (cleanup && fn->blocks[b].term.kind == CF_CHECKED_RETURN) {
            /* Save the return-edge facts for lowering after the worklist is done. */
            memcpy(scratch->initialized[b], facts, words * sizeof(*facts));
            for (unsigned w = 0; w < words; w++)
                cleanup->conditional[w] |= cleanup->possible[b][w] & ~facts[w];
        }
    }
    return true;
}

static bool verify(const CfCheckedFunction *fn, CfCheckedScratch *scratch,
                   CleanupFacts *cleanup, BorrowFacts *borrows, CfCheckedError *error) {
    if (error) *error = (CfCheckedError){0};
    if (!verify_structure(fn, cleanup, borrows, error)) return false;
    if (!borrows || !fn->infer_loan_ends) return verify_flow(fn, scratch, cleanup, borrows, error);

    ReferenceLiveness liveness;
    liveness.at_op = fn->op_count ? malloc(fn->op_count * sizeof(*liveness.at_op)) : NULL;
    if (fn->op_count && !liveness.at_op)
        return reject(error, (CfCheckedSpan){0}, "cannot allocate reference liveness table", (CfStr){0});
    solve_reference_liveness(fn, borrows, &liveness);
    borrows->liveness = &liveness;
    bool valid = verify_flow(fn, scratch, cleanup, borrows, error);
    borrows->liveness = NULL;
    free(liveness.at_op);
    return valid;
}

static __attribute__((noinline)) bool verify_borrows(const CfCheckedFunction *fn, CfCheckedScratch *scratch,
                                                     CleanupFacts *cleanup, CfCheckedError *error) {
    /* Structure validation diagnoses malformed counts before accessing inputs. */
    unsigned blocks = fn->block_count > 0 && fn->block_count <= CF_CHECKED_MAX_BLOCKS ? fn->block_count : 1;
    BorrowState inputs[blocks];
    BorrowFacts borrows = {.inputs = inputs};
    return verify(fn, scratch, cleanup, &borrows, error);
}

static bool verify_function(const CfCheckedFunction *fn, CfCheckedScratch *scratch,
                            CleanupFacts *cleanup, CfCheckedError *error) {
    if (fn->loan_count || borrowed_result(fn) || fn->thread_entry)
        return verify_borrows(fn, scratch, cleanup, error);
    return verify(fn, scratch, cleanup, NULL, error);
}

static __attribute__((noinline)) bool verify_owners(const CfCheckedFunction *fn,
                                                    CfCheckedScratch *scratch, CfCheckedError *error) {
    CleanupFacts cleanup;
    return verify_function(fn, scratch, &cleanup, error);
}

bool cf_checked_verify(const CfCheckedFunction *fn, CfCheckedScratch *scratch, CfCheckedError *error) {
    if (fn->aggregate_count) return process_aggregate_fields(fn, scratch, NULL, false, error);
    if (fn->drop_count) return verify_owners(fn, scratch, error);
    return verify_function(fn, scratch, NULL, error);
}

static CType abi_type(CfCheckedType type) {
    if (type == CF_CHECKED_SHARED_I64) return (CType){.base = TY_I64, .ptr_depth = 1};
    return (CType){.base = type == CF_CHECKED_BOOL ? TY_BOOL : TY_I64};
}

static uint8_t place_flags(const CfCheckedFunction *fn, uint16_t place) {
    return fn->places[place].type == CF_CHECKED_BOOL ? FLAG_BOOL | FLAG_NONNEG : 0;
}

static uint16_t lower_slot(const CfCheckedFunction *fn, uint16_t *values, uint16_t place) {
    if (values[place] == WIRE_NONE) {
        uint8_t flags = place_flags(fn, place);
        bool abi_bool = place < fn->param_count && fn->places[place].type == CF_CHECKED_BOOL;
        uint16_t wire = cf_ir_append(OP_FFLOP_RD, FLAG_PURE | (abi_bool ? 0 : flags), 0,
                                     WIRE_NONE, WIRE_NONE, WIRE_NONE, place);
        /* A caller may leave the bits above the incoming bool byte unset. */
        if (abi_bool)
            wire = cf_ir_append(OP_UXTB, FLAG_PURE | flags, 0, wire, WIRE_NONE, WIRE_NONE, 0);
        values[place] = wire;
    }
    return values[place];
}

static uint16_t stack_address(uint16_t offset) {
    return cf_ir_append(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, offset);
}

static uint8_t scalar_mem_kind(CfCheckedType type) {
    return type == CF_CHECKED_BOOL ? MEM_U8 : MEM_I64;
}

static uint16_t load_scalar(const CfCheckedFunction *fn, uint16_t dest, uint16_t address) {
    return cf_ir_append(OP_MEM_LD, FLAG_PURE | place_flags(fn, dest), scalar_mem_kind(fn->places[dest].type),
                        address, WIRE_NONE, WIRE_NONE, 0);
}

static void store_scalar(const CfCheckedFunction *fn, uint16_t source, uint16_t address, uint16_t wire) {
    cf_ir_append(OP_MEM_ST, 0, scalar_mem_kind(fn->places[source].type),
                 address, WIRE_NONE, wire, 0);
}

static uint16_t lower_read(const CfCheckedFunction *fn, uint16_t *values, const uint16_t *offsets, uint16_t place) {
    if (offsets && offsets[place] != WIRE_NONE)
        return load_scalar(fn, place, stack_address(offsets[place]));
    return lower_slot(fn, values, place);
}

static void lower_value(const CfCheckedFunction *fn, uint16_t *values, const uint16_t *offsets,
                        uint16_t place, uint16_t wire, uint8_t flags) {
    if (offsets && offsets[place] != WIRE_NONE) {
        store_scalar(fn, place, stack_address(offsets[place]), wire);
    } else {
        values[place] = wire;
        cf_ir_append(OP_FFLOP_WR, flags, 0, wire, WIRE_NONE, WIRE_NONE, place);
    }
}

static void write_drop_flag(uint16_t flag, uint16_t *values, bool live) {
    uint8_t flags = FLAG_BOOL | FLAG_NONNEG;
    uint16_t wire = cf_ir_append(OP_CONST, FLAG_PURE | flags, 0, WIRE_NONE, WIRE_NONE,
                                 WIRE_NONE, cf_add_const(live));
    values[flag] = wire;
    cf_ir_append(OP_FFLOP_WR, flags, 0, wire, WIRE_NONE, WIRE_NONE, flag);
}

enum { STRONG_COUNT_OFFSET = 8, STRONG_CELL_BYTES = 16 };

static void lower_allocation(const CfCheckedFunction *fn, const CfCheckedTerm *term,
                             const CleanupFacts *cleanup, const CfCheckedDropHook *hook,
                             IPCore *core, uint16_t *values, const uint16_t *offsets,
                             uint32_t label_base, uint16_t block) {
    bool strong = term->kind == CF_CHECKED_ALLOC_STRONG;
    uint16_t address = hook->allocate(core, strong ? STRONG_CELL_BYTES : sizeof(int64_t), hook->context);
    cf_ir_append(OP_BRZ, 0, 0, address, WIRE_NONE, WIRE_NONE, label_base + term->otherwise);
    uint16_t initial = cf_ir_append(OP_CONST, FLAG_PURE | FLAG_NONNEG, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                    cf_add_const(strong));
    if (strong) {
        cf_ir_append(OP_MEM_ST, 0, MEM_I64, address, WIRE_NONE, initial, STRONG_COUNT_OFFSET);
        initial = lower_read(fn, values, offsets, term->length);
    }
    cf_ir_append(OP_MEM_ST, 0, MEM_I64, address, WIRE_NONE, initial, 0);
    cf_ir_append(OP_FFLOP_WR, 0, 0, address, WIRE_NONE, WIRE_NONE, term->value);
    uint16_t flag = cleanup->flags[term->value];
    if (flag != WIRE_NONE) write_drop_flag(flag, values, true);
    if (term->target != block + 1)
        cf_ir_append(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, label_base + term->target);
}

static uint16_t slice_length(uint16_t *values, uint16_t slot) {
    if (values[slot] == WIRE_NONE)
        values[slot] = cf_ir_append(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, slot);
    return values[slot];
}

static void write_length(uint16_t *values, uint16_t slot, uint16_t length) {
    values[slot] = length;
    cf_ir_append(OP_FFLOP_WR, 0, 0, length, WIRE_NONE, WIRE_NONE, slot);
}

enum { THREAD_SLICE_ADDRESS = 8, THREAD_SLICE_LENGTH = 16, THREAD_RECORD_SIZE = 24 };

static uint16_t load_record_word(uint16_t record, unsigned offset) {
    return cf_ir_append(OP_MEM_LD, FLAG_PURE, MEM_I64, record, WIRE_NONE, WIRE_NONE, offset);
}

static void store_record_word(uint16_t record, unsigned offset, uint16_t value) {
    cf_ir_append(OP_MEM_ST, 0, MEM_I64, record, WIRE_NONE, value, offset);
}

static void lower_thread_start(const CfCheckedFunction *fn, const CfCheckedTerm *term,
                                const CleanupFacts *cleanup, const CfCheckedDropHook *hook,
                                IPCore *core, uint16_t *values, uint16_t length_slot, uint16_t frame,
                                uint32_t label_base, uint16_t block) {
    uint16_t owner = term->length;
    uint16_t record = stack_address(frame);
    uint16_t address = lower_slot(fn, values, owner);
    uint16_t length = slice_length(values, length_slot);
    store_record_word(record, THREAD_SLICE_ADDRESS, address);
    store_record_word(record, THREAD_SLICE_LENGTH, length);
    uint16_t status = hook->spawn(core, fn->thread_worker_core, record, hook->context);
    cf_ir_append(OP_BRNZ, 0, 0, status, WIRE_NONE, WIRE_NONE, label_base + term->otherwise);
    if (fn->places[term->value].type == CF_CHECKED_THREAD_I64 && cleanup->flags[owner] != WIRE_NONE)
        write_drop_flag(cleanup->flags[owner], values, false);
    if (term->target != block + 1)
        cf_ir_append(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, label_base + term->target);
}

static void lower_thread_join(const CfCheckedFunction *fn, const CfCheckedOp *op, const CleanupFacts *cleanup,
                               const CfCheckedDropHook *hook, IPCore *core, uint16_t *values,
                               uint16_t length_slot, uint16_t frame, uint32_t trap) {
    uint16_t record = stack_address(frame);
    uint16_t thread = load_record_word(record, 0);
    uint16_t status = hook->join(core, thread, hook->context);
    cf_ir_append(OP_BRNZ, 0, 0, status, WIRE_NONE, WIRE_NONE, trap);
    if (op->dest == WIRE_NONE) return;
    lower_value(fn, values, NULL, op->dest, load_record_word(record, THREAD_SLICE_ADDRESS), 0);
    write_length(values, length_slot, load_record_word(record, THREAD_SLICE_LENGTH));
    if (cleanup->flags[op->dest] != WIRE_NONE) write_drop_flag(cleanup->flags[op->dest], values, true);
}

static uint16_t slice_bytes(uint16_t length) {
    return cf_ir_append(OP_SHL_IMM, FLAG_PURE, 3, length, WIRE_NONE, WIRE_NONE, 0);
}

static void lower_slice_allocation(const CfCheckedFunction *fn, const CfCheckedTerm *term,
                                   const CleanupFacts *cleanup, const CfCheckedDropHook *hook,
                                   IPCore *core, uint16_t *values, const uint16_t *offsets,
                                   uint16_t length_slot, uint32_t label_base, uint16_t block) {
    uint32_t failure = label_base + term->otherwise;
    uint16_t length = lower_read(fn, values, offsets, term->length);
    /* A negative length also exceeds this limit in the unsigned comparison. */
    uint16_t limit = cf_ir_append(OP_CONST, FLAG_PURE | FLAG_NONNEG, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                  cf_add_const(INT64_MAX / 8));
    cf_ir_append(OP_BRZ, 0, 0, length, WIRE_NONE, WIRE_NONE, failure);
    cf_ir_append(OP_BR_CMP, 0, CC_HI, length, limit, WIRE_NONE, failure);
    uint16_t bytes = slice_bytes(length);
    uint16_t address, old_bytes;
    if (term->kind == CF_CHECKED_RESIZE_SLICE) {
        address = lower_slot(fn, values, term->value);
        old_bytes = slice_bytes(slice_length(values, length_slot));
    } else {
        address = old_bytes = cf_ir_append(OP_CONST, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(0));
    }
    address = hook->resize(core, address, old_bytes, bytes, hook->context);
    cf_ir_append(OP_BRZ, 0, 0, address, WIRE_NONE, WIRE_NONE, failure);
    cf_ir_append(OP_FFLOP_WR, 0, 0, address, WIRE_NONE, WIRE_NONE, term->value);
    write_length(values, length_slot, length);
    uint16_t flag = cleanup->flags[term->value];
    if (flag != WIRE_NONE && term->kind == CF_CHECKED_ALLOC_SLICE) write_drop_flag(flag, values, true);
    if (term->target != block + 1)
        cf_ir_append(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, label_base + term->target);
}

static uint16_t indexed_address(const CfCheckedFunction *fn, uint16_t *values, const uint16_t *offsets,
                                uint16_t slice, uint16_t slot, uint16_t index, uint32_t failure) {
    uint16_t element = lower_read(fn, values, offsets, index);
    uint16_t len = slice_length(values, slot);
    cf_ir_append(OP_BR_CMP, 0, CC_HS, element, len, WIRE_NONE, failure);
    uint16_t base = lower_slot(fn, values, slice);
    uint16_t offset = slice_bytes(element);
    return cf_ir_append(OP_ADD, FLAG_PURE, 0, base, offset, WIRE_NONE, 0);
}

static void lower_drop(const CfCheckedFunction *fn, const CfCheckedDropHook *hook,
                       IPCore *core, uint16_t owner, uint16_t value) {
    if (fn->places[owner].type != CF_CHECKED_STRONG_I64) {
        hook->emit(core, owner, value, hook->context);
        return;
    }
    uint32_t skip = cf_new_label(0);
    uint16_t count = cf_ir_update_refcount(value, STRONG_COUNT_OFFSET, false, UINT32_MAX);
    cf_ir_append(OP_BRNZ, 0, 0, count, WIRE_NONE, WIRE_NONE, skip);
    hook->emit(core, owner, value, hook->context);
    cf_ir_append(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, skip);
}

static void lower_drops(const CfCheckedFunction *fn, const CfCheckedScratch *scratch,
                        const CleanupFacts *cleanup, const CfCheckedDropHook *hook,
                        IPCore *core, uint16_t b, uint16_t *values) {
    if (scratch->status[b] == UNREACHED) return;
    for (uint16_t i = 0; i < fn->drop_count; i++) {
        uint16_t owner = fn->drop_order[i];
        if (!is_initialized(cleanup->possible[b], owner)) continue;
        bool conditional = !is_initialized(scratch->initialized[b], owner);
        uint32_t skip = 0;
        if (conditional) {
            uint16_t flag = cleanup->flags[owner];
            uint16_t wire = values[flag];
            if (wire == WIRE_NONE)
                wire = cf_ir_append(OP_FFLOP_RD, FLAG_PURE | FLAG_BOOL | FLAG_NONNEG, 0,
                                     WIRE_NONE, WIRE_NONE, WIRE_NONE, flag);
            skip = cf_new_label(0);
            cf_ir_append(OP_BRZ, 0, 0, wire, WIRE_NONE, WIRE_NONE, skip);
        }
        uint16_t value = lower_slot(fn, values, owner);
        lower_drop(fn, hook, core, owner, value);
        if (conditional)
            cf_ir_append(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, skip);
    }
}

static bool entry_is_targeted(const CfCheckedFunction *fn) {
    for (uint16_t b = 0; b < fn->block_count; b++) {
        const CfCheckedTerm *term = &fn->blocks[b].term;
        if (term->kind != CF_CHECKED_RETURN &&
            (term->target == 0 || (has_two_edges(term->kind) && term->otherwise == 0)))
            return true;
    }
    return false;
}

static unsigned task_slot_offset(uint16_t slot) {
    return 8u * (slot + 1);
}

static uint16_t task_constant(int64_t value) {
    return cf_ir_append(OP_CONST, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(value));
}

static uint16_t task_parameter(uint16_t slot) {
    return cf_ir_append(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, slot);
}

static bool task_export_names(const CfCheckedFunction *fn, char (*names)[CF_IDENT_SIZE], CfCheckedError *error) {
    const char *suffixes[] = {"_resume", "_start", "_cancel"};
    for (unsigned i = 0; i < 3; i++) {
        if (strlen(fn->name) + strlen(suffixes[i]) >= CF_IDENT_SIZE)
            return reject(error, (CfCheckedSpan){0}, "checked coroutine name is too long", (CfStr){0});
        strcpy(names[i], fn->name);
        strcat(names[i], suffixes[i]);
        for (unsigned c = 0; c < g_cf.core_count; c++)
            if (!strcmp(names[i], g_cf.cores[c].name))
                return reject(error, (CfCheckedSpan){0}, "checked coroutine export name already exists", (CfStr){0});
    }
    return true;
}

static IPCore *task_export(const char *name, CType argument, CType result) {
    IPCore *core = &g_cf.cores[g_cf.core_count++];
    cf_reset_core(core);
    strcpy(core->name, name);
    core->is_defined = core->has_checked_memory = true;
    core->num_params = 1;
    core->ret_type = result;
    core->param_offset = cf_reserve_param_types(1);
    g_cf.param_types[core->param_offset] = argument;
    cf_add_core_slot(core, (FlopSlot){0});
    cf_flop_count(core, false);
    core->start_node = g_cf.node_count;
    return core;
}

static void lower_task_exports(const CfCheckedFunction *fn, const CleanupFacts *cleanup,
                               const CfCheckedDropHook *hook, uint16_t persisted,
                               const char *start, const char *cancel) {
    const CType pointer = {.base = TY_VOID, .ptr_depth = 1};
    IPCore *core = task_export(start, (CType){.base = TY_I64}, pointer);
    uint16_t frame = hook->allocate(core, task_slot_offset(persisted), hook->context);
    uint32_t done = cf_new_label(0);
    cf_ir_append(OP_BRZ, 0, 0, frame, WIRE_NONE, WIRE_NONE, done);
    uint16_t zero = task_constant(0);
    store_record_word(frame, 0, zero);
    store_record_word(frame, task_slot_offset(0), task_parameter(0));
    for (uint16_t slot = 1; slot < persisted; slot++)
        store_record_word(frame, task_slot_offset(slot), zero);
    cf_ir_append(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    cf_ir_append(OP_RET, 0, 0, frame, WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;

    core = task_export(cancel, pointer, (CType){.base = TY_VOID});
    frame = task_parameter(0);
    for (uint16_t i = 0; i < fn->drop_count; i++) {
        uint16_t owner = fn->drop_order[i];
        uint32_t next = cf_new_label(0);
        uint16_t live = load_record_word(frame, task_slot_offset(cleanup->flags[owner]));
        cf_ir_append(OP_BRZ, 0, 0, live, WIRE_NONE, WIRE_NONE, next);
        lower_drop(fn, hook, core, owner, load_record_word(frame, task_slot_offset(owner)));
        cf_ir_append(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
    }
    hook->emit(core, WIRE_NONE, frame, hook->context);
    cf_ir_append(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
}

static bool lower_verified(const CfCheckedFunction *fn, const CfCheckedScratch *scratch,
                           CleanupFacts *cleanup, const CfCheckedDropHook *hook,
                           CfCheckedError *error) {
    /* A read may also normalize an incoming boolean before use. */
    uint64_t nodes = 3 * fn->op_count + 5 * fn->block_count, rtl_blocks = 2 * fn->block_count;
    uint32_t labels = fn->block_count;
    uint16_t slots = fn->place_count;
    uint16_t stack_offsets[MAX_LOCALS], frame = 0;
    uint16_t lengths[MAX_LOCALS], thread_frames[MAX_LOCALS];
    const uint16_t *offsets = NULL;
    bool hosted_arm64 = g_cf.target_arch == ARCH_ARM64 && g_cf.target_os != CF_OS_WINDOWS &&
                        !(g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL));
    bool has_slices = fn->thread_entry || (cleanup && cleanup->has_slices);
    bool needs_trap = fn->task_entry;
    if (cleanup && (cleanup->has_heap || cleanup->has_slices || cleanup->has_strong)) {
        if (!hosted_arm64)
            return reject(error, (CfCheckedSpan){0}, "checked heap owners require hosted ARM64 lowering", (CfStr){0});
        if ((cleanup->has_heap || cleanup->has_strong) && (!hook->allocate || !hook->max_alloc_nodes))
            return reject(error, (CfCheckedSpan){0}, "checked heap owners require an allocation hook", (CfStr){0});
        for (uint32_t i = 0; i < fn->op_count; i++) {
            const CfCheckedOp *op = &fn->ops[i];
            if (op->opcode == CF_CHECKED_RELEASE) {
                nodes += 1u + hook->max_nodes;
                if (fn->places[op->dest].type == CF_CHECKED_STRONG_I64) {
                    nodes += 6;
                    labels++;
                }
            } else if (op->opcode == CF_CHECKED_RETAIN) {
                nodes += 5;
                needs_trap = true;
            }
        }
        for (uint16_t b = 0; b < fn->block_count; b++) {
            CfCheckedTermKind kind = fn->blocks[b].term.kind;
            if (kind == CF_CHECKED_ALLOC || kind == CF_CHECKED_ALLOC_STRONG)
                nodes += 8u + hook->max_alloc_nodes;
        }
    }
    if (has_slices) {
        if (cleanup && cleanup->has_slices && (!hook->resize || !hook->max_resize_nodes))
            return reject(error, (CfCheckedSpan){0}, "checked slices require a resize hook", (CfStr){0});
        for (uint16_t p = 0; p < fn->place_count; p++)
            if (slice_type(fn->places[p].type)) lengths[p] = slots++;
        nodes += 2u * fn->op_count; /* Transfers of slice lengths. */
        for (uint32_t i = 0; i < fn->op_count; i++) {
            if (!indexed_access(&fn->ops[i])) continue;
            nodes += 8;
            needs_trap = true;
        }
        for (uint16_t b = 0; b < fn->block_count; b++) {
            CfCheckedTermKind kind = fn->blocks[b].term.kind;
            if (kind == CF_CHECKED_ALLOC_SLICE || kind == CF_CHECKED_RESIZE_SLICE)
                nodes += 12u + hook->max_resize_nodes;
        }
    }
    if (fn->thread_entry) {
        if (!hosted_arm64)
            return reject(error, (CfCheckedSpan){0}, "checked thread workers require hosted ARM64 lowering",
                          (CfStr){0});
        nodes += 7u + fn->block_count;
    }
    if (cleanup && cleanup->has_threads) {
        if (!hook->spawn || !hook->join || !hook->max_spawn_nodes || !hook->max_join_nodes)
            return reject(error, (CfCheckedSpan){0}, "checked thread transfers require spawn and join hooks", (CfStr){0});
        for (uint16_t p = 0; p < fn->place_count; p++) {
            if (!thread_type(fn->places[p].type)) continue;
            thread_frames[p] = frame;
            frame += THREAD_RECORD_SIZE;
        }
        for (uint16_t b = 0; b < fn->block_count; b++)
            if (fn->blocks[b].term.kind == CF_CHECKED_SPAWN_THREAD) nodes += 10u + hook->max_spawn_nodes;
        for (uint32_t i = 0; i < fn->op_count; i++) {
            if (fn->ops[i].opcode != CF_CHECKED_JOIN_THREAD) continue;
            nodes += 10u + hook->max_join_nodes;
            needs_trap = true;
        }
    }
    if (needs_trap) {
        labels++;
        nodes += 3;
    }
    if (fn->loan_count || borrowed_result(fn)) {
        if (!hosted_arm64)
            return reject(error, (CfCheckedSpan){0}, "checked references require hosted ARM64 lowering", (CfStr){0});
        memset(stack_offsets, 0xff, sizeof(stack_offsets));
        offsets = stack_offsets;
        for (uint32_t i = 0; i < fn->op_count; i++) {
            const CfCheckedOp *op = &fn->ops[i];
            if (op->opcode != CF_CHECKED_BORROW) continue;
            uint16_t place = op->value.borrow.place;
            if (heap_type(fn->places[place].type)) continue;
            if (stack_offsets[place] != WIRE_NONE) continue;
            stack_offsets[place] = frame;
            frame += 8;
            if (place < fn->param_count) nodes += 4;
        }
        /* An operation can read and write through two distinct stack addresses. */
        nodes += fn->op_count;
    }
    if (cleanup) {
        uint16_t first_flag = slots;
        memset(cleanup->flags, 0xff, sizeof(cleanup->flags));
        for (uint16_t i = 0; i < fn->drop_count; i++) {
            uint16_t owner = fn->drop_order[i];
            if (fn->task_entry || is_initialized(cleanup->conditional, owner)) cleanup->flags[owner] = slots++;
        }
        if (slots != first_flag) {
            nodes += 2u * (slots - first_flag);
            for (uint32_t i = 0; i < fn->op_count; i++) {
                const CfCheckedOp *op = &fn->ops[i];
                if (op->dest != WIRE_NONE && updates_owner(op, cleanup) && cleanup->flags[op->dest] != WIRE_NONE)
                    nodes += 2;
                if (op->opcode == CF_CHECKED_MOVE && cleanup->flags[op->value.source] != WIRE_NONE)
                    nodes += 2;
            }
            rtl_blocks++;
        }
        for (uint16_t b = 0; b < fn->block_count; b++) {
            if (scratch->status[b] == UNREACHED || fn->blocks[b].term.kind != CF_CHECKED_RETURN)
                continue;
            for (uint16_t i = 0; i < fn->drop_count; i++) {
                uint16_t owner = fn->drop_order[i];
                if (!is_initialized(cleanup->possible[b], owner)) continue;
                nodes += 2u + hook->max_nodes;
                rtl_blocks += hook->max_nodes;
                if (fn->places[owner].type == CF_CHECKED_STRONG_I64) {
                    nodes += 6;
                    labels++;
                }
                if (!is_initialized(scratch->initialized[b], owner)) {
                    nodes += 3;
                    rtl_blocks += 2;
                    labels++;
                }
            }
        }
    }
    uint16_t persisted = slots;
    char task_names[3][CF_IDENT_SIZE];
    if (fn->task_entry) {
        if (!hosted_arm64 || !cleanup || !hook || !hook->allocate || !hook->max_alloc_nodes)
            return reject(error, (CfCheckedSpan){0}, "checked coroutines require hosted ARM64 frame hooks", (CfStr){0});
        if (!task_export_names(fn, task_names, error)) return false;
        slots += 2;
        labels += 1u + fn->drop_count;
        nodes += 32u + persisted * 3u + fn->block_count * (12u + hook->max_nodes) +
                 fn->drop_count * (5u + hook->max_nodes) + hook->max_alloc_nodes;
        for (uint16_t b = 0; b < fn->block_count; b++)
            if (fn->blocks[b].term.kind == CF_CHECKED_YIELD) nodes += 2u * persisted + 8u;
        if (g_cf.core_count > MAX_CORES - 3)
            return reject(error, (CfCheckedSpan){0}, "checked coroutine exceeds function capacity", (CfStr){0});
    }
    if (g_cf.core_count >= MAX_CORES || slots > MAX_LOCALS ||
        labels > cf_label_limit() - g_cf.label_count || nodes > MAX_NODES - g_cf.node_count ||
        ((g_cf.cli_flags & CLI_VERILOG) && rtl_blocks > MAX_VERILOG_BLOCKS))
        return reject(error, (CfCheckedSpan){0}, "checked function exceeds netlist capacity", (CfStr){0});

    IPCore *core = &g_cf.cores[g_cf.core_count++];
    cf_reset_core(core);
    strcpy(core->name, fn->task_entry ? task_names[0] : fn->name);
    core->is_defined = true;
    core->checked_borrow_result = borrowed_result(fn);
    if (fn->thread_entry) core->checked_thread_worker = worker_mode(fn->places[0].type);
    core->is_static = core->checked_borrow_result || core->checked_thread_worker;
    core->has_checked_memory = cleanup != NULL || offsets != NULL || fn->thread_entry;
    core->no_inline = core->has_checked_memory;
    core->local_mem_bytes = (frame + 15u) & ~15u;
    CType pointer = {.base = TY_VOID, .ptr_depth = 1};
    core->ret_type = fn->task_entry ? (CType){.base = TY_BOOL} :
                     fn->thread_entry ? pointer : abi_type(fn->result);
    core->num_params = fn->task_entry ? 2 : fn->thread_entry ? 1 : (uint8_t)fn->param_count;
    core->param_offset = cf_reserve_param_types(core->num_params);
    for (uint16_t p = 0; p < core->num_params; p++)
        g_cf.param_types[core->param_offset + p] = fn->task_entry ?
            (p ? (CType){.base = TY_I64, .ptr_depth = 1} : pointer) :
            fn->thread_entry ? pointer : abi_type(fn->places[p].type);
    for (uint16_t p = 0; p < slots; p++) {
        cf_add_core_slot(core, (FlopSlot){0});
        cf_flop_count(core, false);
    }

    uint32_t label_base = g_cf.label_count;
    uint32_t failure = label_base + fn->block_count;
    g_cf.label_count += fn->block_count + needs_trap;
    core->start_node = g_cf.node_count;
    uint16_t values[MAX_LOCALS];
    bool label_entry = fn->task_entry || slots == fn->place_count || entry_is_targeted(fn);
    if (fn->thread_entry) {
        uint16_t record = cf_ir_append(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        uint16_t address = load_record_word(record, THREAD_SLICE_ADDRESS);
        uint16_t length = load_record_word(record, THREAD_SLICE_LENGTH);
        write_length(values, 0, address);
        write_length(values, 1, length);
        write_length(values, lengths[0], length);
    }
    if (fn->task_entry) {
        uint16_t frame = task_parameter(0);
        uint16_t output = task_parameter(1);
        write_length(values, persisted, frame);
        write_length(values, persisted + 1, output);
        for (uint16_t slot = 0; slot < persisted; slot++)
            write_length(values, slot, load_record_word(frame, task_slot_offset(slot)));
        uint16_t state = load_record_word(frame, 0);
        cf_ir_append(OP_BRZ, 0, 0, state, WIRE_NONE, WIRE_NONE, label_base);
        for (uint16_t b = 0; b < fn->block_count; b++) {
            const CfCheckedTerm *term = &fn->blocks[b].term;
            if (term->kind == CF_CHECKED_YIELD)
                cf_ir_append(OP_BR_CMP, 0, CC_EQ, state, task_constant(term->target + 1),
                             WIRE_NONE, label_base + term->target);
        }
        cf_ir_append(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, failure);
    }
    if (cleanup && !fn->task_entry) {
        /* Initialize once on entry, keeping the writes outside back edges.
         * An untargeted entry can share its RTL state with these writes. */
        for (uint16_t i = 0; i < fn->drop_count; i++) {
            uint16_t owner = fn->drop_order[i];
            if (cleanup->flags[owner] != WIRE_NONE)
                write_drop_flag(cleanup->flags[owner], values, owner < fn->param_count);
        }
    }
    if (offsets) {
        for (uint16_t p = 0; p < fn->param_count; p++) {
            if (offsets[p] == WIRE_NONE) continue;
            values[p] = WIRE_NONE;
            uint16_t wire = lower_slot(fn, values, p);
            store_scalar(fn, p, stack_address(offsets[p]), wire);
        }
    }
    for (uint16_t b = 0; b < fn->block_count; b++) {
        const CfCheckedBlock *block = &fn->blocks[b];
        /* Within a block, reads use the latest wire. A flip-flop read in
         * the same RTL state would see the value before the clock edge. */
        for (uint16_t p = 0; p < slots; p++) values[p] = WIRE_NONE;
        if (b != 0 || label_entry)
            cf_ir_append(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, label_base + b);
        for (uint32_t i = block->first_op; i < block->first_op + block->op_count; i++) {
            const CfCheckedOp *op = &fn->ops[i];
            if (op->opcode == CF_CHECKED_JOIN_THREAD) {
                uint16_t length = op->dest == WIRE_NONE ? WIRE_NONE : lengths[op->dest];
                lower_thread_join(fn, op, cleanup, hook, core, values, length,
                                  thread_frames[op->value.source], failure);
                continue;
            }
            if (op->opcode == CF_CHECKED_RELEASE) {
                uint16_t owner = op->dest;
                lower_drop(fn, hook, core, owner, lower_slot(fn, values, owner));
                values[owner] = WIRE_NONE;
                if (cleanup->flags[owner] != WIRE_NONE) write_drop_flag(cleanup->flags[owner], values, false);
                continue;
            }
            if (indirect_store(op)) {
                uint16_t source = source_place(op);
                uint16_t wire = lower_read(fn, values, offsets, source);
                uint16_t address = indexed_access(op) ?
                    indexed_address(fn, values, offsets, op->dest, lengths[op->dest],
                                    op->value.indexed.index, failure) :
                    lower_slot(fn, values, op->dest);
                if (fn->places[op->dest].type == CF_CHECKED_ATOMIC_SLICE_I64)
                    cf_ir_append(OP_ATOMIC_ST, 0, MEM_I64, address, wire, WIRE_NONE, ATOMIC_SEQ_CST);
                else
                    store_scalar(fn, source, address, wire);
                continue;
            }
            if (!writes_value(op)) continue;
            uint8_t flags = place_flags(fn, op->dest);
            uint16_t wire;
            if (op->opcode == CF_CHECKED_CONST) {
                if (op->value.constant >= 0) flags |= FLAG_NONNEG;
                wire = cf_ir_append(OP_CONST, FLAG_PURE | flags, 0, WIRE_NONE, WIRE_NONE,
                                    WIRE_NONE, cf_add_const(op->value.constant));
            } else if (op->opcode == CF_CHECKED_BORROW) {
                uint16_t place = op->value.borrow.place;
                wire = offsets[place] == WIRE_NONE ? lower_slot(fn, values, place) : stack_address(offsets[place]);
            } else if (op->opcode == CF_CHECKED_BORROW_INDEX) {
                uint16_t source = op->value.indexed.place;
                wire = indexed_address(fn, values, offsets, source, lengths[source],
                                       op->value.indexed.index, failure);
            } else if (op->opcode == CF_CHECKED_LOAD) {
                wire = load_scalar(fn, op->dest, lower_slot(fn, values, op->value.source));
            } else if (op->opcode == CF_CHECKED_LOAD_INDEX) {
                uint16_t source = op->value.indexed.place;
                uint16_t address = indexed_address(fn, values, offsets, source, lengths[source],
                                                   op->value.indexed.index, failure);
                wire = fn->places[source].type == CF_CHECKED_ATOMIC_SLICE_I64 ?
                    cf_ir_append(OP_ATOMIC_LD, 0, MEM_I64, address, WIRE_NONE, WIRE_NONE, ATOMIC_SEQ_CST) :
                    load_scalar(fn, op->dest, address);
            } else if (op->opcode == CF_CHECKED_CALL_BORROW) {
                uint16_t arg = lower_slot(fn, values, op->value.call.argument);
                uint16_t node = cf_ir_append(OP_ARG, 0, 0, arg, WIRE_NONE, WIRE_NONE, 8);
                g_cf.nodes[node].next = WIRE_NONE;
                wire = cf_ir_append(OP_CORE_CALL, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, op->value.call.core);
                core->has_calls = true;
            } else {
                wire = lower_read(fn, values, offsets, op->value.source);
                if (op->opcode == CF_CHECKED_RETAIN)
                    cf_ir_update_refcount(wire, STRONG_COUNT_OFFSET, true, failure);
                if (op->opcode == CF_CHECKED_MOVE) values[op->value.source] = WIRE_NONE;
            }
            lower_value(fn, values, offsets, op->dest, wire, flags);
            if (has_slices && slice_type(fn->places[op->dest].type)) {
                uint16_t len = slice_length(values, lengths[source_place(op)]);
                write_length(values, lengths[op->dest], len);
            }
            if (cleanup) {
                uint16_t dest_flag = cleanup->flags[op->dest];
                if (dest_flag != WIRE_NONE) write_drop_flag(dest_flag, values, true);
                if (op->opcode == CF_CHECKED_MOVE) {
                    uint16_t source_flag = cleanup->flags[op->value.source];
                    if (source_flag != WIRE_NONE) write_drop_flag(source_flag, values, false);
                }
            }
        }
        const CfCheckedTerm *term = &block->term;
        switch (term->kind) {
        case CF_CHECKED_GOTO:
            if (term->target != b + 1)
                cf_ir_append(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, label_base + term->target);
            break;
        case CF_CHECKED_BRANCH: {
            uint16_t condition = lower_read(fn, values, offsets, term->value);
            bool true_falls_through = term->target == b + 1;
            uint16_t target = true_falls_through ? term->otherwise : term->target;
            cf_ir_append(true_falls_through ? OP_BRZ : OP_BRNZ, 0, 0, condition,
                         WIRE_NONE, WIRE_NONE, label_base + target);
            if (!true_falls_through && term->otherwise != b + 1)
                cf_ir_append(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, label_base + term->otherwise);
            break;
        }
        case CF_CHECKED_YIELD: {
            uint16_t frame = task_parameter(persisted);
            for (uint16_t slot = 0; slot < persisted; slot++)
                store_record_word(frame, task_slot_offset(slot), slice_length(values, slot));
            store_record_word(frame, 0, task_constant(term->target + 1));
            cf_ir_append(OP_RET, 0, 0, task_constant(0), WIRE_NONE, WIRE_NONE, 0);
            break;
        }
        case CF_CHECKED_RETURN: {
            uint16_t result = fn->thread_entry ?
                cf_ir_append(OP_CONST, FLAG_PURE | FLAG_NONNEG, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(0)) :
                lower_read(fn, values, offsets, term->value);
            if (cleanup) lower_drops(fn, scratch, cleanup, hook, core, b, values);
            if (fn->task_entry) {
                store_record_word(task_parameter(persisted + 1), 0, result);
                hook->emit(core, WIRE_NONE, task_parameter(persisted), hook->context);
                result = task_constant(1);
            }
            cf_ir_append(OP_RET, 0, 0, result, WIRE_NONE, WIRE_NONE, 0);
            break;
        }
        case CF_CHECKED_ALLOC: case CF_CHECKED_ALLOC_STRONG:
            lower_allocation(fn, term, cleanup, hook, core, values, offsets, label_base, b);
            break;
        case CF_CHECKED_ALLOC_SLICE: case CF_CHECKED_RESIZE_SLICE:
            lower_slice_allocation(fn, term, cleanup, hook, core, values, offsets,
                                   lengths[term->value], label_base, b);
            break;
        case CF_CHECKED_SPAWN_THREAD:
            lower_thread_start(fn, term, cleanup, hook, core, values, lengths[term->length],
                               thread_frames[term->value], label_base, b);
            break;
        }
    }
    if (needs_trap) {
        cf_ir_append(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, failure);
        cf_ir_append(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        cf_ir_append(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, failure);
    }
    core->end_node = g_cf.node_count;
    if (fn->task_entry) lower_task_exports(fn, cleanup, hook, persisted, task_names[1], task_names[2]);
    return true;
}

bool cf_checked_lower(const CfCheckedFunction *fn, CfCheckedScratch *scratch, CfCheckedError *error) {
    if (fn->drop_count)
        return reject(error, (CfCheckedSpan){0}, "checked owners require a cleanup hook", (CfStr){0});
    if (fn->aggregate_count) return process_aggregate_fields(fn, scratch, NULL, true, error);
    return verify_function(fn, scratch, NULL, error) && lower_verified(fn, scratch, NULL, NULL, error);
}

bool cf_checked_lower_with_cleanup(const CfCheckedFunction *fn, CfCheckedScratch *scratch,
                                   const CfCheckedDropHook *hook, CfCheckedError *error) {
    if (!fn->drop_count) return cf_checked_lower(fn, scratch, error);
    if (!hook || !hook->emit)
        return reject(error, (CfCheckedSpan){0}, "checked owners require a cleanup hook", (CfStr){0});
    if (fn->aggregate_count) return process_aggregate_fields(fn, scratch, hook, true, error);
    CleanupFacts cleanup;
    return verify_function(fn, scratch, &cleanup, error) && lower_verified(fn, scratch, &cleanup, hook, error);
}
