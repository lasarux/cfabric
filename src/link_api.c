/* ============================================================================
 * CFabric — Separate compilation as a library call
 *
 * `cfabric --link a.c b.c ...` has always existed in the CLI; this is the same
 * machinery exposed to embedders (src/api.c) so a native host can compile a
 * multi-TU program and call into it.  Each TU is compiled independently, its
 * code and data are appended to the JIT slab / arena, non-static symbols are
 * published, and the recorded reference fixups are patched once every TU has
 * been seen.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "frontend/frontend.h"
#include "util.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int      s_main_off  = -1;
static uint32_t s_link_code;
static uint32_t s_link_data;
static uint32_t s_link_relocs;
static int      s_parallel_linked;
static uint32_t s_parallel_code_used;
static uint32_t s_parallel_data_used;

/* One TU's contribution to the link, in absolute slab / arena offsets. */
typedef struct {
    uint32_t code_end;   /* end of this TU's emitted code */
    uint32_t data_end;   /* end of this TU's data (globals + string literals) */
    int32_t  main_off;   /* absolute offset of main() in this TU, or -1 */
    int32_t  init_off;   /* absolute offset of the global-init core, or -1 */
} TuLanded;

static void link_add_define(const char *def) {
    if (g_cf.cli_def_count >= 64 || !def) return;
    uint32_t idx = g_cf.cli_def_count++;
    const char *eq = strchr(def, '=');
    if (eq) {
        size_t nl = (size_t)(eq - def);
        if (nl >= sizeof(g_cf.cli_defs_name[idx])) nl = sizeof(g_cf.cli_defs_name[idx]) - 1;
        memcpy(g_cf.cli_defs_name[idx], def, nl);
        g_cf.cli_defs_name[idx][nl] = '\0';
        strncpy(g_cf.cli_defs_val[idx], eq + 1, sizeof(g_cf.cli_defs_val[idx]) - 1);
        g_cf.cli_defs_val[idx][sizeof(g_cf.cli_defs_val[idx]) - 1] = '\0';
    } else {
        strncpy(g_cf.cli_defs_name[idx], def, sizeof(g_cf.cli_defs_name[idx]) - 1);
        g_cf.cli_defs_name[idx][sizeof(g_cf.cli_defs_name[idx]) - 1] = '\0';
        strcpy(g_cf.cli_defs_val[idx], "1");
    }
}

/* Compile one translation unit at a caller-chosen code and data base.  This is
 * the whole per-TU step of both link paths: read, compile, dump the optional
 * netlist, publish externally visible symbols into the current link table, copy
 * the TU's string literals into the data arena, and report where everything
 * ended.  On failure g_cf.last_err (or the printed diagnostic) explains why. */
