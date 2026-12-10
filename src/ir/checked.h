#ifndef CF_CHECKED_IR_H
#define CF_CHECKED_IR_H

#include "cfabric_ir.h"

#define CF_CHECKED_MAX_BLOCKS 256
#define CF_CHECKED_PLACE_WORDS ((MAX_LOCALS + 63) / 64)
#define CF_CHECKED_MAX_LOANS 64
#define CF_CHECKED_MAX_REFERENCES 64

typedef struct {
    uint32_t line, column;
} CfCheckedSpan;

typedef enum {
    CF_CHECKED_BOOL,
    CF_CHECKED_I64,
    CF_CHECKED_SHARED_BOOL,
    CF_CHECKED_SHARED_I64,
    CF_CHECKED_EXCLUSIVE_BOOL,
    CF_CHECKED_EXCLUSIVE_I64,
    CF_CHECKED_OWNED_I64, /* Unique owner of an initialized heap cell. */
    CF_CHECKED_OWNED_SLICE_I64,
    CF_CHECKED_SHARED_SLICE_I64,
    CF_CHECKED_EXCLUSIVE_SLICE_I64,
    CF_CHECKED_THREAD_I64, /* Joinable thread uniquely holding an owned slice. */
    CF_CHECKED_STRONG_I64, /* Strong handle to an immutable i64 heap cell. */
    CF_CHECKED_SHARED_THREAD_I64, /* Joinable worker with a scoped shared slice loan. */
    CF_CHECKED_OWNED_ATOMIC_SLICE_I64,
    CF_CHECKED_ATOMIC_SLICE_I64, /* Shared view whose elements can be accessed only atomically. */
} CfCheckedType;

typedef struct {
    CfStr name;
    CfCheckedType type;
} CfCheckedPlace;

typedef struct {
    CfStr name;
    uint16_t first_field, field_count; /* Disjoint, consecutive local places in layout order. */
} CfCheckedAggregate;

typedef enum {
    CF_CHECKED_CONST,
    CF_CHECKED_COPY,
    CF_CHECKED_MOVE, /* Transfer a whole place and make the source unavailable. */
    CF_CHECKED_BORROW, /* dest = reference, borrow.place = scalar or heap owner. */
    CF_CHECKED_BORROW_INDEX, /* dest = shared entry reference, indexed.place = slice owner. */
    CF_CHECKED_LOAD,   /* dest = scalar, source = reference. */
    CF_CHECKED_STORE,  /* dest = exclusive reference, source = scalar. */
    CF_CHECKED_END_LOAN,
    CF_CHECKED_STORAGE_LIVE, /* Start a new, uninitialized lifetime for dest. */
    CF_CHECKED_STORAGE_DEAD, /* End the lifetime of dest after its loans end. */
    CF_CHECKED_RELEASE, /* Drop the heap owner in dest and make it unavailable. */
    CF_CHECKED_LOAD_INDEX,  /* dest = scalar, indexed.place = slice. */
    CF_CHECKED_STORE_INDEX, /* dest = exclusive slice, indexed.place = scalar. */
    CF_CHECKED_CALL_BORROW, /* Call a verified shared-i64-reference helper. */
    CF_CHECKED_MOVE_FIELDS, /* dest and source are aggregate IDs with matching field types. */
    CF_CHECKED_JOIN_THREAD, /* source is the handle, dest receives the owner or is WIRE_NONE for a shared worker. */
    CF_CHECKED_RETAIN, /* Create another strong handle from source. */
} CfCheckedOpcode;

typedef struct {
    CfCheckedSpan span;
    CfCheckedOpcode opcode;
    uint16_t dest;
    union {
        int64_t constant;
        uint16_t source;
        uint16_t loan; /* END_LOAN uses only this operand. */
        struct {
            uint16_t place, loan;
        } borrow;
        struct {
            uint16_t place, index, loan;
        } indexed;
        struct {
            uint16_t argument, core;
        } call;
    } value;
} CfCheckedOp;

typedef enum {
    CF_CHECKED_GOTO,
    CF_CHECKED_BRANCH,
    CF_CHECKED_RETURN,
    CF_CHECKED_ALLOC, /* Allocate and zero an i64 cell, with separate success and failure edges. */
    CF_CHECKED_ALLOC_SLICE,
    CF_CHECKED_RESIZE_SLICE,
    CF_CHECKED_SPAWN_THREAD,
    CF_CHECKED_ALLOC_STRONG, /* Allocate an immutable cell initialized from length. */
    CF_CHECKED_YIELD, /* Save a checked coroutine's frame and resume at target. */
} CfCheckedTermKind;

