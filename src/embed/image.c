/* ============================================================================
 * CFabric — Embeddable compiler: in-memory relocatable images (cf_image.h)
 *
 * A compile runs the hosted-object pipeline (CLI_HOSTED_OBJ): the backends
 * emit position-independent code and record every reference to a function,
 * global, string or external symbol.  Instead of writing an object file, the
 * builder below lays the code, strings, GOT and data out as one image and
 * applies every PC-relative reference right away.  What remains for
 * cf_image_relocate() is absolute: GOT slots and pointers stored in data.
 * ============================================================================ */
#include "cf_image.h"
#include "cfabric_ir.h"
#include "embed/abi.h"
#include "embed/embed.h"
#include "frontend/frontend.h"
#include "object.h"

#include <stdlib.h>
#include <string.h>

#if defined(__has_feature)
#if __has_feature(ptrauth_calls)
#define IMAGE_PTRAUTH_DEFAULT 1
#endif
#if __has_feature(ptrauth_intrinsics)
#include <ptrauth.h>
#define IMAGE_PTRAUTH_INTRINSICS 1
#endif
#endif

#define IMAGE_DEFAULT_PAGE_SIZE 16384u
#define ARM64_VENEER_SIZE 12u

typedef struct {
    char *name;
    bool  weak;
    bool  called;       /* ARM64: reached through a veneer */
    uint32_t veneer;    /* text offset of the veneer */
} ImageImport;

/* A 64-bit absolute value to store at `offset`: the address of the import
 * `import` (if not UINT32_MAX) or of the image offset `target`, plus addend. */
typedef struct {
    uint64_t offset;
    uint64_t target;
    int64_t  addend;
    uint32_t import;
    bool     sign;      /* a function pointer, signed for arm64e */
} ImageFixup;

typedef struct {
    char *name;
    CfImageSymbolKind kind;
    uint64_t offset;
} ImageSymbol;

struct CfImage {
    size_t size;
    size_t page_size;
    CfImageSegment segments[CF_IMAGE_SEGMENT_COUNT];
    uintptr_t base;

    uint8_t *bytes;           /* image contents up to the zero-filled tail */
    size_t byte_count;
    ImageFixup *fixups;
    uint32_t fixup_count;
    ImageImport *imports;
    uint32_t import_count;
    ImageSymbol *symbols;
    uint32_t symbol_count;
    bool ptrauth;             /* arm64e: code pointers are signed */
    size_t function_table_offset;
    size_t function_table_count;
};

/* ---- Compile-time state -------------------------------------------------
 * Everything here lives for one cf_image_compile() call.  A compile error
 * unwinds through g_cf.err_jmpbuf, so whatever the builder allocates is
 * reachable from here and released by build_reset(). */

typedef struct {
    uint32_t data_off;
    uint32_t size;
    uint64_t image_off;
} PlacedGlobal;

typedef struct {
    bool     entry;
    CfAbiSig sig;
    uint8_t  kind;
    uint32_t target;
    uint32_t offset;          /* text offset */
    uint32_t prologue_end, end;
} Adapter;

static struct {
    const CfImageOptions *options;
    uint8_t *code;

    CfImage *image;
    CfEmbedRef *refs;
    uint32_t ref_count, ref_capacity;
    int32_t *extern_import;   /* extern id -> import index, or -1 */
    int32_t *core_import;     /* undefined core id -> import index, or -1 */
    uint32_t import_capacity;
    uint32_t fixup_capacity;

    uint8_t *data;            /* data segment contents while it is built */
    uint64_t data_size, data_capacity, data_nonzero;
    uint64_t *global_offset;  /* global id -> data segment offset */
    PlacedGlobal *placed;
    uint32_t placed_count;
    uint64_t static_bss;

    int32_t *extern_call;     /* extern id -> frontend call adapter request, or -1 */
    int32_t *extern_adapter;  /* extern id -> adapter, or -1 */
    int32_t *core_adapter;    /* core id -> entry adapter (defined) or call adapter (undefined), or -1 */
    Adapter *adapters;
    uint64_t adapter_count, adapter_capacity;
    CfAbiEmitter adapter_code;

    CfEmbedX64Frame *x64_frames;
    uint64_t x64_frame_count, x64_frame_capacity;
    struct Arm64Frame *arm64_frames;
    uint64_t arm64_frame_count, arm64_frame_capacity;

    uint64_t text_offset, strings_offset, got_offset, data_offset;
} s_build;

static void *build_alloc(size_t count, size_t size) {
    if (size && count > SIZE_MAX / size) cf_die(0, "out of memory");
    void *p = calloc(count ? count : 1, size ? size : 1);
    if (!p) cf_die(0, "out of memory");
    return p;
}

static void *build_grow(void *p, uint64_t *capacity, uint64_t needed, size_t item) {
    if (needed <= *capacity) return p;
    uint64_t next = *capacity ? *capacity : 64;
    while (next < needed) next *= 2;
    if (next > SIZE_MAX / item) cf_die(0, "out of memory");
    void *grown = realloc(p, (size_t)(next * item));
    if (!grown) cf_die(0, "out of memory");
    memset((uint8_t *)grown + *capacity * item, 0, (size_t)((next - *capacity) * item));
    *capacity = next;
    return grown;
}

static char *copy_string(const char *s) {
    size_t n = strlen(s) + 1;
    char *copy = malloc(n);
    if (!copy) return NULL;
    memcpy(copy, s, n);
    return copy;
}

static void image_release_metadata(CfImage *image) {
    for (uint32_t i = 0; i < image->import_count; i++) free(image->imports[i].name);
    for (uint32_t i = 0; i < image->symbol_count; i++) free(image->symbols[i].name);
    free(image->imports);
    free(image->symbols);
    free(image->fixups);
    free(image->bytes);
    image->imports = NULL;
    image->symbols = NULL;
    image->fixups = NULL;
    image->bytes = NULL;
    image->import_count = image->symbol_count = image->fixup_count = 0;
    image->byte_count = 0;
}

static void build_reset(void) {
    if (s_build.image) {
        image_release_metadata(s_build.image);
        free(s_build.image);
    }
    cf_embed_pages_free(s_build.code, JIT_BUF_SIZE);
    free(s_build.refs);
    free(s_build.extern_import);
    free(s_build.core_import);
    free(s_build.data);
    free(s_build.global_offset);
    free(s_build.placed);
    free(s_build.extern_call);
    free(s_build.extern_adapter);
    free(s_build.core_adapter);
    free(s_build.adapters);
    free(s_build.adapter_code.code);
    free(s_build.x64_frames);
    free(s_build.arm64_frames);
    memset(&s_build, 0, sizeof(s_build));
    cf_embed_abi_reset();
}

/* ---- Include hooks (c_include.inc) ---------------------------------------- */

uint32_t cf_embed_include_dir_count(void) {
    const CfImageOptions *o = s_build.options;
    return o && o->include_dir_count ? (uint32_t)o->include_dir_count : 1u;
}

const char *cf_embed_include_dir(uint32_t index) {
    const CfImageOptions *o = s_build.options;
    return o && o->include_dir_count ? o->include_dirs[index] : "";
}

const char *cf_embed_load_header(const char *path, size_t *length) {
    const CfImageOptions *o = s_build.options;
    if (!o || !o->load_header) return NULL;
    size_t n = 0;
    const char *text = o->load_header(path, &n, o->load_header_data);
    *length = n;
    return text;
}

/* ---- Diagnostics -------------------------------------------------------------- */

extern uint32_t cf_token_pos;

typedef struct {
    uint32_t token;
    uint16_t file;
} TokenFile;

static struct {
    char     **files;          /* [0] unused: the source */
    uint32_t   file_count, file_capacity;
    uint16_t   current;
    TokenFile *marks;          /* where each run of tokens from one file starts */
    uint32_t   mark_count, mark_capacity;
    bool       lexing, lexed;
} s_diag;

static void diag_reset(void) {
    for (uint32_t i = 1; i < s_diag.file_count; i++) free(s_diag.files[i]);
    free(s_diag.files);
    free(s_diag.marks);
    memset(&s_diag, 0, sizeof(s_diag));
}