static int link_compile_tu(CfLanguage language, const char *path, uint32_t code_base,
                           uint32_t data_base, TuLanded *out, int dump_netlist,
                           const char *const *vala_paths, int vala_count) {
    out->main_off = -1;
    out->init_off = -1;

    g_cf.jit_base_off = code_base;
    g_cf.data_base    = data_base;

#if CF_FRONTEND_VALA
    if (vala_count > 1) {
        vala_compile_files(vala_paths, vala_count);
    } else
#else
    (void)vala_paths;
    (void)vala_count;
#endif
    {
        CfLanguage selected = language == CF_LANG_AUTO ? cf_frontend_detect(path) : language;
        const char *source = selected == CF_LANG_V ? NULL : cf_load_source(path);
        if (!source && selected != CF_LANG_V) return -1;
        cf_frontend_compile(selected, source, path);
    }
    if (cf_function_gc_discovering()) return 0;

    /* Optional per-TU netlist dump for tools/netlist_graph.py.  Append, so one
     * file accumulates every TU behind a banner that names it; the caller is
     * responsible for starting from an empty file.  Parallel links skip this
     * (the parent falls back to the sequential path when it is requested). */
    if (dump_netlist) {
        const char *nl = getenv("CF_LINK_NETLIST");
        if (nl && nl[0]) {
            FILE *nf = fopen(nl, "a");
            if (nf) {
                cf_netlist_dump(nf, path);
                fclose(nf);
            }
        }
    }

    /* Publish this TU's externally visible symbols.  `static` functions and
     * objects are invisible to other TUs, so they must not enter the table
     * (Doom has many file-local helpers with identical names). */
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *co = &g_cf.cores[c];
        if (co->is_defined && !co->is_static)
            cf_link_add_sym(co->name, 1, co->jit_offset, co->body_offset);
    }
    for (uint32_t gi = 0; gi < g_cf.global_count; gi++) {
        GlobalVar *gv = &g_cf.globals[gi];
        if (gv->is_static || strncmp(gv->name, "__sl_", 5) == 0) continue;
        cf_link_add_sym(gv->name, 0, g_cf.data_base + gv->data_off, 0);
    }
    if (g_cf.main_core_id >= 0)
        out->main_off = (int32_t)g_cf.cores[g_cf.main_core_id].jit_offset;
    if (g_cf.init_core_id >= 0)
        out->init_off = (int32_t)g_cf.cores[g_cf.init_core_id].jit_offset;

    /* Strings go into the arena after this TU's globals: the compiler's
     * str_pool is reset for the next TU, so they cannot stay there. */
    uint32_t str_off = (g_cf.data_used + 15u) & ~15u;
    uint32_t tu_end  = str_off + g_cf.str_used;
    if ((uint64_t)g_cf.data_base + tu_end >= DATA_ARENA_SIZE) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                 "cfabric: link: data arena overflow (%u bytes)", (unsigned)tu_end);
        return -1;
    }
    if (g_cf.str_used > 0) {
        memcpy(g_cf.data_arena + g_cf.data_base + str_off, g_cf.str_pool, g_cf.str_used);
    }

    out->code_end = g_cf.jit_len;
    out->data_end = g_cf.data_base + ((tu_end + 15u) & ~15u);
    return 0;
}

/* --- Parallel link: one forked worker per batch of TUs --------------------
 *
 * Each worker compiles its TUs into fixed per-TU slices of a MAP_SHARED slab
 * and data arena, so the addresses baked into its code (JIT slab base + code
 * offset, arena base + data offset) are already valid in the parent's address
 * space.  The worker's link table is published into a per-TU shared slot; the
 * parent imports those in command-line order and then runs the ordinary
 * finalizer, so cross-TU references, dlsym fallback and init-core ordering are
 * exactly the sequential ones.
 *
 * Anything unexpected (slice overflow, table overflow, a fork/wait failure or a
 * worker that exits non-zero) makes the parent discard the attempt and recompile
 * the whole link sequentially.  That keeps the rare failure mode simple: the
 * sequential run prints the real diagnostic.  Workers redirect stdout/stderr to
 * /dev/null for the same reason.
 */
#define CF_PAR_MAX_SYMS    512
#define CF_PAR_MAX_RELOCS  512
#define CF_PAR_NAME        64
#define CF_PAR_MAX_WORKERS 32

/* Publish the slot fields before the state word.  waitpid() is the real
 * synchronisation point (the parent reads only after the worker has exited);
 * this only stops the compiler from reordering the stores, and is compiled out
 * when CFabric builds itself. */
static inline void par_store_barrier(void) {
#if defined(__clang__) || defined(__GNUC__)
    __asm__ __volatile__("" ::: "memory");
#endif
}

typedef struct {
    char     name[CF_PAR_NAME];
    uint32_t value;
    uint32_t body_value;
    uint8_t  is_code;
    uint8_t  pad[3];
} CfParSym;

typedef struct {
    uint32_t patch_off;
    char     name[CF_PAR_NAME];
} CfParReloc;

typedef struct {
    uint32_t   state;       /* 0 = not written, 1 = ok, 2 = capacity overflow */
    uint32_t   code_end;
    uint32_t   data_end;
    int32_t    main_off;
    int32_t    init_off;
    uint32_t   sym_count;
    uint32_t   reloc_count;
    uint32_t   libraries;
    CfParSym   syms[CF_PAR_MAX_SYMS];
    CfParReloc relocs[CF_PAR_MAX_RELOCS];
} CfParTu;

