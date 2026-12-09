#ifndef CF_EMBED_ABI_H
#define CF_EMBED_ABI_H

/* Platform calling-convention adapters for aggregates (abi.c).
 *
 * Inside an image, cfabric passes a struct or union argument as the address
 * of the caller's object and returns one as the address of the callee's
 * frame copy, which the caller copies right away.  Code outside the image
 * follows AAPCS64 (with the Apple variations) or the SysV x86-64 ABI, so
 * every call that may cross the image boundary with an aggregate in its
 * signature goes through an adapter:
 *   call adapter   called with cfabric's convention, makes a native call
 *   entry adapter  called natively, calls the function with cfabric's
 *                  convention; the address of such a function is that of its
 *                  entry adapter
 * Adapters are generated machine code placed in the image text. */

#include "cfabric_ir.h"
#include "embed/embed.h"

typedef struct {
    CType        ret;
    const CType *params;
    uint8_t      count;
    uint8_t      fixed;       /* params[fixed..count) are variadic arguments */
    bool         variadic;    /* the callee is variadic, even if fixed == count */
} CfAbiSig;

/* A struct or union that crosses the boundary by value (va_list is not one). */
bool cf_abi_is_aggregate(CType type);
bool cf_abi_sig_has_aggregate(const CfAbiSig *sig);

/* Fails (cf_die) on signatures the adapters cannot express. */
void cf_abi_validate(const CfAbiSig *sig, int line, const char *what);

enum CfAbiTarget {
    CF_ABI_TARGET_IMPORT,     /* GOT slot of import `target` */
    CF_ABI_TARGET_CORE,       /* function `target` of this image */
    CF_ABI_TARGET_INDIRECT,   /* address passed as an extra, last argument */
};

typedef struct {
    uint8_t       *code;
    uint32_t       size, capacity;
    uint32_t       text_offset;   /* text offset of code[0] */
    CfEmbedRefFunc ref;           /* references, at text offsets */
    void          *ref_data;
    uint32_t       prologue_end;  /* text offset: the end of the last adapter's prologue */
} CfAbiEmitter;

/* Both return the text offset of the adapter. */
uint32_t cf_abi_emit_call_adapter(CfAbiEmitter *e, const CfAbiSig *sig, enum CfAbiTarget kind, uint32_t target);
uint32_t cf_abi_emit_entry_adapter(CfAbiEmitter *e, const CfAbiSig *sig, uint32_t core);

/* The call adapters the C frontend asked for (c_abi.inc).  Each is called
 * through a synthetic extern, whose id this returns. */
uint32_t cf_embed_abi_call(uint32_t index, CfAbiSig *sig, uint8_t *target_kind, uint32_t *target);

/* va_arg (ap, T) for an aggregate T: where the bytes of T are. */
typedef struct {
    uint8_t  kind;            /* CF_ABI_VA_* */
    uint8_t  count;           /* register pieces */
    uint8_t  gprs, fprs;      /* registers the pieces take */
    uint8_t  piece_fpr[4];    /* per piece: 1 if in the FP/SIMD save area */
    uint8_t  piece_size[4];
    uint8_t  piece_off[4];    /* per piece: offset within T */
    uint32_t size;            /* bytes of T */
    uint32_t stack_size;      /* bytes taken from the stack area */
    uint32_t stack_align;
} CfAbiVaLayout;

enum {
    CF_ABI_VA_STACK,          /* the bytes, in the stack area */
    CF_ABI_VA_REF,            /* a pointer to the bytes, in an integer slot */
    CF_ABI_VA_REGS,           /* register pieces, or the stack area if they do not all fit */
};

void cf_abi_va_layout(CType type, CfAbiVaLayout *layout);

#endif