uint16_t cf_embed_enter_file(const char *path) {
    uint16_t parent = s_diag.current;
    uint32_t id = 0;
    for (uint32_t i = 1; i < s_diag.file_count && !id; i++)
        if (!strcmp(s_diag.files[i], path)) id = i;
    if (!id) {
        if (s_diag.file_count >= UINT16_MAX) cf_die(0, "too many included files");
        if (!s_diag.file_count) s_diag.file_count = 1;
        if (s_diag.file_count >= s_diag.file_capacity) {
            uint32_t next = s_diag.file_capacity ? s_diag.file_capacity * 2u : 16u;
            char **grown = realloc(s_diag.files, next * sizeof(*grown));
            if (!grown) cf_die(0, "out of memory");
            grown[0] = NULL;
            s_diag.files = grown;
            s_diag.file_capacity = next;
        }
        char *copy = malloc(strlen(path) + 1);
        if (!copy) cf_die(0, "out of memory");
        strcpy(copy, path);
        id = s_diag.file_count++;
        s_diag.files[id] = copy;
    }
    s_diag.current = (uint16_t)id;
    return parent;
}

void cf_embed_leave_file(uint16_t file) {
    s_diag.current = file;
}

uint16_t cf_embed_current_file(void) {
    return s_diag.current;
}

void cf_embed_note_token_file(uint32_t token, uint16_t file) {
    s_diag.lexing = true;
    if (s_diag.mark_count && s_diag.marks[s_diag.mark_count - 1].file == file) return;
    if (s_diag.mark_count && s_diag.marks[s_diag.mark_count - 1].token == token) {
        s_diag.marks[s_diag.mark_count - 1].file = file;
        return;
    }
    if (s_diag.mark_count == s_diag.mark_capacity) {
        uint32_t next = s_diag.mark_capacity ? s_diag.mark_capacity * 2u : 64u;
        TokenFile *grown = realloc(s_diag.marks, next * sizeof(*grown));
        if (!grown) cf_die(0, "out of memory");
        s_diag.marks = grown;
        s_diag.mark_capacity = next;
    }
    s_diag.marks[s_diag.mark_count++] = (TokenFile){token, file};
}

void cf_embed_lexed(void) {
    s_diag.lexed = true;
}

static uint16_t token_file(uint32_t token) {
    uint32_t lo = 0, hi = s_diag.mark_count;
    while (hi - lo > 1) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (s_diag.marks[mid].token <= token) lo = mid;
        else hi = mid;
    }
    return s_diag.mark_count ? s_diag.marks[lo].file : 0;
}

void cf_embed_note_eof_file(void) {
    if (g_cf.tok_count && s_diag.mark_count) cf_embed_note_token_file(g_cf.tok_count, token_file(g_cf.tok_count - 1u));
}

void cf_embed_format_location(char *buf, size_t size, int line) {
    buf[0] = '\0';
    if (line <= 0) return;
    uint16_t file = s_diag.current;
    if (s_diag.lexed) file = token_file(cf_token_pos);
    else if (s_diag.lexing && s_diag.mark_count) file = s_diag.marks[s_diag.mark_count - 1].file;
    const char *source = s_build.options ? s_build.options->source_name : NULL;
    const char *name = file && file < s_diag.file_count ? s_diag.files[file] : source;
    if (name) snprintf(buf, size, "%s:%d: ", name, line);
    else snprintf(buf, size, "line %d: ", line);
}

/* ---- Imports ---------------------------------------------------------------- */

static uint32_t add_import(const char *name, bool weak) {
    CfImage *image = s_build.image;
    for (uint32_t i = 0; i < image->import_count; i++) {
        if (!strcmp(image->imports[i].name, name)) {
            image->imports[i].weak &= weak;
            return i;
        }
    }
    uint64_t capacity = s_build.import_capacity;
    image->imports = build_grow(image->imports, &capacity, image->import_count + 1u, sizeof(ImageImport));
    s_build.import_capacity = (uint32_t)capacity;
    ImageImport *import = &image->imports[image->import_count];
    import->name = copy_string(name);
    if (!import->name) cf_die(0, "out of memory");
    import->weak = weak;
    return image->import_count++;
}

static uint32_t extern_import(uint32_t id) {
    if (id >= g_cf.extern_count) cf_die(0, "internal error: extern %u out of range", id);
    if (s_build.extern_import[id] < 0) {
        const ExternFn *ef = &g_cf.externs[id];
        if (ef->thread_local) cf_die(0, "thread-local storage is not supported ('%s')", ef->name);
        const char *name = ef->asm_label ? g_cf.str_pool + ef->asm_label - 1 : ef->name;
        s_build.extern_import[id] = (int32_t)add_import(name, ef->weak_undefined);
    }
    return (uint32_t)s_build.extern_import[id];
}

static bool core_is_placed(uint32_t id) {
    const IPCore *core = &g_cf.cores[id];
    return cf_core_has_body(core) && core->jit_offset < g_cf.jit_len;
}

/* A function that is declared but not defined here is an import. */
static uint32_t core_import(uint32_t id) {
    if (s_build.core_import[id] < 0)
        s_build.core_import[id] = (int32_t)add_import(g_cf.cores[id].name, g_cf.cores[id].weak);
    return (uint32_t)s_build.core_import[id];
}

/* ---- Aggregate adapters (abi.h) ----------------------------------------------- */

static uint32_t add_adapter(bool entry, CfAbiSig sig, uint8_t kind, uint32_t target) {
    s_build.adapters = build_grow(s_build.adapters, &s_build.adapter_capacity, s_build.adapter_count + 1u,
                                  sizeof(Adapter));
    Adapter *a = &s_build.adapters[s_build.adapter_count];
    a->entry = entry;
    a->sig = sig;
    a->kind = kind;
    a->target = target;
    return (uint32_t)s_build.adapter_count++;
}

static CfAbiSig core_sig(uint32_t id) {
    const IPCore *core = &g_cf.cores[id];
    CfAbiSig sig = {core->ret_type, &g_cf.param_types[core->param_offset], core->num_params, core->num_params, false};
    return sig;
}

static bool core_has_aggregate(uint32_t id) {
    CfAbiSig sig = core_sig(id);
    return cf_abi_sig_has_aggregate(&sig);
}

static bool core_is_placed(uint32_t id);
static uint32_t core_import(uint32_t id);

/* Code outside the image reaches a defined function through this. */
static uint32_t core_entry_adapter(uint32_t id) {
    if (s_build.core_adapter[id] < 0) {
        const IPCore *core = &g_cf.cores[id];
        if (core->is_variadic)
            cf_die(0, "'%s': a variadic function with a struct or union parameter or result cannot be "
                      "called from outside the image", core->name);
        CfAbiSig sig = core_sig(id);
        cf_abi_validate(&sig, 0, core->name);
        s_build.core_adapter[id] = (int32_t)add_adapter(true, sig, CF_ABI_TARGET_CORE, id);
    }
    return (uint32_t)s_build.core_adapter[id];
}

/* A declared but undefined function is called through this. */
static uint32_t core_call_adapter(uint32_t id) {
    if (s_build.core_adapter[id] < 0) {
        CfAbiSig sig = core_sig(id);
        cf_abi_validate(&sig, 0, g_cf.cores[id].name);
        s_build.core_adapter[id] = (int32_t)add_adapter(false, sig, CF_ABI_TARGET_IMPORT, core_import(id));
    }
    return (uint32_t)s_build.core_adapter[id];
}

static uint32_t extern_import(uint32_t id);

static uint32_t extern_call_adapter(uint32_t id) {
    if (s_build.extern_adapter[id] < 0) {
        CfAbiSig sig;
        uint8_t kind;
        uint32_t target;
        cf_embed_abi_call((uint32_t)s_build.extern_call[id], &sig, &kind, &target);
        if (kind == CF_ABI_TARGET_IMPORT) {
            target = extern_import(target);
        } else if (kind == CF_ABI_TARGET_CORE && !core_is_placed(target)) {
            kind = CF_ABI_TARGET_IMPORT;
            target = core_import(target);
        }
        s_build.extern_adapter[id] = (int32_t)add_adapter(false, sig, kind, target);
    }
    return (uint32_t)s_build.extern_adapter[id];
}

