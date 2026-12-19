#include "micro_common.h"
#include "cfabric_ir.h"
#include "frontend/frontend.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void mb_init(MicroBuf *b) {
    b->cap = 4096;
    b->len = 0;
    b->data = (char *)malloc(b->cap);
    if (b->data) b->data[0] = '\0';
}

void mb_free(MicroBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void mb_grow(MicroBuf *b, size_t extra) {
    if (b->len + extra + 1 <= b->cap) return;
    size_t ncap = b->cap ? b->cap * 2 : 4096;
    while (ncap < b->len + extra + 1) ncap *= 2;
    char *nd = (char *)realloc(b->data, ncap);
    if (!nd) cf_die(0, "micro_common: out of memory");
    b->data = nd;
    b->cap = ncap;
}

void mb_putn(MicroBuf *b, const char *s, size_t n) {
    if (!s || n == 0) return;
    mb_grow(b, n);
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

void mb_puts(MicroBuf *b, const char *s) {
    if (!s) return;
    mb_putn(b, s, strlen(s));
}

void mb_putc(MicroBuf *b, char c) {
    mb_grow(b, 1);
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}

void mb_printf(MicroBuf *b, const char *fmt, ...) {
    char tmp[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n < sizeof(tmp)) {
        mb_putn(b, tmp, (size_t)n);
        return;
    }
    char *dyn = (char *)malloc((size_t)n + 1);
    if (!dyn) cf_die(0, "micro_common: out of memory");
    va_start(ap, fmt);
    vsnprintf(dyn, (size_t)n + 1, fmt, ap);
    va_end(ap);
    mb_putn(b, dyn, (size_t)n);
    free(dyn);
}

void mb_emit_prelude(MicroBuf *b) {
    mb_puts(b,
        "#include <stdio.h>\n"
        "#include <stdint.h>\n"
        "#include <stdbool.h>\n\n");
}

void mb_emit_hls_fixedpoint_helpers(MicroBuf *b) {
    mb_puts(b,
        "#include <stdint.h>\n"
        "static inline int16_t cf_q8_8_mul(int16_t a, int16_t b) {\n"
        "    return (int16_t)(((int32_t)a * (int32_t)b) >> 8);\n"
        "}\n"
        "static inline int32_t cf_q16_16_mul(int32_t a, int32_t b) {\n"
        "    return (int32_t)(((int64_t)a * (int64_t)b) >> 16);\n"
        "}\n"
        "static inline int16_t cf_q15_sat_add(int16_t a, int16_t b) {\n"
        "    int32_t s = (int32_t)a + (int32_t)b;\n"
        "    if (s > 32767) return 32767;\n"
        "    if (s < -32768) return -32768;\n"
        "    return (int16_t)s;\n"
        "}\n\n");
}

const char *micro_map_scalar_type(const char *t, size_t n, const char *fallback) {
    if (n == 2 && strncmp(t, "i8", 2) == 0) return "int8_t";
    if (n == 2 && strncmp(t, "u8", 2) == 0) return "uint8_t";
    if (n == 3 && strncmp(t, "i16", 3) == 0) return "int16_t";
    if (n == 3 && strncmp(t, "u16", 3) == 0) return "uint16_t";
    if (n == 3 && strncmp(t, "i32", 3) == 0) return "int32_t";
    if (n == 3 && strncmp(t, "u32", 3) == 0) return "uint32_t";
    if (n == 3 && strncmp(t, "i64", 3) == 0) return "int64_t";
    if (n == 3 && strncmp(t, "u64", 3) == 0) return "uint64_t";
    if (n == 5 && strncmp(t, "usize", 5) == 0) return "size_t";
    if (n == 5 && strncmp(t, "isize", 5) == 0) return "int64_t";
    if (n == 3 && strncmp(t, "f32", 3) == 0) return "float";
    if (n == 3 && strncmp(t, "f64", 3) == 0) return "double";
    if (n == 5 && strncmp(t, "float", 5) == 0) return "double";
    if (n == 4 && strncmp(t, "bool", 4) == 0) return "bool";
    if (n == 3 && strncmp(t, "int", 3) == 0) return "int64_t";
    if (n == 4 && strncmp(t, "uint", 4) == 0) return "uint64_t";
    if (n == 4 && strncmp(t, "void", 4) == 0) return "void";
    return fallback;
}

void micro_emit_hls_directive(MicroBuf *out, const char *attr, size_t len) {
    while (len > 0 && isspace((unsigned char)*attr)) { attr++; len--; }
    while (len > 0 && isspace((unsigned char)attr[len - 1])) len--;
    if (len == 0) return;

    const char *kw = attr;
    size_t kwlen = 0;
    while (kwlen < len && (isalnum((unsigned char)kw[kwlen]) || kw[kwlen] == '_')) kwlen++;

    int val = 0;
    bool has_val = false;
    for (size_t i = kwlen; i < len; i++) {
        if (isdigit((unsigned char)attr[i])) {
            has_val = true;
            val = val * 10 + (attr[i] - '0');
        }
    }

    if ((kwlen == 2 && strncmp(kw, "hw", 2) == 0) ||
        (kwlen == 6 && strncmp(kw, "kernel", 6) == 0)) {
        mb_puts(out, "#pragma cf hls kernel\n");
    } else if (kwlen == 6 && strncmp(kw, "stream", 6) == 0) {
        mb_puts(out, "#pragma cf hls stream\n");
    } else if (kwlen == 8 && strncmp(kw, "pipeline", 8) == 0) {
        mb_printf(out, "#pragma cf hls pipeline %d\n", has_val && val > 0 ? val : 1);
    } else if (kwlen == 6 && strncmp(kw, "unroll", 6) == 0) {
        mb_printf(out, "#pragma cf hls unroll %d\n", has_val && val > 1 ? val : 2);
    }
}

void micro_emit_int_params(MicroBuf *out, const char *start, const char *end,
                           char sigil, MicroLocals *locals) {
    bool first = true;
    const char *p = start;
    while (p < end) {
        while (p < end && (isspace((unsigned char)*p) || *p == ',' || *p == sigil)) p++;
        if (p == end) break;
        const char *name = p;
        while (p < end && (isalnum((unsigned char)*p) || *p == '_')) p++;
        size_t len = (size_t)(p - name);
        if (!first) mb_puts(out, ", ");
        first = false;
        mb_putn(out, "int64_t ", sizeof("int64_t ") - 1);
        mb_putn(out, name, len);
        if (locals && (size_t)locals->count < sizeof(locals->names) / sizeof(*locals->names) &&
            len < sizeof(*locals->names)) {
            cf_str_terminate(locals->names[locals->count++], cf_str(name, len));
        }
        while (p < end && *p != ',') p++;
    }
    if (first) mb_puts(out, "void");
}

/* The line translators share one output buffer. Forth calls the same
 * hook at word boundaries, Java marks its buffered method bodies itself. */
bool micro_debug_lines;
static MicroBuf *debug_out;
static const char *debug_cursor;
static unsigned debug_line;

void micro_debug_at(const char *cursor) {
    unsigned previous = debug_line;
    if (!debug_line) debug_line = 1;
    while (debug_cursor < cursor) debug_line += *debug_cursor++ == '\n';
    if (debug_line != previous) mb_printf(debug_out, CF_DEBUG_MARK, 1u, debug_line);
}

void micro_compile(CfLanguage lang, const char *src, const char *path) {
    MicroBuf out;
    mb_init(&out);
    if (CF_DEBUG) {
        micro_debug_lines = true;
        debug_out = &out;
        debug_cursor = src;
        debug_line = 0;
    }
    if (strstr(src, "cf_q") != NULL) {
        mb_emit_hls_fixedpoint_helpers(&out);
    }
    switch (lang) {
        case CF_LANG_PYTHON:  micro_python_to_c(src, &out); break;
        case CF_LANG_GO:      micro_go_to_c(src, &out); break;
        case CF_LANG_JS:      micro_js_to_c(src, &out); break;
        case CF_LANG_JAVA:    micro_java_to_c(src, path, &out); break;
        case CF_LANG_PHP:     micro_php_to_c(src, &out); break;
        case CF_LANG_BASIC:   micro_basic_to_c(src, &out); break;
        case CF_LANG_FORTH:   micro_forth_to_c(src, &out); break;
        case CF_LANG_JULIA:   micro_julia_to_c(src, &out); break;
        case CF_LANG_LUA:     micro_lua_to_c(src, &out); break;
        case CF_LANG_R:       micro_r_to_c(src, &out); break;
        case CF_LANG_FORTRAN: micro_fortran_to_c(src, &out); break;
        case CF_LANG_PASCAL:  micro_pascal_to_c(src, &out); break;
        case CF_LANG_CPP:     micro_cpp_to_c(src, &out); break;
        case CF_LANG_CSHARP:  micro_csharp_to_c(src, &out); break;
        case CF_LANG_ZIG:     micro_zig_to_c(src, &out); break;
        case CF_LANG_NIM:     micro_nim_to_c(src, &out); break;
        case CF_LANG_MATLAB:  micro_matlab_to_c(src, &out); break;
        case CF_LANG_CHAPEL:  micro_chapel_to_c(src, &out); break;
        case CF_LANG_ODIN:    micro_odin_to_c(src, &out); break;
        case CF_LANG_D:       micro_d_to_c(src, &out); break;
        case CF_LANG_ADA:     micro_ada_to_c(src, &out); break;
        case CF_LANG_MOJO:    micro_mojo_to_c(src, &out); break;
        default:
            mb_free(&out);
            cf_die(0, "no legacy frontend for %s", cf_frontend_name(lang));
    }
    if (micro_debug_lines) {
        micro_debug_lines = false;
        debug_out = NULL;
        debug_cursor = NULL;
    }
    cf_compile_pipeline(out.data);
    mb_free(&out);
}
