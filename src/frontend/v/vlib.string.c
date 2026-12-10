#include "vlib.h"

static bool take(VLexer *lex, int kind) {
    if (lex->token.kind != kind) return false;
    v_advance(lex);
    return true;
}

static bool take_name(VLexer *lex, CfStr name) {
    return cf_str_eq(lex->token.text, name) && take(lex, V_NAME);
}

static bool matching_method(VLexer lex, CfStr receiver, CfStr name, CfStr result) {
    return take(&lex, V_FN) && take(&lex, '(') && take(&lex, V_NAME) &&
           take_name(&lex, receiver) && take(&lex, ')') && take_name(&lex, name) &&
           take(&lex, '(') && take(&lex, ')') && take_name(&lex, result) && lex.token.kind == '{';
}

static void skip_body(VLexer *lex) {
    unsigned depth = 0;
    do {
        if (lex->token.kind == '{') depth++;
        if (lex->token.kind == '}') depth--;
        v_advance(lex);
    } while (depth && lex->token.kind);
}

static int find_method(VProgram *program, const char *filename, CfStr receiver, CfStr name,
                       CfStr result, VLexer *declaration) {
    int id = v_builtin_source_file(program, filename);
    if (id < 0) return -1;
    const VFile *file = &program->files[id];
    const char *saved = g_cf.diagnostic_file;
    g_cf.diagnostic_file = file->path;
    VLexer lex = file->declarations;
    int found = -1;
    /* Load only the requested method. Other builtin declarations can depend
     * on the reference backend's layouts and conditional compilation. */
    while (lex.token.kind) {
        if (lex.token.kind == '{') {
            skip_body(&lex);
            continue;
        }
        bool public = lex.token.kind == V_PUB;
        v_advance(&lex);
        if (public && matching_method(lex, receiver, name, result)) {
            *declaration = lex;
            found = id;
            break;
        }
    }
    g_cf.diagnostic_file = saved;
    return found;
}

bool vlib_string_method_name(CfStr name) {
    return cf_str_eq(name, CF_STR_LIT("to_lower_ascii")) || cf_str_eq(name, CF_STR_LIT("to_upper_ascii"));
}

int vlib_find_string_method(VProgram *program, CfStr name, VLexer *declaration) {
    return find_method(program, "string.v", CF_STR_LIT("string"), name, CF_STR_LIT("string"), declaration);
}

int vlib_find_byte_predicate(VProgram *program, CfStr name, VLexer *declaration) {
    const char *filename = cf_str_eq(name, CF_STR_LIT("is_capital")) ? "int.v" : "string.v";
    return find_method(program, filename, CF_STR_LIT("u8"), name, CF_STR_LIT("bool"), declaration);
}
