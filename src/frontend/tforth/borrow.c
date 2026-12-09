#include "borrow.h"
#include "liveness.h"

#include <stdlib.h>

#define VIEW_WORDS ((MAX_LOCALS + 63) / 64)

typedef enum {
    LOAN_DEFINE, LOAN_USE, LOAN_CONFLICT, LOAN_COPY, LOAN_END_COPIES,
} LoanOpKind;

typedef struct {
    LoanOpKind kind;
    uint16_t value, source;
    int line;
} LoanOp;

typedef struct {
    unsigned first, end, target, otherwise;
    uint64_t live[VIEW_WORDS];
} LoanBlock;

/* Reused after a diagnostic unwinds the serialized frontend. */
static struct {
    LoanBlock *blocks;
    LoanOp *ops;
    uint16_t labels[MAX_NODES];
    unsigned count, current, op_count, block_capacity, op_capacity;
    bool conflicts, copying;
} loans;

static void *grow(void *buffer, unsigned *capacity, size_t item_size, int line) {
    unsigned next = *capacity ? *capacity * 2 : 32;
    void *larger = realloc(buffer, next * item_size);
    if (!larger) cf_die(line, "tforth: out of memory for loan analysis");
    *capacity = next;
    return larger;
}

static unsigned new_block(int line) {
    if (loans.count == MAX_NODES) cf_die(line, "tforth: too many loan analysis blocks");
    if (loans.count == loans.block_capacity)
        loans.blocks = grow(loans.blocks, &loans.block_capacity, sizeof(*loans.blocks), line);
    unsigned block = loans.count++;
    loans.blocks[block] = (LoanBlock){.target = WIRE_NONE, .otherwise = WIRE_NONE};
    return block;
}

void cf_tf_loans_label(unsigned label, int line) {
    loans.labels[label] = new_block(line);
}

void cf_tf_loans_start(void) {
    loans.count = loans.op_count = 0;
    loans.current = new_block(0);
    loans.conflicts = loans.copying = false;
}

void cf_tf_loans_return(void) {
    loans.blocks[loans.current].end = loans.op_count;
    loans.current = WIRE_NONE;
}

static void jump_to(unsigned block) {
    loans.blocks[loans.current].target = block;
    cf_tf_loans_return();
}

void cf_tf_loans_jump(unsigned label) {
    jump_to(loans.labels[label]);
}

static void enter_block(unsigned block) {
    if (loans.current != WIRE_NONE) jump_to(block);
    loans.current = block;
    loans.blocks[block].first = loans.op_count;
    loans.blocks[block].end = loans.op_count;
}

void cf_tf_loans_enter(unsigned label) {
    enter_block(loans.labels[label]);
}

void cf_tf_loans_branch(unsigned target, int line) {
    loans.blocks[loans.current].otherwise = loans.labels[target];
    enter_block(new_block(line));
}

static void record(LoanOpKind kind, unsigned value, unsigned source, int line) {
    if (loans.op_count == MAX_NODES) cf_die(line, "tforth: too many loan analysis operations");
    if (loans.op_count == loans.op_capacity)
        loans.ops = grow(loans.ops, &loans.op_capacity, sizeof(*loans.ops), line);
    loans.ops[loans.op_count++] = (LoanOp){kind, value, source, line};
}

void cf_tf_loans_define(unsigned value, int line) {
    record(LOAN_DEFINE, value, 0, line);
}

void cf_tf_loans_use(unsigned value, int line) {
    record(LOAN_USE, value, 0, line);
}

void cf_tf_loans_conflict(unsigned value, int line) {
    record(LOAN_CONFLICT, value, 0, line);
    loans.conflicts = true;
}

void cf_tf_loans_copy(unsigned dest, unsigned src, int line) {
    record(LOAN_COPY, dest, src, line);
    loans.copying = true;
}

void cf_tf_loans_end_copies(int line) {
    if (loans.copying) record(LOAN_END_COPIES, 0, 0, line);
    loans.copying = false;
}

static uint64_t bit(unsigned value) {
    return UINT64_C(1) << (value % 64);
}

static void scan(const LoanBlock *block, uint64_t *live, bool diagnose) {
    for (unsigned word = 0; word < VIEW_WORDS; word++) {
        live[word] = block->target == WIRE_NONE ? 0 : loans.blocks[block->target].live[word];
        if (block->otherwise != WIRE_NONE) live[word] |= loans.blocks[block->otherwise].live[word];
    }
    for (unsigned i = block->end; i > block->first;) {
        const LoanOp *op = &loans.ops[--i];
        switch (op->kind) {
        case LOAN_DEFINE:
            live[op->value / 64] &= ~bit(op->value);
            break;
        case LOAN_USE:
            live[op->value / 64] |= bit(op->value);
            break;
        case LOAN_CONFLICT:
            if (diagnose && (live[op->value / 64] & bit(op->value)))
                cf_die(op->line, "tforth: cannot 'slice!' an owned-slice with a live borrow");
            break;
        case LOAN_END_COPIES: {
            /* Loop edges can permute their inputs. Read every source from
             * the same state, before substituting any of the destinations. */
            uint64_t sources[VIEW_WORDS] = {0};
            while (i > block->first && loans.ops[i - 1].kind == LOAN_COPY) {
                const LoanOp *copy = &loans.ops[--i];
                if (live[copy->value / 64] & bit(copy->value))
                    sources[copy->source / 64] |= bit(copy->source);
                live[copy->value / 64] &= ~bit(copy->value);
            }
            for (unsigned word = 0; word < VIEW_WORDS; word++) live[word] |= sources[word];
            break;
        }
        case LOAN_COPY:
            break;
        }
    }
}

static bool update(void *context, unsigned block) {
    (void)context;
    LoanBlock *entry = &loans.blocks[block];
    uint64_t live[VIEW_WORDS];
    scan(entry, live, false);
    bool changed = memcmp(entry->live, live, sizeof(live)) != 0;
    memcpy(entry->live, live, sizeof(live));
    return changed;
}

void cf_tf_loans_verify(void) {
    if (!loans.conflicts) return;
    cf_liveness_solve(loans.count, update, NULL);
    for (unsigned block = 0; block < loans.count; block++) {
        uint64_t live[VIEW_WORDS];
        scan(&loans.blocks[block], live, true);
    }
}