/* A reference that is the target of a call, rather than an address taken. */
static bool ref_is_call(const CfEmbedRef *ref) {
    if (ref->kind == CF_EMBED_REF_ARM64_BRANCH26) return true;
    if (ref->kind != CF_EMBED_REF_X64_LEA || ref->aux != 11 || ref->offset + 10u > g_cf.jit_len) return false;
    const uint8_t *next = s_build.code + ref->offset + 7;
    return next[0] == 0x41 && next[1] == 0xFF && (next[2] == 0xD3 || next[2] == 0xE3);
}

static void push_ref(const CfEmbedRef *ref) {
    uint64_t capacity = s_build.ref_capacity;
    s_build.refs = build_grow(s_build.refs, &capacity, s_build.ref_count + 1u, sizeof(CfEmbedRef));
    s_build.ref_capacity = (uint32_t)capacity;
    s_build.refs[s_build.ref_count++] = *ref;
}

static void adapter_ref(const CfEmbedRef *ref, void *user_data) {
    (void)user_data;
    push_ref(ref);
}

/* ---- Reference collection -------------------------------------------------- */

static void collect_ref(const CfEmbedRef *ref, void *user_data) {
    (void)user_data;
    CfEmbedRef r = *ref;
    if (r.target_kind == CF_EMBED_TARGET_EXTERN && s_build.extern_call[r.target] >= 0) {
        if (r.kind != CF_EMBED_REF_X64_GOT && r.kind != CF_EMBED_REF_ARM64_BRANCH26)
            cf_die(0, "internal error: unexpected reference to a call adapter");
        r.target = extern_call_adapter(r.target);
        r.target_kind = CF_EMBED_TARGET_ADAPTER;
        if (r.kind == CF_EMBED_REF_X64_GOT) r.kind = CF_EMBED_REF_X64_LEA;
        push_ref(&r);
        return;
    }
    if (r.target_kind == CF_EMBED_TARGET_CORE && core_has_aggregate(r.target)) {
        bool call = ref_is_call(&r);
        bool placed = core_is_placed(r.target);
        if (placed != call) {
            r.target = placed ? core_entry_adapter(r.target) : core_call_adapter(r.target);
            r.target_kind = CF_EMBED_TARGET_ADAPTER;
            push_ref(&r);
            return;
        }
    }
    if ((r.target_kind == CF_EMBED_TARGET_CORE || r.target_kind == CF_EMBED_TARGET_CORE_BODY) &&
        !core_is_placed(r.target)) {
        if (r.target_kind == CF_EMBED_TARGET_CORE_BODY)
            cf_die(0, "internal error: tail call into undefined '%s'", g_cf.cores[r.target].name);
        r.target_kind = CF_EMBED_TARGET_EXTERN;
        r.target = core_import(r.target);
        r.kind = r.kind == CF_EMBED_REF_X64_LEA ? CF_EMBED_REF_X64_GOT :
                 r.kind == CF_EMBED_REF_ARM64_PAGE_ADD ? CF_EMBED_REF_ARM64_PAGE_GOT :
                 r.kind == CF_EMBED_REF_ARM64_PAGE_ADD_PAC ? CF_EMBED_REF_ARM64_PAGE_GOT_PAC : r.kind;
        if (r.kind != CF_EMBED_REF_X64_GOT && r.kind != CF_EMBED_REF_ARM64_PAGE_GOT &&
            r.kind != CF_EMBED_REF_ARM64_PAGE_GOT_PAC && r.kind != CF_EMBED_REF_ARM64_BRANCH26)
            cf_die(0, "unsupported reference to undefined function '%s'", g_cf.cores[ref->target].name);
    } else if (r.target_kind == CF_EMBED_TARGET_EXTERN) {
        r.target = extern_import(r.target);
    }
    uint64_t capacity = s_build.ref_capacity;
    s_build.refs = build_grow(s_build.refs, &capacity, s_build.ref_count + 1u, sizeof(CfEmbedRef));
    s_build.ref_capacity = (uint32_t)capacity;
    if (r.target_kind == CF_EMBED_TARGET_EXTERN && r.kind == CF_EMBED_REF_ARM64_BRANCH26)
        s_build.image->imports[r.target].called = true;
    if (r.target_kind == CF_EMBED_TARGET_EXTERN && r.kind != CF_EMBED_REF_X64_GOT &&
        r.kind != CF_EMBED_REF_ARM64_PAGE_GOT && r.kind != CF_EMBED_REF_ARM64_PAGE_GOT_PAC &&
        r.kind != CF_EMBED_REF_ARM64_BRANCH26)
        cf_die(0, "unsupported reference to external symbol '%s'",
               s_build.image->imports[r.target].name);
    s_build.refs[s_build.ref_count++] = r;
}

/* ---- Data segment ------------------------------------------------------------ */

static uint8_t *data_reserve(uint64_t count) {
    uint64_t at = s_build.data_size;
    if (count > UINT32_MAX || at + count > UINT32_MAX) cf_die(0, "data segment too large");
    s_build.data = build_grow(s_build.data, &s_build.data_capacity, at + count, 1);
    s_build.data_size = at + count;
    return s_build.data + at;
}

static void data_align(uint32_t align) {
    if (align < 1) align = 1;
    uint64_t pad = (align - (s_build.data_size % align)) % align;
    data_reserve(pad);
}

static void add_fixup(uint64_t offset, uint32_t import, uint64_t target, int64_t addend, bool sign) {
    CfImage *image = s_build.image;
    uint64_t capacity = s_build.fixup_capacity;
    image->fixups = build_grow(image->fixups, &capacity, image->fixup_count + 1u, sizeof(ImageFixup));
    s_build.fixup_capacity = (uint32_t)capacity;
    image->fixups[image->fixup_count++] = (ImageFixup){offset, target, addend, import, sign};
}

static void data_static_bss(void *ctx, uint32_t size) {
    (void)ctx;
    data_align(16);
    s_build.static_bss = s_build.data_size;
    data_reserve(size);
}

static void data_begin(void *ctx, const GlobalVar *var, bool initialized) {
    (void)ctx;
    (void)initialized;
    if (var->thread_local) cf_die(0, "thread-local storage is not supported ('%s')", var->name);
    data_align(var->alignment ? var->alignment : cf_type_align(var->type));
    uint32_t id = (uint32_t)(var - g_cf.globals);
    s_build.global_offset[id] = s_build.data_size;
    s_build.placed[s_build.placed_count++] =
        (PlacedGlobal){var->data_off, var->byte_size, s_build.data_size};
}

static void data_zeros(void *ctx, uint32_t count) {
    (void)ctx;
    data_reserve(count);
}

static void data_bytes(void *ctx, const uint8_t *bytes, uint32_t count) {
    (void)ctx;
    memcpy(data_reserve(count), bytes, count);
    s_build.data_nonzero = s_build.data_size;
}

static uint64_t global_image_offset(uint32_t id) {
    uint32_t def = cf_global_definition(id);
    const GlobalVar *var = &g_cf.globals[def];
    if (var->in_static_bss) return s_build.data_offset + s_build.static_bss + var->static_bss_off;
    if (s_build.global_offset[def] == UINT64_MAX) cf_die(0, "internal error: global '%s' not placed", var->name);
    return s_build.data_offset + s_build.global_offset[def];
}

static uint32_t label_offset(uint32_t label) {
    return g_cf.target_arch == ARCH_ARM64 ? cf_embed_arm64_label_offset(label)
                                          : cf_x64_label_offset(label);
}

