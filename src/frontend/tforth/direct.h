#ifndef CF_TFORTH_DIRECT_H
#define CF_TFORTH_DIRECT_H

#include "cfabric_ir.h"

enum {
    TF_ALIAS = 256,
    TF_RESULT_SLOT,
    TF_SLICE_NEW,
    TF_SLICE_DROP,
    TF_SLICE_GET, /* left is the pointer, right is the index, immediate is the length value ID. */
    TF_SLICE_SET,
    TF_SLICE_SUB
};

/* A word's typed scalar graph. Value IDs come from the TForth stack checker.
 * Arguments staged with cf_tf_pass belong to the next unconditional edge. */
void cf_tf_start(IPCore *core);
unsigned cf_tf_block(int line);
void cf_tf_enter(unsigned block, int line);
void cf_tf_jump(unsigned block, int line);
void cf_tf_branch(unsigned block, unsigned condition, bool when_zero, int line);
void cf_tf_pass(unsigned parameter, unsigned value, uint8_t type, int line);
void cf_tf_return(unsigned value);
void cf_tf_value(unsigned result, uint8_t type, uint16_t op, uint8_t aux,
                 unsigned left, unsigned right, int64_t immediate, bool checked, int line);
void cf_tf_slice_store(unsigned pointer, unsigned length, unsigned index, unsigned value, int line);
void cf_tf_slice_sub(unsigned result, unsigned pointer, unsigned length, unsigned start, unsigned count, int line);
void cf_tf_lower(void);

#endif