static int link_parallel_available(int n) {
    if (n < 2 || n > 512) return 0;
    if (g_cf.target_os == CF_OS_WINDOWS) return 0; /* serial image build */
    if (cf_link_plan_jobs() <= 1) return 0;
    if (!cf_link_slab_shared()) return 0;         /* slab already mapped privately */
    if ((uint64_t)n * CF_LINK_CODE_SLICE + (1u << 20) > g_cf.jit_slab_size) return 0;
    if ((uint64_t)n * CF_LINK_DATA_SLICE + (1u << 20) > DATA_ARENA_SIZE) return 0;
    const char *nl = getenv("CF_LINK_NETLIST");
    if (nl && nl[0]) return 0;                     /* append-only dump: serial */
    /* --netlist dumps g_cf, which only the sequential path leaves populated. */
    if (g_cf.cli_flags & CLI_DUMP_NETLIST) return 0;
    return 1;
}

static void link_child_run(CfLanguage language, const char *const *paths, int n, int w, int workers,
                           CfParTu *slots) {
    /* A failed worker is re-run sequentially by the parent, which prints the
     * real diagnostic; the first attempt's noise would only confuse. */
    int trace = getenv("CF_LINK_TRACE") != NULL;
    if (!trace) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
    }
    int64_t tw0 = cf_now_ns();

    cf_link_begin();
    g_cf.jit_len = 0;

    for (int i = w; i < n; i += workers) {
        if (g_cf.cli_flags & CLI_GC_FUNCTIONS) cf_function_gc_unit(i);
        CfParTu *slot = &slots[i];
        uint32_t code_base = (uint32_t)i * CF_LINK_CODE_SLICE;
        uint32_t data_base = (uint32_t)i * CF_LINK_DATA_SLICE;
        uint32_t sym0  = cf_link_sym_count();
        uint32_t rel0  = cf_link_reloc_count();
        int64_t  tu0   = trace ? cf_now_ns() : 0;
        TuLanded landed;

        /* Emit with the full slab as the bound so an oversized TU is detected
         * rather than killing the worker mid-instruction; the attempt is
         * discarded if it crossed its slice.  g_cf.jit_slab_size is the mapped
         * size inherited from the parent. */
        if (link_compile_tu(language, paths[i], code_base, data_base, &landed, 0, NULL, 0) != 0) _exit(1);

        uint32_t syms  = cf_link_sym_count()    - sym0;
        uint32_t rels  = cf_link_reloc_count()  - rel0;
        int overflow = landed.code_end > code_base + CF_LINK_CODE_SLICE ||
                       landed.data_end > data_base + CF_LINK_DATA_SLICE ||
                       syms > CF_PAR_MAX_SYMS || rels > CF_PAR_MAX_RELOCS;
        if (overflow) {
            if (trace)
                fprintf(stderr, "[w%d] tu %d overflow: code %u/%u data %u/%u syms %u relocs %u\n",
                        w, i, landed.code_end - code_base, CF_LINK_CODE_SLICE,
                        landed.data_end - data_base, CF_LINK_DATA_SLICE,
                        syms, rels);
            slot->state = 2;
            break;   /* the parent falls back; no point compiling the rest */
        }

        slot->code_end = landed.code_end;
        slot->data_end = landed.data_end;
        slot->main_off = landed.main_off;
        slot->init_off = landed.init_off;
        slot->sym_count = syms;
        slot->reloc_count = rels;
        slot->libraries = g_cf.required_libraries;
        for (uint32_t k = 0; k < syms; k++) {
            int is_code = 0;
            cf_link_sym_get(sym0 + k, slot->syms[k].name, CF_PAR_NAME,
                            &is_code, &slot->syms[k].value, &slot->syms[k].body_value);
            slot->syms[k].is_code = (uint8_t)is_code;
        }
        for (uint32_t k = 0; k < rels; k++) {
            cf_link_reloc_get(rel0 + k, &slot->relocs[k].patch_off,
                              slot->relocs[k].name, CF_PAR_NAME);
        }
        par_store_barrier();
        slot->state = 1;
        if (trace) fprintf(stderr, "[w%d] tu %d %.3f ms\n", w, i, (double)(cf_now_ns() - tu0)/1e6);
    }
    if (trace) fprintf(stderr, "[w%d] done %.3f ms\n", w, (double)(cf_now_ns() - tw0)/1e6);
    _exit(0);
}

