#include "cfabric_ir.h"

#include <stdlib.h>

typedef struct JitUnitData {
    struct JitUnitData *previous;
} JitUnitData;

/* The API keeps all compiled entry points live, including their static data. */
static JitUnitData *s_jit_units;
enum { JIT_UNIT_HEADER = 16 };

uint8_t *cf_jit_data_ptr(void) {
    return g_cf.jit_unit_data ? g_cf.jit_unit_data : g_cf.data_arena + g_cf.data_base;
}

const char *cf_jit_strings_ptr(void) {
    if (g_cf.jit_unit_data || cf_link_active())
        return (const char *)cf_jit_data_ptr() + ((g_cf.data_used + 15u) & ~15u);
    return g_cf.str_pool;
}

static void prepare_jit_unit_data(void) {
    if (!g_cf.lib_mode || cf_link_active() || (!g_cf.data_used && !g_cf.str_used)) return;
    size_t globals = (g_cf.data_used + 15u) & ~15u;
    JitUnitData *unit = calloc(1, JIT_UNIT_HEADER + globals + g_cf.str_used);
    if (!unit) cf_die(0, "cannot allocate JIT unit data");
    unit->previous = s_jit_units;
    s_jit_units = unit;
    g_cf.jit_unit_data = (uint8_t *)unit + JIT_UNIT_HEADER;
    if (g_cf.str_used) memcpy(g_cf.jit_unit_data + globals, g_cf.str_pool, g_cf.str_used);
}

static void apply_scalar_global_inits(void) {
    if (!cf_jit_preinit_scalars() || g_cf.global_init_count == 0) return;
    uint8_t *base = cf_jit_data_ptr();
    if (!base) return;
    for (uint32_t i = 0; i < g_cf.global_init_count; i++) {
        const GlobalInit *init = &g_cf.global_inits[i];
        if (init->sym_kind != INIT_VALUE) continue;
        if (!cf_function_gc_init_live(init->data_off)) continue;
        uint8_t *dst = base + init->data_off;
        switch (init->mem_kind) {
        case MEM_I8: case MEM_U8:
            { uint8_t v = (uint8_t)init->val; memcpy(dst, &v, 1); break; }
        case MEM_I16: case MEM_U16:
            { uint16_t v = (uint16_t)init->val; memcpy(dst, &v, 2); break; }
        case MEM_I32: case MEM_U32: case MEM_F32:
            { uint32_t v = (uint32_t)init->val; memcpy(dst, &v, 4); break; }
        default:
            { uint64_t v = (uint64_t)init->val; memcpy(dst, &v, 8); break; }
        }
    }
}

void cf_discard_jit_unit_data(void) {
    if (!g_cf.jit_unit_data) return;
    JitUnitData *unit = s_jit_units;
    s_jit_units = unit->previous;
    g_cf.jit_unit_data = NULL;
    free(unit);
    cf_jit_tls_invalidate();
}

int cf_codegen_object_batches(int64_t start, int64_t parsed, int64_t lowered,
                              bool (*load)(void *), void *context) {
    bool trace = getenv("CF_LINK_TRACE") != NULL;
    bool time_phases = trace || (g_cf.cli_flags & CLI_DUMP_STATS);
    int64_t opt_ns = 0, pnr_ns = 0, emit_ns = 0;
    bool arm = g_cf.target_arch == ARCH_ARM64;
    g_cf.object_ir_batched = true;
    prepare_jit_unit_data();
    cf_fabric_write_enable();
    if (arm) cf_arm64_emit_start();
    else cf_x64_emit_start();
    while (load(context)) {
        int64_t before = time_phases ? cf_now_ns() : 0;
        cf_opt_netlist();
        int64_t after_opt = time_phases ? cf_now_ns() : 0;
        cf_pnr_allocate(g_cf.target_arch);
        int64_t after_pnr = time_phases ? cf_now_ns() : 0;
        if (g_cf.cli_flags & CLI_DUMP_NETLIST) cf_netlist_dump(stderr, NULL);
        if (arm) cf_arm64_emit_batch();
        else cf_x64_emit_batch();
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            IPCore *core = &g_cf.cores[c];
            if (core->state != CF_CORE_PRUNED && core->is_defined) core->state = CF_CORE_EMITTED;
        }
        if (time_phases) {
            opt_ns += after_opt - before;
            pnr_ns += after_pnr - after_opt;
            emit_ns += cf_now_ns() - after_pnr;
        }
    }
    if (arm) cf_arm64_emit_finish();
    else cf_x64_emit_finish();
    cf_unit_transition(CF_UNIT_EMITTED);
    cf_fabric_exec_enable();
    if (!cf_link_active() && !(g_cf.cli_flags & (CLI_HOSTED_OBJ | CLI_BARE_METAL)) &&
        g_cf.target_arch == HOST_ARCH)
        cf_fabric_flush_icache(g_cf.jit_buf, g_cf.jit_len);
    g_cf.compile_ns = cf_now_ns() - start;
    g_cf.parse_ns = parsed - start;
    g_cf.ir_gen_ns = lowered - parsed;
    g_cf.opt_ns = opt_ns;
    g_cf.codegen_ns = pnr_ns + emit_ns;
    if (trace) {
        fprintf(stderr, "[phase] lex %.2f synth %.2f opt %.2f pnr %.2f emit %.2f ms\n",
                (double)(parsed - start) / 1e6, (double)(lowered - parsed) / 1e6,
                (double)opt_ns / 1e6, (double)pnr_ns / 1e6, (double)emit_ns / 1e6);
    }
    return 0;
}

