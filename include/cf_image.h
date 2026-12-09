/* ============================================================================
 * CFabric — Embeddable compiler: C source to a relocatable in-memory image
 *
 * cf_image_compile() turns one C translation unit into a self-contained,
 * heap-owned image.  The embedder allocates memory for it, has it relocated
 * there (writing through one address while it will execute at another, if it
 * likes), applies the page protections of each segment, and looks up the
 * symbols it defines.  The library never allocates executable memory, never
 * changes page protections, never touches the file system and never resolves
 * a symbol on its own.
 *
 * Image layout, at offsets from the image base:
 *   text    [0, ...)                code and the veneers of external calls  R-X
 *   rodata  page-aligned            string literals and the GOT             R--
 *   data    page-aligned            globals and statics (zero-filled tail)  RW-
 * Each segment starts on a `page_size` boundary and the image size is a
 * multiple of it.  An empty segment has size 0.  References to external
 * symbols go through GOT slots in rodata, so resolved addresses may lie
 * anywhere in the address space.
 *
 * Threading: cf_image_compile() uses process-global compiler state.  Calls to
 * it must be serialized by the embedder (no two may run at the same time in
 * one process).  Every other function only reads or writes the image it is
 * given, so calls on different images need no serialization, and an image
 * may be used while another one is being compiled.
 * ============================================================================ */
#ifndef CF_IMAGE_H
#define CF_IMAGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CfImage CfImage;

/* Returns the text of the header at `path` and its length in bytes, or NULL
 * if there is no such header.  The text must stay valid until the callback
 * is called again or cf_image_compile() returns; it need not be
 * NUL-terminated. */
typedef const char *(*CfImageLoadHeaderFunc)(const char *path, size_t *length, void *user_data);

/* Returns the address of the external symbol `name` (its C name, without any
 * platform prefix), or NULL if it is unknown. */
typedef void *(*CfImageResolveFunc)(const char *name, void *user_data);

typedef enum {
    CF_IMAGE_SYMBOL_FUNCTION,
    CF_IMAGE_SYMBOL_DATA
} CfImageSymbolKind;

typedef void (*CfImageSymbolFunc)(const char *name, CfImageSymbolKind kind, void *address,
                                  void *user_data);

typedef struct {
    const char *name;
    const char *value;        /* NULL defines the macro as 1 */
} CfImageDefine;

typedef enum {
    /* x86-64: use only the instruction set extensions every x86-64 CPU has
     * (up to SSE2).  By default the code may use POPCNT and SSE4.1 where the
     * CPU that compiles it has them, so it is meant to run on that machine. */
    CF_IMAGE_COMPILE_BASELINE_ISA = 1 << 0,

    /* arm64: sign and authenticate code pointers the arm64e way, or don't.
     * By default an image does so when this library is built for arm64e
     * (with pointer authentication), so it suits the process that compiles
     * it.  With signing:
     *   - Function pointers are signed with the IA key and discriminator 0
     *     (paciza), as arm64e C code signs them, wherever the image creates
     *     one: taking a function's address, function pointers in
     *     initialized data (signed by cf_image_relocate() for the address
     *     the image executes at), and the function symbols that
     *     cf_image_find_symbol() and cf_image_enumerate_symbols() return
     *     after relocation.  Data symbols are not signed.
     *   - Calls through function pointers, and calls to imports through
     *     their GOT slots, authenticate the pointer (blraaz, braaz).  So
     *     the address the resolver returns for an imported function must be
     *     signed that way, as one taken in arm64e C is; the address of
     *     imported data is used as is.
     *   - Functions with a frame sign their return address (pacibsp,
     *     retab).
     * Other code addresses, of labels and jump table entries, stay plain.
     * Ignored on other architectures.  Forcing it on fails in a build of
     * this library that cannot sign pointers. */
    CF_IMAGE_COMPILE_PTRAUTH = 1 << 1,
    CF_IMAGE_COMPILE_NO_PTRAUTH = 1 << 2
} CfImageCompileFlags;

