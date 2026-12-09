/* ============================================================================
 * CFabric — Embeddable C-ABI Micro-JIT Library Interface (libcfabric)
 * Works natively on both ARM64 and x86-64 hosts with zero wrapper overhead.
 * ============================================================================ */
#include "cfabric.h"
#include "cfabric_ir.h"
#include "frontend/frontend.h"

#include <string.h>

static int compile_jit(const char *source, CfLanguage language, uint32_t flags) {
    if (!source) {
        strcpy(g_cf.last_err, "cfabric: NULL source string");
        return -1;
    }
    g_cf.last_err[0] = '\0';
    g_cf.lib_mode    = 1;
    g_cf.cli_flags   = flags;
    g_cf.target_arch = HOST_ARCH;
    g_cf.target_os   = HOST_OS;
    g_cf.jit_unit_data = NULL;

    if (cf_fabric_init() != 0) {
        strcpy(g_cf.last_err, "cfabric: failed to initialize JIT fabric");
        return -1;
    }

    if (setjmp(g_cf.err_jmpbuf) != 0) {
        cf_discard_jit_unit_data();
        return -1;
    }

    /* Advance jit_buf cursor so previously compiled function pointers stay live */
    size_t slab_size = g_cf.jit_slab_size ? g_cf.jit_slab_size : JIT_BUF_SIZE;
    size_t used = (size_t)(g_cf.jit_slab_cur - g_cf.jit_slab_base);
    if (used + 65536 >= slab_size) {
        strcpy(g_cf.last_err, "cfabric: JIT slab exhausted");
        return -1;
    }
    g_cf.jit_buf = g_cf.jit_slab_cur;

    cf_frontend_compile(language, source, NULL);

    /* Advance slab cursor (16-byte aligned) */
    uint32_t adv = (g_cf.jit_len + 15u) & ~15u;
    g_cf.jit_slab_cur = g_cf.jit_buf + adv;

    /* Run global initializer core if present */
    if (g_cf.init_core_id >= 0) {
        void (*init_fn)(void) = (void (*)(void))(void *)(g_cf.jit_buf + g_cf.cores[g_cf.init_core_id].jit_offset);
        init_fn();
    }

    return 0;
}

int cf_compile(const char *c_src) {
    return compile_jit(c_src, CF_LANG_C, 0);
}

int cf_compile_fab(const char *fab_src) {
    return compile_jit(fab_src, CF_LANG_FAB, 0);
}

int cf_compile_typed_forth(const char *source) {
    return compile_jit(source, CF_LANG_TYPED_FORTH, 0);
}

int cf_compile_typed_forth_unsafe(const char *source) {
    int result = compile_jit(source, CF_LANG_TYPED_FORTH, CLI_TFORTH_UNSAFE);
    g_cf.cli_flags &= ~CLI_TFORTH_UNSAFE;
    return result;
}

int cf_compile_ts(const char *ts_src) {
    return compile_jit(ts_src, CF_LANG_TS, 0);
}

int cf_compile_vala(const char *vala_src) {
    return cf_compile_vala_with_profile(vala_src, CF_VALA_PROFILE_GOBJECT);
}

int cf_compile_vala_with_profile(const char *vala_src, CfValaProfile profile) {
    if (profile != CF_VALA_PROFILE_GOBJECT && profile != CF_VALA_PROFILE_POSIX) {
        strcpy(g_cf.last_err, "cfabric: invalid Vala profile");
        return -1;
    }
#if CF_FRONTEND_VALA
    CfValaProfile old = g_cf.vala_profile;
    g_cf.vala_profile = profile;
    int result = compile_jit(vala_src, CF_LANG_VALA, 0);
    g_cf.vala_profile = old;
    return result;
#else
    return compile_jit(vala_src, CF_LANG_VALA, 0);
#endif
}

void *cf_get_fn(const char *name) {
    if (!name || !g_cf.jit_buf) return NULL;
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (core->is_defined && !core->private_abi && strcmp(core->name, name) == 0)
            return (void *)(g_cf.jit_buf + core->jit_offset);
    }
    return NULL;
}

int cf_add_symbol(const char *name, void *addr) {
    if (!name || !addr || strlen(name) >= CF_IDENT_SIZE) return -1;
    for (uint32_t i = 0; i < g_cf.user_sym_count; i++) {
        if (strcmp(g_cf.user_syms[i].name, name) == 0) {
            g_cf.user_syms[i].addr = addr;
            return 0;
        }
    }
    if (g_cf.user_sym_count >= MAX_USER_SYMS) return -1;
    strcpy(g_cf.user_syms[g_cf.user_sym_count].name, name);
    g_cf.user_syms[g_cf.user_sym_count].addr = addr;
    g_cf.user_sym_count++;
    return 0;
}

/* Text buffers are static by default. Opt into heap growth before the first
 * cf_compile()/cf_link_files() call for sources or headers beyond those limits. */
void cf_set_buffer_growth(int enabled) {
    g_cf.allow_buffer_growth = enabled ? true : false;
}

void cf_set_parallel_threads(int n) { cf_set_par_threads(n); }

int64_t cf_compile_ns(void) { return g_cf.compile_ns; }
int64_t cf_code_bytes(void) { return (int64_t)g_cf.jit_len; }
const char *cf_last_error(void) { return g_cf.last_err; }

void cf_reset_globals(void) {
    if (g_cf.jit_unit_data) {
        for (uint32_t i = 0; i < g_cf.global_count; i++) {
            const GlobalVar *global = &g_cf.globals[i];
            if (!global->runtime_state)
                memset(g_cf.jit_unit_data + global->data_off, 0, global->byte_size);
        }
        return;
    }
    if (g_cf.data_arena && g_cf.data_used > 0) {
        memset(g_cf.data_arena, 0, g_cf.data_used);
    }
}

void *cf_data_arena_ptr(void) { return g_cf.jit_unit_data ? g_cf.jit_unit_data : g_cf.data_arena; }
uint32_t cf_data_size(void) { return g_cf.data_used; }

uint32_t cf_global_offset(const char *name) {
    if (!name) return 0xFFFFFFFFu;
    for (uint32_t i = 0; i < g_cf.global_count; i++)
        if (strcmp(g_cf.globals[i].name, name) == 0)
            return g_cf.globals[i].data_off;
    return 0xFFFFFFFFu;
}
