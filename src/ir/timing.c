/* ============================================================================
 * CFabric -- Static timing analysis for the flat FPGA netlist.
 *
 * The netlist is a dataflow DAG between sequential boundaries (Flip-Flops,
 * calls, ports), so two relaxations in node order give the two numbers that
 * matter for a synchronous design:
 *
 *   long[]  -- latest arrival, max over predecessors -> setup critical path
 *   short[] -- earliest arrival, min over predecessors, seeded only at
 *              Flip-Flop reads                      -> hold proxy
 *
 * A short path of 0 is a direct flop-to-flop copy: the classic hold hazard.
 * Restricting the launch points to Flip-Flop reads is what makes the number a
 * hold metric instead of a meaningless 0 through constants.
 *
 * Latencies are abstract units from cf_op_latency(); a spilled value is
 * charged the store+reload pair, matching the heat model (CritCost).  One
 * unit is cf_set_timing_unit() nanoseconds (default 1.0), so
 * Fmax = 1 / (long * unit).  This is a relative model, not timing signoff.
 * ============================================================================ */
#include "cfabric_ir.h"

static CF_SCRATCH(uint32_t, s_long, MAX_NODES);      /* latest arrival at a wire */
static CF_SCRATCH(uint32_t, s_short, MAX_NODES);     /* earliest arrival from a Flip-Flop */
static CF_SCRATCH(uint32_t, s_long_pred, MAX_NODES); /* predecessor on the critical path */
static uint32_t s_forward_refs;         /* inputs numbered after their user */
static bool     s_computed;
static double   s_ns_per_unit = 1.0;

void cf_set_timing_unit(double ns_per_unit) {
    if (ns_per_unit > 0.0) s_ns_per_unit = ns_per_unit;
}

/* Flip-Flop pins, constants and markers are wires, not logic; everything else
 * costs its cf_op_latency().  A spilled value pays a store and a reload. */
static uint32_t timing_latency(const Node *n) {
    uint32_t lat;
    switch (n->op) {
    case OP_FFLOP_RD: case OP_FFLOP_WR:
    case OP_CONST: case OP_ARG: case OP_LABEL: case OP_NOP:
    case OP_STACK_ADDR: case OP_GLOB_ADDR: case OP_STR_ADDR: case OP_CORE_ADDR:
    /* Control pins terminate a path; the compare that drives them is its own
     * node, so charging the branch again would inflate every loop's Long. */
    case OP_RET: case OP_JMP: case OP_BRZ: case OP_BRNZ:
    case OP_BR_CMP: case OP_BR_CMP_IMM: case OP_BR_FCMP:
        lat = 0;
        break;
    default:
        lat = cf_op_latency(n->op);
        break;
    }
    if (n->reg == REG_SPILLED) lat += 8u;
    return lat;
}

/* Op families for critical-path attribution, mirroring cf_op_latency()'s
 * buckets.  A spill is charged separately so a deep path caused by register
 * pressure does not look like a deep path through memory ops. */
enum {
    TF_ALU = 0, TF_MUL, TF_MEM, TF_CALL, TF_DIV, TF_FPDIV, TF_SPILL, TF_COUNT
};

static const char *const s_family_names[TF_COUNT] = {
    "alu", "mul", "mem", "call", "div", "fpdiv", "spill"
};

static uint32_t timing_family(uint8_t op) {
    switch (op) {
    case OP_FDIV: case OP_FSQRT:
        return TF_FPDIV;
    case OP_SDIV: case OP_UDIV: case OP_SMOD: case OP_UMOD:
        return TF_DIV;
    case OP_CORE_CALL: case OP_EXTERN_CALL: case OP_CALL_IND:
        return TF_CALL;
    case OP_MEM_LD: case OP_MEM_ST: case OP_VLOAD: case OP_VSTORE:
        return TF_MEM;
    case OP_MUL: case OP_FMUL: case OP_FADD: case OP_FSUB:
    case OP_DSP_MADD: case OP_DSP_MSUB: case OP_DSP_FMADD: case OP_DSP_FMSUB:
    case OP_VMUL: case OP_VFMA: case OP_VPADAL:
        return TF_MUL;
    default:
        return TF_ALU;
    }
}

static uint32_t sat_add(uint32_t a, uint32_t b) {
    if (a == CF_TIMING_NONE) return CF_TIMING_NONE;
    return (a > CF_TIMING_NONE - b) ? CF_TIMING_NONE : a + b;
}