typedef struct {
    CfCheckedSpan span;
    CfCheckedTermKind kind;
    uint16_t value; /* Condition, return place, or allocation destination. */
    uint16_t target, otherwise; /* For ALLOC, success and failure respectively. */
    uint16_t length; /* Slice length, spawned owner, or initial value for ALLOC_STRONG. */
} CfCheckedTerm;

typedef struct {
    uint32_t first_op, op_count;
    CfCheckedTerm term;
} CfCheckedBlock;

enum { CF_CHECKED_WORKER_EXCLUSIVE = 1, CF_CHECKED_WORKER_SHARED, CF_CHECKED_WORKER_ATOMIC };

typedef struct {
    const char *name;
    const CfCheckedPlace *places; /* Parameters occupy the first places. */
    const CfCheckedBlock *blocks; /* Block zero is the entry. */
    const CfCheckedOp *ops;
    uint16_t place_count, param_count, block_count;
    uint32_t op_count;
    CfCheckedType result; /* A shared i64 reference result is tied to the sole reference input. */
    const uint16_t *drop_order; /* Owning places, in cleanup order at normal returns. */
    uint16_t drop_count;
    uint16_t loan_count; /* Dense IDs, each defined by one borrow operation. */
    bool infer_loan_ends; /* Use reference liveness in addition to explicit END_LOAN operations. */
    const CfCheckedAggregate *aggregates;
    uint16_t aggregate_count;
    bool thread_entry; /* The worker receives a slice view and its length. */
    bool task_entry; /* Export hosted start, resume, and cancel functions. */
    uint16_t thread_worker_core; /* Verified worker used by this function's SPAWN_THREAD terminators. */
} CfCheckedFunction;

typedef struct {
    uint64_t initialized[CF_CHECKED_MAX_BLOCKS][CF_CHECKED_PLACE_WORDS];
    uint16_t pending[CF_CHECKED_MAX_BLOCKS];
    uint8_t status[CF_CHECKED_MAX_BLOCKS];
} CfCheckedScratch;

typedef struct {
    CfCheckedSpan span;
    const char *message;
    CfStr place;
    CfCheckedSpan move_span;
    CfCheckedSpan loan_span;
    CfCheckedSpan release_span;
} CfCheckedError;

typedef struct {
    /* A trusted lowering hook appends at most max_nodes straight-line nodes.
     * The owner value has already been checked and, when needed, guarded.
     * For a heap owner, emit frees the cell from the paired allocator.
     * For a strong handle, lowering calls emit only on the final release. */
    void (*emit)(IPCore *core, uint16_t place, uint16_t value, void *context);
    void *context;
    uint16_t max_nodes;
    /* A trusted allocator appends at most max_alloc_nodes straight-line nodes.
     * Its result wire is null or points to a fresh, aligned region of bytes
     * writable by the caller and releasable by emit. */
    uint16_t (*allocate)(IPCore *core, uint32_t bytes, void *context);
    uint16_t max_alloc_nodes;
    /* With a null address, allocate zeroed storage. Otherwise resize the
     * existing allocation, preserving its prefix and zeroing newly added
     * bytes. A null result leaves the previous allocation intact. All
     * operands are wires. Append at most max_resize_nodes straight-line nodes. */
    uint16_t (*resize)(IPCore *core, uint16_t address, uint16_t old_bytes, uint16_t bytes, void *context);
    uint16_t max_resize_nodes;
    /* A thread record has three aligned words for the native thread ID,
     * slice address, and length. Spawn passes the record to the verified
     * worker and reports zero on success or nonzero with no child started.
     * Join reports zero after synchronization or nonzero to trap. */
    uint16_t (*spawn)(IPCore *core, uint16_t worker, uint16_t record, void *context);
    uint16_t (*join)(IPCore *core, uint16_t thread, void *context);
    uint16_t max_spawn_nodes, max_join_nodes;
} CfCheckedDropHook;

bool cf_checked_verify(const CfCheckedFunction *fn, CfCheckedScratch *scratch, CfCheckedError *error);
/* Verify before appending a function to the current netlist. */
bool cf_checked_lower(const CfCheckedFunction *fn, CfCheckedScratch *scratch, CfCheckedError *error);
bool cf_checked_lower_with_cleanup(const CfCheckedFunction *fn, CfCheckedScratch *scratch,
                                   const CfCheckedDropHook *hook, CfCheckedError *error);

#endif
