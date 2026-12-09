/* ============================================================================
 * CFabric — Embedded build configuration
 *
 * Force-included ahead of every translation unit of the embeddable image
 * library (meson.build).  The embedding host owns the process: the compiler
 * must not read the environment or write to the standard streams.  The
 * compiler sources keep their tracing and file-writing paths; here they are
 * routed to sinks, so the shared code needs no per-site changes.
 *
 * The C library headers that declare the redirected functions are included
 * first, so their declarations are seen before the macros exist.
 * ============================================================================ */
#ifndef CF_EMBED_CONFIG_H
#define CF_EMBED_CONFIG_H

#define CF_EMBED 1

#ifdef _MSC_VER
#include "msvc_compat.h"
#endif

/* Fails (cf_die) once the parser's recursion has used up its share of the
 * embedder's stack budget; image.c. */
void cf_embed_check_stack(void);

/* x86-64 extensions beyond SSE2 that generated code may use: those of the
 * compiling CPU, unless the embedder asked for the baseline; image.c. */
#define CF_EMBED_X64_POPCNT 1u
#define CF_EMBED_X64_SSE41  2u
unsigned cf_embed_x64_features(void);

/* Non-zero when arm64 code signs and authenticates code pointers the arm64e
 * way: by default when the library itself is built for arm64e; image.c. */
int cf_embed_arm64_ptrauth(void);

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

static inline int cf_embed_print(const char *fmt, ...) { (void)fmt; return 0; }
static inline int cf_embed_vprint(const char *fmt, va_list ap) { (void)fmt; (void)ap; return 0; }
static inline int cf_embed_puts(const char *s) { (void)s; return 0; }
static inline int cf_embed_putc(int c) { return c; }
static inline size_t cf_embed_write(const void *p, size_t size, size_t count) {
    (void)p;
    (void)size;
    return count;
}

#undef getenv
#define getenv(name) ((char *)NULL)

#undef stdin
#undef stdout
#undef stderr
#define stdin ((FILE *)NULL)
#define stdout ((FILE *)NULL)
#define stderr ((FILE *)NULL)

#undef printf
#undef fprintf
#undef vfprintf
#undef fputs
#undef fputc
#undef putc
#undef puts
#undef putchar
#undef fwrite
#undef fflush
#undef perror
#undef fopen
#undef fclose
#undef ferror
#define printf(...) cf_embed_print(__VA_ARGS__)
#define fprintf(stream, ...) ((void)(stream), cf_embed_print(__VA_ARGS__))
#define vfprintf(stream, fmt, ap) ((void)(stream), cf_embed_vprint(fmt, ap))
#define fputs(s, stream) ((void)(stream), cf_embed_puts(s))
#define fputc(c, stream) ((void)(stream), cf_embed_putc(c))
#define putc(c, stream) ((void)(stream), cf_embed_putc(c))
#define puts(s) cf_embed_puts(s)
#define putchar(c) cf_embed_putc(c)
#define fwrite(p, size, count, stream) ((void)(stream), cf_embed_write(p, size, count))
#define fflush(stream) ((void)(stream), 0)
#define perror(s) ((void)(s))
#define fopen(path, mode) ((void)(path), (void)(mode), (FILE *)NULL)
#define fclose(stream) ((void)(stream), 0)
#define ferror(stream) ((void)(stream), 0)

#endif