int cf_codegen(int64_t start, int64_t parsed, int64_t lowered) {
    cf_function_gc_prepare(false);
    if (cf_function_gc_discovering()) return 0;
    bool trace_phase = getenv("CF_LINK_TRACE") != NULL;
    bool trace_step = getenv("CF_JIT_TRACE") != NULL;

    if (trace_step) fprintf(stderr, "[step] opt\n");
    cf_opt_netlist();
    int64_t t_opt = cf_now_ns();

    g_cf.parse_ns = parsed - start;
    g_cf.ir_gen_ns = lowered - parsed;
    g_cf.opt_ns = t_opt - lowered;

    /* GPU targets produce kernel source text, not machine code in the JIT slab. */
    if (g_cf.target_arch == ARCH_CUDA || g_cf.target_arch == ARCH_HIP ||
        g_cf.target_arch == ARCH_METAL) {
        cf_gpu_emit_source();
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            IPCore *core = &g_cf.cores[c];
            if (core->state != CF_CORE_PRUNED && core->is_defined) core->state = CF_CORE_EMITTED;
        }
        cf_unit_transition(CF_UNIT_EMITTED);
        g_cf.jit_len = 0;
        int64_t tg = cf_now_ns();
        g_cf.compile_ns = tg - start;
        g_cf.codegen_ns = tg - t_opt;
        return 0;
    }

    if (g_cf.target_arch == ARCH_WASM) {
        cf_fabric_write_enable();
        cf_bitstream_emit_wasm();
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            IPCore *core = &g_cf.cores[c];
            if (core->state != CF_CORE_PRUNED && core->is_defined) core->state = CF_CORE_EMITTED;
        }
        cf_unit_transition(CF_UNIT_EMITTED);
        cf_fabric_exec_enable();
        int64_t tw = cf_now_ns();
        g_cf.compile_ns = tw - start;
        g_cf.codegen_ns = tw - t_opt;
        return 0;
    }

    if (trace_step) fprintf(stderr, "[step] pnr\n");
    cf_pnr_allocate(g_cf.target_arch);
    int64_t t_pnr = cf_now_ns();

    if (!(g_cf.cli_flags & CLI_VERILOG)) {
        prepare_jit_unit_data();
        apply_scalar_global_inits();
        if (trace_step) fprintf(stderr, "[step] emit\n");
        cf_fabric_write_enable();
        if (g_cf.target_arch == ARCH_ARM64) {
            cf_bitstream_emit_arm64();
        } else if (g_cf.target_arch == ARCH_RV64) {
            cf_bitstream_emit_rv64();
        } else if (g_cf.target_arch == ARCH_XTENSA) {
            cf_bitstream_emit_xtensa();
        } else if (g_cf.target_arch == ARCH_Z80) {
            cf_bitstream_emit_z80();
        } else if (g_cf.target_arch == ARCH_6502) {
            cf_bitstream_emit_6502();
        } else if (g_cf.target_arch == ARCH_M68K) {
            cf_bitstream_emit_68k();
        } else if (g_cf.target_arch == ARCH_I8086) {
            cf_bitstream_emit_8086();
        } else if (g_cf.target_arch == ARCH_PDP11) {
            cf_bitstream_emit_pdp11();
        } else if (g_cf.target_arch == ARCH_X86) {
            cf_bitstream_emit_x86();
        } else {
            cf_bitstream_emit_x64();
        }
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            IPCore *core = &g_cf.cores[c];
            if (core->state != CF_CORE_PRUNED && core->is_defined) core->state = CF_CORE_EMITTED;
        }
        cf_unit_transition(CF_UNIT_EMITTED);
        if (!cf_link_active()) {
            cf_fabric_exec_enable();
            if (!(g_cf.cli_flags & CLI_BARE_METAL) && g_cf.target_arch == HOST_ARCH) {
                cf_fabric_flush_icache(g_cf.jit_buf, g_cf.jit_len);
            }
        }
    }

    int64_t t1 = cf_now_ns();
    g_cf.compile_ns = t1 - start;
    g_cf.codegen_ns = t1 - t_opt;
    if (trace_phase) {
        fprintf(stderr, "[phase] lex %.2f synth %.2f opt %.2f pnr %.2f emit %.2f ms\n",
                (double)(parsed - start) / 1e6, (double)(lowered - parsed) / 1e6,
                (double)(t_opt - lowered) / 1e6, (double)(t_pnr - t_opt) / 1e6,
                (double)(t1 - t_pnr) / 1e6);
    }
    return 0;
}