void cf_compute_timing(void) {
    memset(s_long, 0, MAX_NODES * sizeof(*s_long));
    memset(s_long_pred, 0xFF, MAX_NODES * sizeof(*s_long_pred));
    for (uint32_t i = 0; i < MAX_NODES; i++) s_short[i] = CF_TIMING_NONE;
    s_forward_refs = 0;

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || core->end_node <= core->start_node) continue;
        for (uint32_t i = core->start_node; i < core->end_node; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            uint32_t lat = timing_latency(n);
            uint32_t best = 0, best_pred = CF_TIMING_NONE;
            uint32_t min_arr = CF_TIMING_NONE;
            const uint16_t ins[3] = { n->in0, n->in1, n->in2 };
            for (int k = 0; k < 3; k++) {
                uint32_t w = ins[k];
                if (w == WIRE_NONE || w >= g_cf.node_count) continue;
                /* Cross-core wires are ports/call results: treat them as
                 * sources so a callee never inherits its caller's path. */
                if (w < core->start_node || w >= core->end_node) continue;
                if (w >= i) { s_forward_refs++; continue; }
                if (s_long[w] > best) { best = s_long[w]; best_pred = w; }
                if (s_short[w] < min_arr) min_arr = s_short[w];
            }
            s_long[i] = sat_add(best, lat);
            s_long_pred[i] = best_pred;
            s_short[i] = (n->op == OP_FFLOP_RD) ? 0u : sat_add(min_arr, lat);
        }
    }
    s_computed = true;
}

uint32_t cf_timing_long(uint32_t node) {
    if (!s_computed) cf_compute_timing();
    return node < g_cf.node_count ? s_long[node] : 0;
}

uint32_t cf_timing_short(uint32_t node) {
    if (!s_computed) cf_compute_timing();
    return node < g_cf.node_count ? s_short[node] : CF_TIMING_NONE;
}

/* Compact op chain ending at the critical wire, most expensive last. */
static void format_critical_path(uint32_t end, char *buf, size_t cap) {
    const char *ops[8];
    uint32_t nops = 0;
    for (uint32_t cur = end; cur != CF_TIMING_NONE && nops < 8; cur = s_long_pred[cur]) {
        const Node *n = &g_cf.nodes[cur];
        if (timing_latency(n) > 0) ops[nops++] = cf_op_name(n->op);
    }
    size_t used = 0;
    buf[0] = '\0';
    for (uint32_t k = nops; k > 0; k--) {
        int wrote = snprintf(buf + used, cap - used, "%s%s",
                             used ? " -> " : "", ops[k - 1]);
        if (wrote < 0 || (size_t)wrote >= cap - used) break;
        used += (size_t)wrote;
    }
    if (!buf[0]) snprintf(buf, cap, "-");
}

/* Attribute every latency unit on the critical path to its op family.  The
 * walk follows the same s_long_pred chain Long was built from, so the family
 * costs sum to Long exactly (the test suite relies on that invariant). */
static void attribute_path(uint32_t end, uint32_t *cost) {
    memset(cost, 0, TF_COUNT * sizeof cost[0]);
    for (uint32_t cur = end; cur != CF_TIMING_NONE; cur = s_long_pred[cur]) {
        const Node *n = &g_cf.nodes[cur];
        uint32_t lat = timing_latency(n);
        if (!lat) continue;
        if (n->reg == REG_SPILLED && lat >= 8u) {
            cost[TF_SPILL] += 8u;
            lat -= 8u;
        }
        if (lat) cost[timing_family(n->op)] += lat;
    }
}

/* "fpdiv=28 mul=10 spill=16": non-zero families, most expensive first. */
static void format_attribution(const uint32_t *cost, char *buf, size_t cap) {
    uint32_t order[TF_COUNT];
    uint32_t n = 0;
    for (uint32_t f = 0; f < TF_COUNT; f++)
        if (cost[f]) order[n++] = f;
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t j = i + 1; j < n; j++)
            if (cost[order[j]] > cost[order[i]]) {
                uint32_t t = order[i]; order[i] = order[j]; order[j] = t;
            }
    size_t used = 0;
    buf[0] = '\0';
    for (uint32_t i = 0; i < n && i < 5; i++) {
        int wrote = snprintf(buf + used, cap - used, "%s%s=%u",
                             used ? " " : "", s_family_names[order[i]],
                             cost[order[i]]);
        if (wrote < 0 || (size_t)wrote >= cap - used) break;
        used += (size_t)wrote;
    }
    if (!buf[0]) snprintf(buf, cap, "-");
}

