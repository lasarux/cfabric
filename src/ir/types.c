#include "cfabric_ir.h"

const StructDef cf_arm_va_list_record = {
    .size = sizeof(ArmVaList), .align = 8, .defined = 1,
};

const StructDef cf_sysv_va_list_record = {
    .size = 24, .align = 8, .defined = 1,
};

const StructDef *cf_va_list_record(void) {
    return g_cf.target_arch == ARCH_X64 ? &cf_sysv_va_list_record : &cf_arm_va_list_record;
}

static const StructDef *type_record(CType type) {
    return type.base == TY_ARM_VA_LIST ? cf_va_list_record()
                                      : &g_cf.structs[type.base - TY_STRUCT_BASE];
}

uint32_t cf_type_align(CType t) {
    if (t.is_array && t.ptr_to_arr) return cf_ptr_size();   /* T(*)[N] is a pointer */
    if (t.is_array) {
        CF_CHECK_STACK();
        CType elem = cf_array_element(t);
        return cf_type_align(elem);
    }
    if (t.ptr_depth > 0) return cf_ptr_size();
    if (t.alignment) return t.alignment;
    switch (t.base) {
    case TY_VOID: case TY_BOOL: case TY_I8: case TY_U8: return 1;
    case TY_I16:  case TY_U16: return 2;
    case TY_I32:  case TY_U32: case TY_F32: return 4;
    case TY_I64:  case TY_U64: case TY_F64: return 8;
    case TY_F128: return 16;
    default:
        if (t.base >= TY_STRUCT_BASE) {
            uint32_t sid = (uint32_t)(t.base - TY_STRUCT_BASE);
            if (sid < g_cf.struct_count || t.base == TY_ARM_VA_LIST) {
                uint32_t align = type_record(t)->align;
                if (align) return align;
            }
        }
        return 8;
    }
}

uint32_t cf_type_size(CType t) {
    if (t.is_array && t.ptr_to_arr) return cf_ptr_size();   /* T(*)[N] is a pointer */
    if (t.is_array) {
        CF_CHECK_STACK();
        CType elem = cf_array_element(t);
        /* 64-bit intermediate: `int big[0x40000000]` used to wrap to 0 in
         * uint32_t arithmetic, which then passed the data-arena check and the
         * stack-frame sizing, and the JIT'd program wrote straight past both. */
        uint64_t total = (uint64_t)t.array_len * (uint64_t)cf_type_size(elem);
        if (total > 0xFFFFFFFFu)
            cf_die(0, "type is too large (%llu bytes)", (unsigned long long)total);
        return (uint32_t)total;
    }
    if (t.ptr_depth > 0) return cf_ptr_size();
    switch (t.base) {
    case TY_VOID: return 1;
    case TY_BOOL: case TY_I8: case TY_U8: return 1;
    case TY_I16:  case TY_U16: return 2;
    case TY_I32:  case TY_U32: case TY_F32: return 4;
    case TY_I64:  case TY_U64: case TY_F64: return 8;
    case TY_F128: return 16;
    default:
        if (t.base >= TY_STRUCT_BASE) {
            uint32_t sid = (uint32_t)(t.base - TY_STRUCT_BASE);
            if (sid < g_cf.struct_count || t.base == TY_ARM_VA_LIST)
                return type_record(t)->size;
        }
        return 8;
    }
}
