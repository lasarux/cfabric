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

void micro_compile(CfLanguage lang, const char *src) {
    MicroBuf out;
    mb_init(&out);
    switch (lang) {
        case CF_LANG_PYTHON:  micro_python_to_c(src, &out); break;
        case CF_LANG_RUST:    micro_rust_to_c(src, &out); break;
        case CF_LANG_GO:      micro_go_to_c(src, &out); break;
        case CF_LANG_JS:      micro_js_to_c(src, &out); break;
        case CF_LANG_JAVA:    micro_java_to_c(src, &out); break;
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
    cf_compile_pipeline(out.data);
    mb_free(&out);
}
