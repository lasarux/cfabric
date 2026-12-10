#include "vlib.h"

bool vlib_string_method_name(CfStr name) {
    return cf_str_eq(name, CF_STR_LIT("to_lower_ascii")) || cf_str_eq(name, CF_STR_LIT("to_upper_ascii"));
}

int vlib_find_string_method(VProgram *program, CfStr name, VLexer *declaration) {
    return v_find_builtin_function(program, "string.v", name, CF_STR_LIT("string"), CF_STR_LIT("string"),
                                   declaration);
}

int vlib_find_byte_predicate(VProgram *program, CfStr name, VLexer *declaration) {
    const char *filename = cf_str_eq(name, CF_STR_LIT("is_capital")) ? "int.v" : "string.v";
    return v_find_builtin_function(program, filename, name, CF_STR_LIT("u8"), CF_STR_LIT("bool"), declaration);
}