static void data_pointer(void *ctx, const GlobalInit *init) {
    (void)ctx;
    uint64_t at = s_build.data_offset + s_build.data_size;
    data_reserve(8);
    s_build.data_nonzero = s_build.data_size;
    uint32_t import = UINT32_MAX;
    uint64_t target = 0;
    bool sign = false;
    switch (init->sym_kind) {
    case INIT_CORE:
        if (core_is_placed(init->sym_id) && s_build.core_adapter[init->sym_id] >= 0)
            target = s_build.adapters[s_build.core_adapter[init->sym_id]].offset;
        else if (core_is_placed(init->sym_id)) target = s_build.text_offset + g_cf.cores[init->sym_id].jit_offset;
        else import = core_import(init->sym_id);
        sign = import == UINT32_MAX && init->val == 0 && s_build.image->ptrauth;
        break;
    case INIT_GLOBAL:
        target = global_image_offset(init->sym_id);
        break;
    case INIT_EXTERN:
        import = extern_import(init->sym_id);
        break;
    case INIT_STRING:
        target = s_build.strings_offset;
        break;
    case INIT_LABEL:
        target = s_build.text_offset + label_offset(init->sym_id);
        break;
    default:
        cf_die(0, "unsupported initializer kind %u", (unsigned)init->sym_kind);
    }
    add_fixup(at, import, target, init->val, sign);
}

static const CfObjectGlobals s_data_writer = {
    .begin = data_begin, .zeros = data_zeros, .bytes = data_bytes,
    .pointer = data_pointer, .end = NULL, .static_bss = data_static_bss,
};

static uint64_t placed_global_offset(uint32_t data_off) {
    uint32_t low = 0, high = s_build.placed_count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (s_build.placed[middle].data_off <= data_off) low = middle + 1;
        else high = middle;
    }
    while (low) {
        const PlacedGlobal *g = &s_build.placed[low - 1];
        if (data_off - g->data_off < g->size) return s_build.data_offset + g->image_off + (data_off - g->data_off);
        if (g->data_off != data_off) break;
        low--;
    }
    cf_die(0, "internal error: no global at data offset %u", data_off);
    return 0;
}

/* ---- Code patching ------------------------------------------------------------ */

static uint64_t align_up(uint64_t value, uint64_t align) {
    return (value + align - 1) & ~(align - 1);
}

static uint32_t read32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static void write32(uint8_t *p, uint32_t v) {
    memcpy(p, &v, 4);
}

static uint64_t ref_target(const CfEmbedRef *ref) {
    switch (ref->target_kind) {
    case CF_EMBED_TARGET_CODE:          return s_build.text_offset + ref->target;
    case CF_EMBED_TARGET_CORE:          return s_build.text_offset + g_cf.cores[ref->target].jit_offset;
    case CF_EMBED_TARGET_CORE_BODY:     return s_build.text_offset + g_cf.cores[ref->target].body_offset;
    case CF_EMBED_TARGET_STRING:        return s_build.strings_offset + ref->target;
    case CF_EMBED_TARGET_GLOBAL:        return global_image_offset(ref->target);
    case CF_EMBED_TARGET_GLOBAL_OFFSET: return placed_global_offset(ref->target);
    case CF_EMBED_TARGET_STATIC_BSS:    return s_build.data_offset + s_build.static_bss + ref->target;
    case CF_EMBED_TARGET_ADAPTER:       return s_build.adapters[ref->target].offset;
    case CF_EMBED_TARGET_EXTERN:
        if (ref->kind == CF_EMBED_REF_ARM64_BRANCH26) return s_build.image->imports[ref->target].veneer;
        return s_build.got_offset + 8u * ref->target;
    }
    return 0;
}

static void patch_adrp(uint8_t *bytes, uint64_t place, uint64_t target) {
    int64_t pages = (int64_t)(target >> 12) - (int64_t)(place >> 12);
    if (pages < -(1 << 20) || pages >= (1 << 20)) cf_die(0, "image too large for adrp");
    uint32_t insn = read32(bytes + place) & ~((3u << 29) | (0x7FFFFu << 5));
    insn |= ((uint32_t)pages & 3u) << 29;
    insn |= (((uint32_t)pages >> 2) & 0x7FFFFu) << 5;
    write32(bytes + place, insn);
}

static void apply_ref(uint8_t *bytes, const CfEmbedRef *ref) {
    uint64_t place = s_build.text_offset + ref->offset;
    uint64_t target = ref_target(ref) + (uint64_t)ref->addend;
    switch (ref->kind) {
    case CF_EMBED_REF_ARM64_PAGE_ADD:
    case CF_EMBED_REF_ARM64_PAGE_ADD_PAC: {
        patch_adrp(bytes, place, target);
        uint32_t insn = read32(bytes + place + 4);
        write32(bytes + place + 4, insn | ((uint32_t)(target & 0xFFFu) << 10));
        break;
    }
    case CF_EMBED_REF_ARM64_PAGE_GOT:
    case CF_EMBED_REF_ARM64_PAGE_GOT_PAC: {
        patch_adrp(bytes, place, target);
        uint32_t rd = ref->aux & 31u;
        write32(bytes + place + 4, 0xF9400000u | ((uint32_t)((target & 0xFFFu) >> 3) << 10) | (rd << 5) | rd);
        if (ref->kind == CF_EMBED_REF_ARM64_PAGE_GOT_PAC) write32(bytes + place + 8, 0xD503201Fu); /* nop */
        break;
    }
    case CF_EMBED_REF_ARM64_PAGE_LDST: {
        patch_adrp(bytes, place, target);
        uint32_t insn = read32(bytes + place + 4);
        uint32_t lo12 = (uint32_t)(target & 0xFFFu);
        if ((insn & 0x3B000000u) != 0x39000000u) cf_die(0, "internal error: unexpected ARM64 load/store form");
        if (lo12 & ((1u << ref->aux) - 1u)) cf_die(0, "internal error: misaligned global access");
        uint32_t imm = ((insn >> 10) & 0xFFFu) + (lo12 >> ref->aux);
        if (imm > 0xFFFu) cf_die(0, "internal error: global access offset out of range");
        write32(bytes + place + 4, (insn & ~(0xFFFu << 10)) | (imm << 10));
        break;
    }
    case CF_EMBED_REF_ARM64_BRANCH26: {
        int64_t delta = (int64_t)target - (int64_t)place;
        if (delta < -(1 << 27) || delta >= (1 << 27)) cf_die(0, "image too large for a direct branch");
        uint32_t insn = read32(bytes + place) & 0xFC000000u;
        write32(bytes + place, insn | (((uint32_t)(delta >> 2)) & 0x03FFFFFFu));
        break;
    }
    case CF_EMBED_REF_X64_LEA:
    case CF_EMBED_REF_X64_GOT: {
        int64_t disp = (int64_t)target - (int64_t)(place + 7u);
        if (disp < INT32_MIN || disp > INT32_MAX) cf_die(0, "image too large for rip-relative addressing");
        if (bytes[place + 1] != 0x8D) cf_die(0, "internal error: unexpected x86-64 reference form");
        if (ref->kind == CF_EMBED_REF_X64_GOT) bytes[place + 1] = 0x8B;
        int32_t d = (int32_t)disp;
        memcpy(bytes + place + 3, &d, 4);
        break;
    }
    default:
        cf_die(0, "internal error: unknown reference kind %u", (unsigned)ref->kind);
    }
}

/* ---- Windows x64 unwind data ----------------------------------------------------
 * One RUNTIME_FUNCTION per function and adapter, each pointing at an
 * UNWIND_INFO, all in rodata at offsets from the image base.  A function
 * with a frame is unwound from rbp: the codes reset rsp to just below the
 * registers pushed after rbp, restore those, and pop rbp; so alloca and
 * other dynamic stack use in the body need no description.  The
 * instructions between the push of rbp and the end of the prologue are
 * described as if all at its end. */

enum {
    UWOP_PUSH_NONVOL = 0,
    UWOP_ALLOC_SMALL = 2,
    UWOP_SET_FPREG = 3,
    UWOP_SAVE_NONVOL = 4,
};

#define X64_RBP 5u

void cf_embed_x64_frames_reset(void) {
    s_build.x64_frame_count = 0;
}

void cf_embed_x64_frame(const CfEmbedX64Frame *frame) {
    s_build.x64_frames = build_grow(s_build.x64_frames, &s_build.x64_frame_capacity, s_build.x64_frame_count + 1u,
                                    sizeof(CfEmbedX64Frame));
    s_build.x64_frames[s_build.x64_frame_count++] = *frame;
}

static uint32_t x64_saved_area(const CfEmbedX64Frame *frame) {
    return (uint32_t)align_up(8u * frame->saved_count, 16);
}