void cf_dump_timing(void) {
    /* Always relax the current netlist: a library user may compile more than
     * one source per process, and s_computed would then be stale. */
    cf_compute_timing();
    fprintf(stderr, "\n=== CFabric Static Timing (latency units, %.2f ns/unit) ===\n",
            s_ns_per_unit);
    fprintf(stderr, "%-26s | %5s | %6s | %5s | %9s | %-34s | %s | %6s | %5s | %5s\n",
            "IP Core", "Nodes", "Long", "Short", "Fmax(MHz)", "Critical path", "Attrib",
            "Work", "ILP", "Hot");
    fprintf(stderr,
            "---------------------------------------------------------------------------------------------------"
            "---------------------------------\n");
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || core->end_node <= core->start_node) continue;
        if (g_cf.cli_flags & CLI_HEATMAP) cf_compute_core_heat(core);
        uint32_t live = 0, long_max = 0, long_arg = CF_TIMING_NONE;
        uint32_t short_min = CF_TIMING_NONE, hot_max = 0, max_heat = 0;
        bool has_hot = false;
        uint64_t work = 0;
        for (uint32_t i = core->start_node; i < core->end_node; i++) {
            const Node *n = &g_cf.nodes[i];
            if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
            live++;
            work += timing_latency(n);
            if (s_long[i] > long_max) { long_max = s_long[i]; long_arg = i; }
            if (g_cf_node_heat[i] > max_heat) max_heat = g_cf_node_heat[i];
            if (n->op == OP_FFLOP_WR && n->in0 != WIRE_NONE &&
                n->in0 >= core->start_node && n->in0 < core->end_node &&
                s_short[n->in0] < short_min)
                short_min = s_short[n->in0];
        }
        if (!live) continue;
        /* "Hot" is within two orders of magnitude of the core's peak heat (and
         * at least one loop deep).  The longest path may be cold solution or
         * error code inside a very hot function, so report the deepest arrival
         * among hot nodes separately. */
        uint32_t hot_threshold = max_heat / 100u;
        if (hot_threshold < 10u) hot_threshold = 10u;
        if (g_cf.cli_flags & CLI_HEATMAP) {
            for (uint32_t i = core->start_node; i < core->end_node; i++) {
                if ((g_cf.nodes[i].flags & FLAG_DEAD) || g_cf.nodes[i].op == OP_NOP)
                    continue;
                if (g_cf_node_heat[i] >= hot_threshold) {
                    has_hot = true;
                    if (s_long[i] > hot_max) hot_max = s_long[i];
                }
            }
        }
        char shortbuf[16], fmaxbuf[16], path[96], attrib[96], ilpbuf[16], hotbuf[16];
        uint32_t cost[TF_COUNT];
        if (short_min == CF_TIMING_NONE) snprintf(shortbuf, sizeof shortbuf, "-");
        else snprintf(shortbuf, sizeof shortbuf, "%u", short_min);
        if (long_max == 0) snprintf(fmaxbuf, sizeof fmaxbuf, "-");
        else snprintf(fmaxbuf, sizeof fmaxbuf, "%.1f",
                      1000.0 / ((double)long_max * s_ns_per_unit));
        /* Work is every latency unit in the core, so Work / Long is an upper
         * bound on the parallelism the dependency graph exposes: 1.0 is a
         * single chain, high values mean the code is throughput-bound. */
        if (long_max == 0) snprintf(ilpbuf, sizeof ilpbuf, "-");
        else snprintf(ilpbuf, sizeof ilpbuf, "%.2f", (double)work / (double)long_max);
        if (!(g_cf.cli_flags & CLI_HEATMAP) || !has_hot)
            snprintf(hotbuf, sizeof hotbuf, "-");
        else snprintf(hotbuf, sizeof hotbuf, "%u", hot_max);
        format_critical_path(long_arg, path, sizeof path);
        attribute_path(long_arg, cost);
        format_attribution(cost, attrib, sizeof attrib);
        fprintf(stderr, "%-26s | %5u | %6u | %5s | %9s | %-34s | %s | %6llu | %5s | %5s\n",
                core->name, live, long_max, shortbuf, fmaxbuf, path, attrib,
                (unsigned long long)work, ilpbuf, hotbuf);
    }
    if (s_forward_refs)
        fprintf(stderr, "[timing] %u forward references treated as sources\n",
                s_forward_refs);
}

uint32_t cf_timing_core_crit(const IPCore *core, double *out_fmax_mhz, uint32_t *out_work) {
    if (!core || !core->is_defined || core->end_node <= core->start_node) {
        if (out_fmax_mhz) *out_fmax_mhz = 0.0;
        if (out_work) *out_work = 0;
        return 0;
    }
    cf_compute_timing();
    uint32_t long_max = 0;
    uint32_t work = 0;
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
        work += timing_latency(n);
        if (s_long[i] > long_max) long_max = s_long[i];
    }
    if (out_fmax_mhz) {
        *out_fmax_mhz = (long_max > 0 && s_ns_per_unit > 0.0)
            ? (1000.0 / ((double)long_max * s_ns_per_unit))
            : 0.0;
    }
    if (out_work) *out_work = work;
    return long_max;
}

#ifdef CF_EMBED
const CfScratch cf_scratch_timing[] = {
    CF_SCRATCH_ENTRY(s_long),
    CF_SCRATCH_ENTRY(s_short),
    CF_SCRATCH_ENTRY(s_long_pred),
    {NULL, 0}
};
#endif
