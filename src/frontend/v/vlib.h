#ifndef CF_V_VLIB_H
#define CF_V_VLIB_H

#include "module.h"

bool vlib_string_method_name(CfStr name);
int vlib_find_string_method(VProgram *program, CfStr name, VLexer *declaration);
int vlib_find_byte_predicate(VProgram *program, CfStr name, VLexer *declaration);

#endif