static uint32_t x64_unwind_slots(const CfEmbedX64Frame *frame) {
    if (!frame->frame) return frame->saved_count;
    return 2u + 2u * frame->saved_count + (x64_saved_area(frame) ? 1u : 0u);
}

static uint32_t x64_unwind_info_size(const CfEmbedX64Frame *frame) {
    return 4u + 2u * (uint32_t)align_up(x64_unwind_slots(frame), 2);
}

static uint32_t x64_prologue_offset(const CfEmbedX64Frame *frame, uint32_t end) {
    uint32_t offset = end - frame->start;
    if (offset > 255u) cf_die(0, "function prologue too long for its unwind data");
    return offset;
}

static void write_x64_unwind_info(uint8_t *info, const CfEmbedX64Frame *frame) {
    uint8_t *code = info + 4;
    uint32_t prologue = 0;
    if (frame->frame) {
        prologue = x64_prologue_offset(frame, frame->prologue_end);
        uint32_t area = x64_saved_area(frame);
        *code++ = (uint8_t)prologue; *code++ = UWOP_SET_FPREG;
        for (uint32_t i = 0; i < frame->saved_count; i++) {
            uint32_t below = area - 8u * (i + 1u);
            *code++ = (uint8_t)prologue; *code++ = (uint8_t)(UWOP_SAVE_NONVOL | frame->saved[i] << 4);
            *code++ = (uint8_t)(below / 8u); *code++ = (uint8_t)((below / 8u) >> 8);
        }
        if (area) { *code++ = (uint8_t)prologue; *code++ = (uint8_t)(UWOP_ALLOC_SMALL | ((area - 8u) / 8u) << 4); }
        *code++ = 1; *code++ = (uint8_t)(UWOP_PUSH_NONVOL | X64_RBP << 4);
        info[3] = (uint8_t)(X64_RBP | (area / 16u) << 4);
    } else if (frame->saved_count) {
        prologue = x64_prologue_offset(frame, frame->saved_end[frame->saved_count - 1u]);
        for (uint32_t i = frame->saved_count; i-- > 0;) {
            *code++ = (uint8_t)x64_prologue_offset(frame, frame->saved_end[i]);
            *code++ = (uint8_t)(UWOP_PUSH_NONVOL | frame->saved[i] << 4);
        }
    }
    info[0] = 1;  /* version 1, no handler */
    info[1] = (uint8_t)prologue;
    info[2] = (uint8_t)x64_unwind_slots(frame);
}

static bool has_x64_unwind_data(void) {
    return g_cf.target_arch == ARCH_X64 && cf_target_windows();
}

/* Adapters are framed like functions without saved registers. */
static CfEmbedX64Frame adapter_frame(const Adapter *a) {
    return (CfEmbedX64Frame){ .start = a->offset, .end = a->end, .prologue_end = a->prologue_end, .frame = true };
}

static uint64_t x64_unwind_size(uint64_t *count) {
    uint64_t size = 0;
    for (uint64_t i = 0; i < s_build.x64_frame_count; i++) size += x64_unwind_info_size(&s_build.x64_frames[i]);
    for (uint64_t i = 0; i < s_build.adapter_count; i++) {
        CfEmbedX64Frame frame = adapter_frame(&s_build.adapters[i]);
        size += x64_unwind_info_size(&frame);
    }
    *count = s_build.x64_frame_count + s_build.adapter_count;
    return 12u * *count + size;
}

static void write_x64_function_entry(uint8_t *table, uint64_t *info_at, const CfEmbedX64Frame *frame) {
    CfImage *image = s_build.image;
    write32(table, frame->start);
    write32(table + 4, frame->end);
    write32(table + 8, (uint32_t)*info_at);
    write_x64_unwind_info(image->bytes + *info_at, frame);
    *info_at += x64_unwind_info_size(frame);
}

/* Functions come first in text and adapters after them, each in order, so
 * the table is sorted by address as RtlAddFunctionTable requires. */
static void write_x64_unwind_data(void) {
    CfImage *image = s_build.image;
    uint8_t *table = image->bytes + image->function_table_offset;
    uint64_t info_at = image->function_table_offset + 12u * image->function_table_count;
    for (uint64_t i = 0; i < s_build.x64_frame_count; i++, table += 12)
        write_x64_function_entry(table, &info_at, &s_build.x64_frames[i]);
    for (uint64_t i = 0; i < s_build.adapter_count; i++, table += 12) {
        CfEmbedX64Frame frame = adapter_frame(&s_build.adapters[i]);
        write_x64_function_entry(table, &info_at, &frame);
    }
}

/* ---- Windows arm64 unwind data ---------------------------------------------------
 * One RUNTIME_FUNCTION (start, .xdata offset) per function, adapter and import
 * veneer, in rodata at offsets from the image base.  The unwind codes are
 * those of the prolog's instructions, decoded from the code itself, in
 * reverse.  A function with a frame ends its prolog with mov x29, sp, x29
 * then pointing at its {x29, x30} record as fast stack walks need, so the
 * first code resets sp from x29 and the rest are relative to it, whatever
 * alloca or outgoing arguments did to sp.  There are no epilog scopes: an
 * unwind that starts inside an epilog, which only an asynchronous one can,
 * is not exact. */

typedef struct Arm64Frame {
    uint32_t start, prolog_end, end;  /* text offsets */
} Arm64Frame;

void cf_embed_arm64_frames_reset(void) {
    s_build.arm64_frame_count = 0;
}

void cf_embed_arm64_frame(uint32_t start, uint32_t prolog_end, uint32_t end) {
    s_build.arm64_frames = build_grow(s_build.arm64_frames, &s_build.arm64_frame_capacity,
                                      s_build.arm64_frame_count + 1u, sizeof(Arm64Frame));
    s_build.arm64_frames[s_build.arm64_frame_count++] = (Arm64Frame){start, prolog_end, end};
}

static bool has_arm64_unwind_data(void) {
    return g_cf.target_arch == ARCH_ARM64 && cf_target_windows();
}

static uint32_t text_word(uint32_t offset) {
    const CfAbiEmitter *adapters = &s_build.adapter_code;
    if (offset < g_cf.jit_len) return read32(s_build.code + offset);
    return read32(adapters->code + (offset - adapters->text_offset));
}

/* Stores the code that undoes `insn` and returns its length. */
static uint32_t arm64_unwind_code(uint32_t insn, uint8_t code[4]) {
    if ((insn & 0xFFC07FFFu) == 0xA9807BFDu) {          /* stp x29, x30, [sp, #-n]! */
        uint32_t n = (0x80u - ((insn >> 15) & 0x7Fu)) * 8u;
        code[0] = (uint8_t)(0x80u | (n / 8u - 1u));      /* save_fplr_x */
        return 1;
    }
    if (insn == 0xA9007BFDu) {                          /* stp x29, x30, [sp] */
        code[0] = 0x40;                                 /* save_fplr */
        return 1;
    }
    if (insn == 0x910003FDu) {                          /* mov x29, sp */
        code[0] = 0xE1;                                 /* set_fp */
        return 1;
    }
    if ((insn & 0xFF8003FFu) == 0xD10003FFu) {          /* sub sp, sp, #imm{, lsl #12} */
        uint32_t size = ((insn >> 10) & 0xFFFu) << ((insn >> 22) & 1u ? 12 : 0);
        uint32_t x = size / 16u;
        if (size % 16u) cf_die(0, "internal error: unaligned stack allocation");
        if (size < 512u) {
            code[0] = (uint8_t)x;                       /* alloc_s */
            return 1;
        }
        if (size < 32768u) {
            code[0] = (uint8_t)(0xC0u | x >> 8);        /* alloc_m */
            code[1] = (uint8_t)x;
            return 2;
        }
        code[0] = 0xE0;                                 /* alloc_l */
        code[1] = (uint8_t)(x >> 16);
        code[2] = (uint8_t)(x >> 8);
        code[3] = (uint8_t)x;
        return 4;
    }
    uint32_t rt = insn & 31u, rt2 = (insn >> 10) & 31u, z = (insn >> 15) & 0x7Fu;
    if ((insn & 0xFFC003E0u) == 0xA90003E0u && rt >= 19 && rt <= 27 && rt2 == rt + 1 && z < 64) {
        code[0] = (uint8_t)(0xC8u | (rt - 19u) >> 2);   /* save_regp: stp x(19+X), x(20+X), [sp, #8z] */
        code[1] = (uint8_t)(((rt - 19u) & 3u) << 6 | z);
        return 2;
    }
    if ((insn & 0xFFC003E0u) == 0x6D0003E0u && rt >= 8 && rt <= 14 && rt2 == rt + 1 && z < 64) {
        code[0] = (uint8_t)(0xD8u | (rt - 8u) >> 2);    /* save_fregp: stp d(8+X), d(9+X), [sp, #8z] */
        code[1] = (uint8_t)(((rt - 8u) & 3u) << 6 | z);
        return 2;
    }
    code[0] = 0xE3;                                     /* nop: argument homing, stack probes */
    return 1;
}

