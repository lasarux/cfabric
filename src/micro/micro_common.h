#ifndef MICRO_COMMON_H
#define MICRO_COMMON_H

#include "cf_str.h"
#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

extern bool micro_debug_lines;
void micro_debug_at(const char *cursor);

static inline CfStr micro_next_line(const char **cursor) {
    const char *start = *cursor;
    if (micro_debug_lines) micro_debug_at(start);
    const char *eol = strchr(start, '\n');
    if (eol) {
        *cursor = eol + 1;
        return cf_str_between(start, eol);
    }
    CfStr line = cf_str_cstr(start);
    *cursor = start + line.len;
    return line;
}

static inline CfStr micro_next_trimmed_line(const char **cursor) {
    CfStr line = micro_next_line(cursor);
    while (line.len && isspace((unsigned char)line.ptr[line.len - 1])) line.len--;
    while (line.len && isspace((unsigned char)*line.ptr)) {
        line.ptr++;
        line.len--;
    }
    return line;
}

static inline bool micro_starts_ci(const char *text, size_t len, const char *prefix) {
    size_t prefix_len = strlen(prefix);
    if (len < prefix_len) return false;
    for (size_t i = 0; i < prefix_len; i++) {
        if (toupper((unsigned char)text[i]) != toupper((unsigned char)prefix[i])) return false;
    }
    return true;
}

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} MicroBuf;

typedef struct {
    char names[128][64];
    int count;
} MicroLocals;

void mb_init(MicroBuf *b);
void mb_free(MicroBuf *b);
void mb_puts(MicroBuf *b, const char *s);
void mb_putn(MicroBuf *b, const char *s, size_t n);
void mb_putc(MicroBuf *b, char c);
void mb_printf(MicroBuf *b, const char *fmt, ...);
void mb_emit_prelude(MicroBuf *b);
void mb_emit_hls_fixedpoint_helpers(MicroBuf *b);
const char *micro_map_scalar_type(const char *t, size_t n, const char *fallback);
void micro_emit_hls_directive(MicroBuf *out, const char *attr, size_t len);
void micro_emit_int_params(MicroBuf *out, const char *start, const char *end,
                           char sigil, MicroLocals *locals);

/* Individual frontend entry points (each emits C99 into out and returns) */
void micro_python_to_c(const char *src, MicroBuf *out);
void micro_go_to_c(const char *src, MicroBuf *out);
void micro_js_to_c(const char *src, MicroBuf *out);
void micro_java_to_c(const char *src, const char *path, MicroBuf *out);
void micro_php_to_c(const char *src, MicroBuf *out);
void micro_basic_to_c(const char *src, MicroBuf *out);
void micro_forth_to_c(const char *src, MicroBuf *out);
void micro_julia_to_c(const char *src, MicroBuf *out);
void micro_lua_to_c(const char *src, MicroBuf *out);
void micro_r_to_c(const char *src, MicroBuf *out);
void micro_fortran_to_c(const char *src, MicroBuf *out);
void micro_pascal_to_c(const char *src, MicroBuf *out);
void micro_cpp_to_c(const char *src, MicroBuf *out);
void micro_csharp_to_c(const char *src, MicroBuf *out);
void micro_zig_to_c(const char *src, MicroBuf *out);
void micro_nim_to_c(const char *src, MicroBuf *out);
void micro_matlab_to_c(const char *src, MicroBuf *out);
void micro_chapel_to_c(const char *src, MicroBuf *out);
void micro_odin_to_c(const char *src, MicroBuf *out);
void micro_d_to_c(const char *src, MicroBuf *out);
void micro_ada_to_c(const char *src, MicroBuf *out);
void micro_mojo_to_c(const char *src, MicroBuf *out);

#endif /* MICRO_COMMON_H */
