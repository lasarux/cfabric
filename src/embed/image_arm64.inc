/* Embedded build: hand the ARM64 object relocations to the image builder.
 * Included by bitstream_arm64.c. */
#include "embed/embed.h"

static void embed_arm64_global_target(CfEmbedRef *ref, uint32_t id) {
    uint32_t def_id = cf_global_definition(id);
    const GlobalVar *var = &g_cf.globals[def_id];
    if (var->thread_local) cf_die(0, "thread-local storage is not supported ('%s')", var->name);
    if (var->in_static_bss) {
        ref->target_kind = CF_EMBED_TARGET_STATIC_BSS;
        ref->target = var->static_bss_off;
    } else {
        ref->target_kind = CF_EMBED_TARGET_GLOBAL;
        ref->target = def_id;
    }
}

void cf_embed_arm64_refs(CfEmbedRefFunc func, void *user_data) {
    for (uint32_t i = 0; i < s_reloc_count; i++) {
        const ArmReloc *reloc = &s_relocs[i];
        CfEmbedRef ref = { .offset = reloc->offset, .kind = CF_EMBED_REF_ARM64_PAGE_ADD };
        switch (reloc->kind) {
        case RELOC_CALL:
        case RELOC_TAIL:
            ref.kind = CF_EMBED_REF_ARM64_BRANCH26;
            ref.target_kind = reloc->kind == RELOC_TAIL ? CF_EMBED_TARGET_CORE_BODY
                                                        : CF_EMBED_TARGET_CORE;
            ref.target = reloc->target;
            break;
        case RELOC_CALL_EXTERN:
            ref.kind = CF_EMBED_REF_ARM64_BRANCH26;
            ref.target_kind = CF_EMBED_TARGET_EXTERN;
            ref.target = reloc->target;
            break;
        case RELOC_EXTERN:
            ref.kind = CF_EMBED_REF_ARM64_PAGE_GOT;
            ref.target_kind = CF_EMBED_TARGET_EXTERN;
            ref.target = reloc->target;
            ref.aux = reloc->reg;
            break;
        case RELOC_CORE:
        case RELOC_PUBLIC_CORE:
            if (reloc->reg & ARM_RELOC_PAC) ref.kind = CF_EMBED_REF_ARM64_PAGE_ADD_PAC;
            ref.target_kind = CF_EMBED_TARGET_CORE;
            ref.target = reloc->target;
            ref.aux = reloc->reg & 31u;
            break;
        case RELOC_LABEL:
            ref.target_kind = CF_EMBED_TARGET_CODE;
            ref.target = s_lbl_off[reloc->target];
            ref.aux = reloc->reg;
            break;
        case RELOC_STRING:
            ref.target_kind = CF_EMBED_TARGET_STRING;
            ref.target = reloc->target;
            ref.aux = reloc->reg;
            break;
        case RELOC_GLOBAL:
            embed_arm64_global_target(&ref, reloc->target);
            ref.aux = reloc->reg;
            break;
        case RELOC_GLOBAL_LDST:
            ref.kind = CF_EMBED_REF_ARM64_PAGE_LDST;
            ref.aux = reloc->reg & 3u;
            embed_arm64_global_target(&ref, reloc->target);
            break;
        case RELOC_TLS:
        case RELOC_EXTERN_TLS:
            cf_die(0, "thread-local storage is not supported");
            break;
        default:
            cf_die(0, "unsupported ARM64 relocation kind %u", (unsigned)reloc->kind);
            break;
        }
        func(&ref, user_data);
    }
}

uint32_t cf_embed_arm64_label_offset(uint32_t label) {
    return label < MAX_LABELS ? s_lbl_off[label] : 0u;
}

/* Returns the heap memory the backend keeps between translation units. */
void cf_embed_arm64_release(void) {
    free(s_fixups);
    s_fixups = NULL;
    s_fix_capacity = 0;
    s_fix_cnt = 0;
    if (s_relocs != s_static_relocs) free(s_relocs);
    s_relocs = s_static_relocs;
    s_reloc_capacity = ARM_STATIC_RELOCS;
    s_reloc_count = 0;
}