/* Writes the .xdata record of `frame` to `out` (if not NULL) and returns
 * its size. */
static uint32_t arm64_xdata(const Arm64Frame *frame, uint8_t *out) {
    uint8_t codes[128];
    uint32_t size = 0;
    for (uint32_t at = frame->prolog_end; at > frame->start;) {
        at -= 4;
        if (size + 5u > sizeof(codes)) cf_die(0, "function prolog too long for its unwind data");
        size += arm64_unwind_code(text_word(at), codes + size);
    }
    codes[size++] = 0xE4;                               /* end */
    uint32_t words = (size + 3u) / 4u;
    while (size < 4u * words) codes[size++] = 0xE4;
    uint32_t length = (frame->end - frame->start) / 4u;
    if (length >= (1u << 18) || words > 31u) cf_die(0, "function too large for its unwind data");
    if (out) {
        write32(out, length | words << 27);
        memcpy(out + 4, codes, size);
    }
    return 4u + size;
}

static Arm64Frame adapter_arm64_frame(const Adapter *a) {
    return (Arm64Frame){a->offset, a->prologue_end, a->end};
}

static Arm64Frame veneer_frame(const ImageImport *import) {
    return (Arm64Frame){import->veneer, import->veneer, import->veneer + ARM64_VENEER_SIZE};
}

/* Visits functions, adapters and veneers in address order, as the table
 * must be sorted, writing their entries and .xdata records if `bytes` is not
 * NULL.  Returns the end of the records. */
static uint64_t arm64_unwind_walk(uint8_t *bytes, uint64_t table, uint64_t info) {
    CfImage *image = s_build.image;
    uint64_t count = 0;
    for (uint64_t i = 0, n = s_build.arm64_frame_count + s_build.adapter_count + image->import_count; i < n; i++) {
        Arm64Frame frame;
        if (i < s_build.arm64_frame_count) {
            frame = s_build.arm64_frames[i];
        } else if (i < s_build.arm64_frame_count + s_build.adapter_count) {
            frame = adapter_arm64_frame(&s_build.adapters[i - s_build.arm64_frame_count]);
        } else {
            const ImageImport *import = &image->imports[i - s_build.arm64_frame_count - s_build.adapter_count];
            if (!import->called) continue;
            frame = veneer_frame(import);
        }
        if (bytes) {
            write32(bytes + table + 8u * count, frame.start);
            write32(bytes + table + 8u * count + 4u, (uint32_t)info);
        }
        info += arm64_xdata(&frame, bytes ? bytes + info : NULL);
        count++;
    }
    return info;
}

static uint64_t arm64_unwind_count(void) {
    uint64_t count = s_build.arm64_frame_count + s_build.adapter_count;
    for (uint32_t i = 0; i < s_build.image->import_count; i++) count += s_build.image->imports[i].called;
    return count;
}

static void write_veneer(uint8_t *bytes, uint64_t place, uint64_t got_slot) {
    write32(bytes + place, 0x90000010u);                 /* adrp x16, slot */
    patch_adrp(bytes, place, got_slot);
    write32(bytes + place + 4, 0xF9400210u | (uint32_t)(((got_slot & 0xFFFu) >> 3) << 10)); /* ldr x16, [x16, #slot] */
    write32(bytes + place + 8, s_build.image->ptrauth ? 0xD61F0A1Fu : 0xD61F0200u); /* braaz x16 / br x16 */
}

/* ---- Image construction --------------------------------------------------------- */

static void add_symbol(const char *name, CfImageSymbolKind kind, uint64_t offset, uint32_t *capacity) {
    CfImage *image = s_build.image;
    uint64_t cap = *capacity;
    image->symbols = build_grow(image->symbols, &cap, image->symbol_count + 1u, sizeof(ImageSymbol));
    *capacity = (uint32_t)cap;
    ImageSymbol *symbol = &image->symbols[image->symbol_count];
    symbol->name = copy_string(name);
    if (!symbol->name) cf_die(0, "out of memory");
    symbol->kind = kind;
    symbol->offset = offset;
    image->symbol_count++;
}