/* Returns 0 when every TU was compiled and imported, -1 to fall back. */
static int link_compile_parallel(CfLanguage language, const char *const *paths, int n, int trace,
                                 uint32_t *libraries) {
    int64_t t0 = cf_now_ns();
    size_t bytes = (size_t)n * sizeof(CfParTu);
    CfParTu *slots = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                          MAP_SHARED | MAP_ANON, -1, 0);
    if (slots == MAP_FAILED) return -1;
    memset(slots, 0, bytes);

    /* Never spend a fork on a single small TU: with fewer than two TUs per
     * worker the fork cost exceeds the work being parallelised. */
    int workers = cf_link_plan_jobs();
    if (workers > n) workers = n;
    if (workers > (n + 1) / 2) workers = (n + 1) / 2;
    if (workers > CF_PAR_MAX_WORKERS) workers = CF_PAR_MAX_WORKERS;
    if (workers < 2) { munmap(slots, bytes); return -1; }

    pid_t pids[CF_PAR_MAX_WORKERS];
    int forked = 0;
    int64_t tf0 = cf_now_ns();
    for (int w = 0; w < workers; w++) {
        pid_t pid = fork();
        if (pid == 0) {
            link_child_run(language, paths, n, w, workers, slots);
            _exit(1);   /* not reached */
        }
        if (pid < 0) break;   /* fewer workers is fine; wait for the rest */
        pids[forked++] = pid;
    }

    int64_t tf1 = cf_now_ns();
    int ok = (forked > 0);
    for (int w = 0; w < forked; w++)
        if (!cf_wait_child(pids[w])) ok = 0;

    uint32_t code_end = 0, data_end = 0;
    uint32_t code_used = 0, data_used = 0;
    int32_t  main_off = -1;
    if (ok) {
        for (int i = 0; i < n; i++) {
            if (slots[i].state != 1) { ok = 0; break; }
            if (slots[i].code_end > code_end) code_end = slots[i].code_end;
            if (slots[i].data_end > data_end) data_end = slots[i].data_end;
            code_used += slots[i].code_end - (uint32_t)i * CF_LINK_CODE_SLICE;
            data_used += slots[i].data_end - (uint32_t)i * CF_LINK_DATA_SLICE;
            if (slots[i].main_off >= 0) main_off = slots[i].main_off;
        }
    }

    /* Import in TU order, exactly as the sequential loop would have. */
    if (ok) {
        for (int i = 0; i < n; i++) {
            const CfParTu *slot = &slots[i];
            *libraries |= slot->libraries;
            for (uint32_t k = 0; k < slot->sym_count; k++) {
                cf_link_add_sym(slot->syms[k].name, slot->syms[k].is_code,
                                slot->syms[k].value, slot->syms[k].body_value);
            }
            for (uint32_t k = 0; k < slot->reloc_count; k++) {
                cf_link_record_reloc(slot->relocs[k].patch_off, slot->relocs[k].name);
            }
            if (slot->init_off >= 0) cf_link_note_init((uint32_t)slot->init_off);
        }
        g_cf.jit_len = code_end;
        cf_link_set_data_end(data_end);
        s_main_off = main_off;
        s_parallel_linked    = 1;
        s_parallel_code_used = code_used;
        s_parallel_data_used = data_used;
    }

    if (trace) {
        fprintf(stderr, "[par] fork %.3f ms, wait %.3f ms\n",
                (double)(tf1 - tf0) / 1e6, (double)(cf_now_ns() - tf1) / 1e6);
        fprintf(stderr, "[par] %s %d TUs / %d workers in %.3f ms\n",
                ok ? "linked" : "fallback", n, forked,
                (double)(cf_now_ns() - t0) / 1e6);
    }
    munmap(slots, bytes);
    return ok ? 0 : -1;
}

static bool is_vala_path(CfLanguage language, const char *path) {
    return (language == CF_LANG_AUTO ? cf_frontend_detect(path) : language) == CF_LANG_VALA;
}

