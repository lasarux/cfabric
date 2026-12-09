/* ============================================================================
 * CFabric — Runtime services for the embedded build
 *
 * Stands in for runtime.c and util.c.  The image library emits relocatable
 * code into a heap buffer that image.c provides, so there is no JIT slab, no
 * data arena, no host symbol lookup, no parallel loop runtime and no
 * separate-compilation link table here.  Errors always unwind to the
 * cf_image_compile() call through g_cf.err_jmpbuf.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "embed/embed.h"
#include "util.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

CFState g_cf;

void cf_grow_core_slots(IPCore *core) {
    if (core->slot_capacity == MAX_LOCALS) cf_die(0, "Flip-Flop slot overflow");
    uint16_t capacity = core->slot_capacity ? core->slot_capacity * 2 : 16;
    if (capacity > MAX_LOCALS) capacity = MAX_LOCALS;
    FlopSlot *slots = realloc(core->slots, capacity * sizeof(*slots));
    if (!slots) cf_die(0, "cannot grow Flip-Flop slot table");
    core->slots = slots;
    core->slot_capacity = capacity;
}

char *cf_grow_source_buffer(char *buf, const char *initial, size_t *capacity) {
    if (!g_cf.allow_buffer_growth) return NULL;
    if (*capacity > SIZE_MAX / 2) return NULL;
    size_t next = *capacity * 2;
    char *grown;
    if (buf == initial) {
        grown = malloc(next);
        if (grown) memcpy(grown, buf, *capacity);
    } else {
        grown = realloc(buf, next);
    }
    if (grown) *capacity = next;
    return grown;
}

/* image.c points jit_buf at its own heap buffer; nothing here is executable. */
int cf_fabric_init(void) { return 0; }
void cf_fabric_write_enable(void) {}
void cf_fabric_exec_enable(void) {}
void cf_fabric_flush_icache(void *ptr, size_t len) {
    (void)ptr;
    (void)len;
}

uint32_t cf_jit_capacity(void) {
    if (!g_cf.jit_slab_base || !g_cf.jit_buf) return 0;
    size_t off = (size_t)(g_cf.jit_buf - g_cf.jit_slab_base);
    if (off >= (size_t)g_cf.jit_slab_size) return 0;
    return (uint32_t)((size_t)g_cf.jit_slab_size - off);
}

/* Compile-phase telemetry is not collected. */
int64_t cf_now_ns(void) { return 0; }

void cf_set_par_threads(int n) { (void)n; }
int cf_hw_threads(void) { return 1; }

void cf_run_parallel(cf_par_fn fn, int nchunks, void *ctx, int64_t trips) {
    (void)trips;
    for (int c = 0; c < nchunks; c++) fn((int64_t)c, (int64_t)nchunks, ctx);
}

void cf_die(int line, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    cf_embed_format_location(g_cf.last_err, sizeof(g_cf.last_err), line);
    size_t n = strlen(g_cf.last_err);
    if (n < sizeof(g_cf.last_err))
        vsnprintf(g_cf.last_err + n, sizeof(g_cf.last_err) - n, fmt, ap);
    va_end(ap);
    g_cf.diagnostic_file = NULL;
    longjmp(g_cf.err_jmpbuf, 1);
}

void cf_add_include_dir(const char *dir) {
    (void)dir;
    cf_die(0, "include search paths are not supported");
}

void cf_load_host_runtime_libraries(uint32_t libraries, int line) {
    (void)libraries;
    (void)line;
}

void cf_load_runtime_libraries(uint32_t libraries, int line) {
    (void)libraries;
    (void)line;
}

/* Hosted objects reference external symbols through relocations; nothing is
 * bound while compiling. */
void *cf_resolve_extern(const char *name) {
    (void)name;
    return NULL;
}

void *cf_resolve_extern_quiet(const char *name) {
    (void)name;
    return NULL;
}

/* Images reject thread-local storage, so there are no per-thread blocks. */
uint8_t *cf_jit_tls_addr(uint8_t *unit, uint32_t offset, uint32_t size) {
    (void)unit;
    (void)offset;
    (void)size;
    return NULL;
}

void cf_jit_tls_invalidate(void) {}

void cf_write_zeros(FILE *out, uint64_t count) {
    (void)out;
    (void)count;
}

/* Separate compilation is never active. */
void cf_link_begin(void) {}
void cf_link_end(void) {}
int cf_link_active(void) { return 0; }
int cf_link_resolving(void) { return 0; }
uint32_t cf_link_data_end(void) { return 0; }
uint32_t cf_link_reloc_count(void) { return 0; }
void cf_link_set_data_end(uint32_t end) { (void)end; }
void *cf_link_lookup(const char *name) {
    (void)name;
    return NULL;
}
void *cf_link_lookup_body(const char *name) {
    (void)name;
    return NULL;
}
int cf_link_lookup_off(const char *name, int *is_code, uint32_t *offset) {
    (void)name;
    (void)is_code;
    (void)offset;
    return 0;
}
void cf_link_record_reloc(uint32_t patch_off, const char *name) {
    (void)patch_off;
    (void)name;
    cf_die(0, "internal error: link relocation outside a link");
}
void cf_link_add_sym(const char *name, int is_code, uint32_t value, uint32_t body_value) {
    (void)name;
    (void)is_code;
    (void)value;
    (void)body_value;
}

/* The forked ARM64 object pipeline is not part of the embedded build. */
#if CF_FRONTEND_C && defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
void cf_arm64_object_pipeline_begin(bool trace, bool try_source) {
    (void)trace;
    (void)try_source;
}
void cf_arm64_object_pipeline_body(uint32_t index, uint32_t nodes) {
    (void)index;
    (void)nodes;
}
bool cf_arm64_object_pipeline_finish(void) { return false; }
unsigned cf_arm64_object_source_jobs(void) { return 0; }
bool cf_arm64_object_source_active(void) { return false; }
void cf_arm64_object_source_begin(void) {}
void cf_arm64_object_source_cancel(void) {}
void cf_arm64_object_source_span(uint32_t first, uint32_t end, bool parent_ir) {
    (void)first;
    (void)end;
    (void)parent_ir;
}
bool cf_arm64_object_pipeline_active(void) { return false; }
#endif

/* Only the host's own native backend is reachable from cf_image_compile(). */
static void target_unavailable(void) {
    cf_die(0, "target not available in the embedded build");
}

void cf_bitstream_emit_rv64(void) { target_unavailable(); }
void cf_bitstream_emit_xtensa(void) { target_unavailable(); }
void cf_bitstream_emit_z80(void) { target_unavailable(); }
void cf_bitstream_emit_6502(void) { target_unavailable(); }
void cf_bitstream_emit_68k(void) { target_unavailable(); }
void cf_bitstream_emit_wasm(void) { target_unavailable(); }
void cf_gpu_emit_source(void) { target_unavailable(); }
uint32_t cf_rv64_label_offset(uint32_t id) {
    (void)id;
    target_unavailable();
    return 0;
}
uint32_t cf_bm_arm64_emit_stub(uint8_t *buf, uint32_t *main_bl_off,
                               uint32_t *init_bl_off, uint32_t *str_off_patch) {
    (void)buf;
    (void)main_bl_off;
    (void)init_bl_off;
    (void)str_off_patch;
    target_unavailable();
    return 0;
}