static void build_image(void) {
    CfImage *image = s_build.image;
    size_t page = image->page_size;
    bool arm64 = g_cf.target_arch == ARCH_ARM64;

    for (uint32_t i = 0; i < g_cf.global_count; i++)
        if (g_cf.globals[i].thread_local && !g_cf.globals[i].replacement)
            cf_die(0, "thread-local storage is not supported ('%s')", g_cf.globals[i].name);

    s_build.extern_import = build_alloc(g_cf.extern_count, sizeof(int32_t));
    for (uint32_t i = 0; i < g_cf.extern_count; i++) s_build.extern_import[i] = -1;
    s_build.core_import = build_alloc(g_cf.core_count, sizeof(int32_t));
    for (uint32_t i = 0; i < g_cf.core_count; i++) s_build.core_import[i] = -1;
    s_build.core_adapter = build_alloc(g_cf.core_count, sizeof(int32_t));
    for (uint32_t i = 0; i < g_cf.core_count; i++) s_build.core_adapter[i] = -1;
    s_build.extern_call = build_alloc(g_cf.extern_count, sizeof(int32_t));
    s_build.extern_adapter = build_alloc(g_cf.extern_count, sizeof(int32_t));
    for (uint32_t i = 0; i < g_cf.extern_count; i++) s_build.extern_call[i] = s_build.extern_adapter[i] = -1;
    for (uint32_t i = 0; i < cf_embed_abi_call_count(); i++) {
        CfAbiSig sig;
        uint8_t kind;
        uint32_t target;
        s_build.extern_call[cf_embed_abi_call(i, &sig, &kind, &target)] = (int32_t)i;
    }

    if (arm64) cf_embed_arm64_refs(collect_ref, NULL);
    else cf_embed_x64_refs(collect_ref, NULL);

    /* Pointer initializers can name further imports; find them before the
     * GOT is sized.  The data segment itself is written further down. */
    uint32_t init_count;
    const GlobalInit *inits = cf_global_initializers(&init_count);
    for (uint32_t i = 0; i < init_count; i++) {
        if (inits[i].sym_kind == INIT_EXTERN) extern_import(inits[i].sym_id);
        else if (inits[i].sym_kind == INIT_CORE && !core_is_placed(inits[i].sym_id)) core_import(inits[i].sym_id);
        else if (inits[i].sym_kind == INIT_CORE && core_has_aggregate(inits[i].sym_id))
            core_entry_adapter(inits[i].sym_id);
    }
    for (uint32_t i = 0; i < g_cf.core_count; i++)
        if (!g_cf.cores[i].is_static && core_is_placed(i) && core_has_aggregate(i)) core_entry_adapter(i);

    uint64_t text = align_up(g_cf.jit_len, 16);
    CfAbiEmitter *emitter = &s_build.adapter_code;
    emitter->text_offset = (uint32_t)text;
    emitter->ref = adapter_ref;
    for (uint64_t i = 0; i < s_build.adapter_count; i++) {
        Adapter *a = &s_build.adapters[i];
        a->offset = a->entry ? cf_abi_emit_entry_adapter(emitter, &a->sig, a->target)
                             : cf_abi_emit_call_adapter(emitter, &a->sig, (enum CfAbiTarget)a->kind, a->target);
        a->prologue_end = emitter->prologue_end;
        a->end = emitter->text_offset + emitter->size;
    }
    text += emitter->size;
    text = align_up(text, 4);
    if (arm64) {
        for (uint32_t i = 0; i < image->import_count; i++) {
            if (!image->imports[i].called) continue;
            image->imports[i].veneer = (uint32_t)text;
            text += ARM64_VENEER_SIZE;
        }
    }
    s_build.text_offset = 0;
    s_build.strings_offset = align_up(text, page);
    s_build.got_offset = align_up(s_build.strings_offset + g_cf.str_used, 8);
    uint64_t rodata_end = s_build.got_offset + 8u * (uint64_t)image->import_count;
    if (has_x64_unwind_data()) {
        uint64_t count;
        uint64_t size = x64_unwind_size(&count);
        image->function_table_offset = (size_t)align_up(rodata_end, 4);
        image->function_table_count = (size_t)count;
        rodata_end = image->function_table_offset + size;
    } else if (has_arm64_unwind_data()) {
        image->function_table_offset = (size_t)align_up(rodata_end, 4);
        image->function_table_count = (size_t)arm64_unwind_count();
        uint64_t info = image->function_table_offset + 8u * image->function_table_count;
        rodata_end = arm64_unwind_walk(NULL, image->function_table_offset, info);
    }
    s_build.data_offset = align_up(rodata_end, page);

    s_build.global_offset = build_alloc(g_cf.global_count, sizeof(uint64_t));
    for (uint32_t i = 0; i < g_cf.global_count; i++) s_build.global_offset[i] = UINT64_MAX;
    s_build.placed = build_alloc(g_cf.global_count, sizeof(PlacedGlobal));
    if (!cf_object_write_globals(NULL, &s_data_writer)) cf_die(0, "invalid global initializer layout");
    uint64_t data_end = s_build.data_offset + s_build.data_size;

    image->segments[CF_IMAGE_SEGMENT_TEXT] =
        (CfImageSegment){0, (size_t)align_up(text, page), CF_IMAGE_PROT_READ | CF_IMAGE_PROT_EXEC};
    image->segments[CF_IMAGE_SEGMENT_RODATA] =
        (CfImageSegment){(size_t)s_build.strings_offset, (size_t)(s_build.data_offset - s_build.strings_offset),
                         CF_IMAGE_PROT_READ};
    image->segments[CF_IMAGE_SEGMENT_DATA] =
        (CfImageSegment){(size_t)s_build.data_offset, (size_t)(align_up(data_end, page) - s_build.data_offset),
                         CF_IMAGE_PROT_READ | CF_IMAGE_PROT_WRITE};
    if (!text) image->segments[CF_IMAGE_SEGMENT_TEXT].size = 0;
    image->size = (size_t)align_up(data_end, page);
    if (!image->size) image->size = page;

    uint64_t content = s_build.data_offset + s_build.data_nonzero;
    if (!s_build.data_nonzero) content = rodata_end;
    image->bytes = build_alloc((size_t)content, 1);
    image->byte_count = (size_t)content;
    memcpy(image->bytes, s_build.code, g_cf.jit_len);
    if (emitter->size) memcpy(image->bytes + emitter->text_offset, emitter->code, emitter->size);
    memcpy(image->bytes + s_build.strings_offset, g_cf.str_pool, g_cf.str_used);
    if (s_build.data_nonzero)
        memcpy(image->bytes + s_build.data_offset, s_build.data, (size_t)s_build.data_nonzero);

    for (uint32_t i = 0; i < image->import_count; i++) {
        uint64_t slot = s_build.got_offset + 8u * i;
        add_fixup(slot, i, 0, 0, false);
        if (image->imports[i].called) write_veneer(image->bytes, image->imports[i].veneer, slot);
    }
    for (uint32_t i = 0; i < s_build.ref_count; i++) apply_ref(image->bytes, &s_build.refs[i]);
    if (has_x64_unwind_data()) write_x64_unwind_data();
    if (has_arm64_unwind_data())
        arm64_unwind_walk(image->bytes, image->function_table_offset,
                          image->function_table_offset + 8u * image->function_table_count);

    uint32_t symbol_capacity = 0;
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (core->is_static || !core_is_placed(i)) continue;
        uint64_t entry = s_build.core_adapter[i] >= 0 ? s_build.adapters[s_build.core_adapter[i]].offset
                                                      : s_build.text_offset + core->jit_offset;
        add_symbol(core->name, CF_IMAGE_SYMBOL_FUNCTION, entry, &symbol_capacity);
    }
    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        const GlobalVar *var = &g_cf.globals[i];
        if (var->is_static || var->replacement || var->runtime_state || s_build.global_offset[i] == UINT64_MAX)
            continue;
        add_symbol(var->name, CF_IMAGE_SYMBOL_DATA, s_build.data_offset + s_build.global_offset[i], &symbol_capacity);
    }
}

/* ---- Stack budget ------------------------------------------------------------------ */

#define IMAGE_DEFAULT_STACK_SIZE (512u * 1024u)
#define IMAGE_MIN_STACK_SIZE     (160u * 1024u)
/* Kept free for the work below the deepest check: the rest of one recursive
 * cycle, and the optimizer and backends, which run on top of a function's
 * declaration rather than inside its body.  That path takes about 40 KiB in
 * optimized builds and 105 KiB in unoptimized ones. */
#define IMAGE_STACK_RESERVE      (128u * 1024u)

static uintptr_t s_stack_base;
static size_t    s_stack_budget;

void cf_embed_check_stack(void) {
    char marker;
    uintptr_t here = (uintptr_t)&marker;
    size_t used = here < s_stack_base ? s_stack_base - here : here - s_stack_base;
    if (used > s_stack_budget) cf_die(0, "source nests too deeply");
}

/* ---- CPU features ---------------------------------------------------------------- */

#if defined(__x86_64__) || defined(_M_X64)
#ifdef _MSC_VER
#include <intrin.h>
#else
#include <cpuid.h>
#endif

static unsigned detect_x64_features(void) {
    unsigned ecx;
#ifdef _MSC_VER
    int regs[4];
    __cpuid(regs, 1);
    ecx = (unsigned)regs[2];
#else
    unsigned eax, ebx, edx;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) return 0;
#endif
    unsigned features = 0;
    if (ecx & (1u << 23)) features |= CF_EMBED_X64_POPCNT;
    if (ecx & (1u << 19)) features |= CF_EMBED_X64_SSE41;
    return features;
}
#else
static unsigned detect_x64_features(void) {
    return 0;
}
#endif

static unsigned s_x64_features;

unsigned cf_embed_x64_features(void) {
    return s_x64_features;
}

/* ---- Pointer authentication (arm64e) ---------------------------------------------- */

#if defined(IMAGE_PTRAUTH_INTRINSICS) || (defined(__aarch64__) && defined(__GNUC__))
#define IMAGE_CAN_SIGN 1
#endif

static int s_ptrauth;

int cf_embed_arm64_ptrauth(void) {
    return s_ptrauth;
}

/* Signs a code address with the IA key and discriminator 0, as arm64e does
 * for C function pointers: paciza. */
static uint64_t sign_code_pointer(uint64_t address) {
#if defined(IMAGE_PTRAUTH_INTRINSICS)
    return (uint64_t)(uintptr_t)ptrauth_sign_unauthenticated((void *)(uintptr_t)address,
                                                             ptrauth_key_function_pointer, 0);
#elif defined(IMAGE_CAN_SIGN)
    register uint64_t x16 __asm__("x16") = address;
    __asm__ volatile(".inst 0xdac123f0" : "+r"(x16)); /* paciza x16 */
    return x16;
#else
    return address;
#endif
}

static bool choose_ptrauth(const CfImageOptions *options) {
    unsigned flags = options ? options->flags : 0;
    if (flags & CF_IMAGE_COMPILE_NO_PTRAUTH) return false;
    if (flags & CF_IMAGE_COMPILE_PTRAUTH) return true;
#ifdef IMAGE_PTRAUTH_DEFAULT
    return true;
#else
    return false;
#endif
}

