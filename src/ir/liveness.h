#ifndef CF_LIVENESS_H
#define CF_LIVENESS_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* Transfer the successor entries backwards through one block. The callback
 * writes the new entry and reports whether it changed. Entries start empty. */
static inline void cf_liveness_solve(unsigned block_count,
                                     bool (*update)(void *context, unsigned block),
                                     void *context) {
    bool changed;
    do {
        changed = false;
        for (unsigned block = block_count; block-- > 0;)
            changed |= update(context, block);
    } while (changed);
}

#endif
