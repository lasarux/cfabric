/* Embedded build: hand the x86-64 object references to the image builder.
 * Included by object.c. */
#include "embed/embed.h"

void cf_embed_x64_refs(CfEmbedRefFunc func, void *user_data) {
    for (size_t i = 0; i < s_ref_count; i++) {
        const ObjectRef *object_ref = &s_refs[i];
        CfEmbedRef ref = { .offset = object_ref->offset, .kind = CF_EMBED_REF_X64_LEA,
                           .aux = (uint8_t)object_ref->reg };
        switch (object_ref->kind) {
        case CF_OBJ_CORE:
            ref.target_kind = CF_EMBED_TARGET_CORE;
            ref.target = object_ref->target;
            break;
        case CF_OBJ_GLOBAL:
            ref.target_kind = CF_EMBED_TARGET_GLOBAL_OFFSET;
            ref.target = object_ref->target;
            break;
        case CF_OBJ_STRING:
            ref.target_kind = CF_EMBED_TARGET_STRING;
            ref.target = object_ref->target;
            break;
        case CF_OBJ_EXTERN:
            ref.kind = CF_EMBED_REF_X64_GOT;
            ref.target_kind = CF_EMBED_TARGET_EXTERN;
            ref.target = object_ref->target;
            break;
        case CF_OBJ_TLS_GLOBAL:
        case CF_OBJ_TLS_EXTERN:
            cf_die(0, "thread-local storage is not supported");
            break;
        }
        func(&ref, user_data);
    }
}

/* Returns the heap memory object.c keeps between translation units. */
void cf_embed_object_release(void) {
    free(s_refs);
    s_refs = NULL;
    s_ref_count = s_ref_capacity = 0;
}