/* ---- Public API ------------------------------------------------------------------- */

static char *make_error(const char *message) {
    char *copy = copy_string(message && *message ? message : "unknown error");
    return copy;
}

static void set_defines(const CfImageOptions *options) {
    g_cf.cli_def_count = 0;
    if (!options) return;
    if (options->define_count > sizeof(g_cf.cli_defs_name) / sizeof(g_cf.cli_defs_name[0]))
        cf_die(0, "too many defines (max %u)", (unsigned)(sizeof(g_cf.cli_defs_name) / sizeof(g_cf.cli_defs_name[0])));
    for (size_t i = 0; i < options->define_count; i++) {
        const char *name = options->defines[i].name;
        const char *value = options->defines[i].value ? options->defines[i].value : "1";
        if (!name || !*name) cf_die(0, "define without a name");
        if (strlen(name) >= sizeof(g_cf.cli_defs_name[0]))
            cf_die(0, "define name too long: %s", name);
        if (strlen(value) >= sizeof(g_cf.cli_defs_val[0]))
            cf_die(0, "define value too long for %s", name);
        strcpy(g_cf.cli_defs_name[i], name);
        strcpy(g_cf.cli_defs_val[i], value);
        g_cf.cli_def_count++;
    }
}

/* Releases everything the compile used but the image. */
static void finish_compile(void) {
    build_reset();
    diag_reset();
    cf_embed_release_state();
}

CfImage *cf_image_compile(const char *source, const CfImageOptions *options, char **error) {
    if (error) *error = NULL;
    if (!source) {
        if (error) *error = make_error("no source");
        return NULL;
    }
    size_t page = options && options->page_size ? options->page_size : IMAGE_DEFAULT_PAGE_SIZE;
    if (page < 4096 || (page & (page - 1)) || page > (1u << 30)) {
        if (error) *error = make_error("invalid page size");
        return NULL;
    }
    size_t stack = options && options->stack_size ? options->stack_size : IMAGE_DEFAULT_STACK_SIZE;
    if (stack < IMAGE_MIN_STACK_SIZE) {
        if (error) *error = make_error("stack size too small");
        return NULL;
    }
    char stack_marker;
    s_stack_base = (uintptr_t)&stack_marker;
    s_stack_budget = stack - IMAGE_STACK_RESERVE;

    s_x64_features = options && (options->flags & CF_IMAGE_COMPILE_BASELINE_ISA) ? 0 : detect_x64_features();
    s_ptrauth = HOST_ARCH == ARCH_ARM64 && choose_ptrauth(options);
#ifndef IMAGE_CAN_SIGN
    if (s_ptrauth) {
        if (error) *error = make_error("pointer authentication is not supported by this build");
        return NULL;
    }
#endif
    build_reset();
    diag_reset();
    if (!cf_embed_acquire_state()) {
        if (error) *error = make_error("out of memory");
        return NULL;
    }
    s_build.options = options;
    g_cf.last_err[0] = '\0';
    g_cf.diagnostic_file = NULL;
    g_cf.lib_mode = 0;
    g_cf.cli_flags = CLI_HOSTED_OBJ;
    g_cf.target_arch = HOST_ARCH;
    g_cf.target_os = HOST_OS;
    g_cf.allow_buffer_growth = true;
    g_cf.par_threads = 0;
    g_cf.par_unroll = 0;
    g_cf.no_opt = false;
    g_cf.c_std = 0;
    g_cf.base_dir[0] = '\0';
    g_cf.inc_dir_count = 0;
    g_cf.user_sym_count = 0;
    g_cf.jit_unit_data = NULL;
    g_cf.data_arena = NULL;
    g_cf.jit_base_off = 0;
    g_cf.data_base = 0;
    g_cf.jit_len = 0;

    if (setjmp(g_cf.err_jmpbuf) != 0) {
        if (error) *error = make_error(g_cf.last_err);
        finish_compile();
        return NULL;
    }

    s_build.image = build_alloc(1, sizeof(CfImage));
    s_build.image->page_size = page;
    s_build.image->ptrauth = s_ptrauth != 0;
    s_build.code = cf_embed_pages_alloc(JIT_BUF_SIZE);
    if (!s_build.code) cf_die(0, "out of memory");
    g_cf.jit_buf = g_cf.jit_slab_base = g_cf.jit_slab_cur = s_build.code;
    g_cf.jit_slab_size = JIT_BUF_SIZE;
    set_defines(options);

    cf_frontend_compile(CF_LANG_C, source, NULL);
    build_image();

    CfImage *image = s_build.image;
    s_build.image = NULL;
    finish_compile();
    return image;
}

void cf_image_free_error(char *error) {
    free(error);
}

size_t cf_image_get_size(const CfImage *image) {
    return image->size;
}

size_t cf_image_get_alignment(const CfImage *image) {
    return image->page_size;
}

void cf_image_get_segments(const CfImage *image, CfImageSegment segments[CF_IMAGE_SEGMENT_COUNT]) {
    memcpy(segments, image->segments, sizeof(image->segments));
}

int cf_image_relocate(CfImage *image, void *writable, uintptr_t executable,
                      CfImageResolveFunc resolve, void *resolve_data, char **error) {
    if (error) *error = NULL;
    if (!image->bytes) {
        if (error) *error = make_error("image metadata has been dropped");
        return -1;
    }
    if (executable & (image->page_size - 1)) {
        if (error) *error = make_error("executable address is not aligned to the image alignment");
        return -1;
    }
    void **addresses = calloc(image->import_count ? image->import_count : 1, sizeof(void *));
    if (!addresses) {
        if (error) *error = make_error("out of memory");
        return -1;
    }
    for (uint32_t i = 0; i < image->import_count; i++) {
        const ImageImport *import = &image->imports[i];
        addresses[i] = resolve ? resolve(import->name, resolve_data) : NULL;
        if (!addresses[i] && !import->weak) {
            if (error) {
                const char *prefix = "undefined symbol: ";
                size_t n = strlen(prefix) + strlen(import->name) + 1;
                *error = malloc(n);
                if (*error) {
                    strcpy(*error, prefix);
                    strcat(*error, import->name);
                }
            }
            free(addresses);
            return -1;
        }
    }

    uint8_t *out = writable;
    memcpy(out, image->bytes, image->byte_count);
    memset(out + image->byte_count, 0, image->size - image->byte_count);
    for (uint32_t i = 0; i < image->fixup_count; i++) {
        const ImageFixup *fixup = &image->fixups[i];
        uint64_t value = fixup->import != UINT32_MAX ? (uint64_t)(uintptr_t)addresses[fixup->import]
                                                     : (uint64_t)executable + fixup->target;
        value += (uint64_t)fixup->addend;
        if (fixup->sign) value = sign_code_pointer(value);
        memcpy(out + fixup->offset, &value, 8);
    }
    free(addresses);
    image->base = executable;
    return 0;
}

static void *symbol_address(const CfImage *image, const ImageSymbol *symbol) {
    uint64_t address = (uint64_t)image->base + symbol->offset;
    if (image->ptrauth && image->base && symbol->kind == CF_IMAGE_SYMBOL_FUNCTION)
        address = sign_code_pointer(address);
    return (void *)(uintptr_t)address;
}

void cf_image_enumerate_symbols(const CfImage *image, CfImageSymbolFunc func, void *user_data) {
    for (uint32_t i = 0; i < image->symbol_count; i++) {
        const ImageSymbol *symbol = &image->symbols[i];
        func(symbol->name, symbol->kind, symbol_address(image, symbol), user_data);
    }
}

void *cf_image_find_symbol(const CfImage *image, const char *name) {
    for (uint32_t i = 0; i < image->symbol_count; i++)
        if (!strcmp(image->symbols[i].name, name))
            return symbol_address(image, &image->symbols[i]);
    return NULL;
}

size_t cf_image_get_function_table(const CfImage *image, size_t *offset) {
    *offset = image->function_table_offset;
    return image->function_table_count;
}

void cf_image_drop_metadata(CfImage *image) {
    image_release_metadata(image);
}

void cf_image_free(CfImage *image) {
    if (!image) return;
    image_release_metadata(image);
    free(image);
}