/* Compile and link `n` translation units.  `inc_dirs` are searched for
 * #include "..." after the including file's own directory; `defs` are
 * preprocessor defines ("NAME" or "NAME=VALUE").  Returns 0 on success, -1 on
 * error (cf_last_error() has the diagnostic).  `emit_only` stops after linking
 * -- useful to validate a program without running its initializer cores. */
int cf_link_sources(CfLanguage language, const char *const *paths, int n,
                    const char *const *inc_dirs, int n_inc,
                    const char *const *defs, int n_defs, int emit_only) {
    g_cf.last_err[0] = '\0';
    g_cf.lib_mode  = 1;
    /* The pipeline must not inherit CLI modes (--bare-metal/--verilog); the
     * caller's flags are restored on the way out so `--stats` etc. still work. */
    uint32_t saved_cli_flags = g_cf.cli_flags;
    g_cf.cli_flags &= CLI_GC_FUNCTIONS | CLI_TFORTH_UNSAFE | CLI_TFORTH_DIRECT;
    if (g_cf.target_os != CF_OS_WINDOWS) {
        g_cf.target_arch = HOST_ARCH;
        g_cf.target_os   = HOST_OS;
    }

    if (HOST_ARCH != ARCH_ARM64 && HOST_ARCH != ARCH_X64 && HOST_ARCH != ARCH_RV64) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                 "cfabric: linking requires an ARM64, x86-64 or RV64 host");
        g_cf.cli_flags = saved_cli_flags;
        return -1;
    }
    if (cf_fabric_init() != 0) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                 "cfabric: failed to initialize JIT fabric");
        g_cf.cli_flags = saved_cli_flags;
        return -1;
    }
    int vala_count = 0, first_vala = -1;
    for (int i = 0; i < n; i++) {
        if (!is_vala_path(language, paths[i])) continue;
        if (!vala_count++) first_vala = i;
    }
    const char **vala_paths = NULL;
    if (vala_count > 1) {
        vala_paths = malloc((size_t)vala_count * sizeof(*vala_paths));
        if (!vala_paths) {
            snprintf(g_cf.last_err, sizeof(g_cf.last_err), "cfabric: cannot allocate Vala linker inputs");
            g_cf.cli_flags = saved_cli_flags;
            return -1;
        }
        int j = 0;
        for (int i = first_vala; i < n; i++)
            if (is_vala_path(language, paths[i])) vala_paths[j++] = paths[i];
    }
    if (setjmp(g_cf.err_jmpbuf) != 0) {
#if CF_FRONTEND_VALA
        if (vala_paths) vala_clear_inputs();
#endif
        free(vala_paths);
        cf_function_gc_end();
        cf_link_end();   /* cf_die unwinds here from anywhere below */
        g_cf.cli_flags = saved_cli_flags;
        return -1;
    }

    if (inc_dirs != (const char *const *)g_cf.inc_dirs) {
        while (g_cf.inc_dir_count) free(g_cf.inc_dirs[--g_cf.inc_dir_count]);
        for (int i = 0; inc_dirs && i < n_inc && inc_dirs[i]; i++) cf_add_include_dir(inc_dirs[i]);
    }
    g_cf.cli_def_count = 0;
    for (int i = 0; i < n_defs; i++) link_add_define(defs[i]);

    cf_link_begin();
    g_cf.jit_len  = 0;
    s_main_off    = -1;
    s_link_code   = 0;
    s_link_data   = 0;
    s_link_relocs = 0;

    int trace_tu = getenv("CF_LINK_TRACE") != NULL;
    uint32_t libraries = 0;

    bool gc = (g_cf.cli_flags & CLI_GC_FUNCTIONS) != 0;
    if (gc) {
        cf_function_gc_begin(n);
        for (int i = 0; i < n; i++) {
            if (vala_count > 1 && i != first_vala && is_vala_path(language, paths[i])) continue;
            cf_function_gc_unit(i);
            TuLanded unused;
            if (link_compile_tu(language, paths[i], 0, 0, &unused, 0,
                                vala_paths, i == first_vala ? vala_count : 0) != 0) {
                cf_function_gc_end();
                free(vala_paths);
                cf_link_end();
                g_cf.cli_flags = saved_cli_flags;
                return -1;
            }
        }
        cf_function_gc_solve();
        g_cf.jit_len = 0;
    }

    s_parallel_linked = 0;
    int parallel = vala_count <= 1 && link_parallel_available(n);
    if (parallel && link_compile_parallel(language, paths, n, trace_tu, &libraries) == 0) {
        /* Every TU was compiled by a worker and imported in order. */
    } else {
        if (parallel) {
            /* Discard the attempt and recompile from scratch: workers may have
             * written slices of the slab, and the first failure's diagnostic was
             * suppressed.  A fresh cf_link_begin() clears the symbol table. */
            cf_link_begin();
            g_cf.jit_len = 0;
            cf_link_set_data_end(0);
            s_main_off = -1;
        }
        for (int i = 0; i < n; i++) {
            if (vala_count > 1 && i != first_vala && is_vala_path(language, paths[i])) continue;
            if (gc) cf_function_gc_unit(i);
            int64_t tu_t0 = trace_tu ? cf_now_ns() : 0;
            TuLanded landed;
            uint32_t code_base = g_cf.jit_len;
            uint32_t data_base = cf_link_data_end();

            if (link_compile_tu(language, paths[i], code_base, data_base, &landed, 1,
                                vala_paths, i == first_vala ? vala_count : 0) != 0) {
                cf_function_gc_end();
                free(vala_paths);
                cf_link_end();
                g_cf.cli_flags = saved_cli_flags;
                return -1;
            }
            libraries |= g_cf.required_libraries;
            if (landed.main_off >= 0) s_main_off = landed.main_off;
            if (landed.init_off >= 0) cf_link_note_init((uint32_t)landed.init_off);
            cf_link_set_data_end(landed.data_end);

            if (trace_tu) {
                fprintf(stderr, "[tu] %8.3f ms %8u B  %s\n",
                        (double)(cf_now_ns() - tu_t0) / 1e6,
                        (unsigned)(landed.code_end - code_base), paths[i]);
            }
        }
    }

    cf_function_gc_end();
    cf_load_runtime_libraries(libraries, 0);
    if (cf_link_finalize() > 0) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err),
                 "cfabric: link: unresolved symbols (see stderr)");
        free(vala_paths);
        cf_link_end();
        g_cf.cli_flags = saved_cli_flags;
        return -1;
    }

    cf_fabric_exec_enable();
    cf_fabric_flush_icache(g_cf.jit_buf, g_cf.jit_len);

    /* A parallel link reports the bytes each TU actually emitted, not the
     * slice-end addresses (the slices leave gaps on purpose). */
    s_link_code   = s_parallel_linked ? s_parallel_code_used : g_cf.jit_len;
    s_link_data   = s_parallel_linked ? s_parallel_data_used : cf_link_data_end();
    s_link_relocs = cf_link_reloc_count();

    if (!emit_only && g_cf.target_os != CF_OS_WINDOWS) cf_link_run_inits();
    cf_link_end();
    g_cf.cli_flags = saved_cli_flags;
    free(vala_paths);
    return 0;
}

int cf_link_files(const char *const *paths, int n,
                  const char *const *inc_dirs, int n_inc,
                  const char *const *defs, int n_defs, int emit_only) {
    return cf_link_sources(CF_LANG_AUTO, paths, n, inc_dirs, n_inc, defs, n_defs, emit_only);
}

/* Address of the linked program's main(), or NULL if no TU defined one. */
void *cf_link_entry(void) {
    if (s_main_off < 0 || !g_cf.jit_buf) return NULL;
    return (void *)(g_cf.jit_buf + s_main_off);
}

uint32_t cf_link_entry_offset(void) { return s_main_off < 0 ? UINT32_MAX : (uint32_t)s_main_off; }

/* Any linked symbol (function or object) by name. */
void *cf_link_get_fn(const char *name) {
    return cf_link_lookup(name);
}

void cf_link_run_initializers(void) { cf_link_run_inits(); }

uint32_t cf_link_code_size(void)          { return s_link_code; }
uint32_t cf_link_data_size(void)          { return s_link_data; }
uint32_t cf_link_relocation_count(void)   { return s_link_relocs; }
