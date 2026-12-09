#ifndef CF_EMBED_H
#define CF_EMBED_H

/* Interfaces between the image library (image.c) and the hooks it places in
 * the shared compiler sources. */

#include "cfabric_ir.h"

/* #include resolution (c_include.inc): candidate paths are offered in order
 * and the first one the embedder knows wins. */
uint32_t    cf_embed_include_dir_count(void);
const char *cf_embed_include_dir(uint32_t index);
const char *cf_embed_load_header(const char *path, size_t *length);

/* Compiler state, allocated for each compile (embed_runtime.c), and the
 * hooks that return what each part keeps between translation units. */
void *cf_embed_pages_alloc(size_t size);
void cf_embed_pages_free(void *pages, size_t size);
bool cf_embed_acquire_state(void);
void cf_embed_release_state(void);
void cf_embed_synth_release(void);
void cf_embed_lexer_release(void);
void cf_embed_builder_release(void);
void cf_embed_arm64_release(void);
void cf_embed_object_release(void);

/* Diagnostics: the file each line comes from.  File 0 is the source. */
uint16_t cf_embed_enter_file(const char *path);   /* returns the file left */
void     cf_embed_leave_file(uint16_t file);
uint16_t cf_embed_current_file(void);
void     cf_embed_note_token_file(uint32_t token, uint16_t file);
void     cf_embed_lexed(void);
void     cf_embed_note_eof_file(void);                /* the end of input is in the last token's file */
/* Writes "<file>:<line>: " for a diagnostic at `line` of the current file. */
void     cf_embed_format_location(char *buf, size_t size, int line);

/* Native code and relocation targets of the last emit, in the neutral form
 * the image builder consumes. */
enum CfEmbedRefKind {
    CF_EMBED_REF_ARM64_PAGE_ADD,   /* adrp + add */
    CF_EMBED_REF_ARM64_PAGE_LDST,  /* adrp + ldr/str, aux = log2 access size */
    CF_EMBED_REF_ARM64_PAGE_GOT,   /* adrp + ldr from a GOT slot */
    CF_EMBED_REF_ARM64_PAGE_ADD_PAC, /* adrp + add + paciza: a function's address */
    CF_EMBED_REF_ARM64_PAGE_GOT_PAC, /* adrp + ldr + a nop in place of the paciza */
    CF_EMBED_REF_ARM64_BRANCH26,   /* bl or b */
    CF_EMBED_REF_X64_LEA,          /* 7-byte lea reg, [rip + disp32] */
    CF_EMBED_REF_X64_GOT,          /* the lea, rewritten to mov reg, [rip + GOT slot] */
};

enum CfEmbedTargetKind {
    CF_EMBED_TARGET_CODE,          /* value = text offset */
    CF_EMBED_TARGET_CORE,          /* value = core id, its entry */
    CF_EMBED_TARGET_CORE_BODY,     /* value = core id, past its prologue */
    CF_EMBED_TARGET_STRING,        /* value = string pool offset */
    CF_EMBED_TARGET_GLOBAL,        /* value = global id, addend within it */
    CF_EMBED_TARGET_GLOBAL_OFFSET, /* value = data-arena offset (x86-64) */
    CF_EMBED_TARGET_STATIC_BSS,    /* value = static BSS offset */
    CF_EMBED_TARGET_EXTERN,        /* value = extern id */
    CF_EMBED_TARGET_ADAPTER,       /* value = adapter index (image.c) */
};

typedef struct {
    uint32_t offset;
    uint8_t  kind;
    uint8_t  aux;
    uint8_t  target_kind;
    uint32_t target;
    int64_t  addend;
} CfEmbedRef;

typedef void (*CfEmbedRefFunc)(const CfEmbedRef *ref, void *user_data);

/* Fail (cf_die) on references the image format cannot express. */
void     cf_embed_arm64_refs(CfEmbedRefFunc func, void *user_data);
uint32_t cf_embed_arm64_label_offset(uint32_t label);
void     cf_embed_x64_refs(CfEmbedRefFunc func, void *user_data);

/* Windows x86-64: how each function's prologue saved the caller's registers,
 * for its unwind data.  With a frame the prologue is push rbp; mov rbp, rsp;
 * the pushes of `saved`, which then lie just below rbp; and the allocation,
 * which ends at prologue_end.  Without one it is the pushes alone. */
typedef struct {
    uint32_t start, end, prologue_end;  /* text offsets */
    bool     frame;
    uint8_t  saved_count;
    uint8_t  saved[7];                  /* register numbers, in push order */
    uint32_t saved_end[7];              /* text offset after each push */
} CfEmbedX64Frame;

void     cf_embed_x64_frames_reset(void);
void     cf_embed_x64_frame(const CfEmbedX64Frame *frame);

/* Windows arm64: each function's extent and the end of its prolog, whose
 * instructions the image builder turns into unwind codes. */
void     cf_embed_arm64_frames_reset(void);
void     cf_embed_arm64_frame(uint32_t start, uint32_t prolog_end, uint32_t end);

/* Call adapters the C frontend asked for (c_abi.inc, abi.h). */
void     cf_embed_abi_reset(void);
uint32_t cf_embed_abi_call_count(void);

#endif
