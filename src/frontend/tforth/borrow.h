#ifndef CF_TFORTH_BORROW_H
#define CF_TFORTH_BORROW_H

#include "cfabric_ir.h"

void cf_tf_loans_start(void);
void cf_tf_loans_label(unsigned block, int line);
void cf_tf_loans_enter(unsigned block);
void cf_tf_loans_jump(unsigned block);
void cf_tf_loans_branch(unsigned target, int line);
void cf_tf_loans_return(void);
void cf_tf_loans_define(unsigned value, int line);
void cf_tf_loans_use(unsigned value, int line);
void cf_tf_loans_conflict(unsigned value, int line);
void cf_tf_loans_copy(unsigned dest, unsigned src, int line);
void cf_tf_loans_end_copies(int line);
void cf_tf_loans_verify(void);

#endif