typedef struct {
    /* Macros defined before the source is read. */
    const CfImageDefine *defines;
    size_t               define_count;

    /* #include "x" is looked up next to the including header first, then
     * like #include <x>: as "<dir>/x" for each of these directories in order
     * ("" means "x" itself; no directories also means just "x").  Each
     * candidate path is offered to load_header.  A header it does not know
     * falls back to the compiler's built-in C library headers. */
    const char *const   *include_dirs;
    size_t               include_dir_count;
    CfImageLoadHeaderFunc load_header;
    void                *load_header_data;

    /* Segment alignment: a power of two of at least 4096, typically the
     * system page size.  0 selects 16384. */
    size_t               page_size;

    /* Bytes of stack available to cf_image_compile(): the distance from the
     * stack pointer at the call down to the lowest usable address of the
     * calling thread's stack, above any guard page.  An embedder that knows
     * its thread's stack bounds passes what is left of it.  At least 160 KiB;
     * 0 selects 512 KiB.  The compiler keeps 128 KiB of it for work that does
     * not recurse, and rejects source whose nesting would need more than the
     * rest, with "source nests too deeply", instead of overflowing the stack.
     * Nesting costs roughly 1-3 KiB of stack per level in optimized builds
     * and several times that in unoptimized ones. */
    size_t               stack_size;

    /* CfImageCompileFlags. */
    unsigned             flags;

    /* Names the source in diagnostics, as in "module.c:12: ...", where the
     * line is that of the source text given.  NULL gives "line 12: ...".
     * Diagnostics in an included header name it by the path load_header was
     * given for it. */
    const char          *source_name;
} CfImageOptions;

typedef enum {
    CF_IMAGE_PROT_READ = 1,
    CF_IMAGE_PROT_WRITE = 2,
    CF_IMAGE_PROT_EXEC = 4
} CfImageProtection;

typedef struct {
    size_t   offset;
    size_t   size;
    unsigned protection;      /* CfImageProtection flags */
} CfImageSegment;

enum { CF_IMAGE_SEGMENT_TEXT, CF_IMAGE_SEGMENT_RODATA, CF_IMAGE_SEGMENT_DATA, CF_IMAGE_SEGMENT_COUNT };

/* Compiles `source` (NUL-terminated).  On failure returns NULL and, if
 * `error` is non-NULL, stores a message to release with
 * cf_image_free_error().  Diagnostics name the line where cfabric knows it. */
CfImage *cf_image_compile(const char *source, const CfImageOptions *options, char **error);

void cf_image_free_error(char *error);

/* Bytes of memory the image needs, a multiple of its alignment. */
size_t cf_image_get_size(const CfImage *image);
size_t cf_image_get_alignment(const CfImage *image);

/* Fills in the CF_IMAGE_SEGMENT_COUNT segments, indexed as above. */
void cf_image_get_segments(const CfImage *image, CfImageSegment segments[CF_IMAGE_SEGMENT_COUNT]);

/* Writes the relocated image to `writable` (cf_image_get_size() bytes) for
 * execution at `executable`, which may be the same address.  The data
 * segment's zero-filled tail is written too.  External symbols are resolved
 * through `resolve`; one that it does not know is an error unless it was
 * declared weak, in which case it is NULL.  The caller makes the text
 * executable, and flushes the instruction cache where the architecture
 * needs it.  Returns 0 on success, -1 with a message in `error` otherwise.
 * An image can be relocated more than once; symbol addresses follow the
 * most recent successful relocation. */
int cf_image_relocate(CfImage *image, void *writable, uintptr_t executable,
                      CfImageResolveFunc resolve, void *resolve_data, char **error);

/* Symbols with external linkage that the source defines.  Addresses are
 * those of the last relocation; before the first one they are offsets from
 * the image base. */
void  cf_image_enumerate_symbols(const CfImage *image, CfImageSymbolFunc func, void *user_data);
void *cf_image_find_symbol(const CfImage *image, const char *name);

/* Windows: the image's function table, which RtlAddFunctionTable() and
 * RtlDeleteFunctionTable() take to let exceptions and longjmp() unwind
 * through the image's code.  Returns the number of RUNTIME_FUNCTION entries
 * and stores their offset from the image base in `offset`; the caller
 * registers `count` entries at base + offset with BaseAddress = base, once
 * the image is relocated to execute at base.  The table and the unwind data
 * it refers to lie in rodata and hold only offsets from the image base, so
 * relocation does not change them.  Returns 0 on other platforms.  Still
 * available after cf_image_drop_metadata(). */
size_t cf_image_get_function_table(const CfImage *image, size_t *offset);

/* Releases the code bytes, relocations and symbol table.  The relocated
 * memory is not affected; size and segments stay available, symbol lookups
 * then find nothing and relocation fails. */
void cf_image_drop_metadata(CfImage *image);

void cf_image_free(CfImage *image);

#ifdef __cplusplus
}
#endif

#endif /* CF_IMAGE_H */
