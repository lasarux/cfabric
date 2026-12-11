/* ============================================================================
 * CFabric — Synthesizable 2-Process FSMD Verilog-2001 HLS Backend (--verilog)
 * Lowers CFabric's flat 16-byte Circuit Netlist directly into Verilator-clean
 * Verilog-2001 hardware modules (combinational LUT/DSP/MUX + clocked Flip-Flops).
 * ============================================================================ */
#include "cfabric_ir.h"

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>

static int  s_vfd;
static char s_vbuf[4096];
static int  s_vlen;

static void v_flush(void) {
    if (s_vlen > 0) {
        ssize_t r = write(s_vfd, s_vbuf, (size_t)s_vlen);
        (void)r;
        s_vlen = 0;
    }
}

static void v_printf(const char *fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(tmp)) {
        v_flush();
        va_start(ap, fmt);
        vdprintf(s_vfd, fmt, ap);
        va_end(ap);
        return;
    }
    if (s_vlen + n >= (int)sizeof(s_vbuf)) v_flush();
    memcpy(s_vbuf + s_vlen, tmp, (size_t)n);
    s_vlen += n;
}

static const char *v_cc_op(uint8_t cc, bool *out_unsigned) {
    *out_unsigned = false;
    switch (cc) {
    case CC_EQ: return "==";
    case CC_NE: return "!=";
    case CC_LT: return "<";
    case CC_LE: return "<=";
    case CC_GT: return ">";
    case CC_GE: return ">=";
    case CC_LO: *out_unsigned = true; return "<";
    case CC_LS: *out_unsigned = true; return "<=";
    case CC_HI: *out_unsigned = true; return ">";
    case CC_HS: *out_unsigned = true; return ">=";
    default:    return "!=";
    }
}

static uint32_t s_bb_start[MAX_VERILOG_BLOCKS];
static uint32_t s_bb_end[MAX_VERILOG_BLOCKS];
static uint32_t s_lbl_to_bb[MAX_LABELS];
static uint8_t  s_cross_bb[MAX_NODES];
static uint32_t s_node_bb[MAX_NODES];
static uint8_t  s_v_bits[MAX_NODES];
static uint8_t  s_v_uns[MAX_NODES];
static uint8_t  s_ff_bits[MAX_LOCALS];
static uint8_t  s_ff_uns[MAX_LOCALS];

static void v_type_bits(CType t, uint8_t *bits, uint8_t *uns) {
    *uns = 0;
    if (t.ptr_depth > 0 || t.is_array) { *bits = 64; *uns = 1; return; }
    switch (t.base) {
    case TY_BOOL: *bits = 1;  *uns = 1; break;
    case TY_I8:   *bits = 8;  *uns = 0; break;
    case TY_U8:   *bits = 8;  *uns = 1; break;
    case TY_I16:  *bits = 16; *uns = 0; break;
    case TY_U16:  *bits = 16; *uns = 1; break;
    case TY_I32:  *bits = 32; *uns = 0; break;
    case TY_U32:  *bits = 32; *uns = 1; break;
    case TY_I64:  *bits = 64; *uns = 0; break;
    case TY_U64:  *bits = 64; *uns = 1; break;
    case TY_F32:  *bits = 32; *uns = 0; break;
    case TY_F64:  *bits = 64; *uns = 0; break;
    default:      *bits = 64; *uns = 0; break;
    }
}

static uint8_t v_const_bits(int64_t val) {
    if (val >= -128 && val <= 127) return 8;
    if (val >= -32768 && val <= 32767) return 16;
    if (val >= INT32_MIN && val <= INT32_MAX) return 32;
    return 64;
}

static void v_emit_decl_type(uint8_t bits, uint8_t is_uns) {
    if (bits <= 1) {
        v_printf("[0:0]");
    } else if (is_uns) {
        v_printf("[%u:0]", (unsigned)(bits - 1));
    } else {
        v_printf("signed [%u:0]", (unsigned)(bits - 1));
    }
}

static void v_emit_zero_lit(uint8_t bits, uint8_t is_uns) {
    if (bits == 0 || bits > 64) bits = 64;
    v_printf("%u'%sd0", (unsigned)bits, (is_uns || bits <= 1) ? "" : "s");
}

static void v_emit_const_lit(uint8_t bits, uint8_t is_uns, int64_t val) {
    if (bits == 0 || bits > 64) bits = 64;
    uint64_t mask = (bits == 64) ? ~0ULL : ((1ULL << bits) - 1ULL);
    uint64_t uval = (uint64_t)val & mask;
    if (is_uns || bits <= 1) {
        v_printf("%u'h%llx", (unsigned)bits, (unsigned long long)uval);
    } else {
        v_printf("$signed(%u'h%llx)", (unsigned)bits, (unsigned long long)uval);
    }
}

static void compute_core_widths(const IPCore *core, uint8_t *param_bits, uint8_t *param_uns,
                                uint8_t *out_ret_bits, uint8_t *out_ret_uns) {
    uint32_t start = core->start_node;
    uint32_t end   = core->end_node;

    uint8_t rbits = 64, runs = 0;
    if (core->hls_ret_bits > 0) {
        rbits = core->hls_ret_bits;
        runs  = core->hls_ret_unsigned;
    } else if (core->ret_type.base != TY_VOID || core->ret_type.ptr_depth > 0) {
        v_type_bits(core->ret_type, &rbits, &runs);
    }
    *out_ret_bits = rbits;
    *out_ret_uns  = runs;

    for (uint16_t f = 0; f < core->num_locals; f++) {
        s_ff_bits[f] = 0;
        s_ff_uns[f]  = 0;
    }
    for (uint8_t p = 0; p < core->num_params; p++) {
        uint8_t pb = 64, pu = 0;
        if (p < 16 && core->hls_param_bits[p] > 0) {
            pb = core->hls_param_bits[p];
            pu = core->hls_param_unsigned[p];
        } else if (core->param_offset + p < MAX_CORES * 8) {
            v_type_bits(g_cf.param_types[core->param_offset + p], &pb, &pu);
        }
        param_bits[p] = pb;
        param_uns[p]  = pu;
        s_ff_bits[p] = pb;
        s_ff_uns[p]  = pu;
    }

    for (uint32_t i = start; i < end; i++) {
        s_v_bits[i] = 64;
        s_v_uns[i]  = 0;
    }

    /* Two-pass width inference across FFs and SSA wires */
    for (int pass = 0; pass < 3; pass++) {
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            uint8_t w = 64, u = 0;
            if (g_cf.node_bits[i] != 0) {
                w = cf_bits_width(g_cf.node_bits[i]);
                u = cf_bits_is_unsigned(g_cf.node_bits[i]) ? 1u : 0u;
            } else {
                switch (n->op) {
                case OP_SXTB: w = 8;  u = 0; break;
                case OP_UXTB: w = 8;  u = 1; break;
                case OP_SXTH: w = 16; u = 0; break;
                case OP_UXTH: w = 16; u = 1; break;
                case OP_SXTW: w = 32; u = 0; break;
                case OP_UXTW: w = 32; u = 1; break;
                case OP_CMP: case OP_CMP_IMM: case OP_FCMP: case OP_LNOT:
                    w = 1; u = 1; break;
                case OP_CONST:
                    w = v_const_bits(g_cf.consts[n->imm]);
                    u = (g_cf.consts[n->imm] >= 0) ? 0u : 0u;
                    break;
                case OP_FFLOP_RD:
                    if (n->imm >= 0 && (uint16_t)n->imm < core->num_locals && s_ff_bits[n->imm] > 0) {
                        w = s_ff_bits[n->imm];
                        u = s_ff_uns[n->imm];
                    }
                    break;
                case OP_COPY: case OP_NEG: case OP_BITNOT: case OP_ABS:
                case OP_ADD_IMM: case OP_SUB_IMM: case OP_SHL_IMM: case OP_ASR_IMM:
                case OP_LSR_IMM: case OP_AND_IMM:
                    if (n->in0 != WIRE_NONE) { w = s_v_bits[n->in0]; u = s_v_uns[n->in0]; }
                    if (n->op == OP_ADD_IMM || n->op == OP_SUB_IMM) {
                        uint8_t cb = v_const_bits(n->imm);
                        if (cb > w) w = cb;
                    }
                    break;
                case OP_ADD: case OP_SUB: case OP_MUL: case OP_SDIV: case OP_UDIV:
                case OP_SMOD: case OP_UMOD: case OP_AND: case OP_OR: case OP_XOR:
                case OP_SHL: case OP_LSR: case OP_ASR:
                    if (n->in0 != WIRE_NONE && n->in1 != WIRE_NONE) {
                        w = (s_v_bits[n->in0] > s_v_bits[n->in1]) ? s_v_bits[n->in0] : s_v_bits[n->in1];
                        u = (n->op == OP_UDIV || n->op == OP_UMOD || n->op == OP_LSR) ? 1u
                            : (s_v_uns[n->in0] && s_v_uns[n->in1]);
                    }
                    break;
                case OP_MUX: case OP_MUX_CMP_IMM: case OP_MUX_TST1:
                    if (n->in0 != WIRE_NONE && n->in1 != WIRE_NONE) {
                        w = (s_v_bits[n->in0] > s_v_bits[n->in1]) ? s_v_bits[n->in0] : s_v_bits[n->in1];
                        u = s_v_uns[n->in0] && s_v_uns[n->in1];
                    }
                    break;
                case OP_DSP_MADD: case OP_DSP_MSUB:
                    w = (s_v_bits[n->in0] > s_v_bits[n->in1]) ? s_v_bits[n->in0] : s_v_bits[n->in1];
                    if (n->in2 != WIRE_NONE && s_v_bits[n->in2] > w) w = s_v_bits[n->in2];
                    break;
                case OP_DSP_ADD_SHL: case OP_DSP_ADD_ASR:
                    w = (s_v_bits[n->in0] > s_v_bits[n->in1]) ? s_v_bits[n->in0] : s_v_bits[n->in1];
                    break;
                case OP_MEM_LD: {
                    uint8_t mk = MEM_AUX_KIND(n->aux);
                    if (mk == MEM_I8 || mk == MEM_U8) { w = 8; u = (mk == MEM_U8); }
                    else if (mk == MEM_I16 || mk == MEM_U16) { w = 16; u = (mk == MEM_U16); }
                    else if (mk == MEM_I32 || mk == MEM_U32) { w = 32; u = (mk == MEM_U32); }
                    break;
                }
                case OP_RET:
                    w = rbits; u = runs;
                    break;
                default:
                    break;
                }
            }
            s_v_bits[i] = w;
            s_v_uns[i]  = u;
            /* Widen loop-carried FFLOPs compared against wider wires or >8-bit immediates */
            if ((n->op == OP_CMP || n->op == OP_BR_CMP) &&
                n->in0 != WIRE_NONE && n->in1 != WIRE_NONE) {
                uint16_t ops[2] = { n->in0, n->in1 };
                for (int side = 0; side < 2; side++) {
                    uint16_t wself = ops[side], wother = ops[1 - side];
                    const Node *nself = &g_cf.nodes[wself];
                    if (nself->op == OP_FFLOP_RD && g_cf.node_bits[wself] == 0 &&
                        nself->imm >= 0 && (uint16_t)nself->imm < core->num_locals &&
                        s_v_bits[wother] > s_ff_bits[nself->imm]) {
                        s_ff_bits[nself->imm] = s_v_bits[wother];
                    }
                }
            } else if ((n->op == OP_CMP_IMM || n->op == OP_BR_CMP_IMM) && n->in0 != WIRE_NONE) {
                int64_t cmp_k = (n->op == OP_BR_CMP_IMM) ? (int64_t)n->next : (int64_t)n->imm;
                uint8_t cb = v_const_bits(cmp_k);
                if (cb > 8u) {
                    uint16_t cur = n->in0;
                    for (int hop = 0; hop < 16 && cur != WIRE_NONE && cur >= start; hop++) {
                        const Node *cn = &g_cf.nodes[cur];
                        if (cn->op == OP_FFLOP_RD && g_cf.node_bits[cur] == 0 &&
                            cn->imm >= 0 && (uint16_t)cn->imm < core->num_locals) {
                            uint8_t want = (cb < 32u) ? 32u : cb;
                            if (want > s_ff_bits[cn->imm]) s_ff_bits[cn->imm] = want;
                            break;
                        }
                        if (cn->op == OP_COPY || cn->op == OP_ADD_IMM || cn->op == OP_SUB_IMM) {
                            cur = cn->in0;
                        } else {
                            break;
                        }
                    }
                }
            }
            if (n->op == OP_FFLOP_WR && n->imm >= 0 && (uint16_t)n->imm < core->num_locals && n->in0 != WIRE_NONE) {
                uint8_t fw = s_v_bits[n->in0];
                if (fw > s_ff_bits[n->imm]) {
                    s_ff_bits[n->imm] = fw;
                    s_ff_uns[n->imm]  = s_v_uns[n->in0];
                }
            }
        }
    }
    for (uint16_t f = 0; f < core->num_locals; f++) {
        if (s_ff_bits[f] == 0) s_ff_bits[f] = 64;
    }
}

static void emit_verilog_wire_ref(uint16_t w, uint32_t cur_bb) {
    if (s_cross_bb[w] && s_node_bb[w] != cur_bb) {
        v_printf("r_w%u", (unsigned)w);
    } else {
        v_printf("w%u", (unsigned)w);
    }
}

static bool core_uses_ext_mem(uint32_t core_id) {
    if (core_id >= g_cf.core_count) return false;
    const IPCore *c = &g_cf.cores[core_id];
    bool has_mem_op = false;
    bool has_stack_op = false;
    bool has_ext_base = false;
    for (uint8_t p = 0; p < c->num_params; p++) {
        if (g_cf.param_types[c->param_offset + p].ptr_depth > 0) has_ext_base = true;
    }
    for (uint32_t i = c->start_node; i < c->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_MEM_LD || n->op == OP_MEM_ST) has_mem_op = true;
        if (n->op == OP_STACK_ADDR) has_stack_op = true;
        if (n->op == OP_GLOB_ADDR || n->op == OP_STR_ADDR) has_ext_base = true;
        if (n->op == OP_CORE_CALL && (uint32_t)n->imm != core_id) {
            if (core_uses_ext_mem((uint32_t)n->imm)) return true;
        }
    }
    if (!has_mem_op) return false;
    return has_ext_base || !has_stack_op || c->local_mem_bytes == 0;
}

static bool core_uses_mem(uint32_t core_id) {
    return core_uses_ext_mem(core_id);
}

static void emit_verilog_core(const IPCore *core) {
    uint32_t start = core->start_node;
    uint32_t end   = core->end_node;

    uint8_t param_bits[MAX_CALL_ARGS];
    uint8_t param_uns[MAX_CALL_ARGS];
    uint8_t ret_bits = 64, ret_uns = 0;
    compute_core_widths(core, param_bits, param_uns, &ret_bits, &ret_uns);

    double hls_fmax = 0.0;
    uint32_t hls_work = 0;
    uint32_t hls_crit = 0;
    bool use_seq_div = !(g_cf.cli_flags & CLI_VERILOG_COMB_DIV);
    if ((g_cf.cli_flags & CLI_TIMING) || core->hls_pipeline_ii > 0) {
        hls_crit = cf_timing_core_crit(core, &hls_fmax, &hls_work);
        /* Analytical HLS trade-off: when --timing is active and critical path
         * already clears 100 MHz with a narrow divider, combinational div avoids
         * multi-cycle ST_DIV stall without violating Fmax. */
        if ((g_cf.cli_flags & CLI_TIMING) && !(g_cf.cli_flags & CLI_VERILOG_COMB_DIV) &&
            hls_crit > 0 && hls_fmax >= 100.0 && ret_bits <= 16) {
            use_seq_div = false;
        }
    }
    bool use_stream  = core->hls_stream || (g_cf.cli_flags & CLI_VERILOG_STREAM);
    uint32_t div_nodes[64];
    uint32_t div_node_bb[64];
    uint32_t num_div_nodes = 0;
    uint8_t  max_div_bits = 8;

    /* Pass 1: Partition live nodes into FSM basic blocks (1..num_bb) */
    uint32_t num_bb = 0;
    bool cur_has_nodes = false;
    bool has_mem = false;
    bool has_stack_addr = false;
    bool has_ext_base = false;
    bool has_tail = false;
    for (uint8_t p = 0; p < core->num_params; p++) {
        if (g_cf.param_types[core->param_offset + p].ptr_depth > 0) has_ext_base = true;
    }
    uint32_t call_cores[64];
    uint32_t num_call_cores = 0;
    uint32_t call_nodes[128];
    uint32_t call_node_bb[128];
    uint32_t num_call_nodes = 0;

    for (uint32_t i = start; i < end; i++) s_cross_bb[i] = 0;

    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_EXTERN_CALL) {
            if (strcmp(g_cf.externs[n->imm].name, "printf") != 0) {
                cf_die(0, "--verilog: external call '%s' is not synthesizable RTL",
                       g_cf.externs[n->imm].name);
            }
        }
        if (n->op == OP_MEM_LD || n->op == OP_MEM_ST) has_mem = true;
        if (n->op == OP_STACK_ADDR) has_stack_addr = true;
        if (n->op == OP_GLOB_ADDR || n->op == OP_STR_ADDR) has_ext_base = true;
        if (n->op == OP_CORE_TAIL) has_tail = true;
        if (n->op == OP_CORE_CALL) {
            uint32_t cid = (uint32_t)n->imm;
            if (cid == (uint32_t)(core - g_cf.cores)) {
                cf_die(0, "--verilog: recursive call in '%s' is not synthesizable", core->name);
            }
            if (core_uses_mem(cid)) has_mem = true;
            bool seen = false;
            for (uint32_t k = 0; k < num_call_cores; k++) {
                if (call_cores[k] == cid) { seen = true; break; }
            }
            if (!seen && num_call_cores < 64) call_cores[num_call_cores++] = cid;
            if (num_call_nodes < 128) {
                call_nodes[num_call_nodes] = i;
                call_node_bb[num_call_nodes] = num_bb;
                num_call_nodes++;
            }
        }

        if (n->op == OP_LABEL) {
            if (cur_has_nodes) {
                s_bb_end[num_bb++] = i;
                cur_has_nodes = false;
            }
            s_lbl_to_bb[n->imm] = num_bb + 1; /* 1-based state index */
            continue;
        }
        if (!cur_has_nodes) {
            if (num_bb == MAX_VERILOG_BLOCKS)
                cf_die(0, "--verilog: too many states in '%s'", core->name);
            s_bb_start[num_bb] = i;
            cur_has_nodes = true;
        }
        s_node_bb[i] = num_bb;
        bool is_seq_div = use_seq_div &&
            (n->op == OP_SDIV || n->op == OP_UDIV || n->op == OP_SMOD || n->op == OP_UMOD);
        if (is_seq_div && num_div_nodes < 64) {
            div_nodes[num_div_nodes] = i;
            div_node_bb[num_div_nodes] = num_bb;
            num_div_nodes++;
            if (s_v_bits[i] > max_div_bits) max_div_bits = s_v_bits[i];
        }
        if (n->op == OP_JMP || n->op == OP_BRZ || n->op == OP_BRNZ ||
            n->op == OP_BR_CMP || n->op == OP_BR_CMP_IMM || n->op == OP_RET ||
            n->op == OP_CORE_TAIL || n->op == OP_CORE_CALL ||
            n->op == OP_MEM_LD || n->op == OP_MEM_ST || is_seq_div) {
            s_bb_end[num_bb++] = i + 1;
            cur_has_nodes = false;
        }
    }
    if (cur_has_nodes) s_bb_end[num_bb++] = end;
    if (num_bb == 0) return;

    bool use_local_bram = has_mem && has_stack_addr && !has_ext_base && core->local_mem_bytes > 0;
    if (use_local_bram) has_mem = false;
    uint32_t lmem_words = 0, lmem_aw = 1;
    if (use_local_bram) {
        lmem_words = (core->local_mem_bytes + 7u) / 8u;
        if (lmem_words < 2u) lmem_words = 2u;
        while ((1u << lmem_aw) < lmem_words && lmem_aw < 16u) lmem_aw++;
    }

    /* Detect cross-block SSA wires */
    for (uint32_t b = 0; b < num_bb; b++) {
        for (uint32_t i = s_bb_start[b]; i < s_bb_end[b]; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            uint16_t ins[3] = { n->in0, n->in1, n->in2 };
            for (int k = 0; k < 3; k++) {
                if (ins[k] != WIRE_NONE && s_node_bb[ins[k]] != b) {
                    s_cross_bb[ins[k]] = 1;
                }
            }
        }
    }
    for (uint32_t k = 0; k < num_div_nodes; k++) {
        s_cross_bb[div_nodes[k]] = 1;
    }

    /* Module Header */
    if (core->hls_pipeline_ii > 0) {
        v_printf("// CFabric HLS: pipeline II=%u\n", (unsigned)core->hls_pipeline_ii);
    }
    if ((g_cf.cli_flags & CLI_TIMING) || core->hls_pipeline_ii > 0) {
        v_printf("// CFabric HLS schedule: states=%u crit=%u fmax=%.1fMHz work=%u div=%s\n",
                 (unsigned)(num_bb + 2 + num_call_nodes + (num_div_nodes > 0 ? 1u : 0u)),
                 (unsigned)hls_crit, hls_fmax, (unsigned)hls_work,
                 num_div_nodes > 0 ? "seq" : "comb");
    }
    v_printf("module %s (\n", core->name);
    v_printf("    input  wire        clk,\n");
    v_printf("    input  wire        rst_n,\n");
    if (use_stream) {
        v_printf("    input  wire        in_valid,\n");
        v_printf("    output wire        in_ready,\n");
    } else {
        v_printf("    input  wire        start,\n");
    }
    for (uint8_t p = 0; p < core->num_params; p++) {
        v_printf("    input  wire ");
        v_emit_decl_type(param_bits[p], param_uns[p]);
        v_printf(" arg%u,\n", (unsigned)p);
    }
    if (has_mem) {
        v_printf("    output reg  [63:0] mem_addr,\n");
        v_printf("    output reg  [63:0] mem_wdata,\n");
        v_printf("    output reg         mem_we,\n");
        v_printf("    input  wire [63:0] mem_rdata,\n");
    }
    v_printf("    output reg  ");
    v_emit_decl_type(ret_bits, ret_uns);
    v_printf(" result,\n");
    if (use_stream) {
        v_printf("    output wire        out_valid,\n");
        v_printf("    input  wire        out_ready\n");
    } else {
        v_printf("    output reg         done\n");
    }
    v_printf(");\n\n");

    /* FSM State & Flip-Flop Bank Registers */
    v_printf("    localparam [15:0] ST_IDLE = 16'd0;\n");
    for (uint32_t b = 0; b < num_bb; b++) {
        v_printf("    localparam [15:0] ST_BB%u = 16'd%u;\n", b + 1, b + 1);
    }
    v_printf("    localparam [15:0] ST_DONE = 16'd%u;\n", num_bb + 1);
    for (uint32_t k = 0; k < num_call_nodes; k++) {
        v_printf("    localparam [15:0] ST_CALL_%u = 16'd%u;\n", call_nodes[k], num_bb + 2 + k);
    }
    if (num_div_nodes > 0) {
        v_printf("    localparam [15:0] ST_DIV = 16'd%u;\n", num_bb + 2 + num_call_nodes);
    }
    v_printf("\n");

    v_printf("    reg [15:0] state, next_state;\n");
    v_printf("    reg ");
    v_emit_decl_type(ret_bits, ret_uns);
    v_printf(" next_result;\n");
    bool fast_stream = use_stream && core->hls_pipeline_ii == 1;
    if (use_stream) {
        if (fast_stream) {
            v_printf("    assign in_ready  = (state == ST_IDLE) || (state == ST_DONE && out_ready);\n");
        } else {
            v_printf("    assign in_ready  = (state == ST_IDLE);\n");
        }
        v_printf("    assign out_valid = (state == ST_DONE);\n");
    }
    if (use_local_bram) {
        v_printf("    reg  [63:0] lmem [0:%u];\n", (unsigned)(lmem_words - 1));
        v_printf("    reg  [63:0] lmem_addr;\n");
        v_printf("    reg  [63:0] lmem_wdata;\n");
        v_printf("    reg         lmem_we;\n");
        v_printf("    wire [63:0] lmem_rdata = lmem[lmem_addr[%u:3]];\n", (unsigned)(lmem_aw + 2));
    }
    for (uint16_t f = 0; f < core->num_locals; f++) {
        v_printf("    reg ");
        v_emit_decl_type(s_ff_bits[f], s_ff_uns[f]);
        v_printf(" ff_%u, next_ff_%u;\n", (unsigned)f, (unsigned)f);
    }
    if (has_tail) {
        for (uint8_t p = 0; p < core->num_params; p++) {
            v_printf("    reg ");
            v_emit_decl_type(param_bits[p], param_uns[p]);
            v_printf(" tail_arg_%u;\n", (unsigned)p);
        }
    }
    if (num_div_nodes > 0) {
        v_printf("    reg [6:0] div_cnt, next_div_cnt;\n");
        v_printf("    reg [%u:0] div_q, next_div_q;\n", (unsigned)(max_div_bits - 1));
        v_printf("    reg [%u:0] div_rem, next_div_rem;\n", (unsigned)(max_div_bits - 1));
        v_printf("    reg [%u:0] div_divisor, next_div_divisor;\n", (unsigned)(max_div_bits - 1));
        v_printf("    reg [%u:0] div_trial;\n", (unsigned)max_div_bits);
        v_printf("    reg div_neg_q, next_div_neg_q;\n");
        v_printf("    reg div_neg_r, next_div_neg_r;\n");
        v_printf("    reg div_is_mod, next_div_is_mod;\n");
        v_printf("    reg [15:0] div_ret_state, next_div_ret_state;\n");
        v_printf("    reg [7:0] div_target, next_div_target;\n");
        v_printf("    reg [%u:0] div_abs_a, div_abs_b;\n", (unsigned)(max_div_bits - 1));
        v_printf("    reg [%u:0] div_final;\n", (unsigned)(max_div_bits - 1));
    }
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_LABEL || n->op == OP_JMP || n->op == OP_BRZ || n->op == OP_BRNZ ||
            n->op == OP_BR_CMP || n->op == OP_BR_CMP_IMM || n->op == OP_FFLOP_WR ||
            n->op == OP_MEM_ST || n->op == OP_ARG || n->op == OP_CORE_TAIL || n->op == OP_RET) {
            continue;
        }
        v_printf("    reg ");
        v_emit_decl_type(s_v_bits[i], s_v_uns[i]);
        v_printf(" w%u;\n", i);
        if (s_cross_bb[i]) {
            v_printf("    reg ");
            v_emit_decl_type(s_v_bits[i], s_v_uns[i]);
            v_printf(" r_w%u;\n", i);
        }
    }

    /* Submodule instantiations for OP_CORE_CALL */
    for (uint32_t k = 0; k < num_call_cores; k++) {
        uint32_t cid = call_cores[k];
        const IPCore *callee = &g_cf.cores[cid];
        bool c_mem = core_uses_mem(cid);
        v_printf("    reg call_%u_start;\n", cid);
        for (uint8_t p = 0; p < callee->num_params; p++) {
            uint8_t cpb = (p < 16 && callee->hls_param_bits[p] > 0) ? callee->hls_param_bits[p] : 64;
            uint8_t cpu = (p < 16) ? callee->hls_param_unsigned[p] : 0;
            v_printf("    reg "); v_emit_decl_type(cpb, cpu); v_printf(" call_%u_arg%u;\n", cid, (unsigned)p);
        }
        if (c_mem) {
            v_printf("    wire [63:0] call_%u_mem_addr, call_%u_mem_wdata;\n", cid, cid);
            v_printf("    wire call_%u_mem_we;\n", cid);
        }
        uint8_t crb = callee->hls_ret_bits > 0 ? callee->hls_ret_bits : 64;
        v_printf("    wire "); v_emit_decl_type(crb, callee->hls_ret_unsigned); v_printf(" call_%u_result;\n", cid);
        v_printf("    wire call_%u_done;\n", cid);
        v_printf("    %s u_call_%u (\n", callee->name, cid);
        v_printf("        .clk(clk), .rst_n(rst_n), .start(call_%u_start),\n", cid);
        for (uint8_t p = 0; p < callee->num_params; p++) {
            v_printf("        .arg%u(call_%u_arg%u),\n", (unsigned)p, cid, (unsigned)p);
        }
        if (c_mem) {
            v_printf("        .mem_addr(call_%u_mem_addr), .mem_wdata(call_%u_mem_wdata),\n", cid, cid);
            v_printf("        .mem_we(call_%u_mem_we), .mem_rdata(mem_rdata),\n", cid);
        }
        v_printf("        .result(call_%u_result), .done(call_%u_done)\n", cid, cid);
        v_printf("    );\n");
    }

    /* Process 1: Combinational LUT / DSP / MUX Fabric */
    v_printf("\n    always @(*) begin\n");
    for (uint32_t k = 0; k < num_call_cores; k++) {
        uint32_t cid = call_cores[k];
        v_printf("        call_%u_start = 1'b0;\n", cid);
        for (uint8_t p = 0; p < g_cf.cores[cid].num_params; p++) {
            uint8_t cpb = (p < 16 && g_cf.cores[cid].hls_param_bits[p] > 0) ? g_cf.cores[cid].hls_param_bits[p] : 64;
            uint8_t cpu = (p < 16) ? g_cf.cores[cid].hls_param_unsigned[p] : 0;
            v_printf("        call_%u_arg%u = ", cid, (unsigned)p);
            v_emit_zero_lit(cpb, cpu);
            v_printf(";\n");
        }
    }
    v_printf("        next_state  = state;\n");
    v_printf("        next_result = result;\n");
    if (num_div_nodes > 0) {
        v_printf("        next_div_cnt       = div_cnt;\n");
        v_printf("        next_div_q         = div_q;\n");
        v_printf("        next_div_rem       = div_rem;\n");
        v_printf("        next_div_divisor   = div_divisor;\n");
        v_printf("        next_div_neg_q     = div_neg_q;\n");
        v_printf("        next_div_neg_r     = div_neg_r;\n");
        v_printf("        next_div_is_mod    = div_is_mod;\n");
        v_printf("        next_div_ret_state = div_ret_state;\n");
        v_printf("        next_div_target    = div_target;\n");
        v_printf("        div_abs_a          = %u'd0;\n", (unsigned)max_div_bits);
        v_printf("        div_abs_b          = %u'd0;\n", (unsigned)max_div_bits);
        v_printf("        div_trial          = %u'd0;\n", (unsigned)(max_div_bits + 1));
        v_printf("        div_final          = %u'd0;\n", (unsigned)max_div_bits);
    }
    if (has_mem) {
        v_printf("        mem_addr    = 64'd0;\n");
        v_printf("        mem_wdata   = 64'd0;\n");
        v_printf("        mem_we      = 1'b0;\n");
    }
    if (use_local_bram) {
        v_printf("        lmem_addr   = 64'd0;\n");
        v_printf("        lmem_wdata  = 64'd0;\n");
        v_printf("        lmem_we     = 1'b0;\n");
    }
    for (uint16_t f = 0; f < core->num_locals; f++) {
        v_printf("        next_ff_%u = ff_%u;\n", (unsigned)f, (unsigned)f);
    }
    if (has_tail) {
        for (uint8_t p = 0; p < core->num_params; p++) {
            v_printf("        tail_arg_%u = ff_%u;\n", (unsigned)p, (unsigned)p);
        }
    }
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_LABEL || n->op == OP_JMP || n->op == OP_BRZ || n->op == OP_BRNZ ||
            n->op == OP_BR_CMP || n->op == OP_BR_CMP_IMM || n->op == OP_FFLOP_WR ||
            n->op == OP_MEM_ST || n->op == OP_ARG || n->op == OP_CORE_TAIL || n->op == OP_RET) {
            continue;
        }
        v_printf("        w%u = ", i);
        v_emit_zero_lit(s_v_bits[i], s_v_uns[i]);
        v_printf(";\n");
    }

    v_printf("        case (state)\n");
    v_printf("            ST_IDLE: begin\n");
    v_printf("                if (%s) begin\n", use_stream ? "in_valid" : "start");
    for (uint8_t p = 0; p < core->num_params; p++) {
        v_printf("                    next_ff_%u = arg%u;\n", (unsigned)p, (unsigned)p);
    }
    v_printf("                    next_state = ST_BB1;\n");
    v_printf("                end\n");
    v_printf("            end\n");

    for (uint32_t b = 0; b < num_bb; b++) {
        v_printf("            ST_BB%u: begin\n", b + 1);
        bool explicit_jump = false;
        for (uint32_t i = s_bb_start[b]; i < s_bb_end[b]; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            switch (n->op) {
            case OP_CONST:
                v_printf("                w%u = ", i);
                v_emit_const_lit(s_v_bits[i], s_v_uns[i], g_cf.consts[n->imm]);
                v_printf(";\n");
                break;
            case OP_COPY:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b); v_printf(";\n");
                break;
            case OP_FFLOP_RD:
                v_printf("                w%u = ff_%d;\n", i, n->imm);
                break;
            case OP_FFLOP_WR:
                v_printf("                next_ff_%d = ", n->imm); emit_verilog_wire_ref(n->in0, b); v_printf(";\n");
                break;
            case OP_SDIV: case OP_SMOD: case OP_UDIV: case OP_UMOD: {
                bool is_signed = (n->op == OP_SDIV || n->op == OP_SMOD);
                bool is_mod    = (n->op == OP_SMOD || n->op == OP_UMOD);
                if (!use_seq_div) {
                    const char *ops = is_mod ? "%" : "/";
                    v_printf("                w%u = (", i);
                    emit_verilog_wire_ref(n->in1, b);
                    v_printf(" != "); v_emit_zero_lit(s_v_bits[n->in1], s_v_uns[n->in1]);
                    if (is_signed) {
                        v_printf(") ? (");
                        emit_verilog_wire_ref(n->in0, b);
                        v_printf(" %s ", ops);
                        emit_verilog_wire_ref(n->in1, b);
                        v_printf(") : ");
                    } else {
                        v_printf(") ? $signed($unsigned(");
                        emit_verilog_wire_ref(n->in0, b);
                        v_printf(") %s $unsigned(", ops);
                        emit_verilog_wire_ref(n->in1, b);
                        v_printf(")) : ");
                    }
                    v_emit_zero_lit(s_v_bits[i], s_v_uns[i]);
                    v_printf(";\n");
                } else {
                    uint32_t d_idx = 0;
                    for (uint32_t k = 0; k < num_div_nodes; k++) {
                        if (div_nodes[k] == i) { d_idx = k; break; }
                    }
                    uint8_t dw = s_v_bits[i];
                    if (dw == 0 || dw > 64) dw = 64;
                    v_printf("                if (");
                    emit_verilog_wire_ref(n->in1, b);
                    v_printf(" == "); v_emit_zero_lit(s_v_bits[n->in1], s_v_uns[n->in1]);
                    v_printf(") begin\n");
                    v_printf("                    w%u = ", i);
                    v_emit_zero_lit(dw, s_v_uns[i]);
                    v_printf(";\n");
                    if (b + 1 < num_bb) v_printf("                    next_state = ST_BB%u;\n", b + 2);
                    else                v_printf("                    next_state = ST_DONE;\n");
                    v_printf("                end else begin\n");
                    if (is_signed && (!s_v_uns[n->in0] || !s_v_uns[n->in1])) {
                        bool a_sig = !s_v_uns[n->in0];
                        bool b_sig = !s_v_uns[n->in1];
                        if (a_sig) {
                            v_printf("                    div_abs_a = (");
                            emit_verilog_wire_ref(n->in0, b);
                            v_printf(" < 0) ? (-");
                            emit_verilog_wire_ref(n->in0, b);
                            v_printf(") : ");
                            emit_verilog_wire_ref(n->in0, b);
                            v_printf(";\n");
                        } else {
                            v_printf("                    div_abs_a = ");
                            emit_verilog_wire_ref(n->in0, b);
                            v_printf(";\n");
                        }
                        if (b_sig) {
                            v_printf("                    div_abs_b = (");
                            emit_verilog_wire_ref(n->in1, b);
                            v_printf(" < 0) ? (-");
                            emit_verilog_wire_ref(n->in1, b);
                            v_printf(") : ");
                            emit_verilog_wire_ref(n->in1, b);
                            v_printf(";\n");
                        } else {
                            v_printf("                    div_abs_b = ");
                            emit_verilog_wire_ref(n->in1, b);
                            v_printf(";\n");
                        }
                        v_printf("                    next_div_neg_q = ");
                        if (a_sig && b_sig) {
                            v_printf("("); emit_verilog_wire_ref(n->in0, b);
                            v_printf(" < 0) ^ ("); emit_verilog_wire_ref(n->in1, b); v_printf(" < 0)");
                        } else if (a_sig) {
                            v_printf("("); emit_verilog_wire_ref(n->in0, b); v_printf(" < 0)");
                        } else {
                            v_printf("("); emit_verilog_wire_ref(n->in1, b); v_printf(" < 0)");
                        }
                        v_printf(";\n");
                        if (a_sig) {
                            v_printf("                    next_div_neg_r = (");
                            emit_verilog_wire_ref(n->in0, b);
                            v_printf(" < 0);\n");
                        } else {
                            v_printf("                    next_div_neg_r = 1'b0;\n");
                        }
                    } else {
                        v_printf("                    div_abs_a = $unsigned(");
                        emit_verilog_wire_ref(n->in0, b);
                        v_printf(");\n");
                        v_printf("                    div_abs_b = $unsigned(");
                        emit_verilog_wire_ref(n->in1, b);
                        v_printf(");\n");
                        v_printf("                    next_div_neg_q = 1'b0;\n");
                        v_printf("                    next_div_neg_r = 1'b0;\n");
                    }
                    v_printf("                    next_div_cnt       = 7'd%u;\n", (unsigned)max_div_bits);
                    v_printf("                    next_div_q         = div_abs_a;\n");
                    v_printf("                    next_div_rem       = %u'd0;\n", (unsigned)max_div_bits);
                    v_printf("                    next_div_divisor   = div_abs_b;\n");
                    v_printf("                    next_div_is_mod    = 1'b%u;\n", is_mod ? 1u : 0u);
                    if (b + 1 < num_bb) v_printf("                    next_div_ret_state = ST_BB%u;\n", b + 2);
                    else                v_printf("                    next_div_ret_state = ST_DONE;\n");
                    v_printf("                    next_div_target    = 8'd%u;\n", (unsigned)d_idx);
                    v_printf("                    next_state         = ST_DIV;\n");
                    v_printf("                end\n");
                    explicit_jump = true;
                }
                break;
            }
            case OP_ADD: case OP_SUB: case OP_MUL:
            case OP_AND: case OP_OR: case OP_XOR: case OP_SHL: case OP_ASR: {
                const char *ops = (n->op==OP_ADD)?"+":(n->op==OP_SUB)?"-":(n->op==OP_MUL)?"*":
                                  (n->op==OP_AND)?"&":(n->op==OP_OR)?"|":(n->op==OP_XOR)?"^":
                                  (n->op==OP_SHL)?"<<":">>>";
                v_printf("                w%u = ", i);
                emit_verilog_wire_ref(n->in0, b);
                v_printf(" %s ", ops);
                emit_verilog_wire_ref(n->in1, b);
                v_printf(";\n");
                break;
            }
            case OP_LSR: {
                v_printf("                w%u = $signed($unsigned(", i);
                emit_verilog_wire_ref(n->in0, b);
                v_printf(") >> $unsigned(");
                emit_verilog_wire_ref(n->in1, b);
                v_printf("));\n");
                break;
            }
            case OP_NEG:
                v_printf("                w%u = -", i); emit_verilog_wire_ref(n->in0, b); v_printf(";\n");
                break;
            case OP_BITNOT:
                v_printf("                w%u = ~", i); emit_verilog_wire_ref(n->in0, b); v_printf(";\n");
                break;
            case OP_LNOT:
                v_printf("                w%u = (", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" == 0) ? 1'b1 : 1'b0;\n");
                break;
            case OP_ABS:
                v_printf("                w%u = (", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" < 0) ? -"); emit_verilog_wire_ref(n->in0, b);
                v_printf(" : "); emit_verilog_wire_ref(n->in0, b); v_printf(";\n");
                break;
            case OP_CLZ: {
                uint8_t cw = s_v_bits[n->in0 != WIRE_NONE ? n->in0 : i];
                if (cw == 0 || cw > 64) cw = 64;
                v_printf("                w%u =\n", i);
                for (unsigned bit = 0; bit < cw; bit++) {
                    v_printf("                    (");
                    emit_verilog_wire_ref(n->in0, b);
                    v_printf("[%u]) ? %u'd%u :\n", cw - 1u - bit, (unsigned)s_v_bits[i], bit);
                }
                v_printf("                    %u'd%u;\n", (unsigned)s_v_bits[i], (unsigned)cw);
                break;
            }
            case OP_ADD_IMM:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" + 64'sd%d;\n", n->imm);
                break;
            case OP_SUB_IMM:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" - 64'sd%d;\n", n->imm);
                break;
            case OP_SHL_IMM:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" << %u;\n", (unsigned)n->aux);
                break;
            case OP_ASR_IMM:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" >>> %u;\n", (unsigned)n->aux);
                break;
            case OP_LSR_IMM:
                v_printf("                w%u = $signed($unsigned(", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(") >> %u);\n", (unsigned)n->aux);
                break;
            case OP_AND_IMM:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" & 64'h%016llx;\n", (unsigned long long)g_cf.consts[n->imm]);
                break;
            case OP_DSP_MADD:
                v_printf("                w%u = (", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" * "); emit_verilog_wire_ref(n->in1, b);
                v_printf(") + "); emit_verilog_wire_ref(n->in2, b); v_printf(";\n");
                break;
            case OP_DSP_MSUB:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in2, b);
                v_printf(" - ("); emit_verilog_wire_ref(n->in0, b);
                v_printf(" * "); emit_verilog_wire_ref(n->in1, b); v_printf(");\n");
                break;
            case OP_DSP_ADD_SHL:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" + ("); emit_verilog_wire_ref(n->in1, b);
                v_printf(" << %u);\n", (unsigned)n->aux);
                break;
            case OP_DSP_ADD_ASR:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(" + ("); emit_verilog_wire_ref(n->in1, b);
                v_printf(" >>> %u);\n", (unsigned)n->aux);
                break;
            case OP_MUX_TST1:
                v_printf("                w%u = ((", i); emit_verilog_wire_ref(n->in2, b);
                v_printf(" & 64'sd1) == 64'sd0) ? "); emit_verilog_wire_ref(n->in0, b);
                v_printf(" : ("); emit_verilog_wire_ref(n->in1, b);
                v_printf(" + 64'sd%u);\n", (unsigned)n->aux);
                break;
            case OP_MUX:
                v_printf("                w%u = (", i); emit_verilog_wire_ref(n->in2, b);
                v_printf(" != 64'sd0) ? "); emit_verilog_wire_ref(n->in0, b);
                v_printf(" : "); emit_verilog_wire_ref(n->in1, b); v_printf(";\n");
                break;
            case OP_MUX_CMP_IMM: {
                bool uns = false;
                const char *cc = v_cc_op(n->aux, &uns);
                v_printf("                w%u = (%s(", i, uns ? "$unsigned" : "");
                emit_verilog_wire_ref(n->in2, b);
                v_printf(") %s %s64'd%d) ? ", cc, uns ? "" : "64'sd", n->imm);
                emit_verilog_wire_ref(n->in0, b);
                v_printf(" : "); emit_verilog_wire_ref(n->in1, b); v_printf(";\n");
                break;
            }
            case OP_CMP: case OP_CMP_IMM: {
                bool uns = false;
                const char *cc = v_cc_op(n->aux, &uns);
                v_printf("                w%u = (", i);
                if (uns) v_printf("$unsigned(");
                emit_verilog_wire_ref(n->in0, b);
                if (uns) v_printf(")");
                v_printf(" %s ", cc);
                if (n->op == OP_CMP) {
                    if (uns) v_printf("$unsigned(");
                    emit_verilog_wire_ref(n->in1, b);
                    if (uns) v_printf(")");
                } else {
                    v_printf("%s%d", uns ? "64'd" : "64'sd", n->imm);
                }
                v_printf(") ? 1'b1 : 1'b0;\n");
                break;
            }
            case OP_SXTB:
                v_printf("                w%u = $signed(", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(s_v_bits[n->in0] >= 8 ? "[7:0]);\n" : ");\n");
                break;
            case OP_SXTH:
                v_printf("                w%u = $signed(", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(s_v_bits[n->in0] >= 16 ? "[15:0]);\n" : ");\n");
                break;
            case OP_SXTW:
                v_printf("                w%u = $signed(", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(s_v_bits[n->in0] >= 32 ? "[31:0]);\n" : ");\n");
                break;
            case OP_UXTB:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(s_v_bits[n->in0] >= 8 ? "[7:0];\n" : ";\n");
                break;
            case OP_UXTH:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(s_v_bits[n->in0] >= 16 ? "[15:0];\n" : ";\n");
                break;
            case OP_UXTW:
                v_printf("                w%u = ", i); emit_verilog_wire_ref(n->in0, b);
                v_printf(s_v_bits[n->in0] >= 32 ? "[31:0];\n" : ";\n");
                break;
            case OP_STACK_ADDR:
                v_printf("                w%u = 64'sd%d;\n", i, n->imm);
                break;
            case OP_MEM_LD: {
                const char *abus = use_local_bram ? "lmem_addr" : "mem_addr";
                const char *rbus = use_local_bram ? "lmem_rdata" : "mem_rdata";
                v_printf("                %s = ", abus); emit_verilog_wire_ref(n->in0, b);
                if (n->in1 != WIRE_NONE) {
                    v_printf(" + ("); emit_verilog_wire_ref(n->in1, b);
                    v_printf(" << %u)", (unsigned)MEM_AUX_SCALE(n->aux));
                }
                if (n->imm != 0) v_printf(" + 64'sd%d", n->imm);
                v_printf(";\n");
                uint8_t mk = MEM_AUX_KIND(n->aux);
                if (use_local_bram && (mk == MEM_I32 || mk == MEM_U32)) {
                    v_printf("                w%u = %s(%s[2] ? %s[63:32] : %s[31:0]);\n",
                             i, mk == MEM_I32 ? "$signed" : "", abus, rbus, rbus);
                } else if (use_local_bram && (mk == MEM_I16 || mk == MEM_U16)) {
                    v_printf("                w%u = %s((%s[2:1] == 2'd0) ? %s[15:0] : (%s[2:1] == 2'd1) ? %s[31:16] : (%s[2:1] == 2'd2) ? %s[47:32] : %s[63:48]);\n",
                             i, mk == MEM_I16 ? "$signed" : "", abus, rbus, abus, rbus, abus, rbus, rbus);
                } else if (use_local_bram && (mk == MEM_I8 || mk == MEM_U8)) {
                    v_printf("                w%u = %s(%s[(%s[2:0] * 8) +: 8]);\n",
                             i, mk == MEM_I8 ? "$signed" : "", rbus, abus);
                } else {
                    v_printf("                w%u = $signed(%s);\n", i, rbus);
                }
                break;
            }
            case OP_MEM_ST: {
                const char *abus = use_local_bram ? "lmem_addr" : "mem_addr";
                const char *wbus = use_local_bram ? "lmem_wdata" : "mem_wdata";
                const char *ebus = use_local_bram ? "lmem_we" : "mem_we";
                v_printf("                %s  = ", abus); emit_verilog_wire_ref(n->in0, b);
                if (n->in1 != WIRE_NONE) {
                    v_printf(" + ("); emit_verilog_wire_ref(n->in1, b);
                    v_printf(" << %u)", (unsigned)MEM_AUX_SCALE(n->aux));
                }
                if (n->imm != 0) v_printf(" + 64'sd%d", n->imm);
                v_printf(";\n");
                uint8_t mk = MEM_AUX_KIND(n->aux);
                if (use_local_bram && (mk == MEM_I32 || mk == MEM_U32)) {
                    v_printf("                %s = %s[2] ? {", wbus, abus);
                    emit_verilog_wire_ref(n->in2, b);
                    v_printf("[31:0], lmem_rdata[31:0]} : {lmem_rdata[63:32], ");
                    emit_verilog_wire_ref(n->in2, b);
                    v_printf("[31:0]};\n");
                } else if (use_local_bram && (mk == MEM_I16 || mk == MEM_U16)) {
                    v_printf("                %s = (lmem_rdata & ~(64'hFFFF << (%s[2:1] * 16))) | ({48'd0, ", wbus, abus);
                    emit_verilog_wire_ref(n->in2, b);
                    v_printf("[15:0]} << (%s[2:1] * 16));\n", abus);
                } else if (use_local_bram && (mk == MEM_I8 || mk == MEM_U8)) {
                    v_printf("                %s = (lmem_rdata & ~(64'hFF << (%s[2:0] * 8))) | ({56'd0, ", wbus, abus);
                    emit_verilog_wire_ref(n->in2, b);
                    v_printf("[7:0]} << (%s[2:0] * 8));\n", abus);
                } else {
                    v_printf("                %s = ", wbus); emit_verilog_wire_ref(n->in2, b); v_printf(";\n");
                }
                v_printf("                %s    = 1'b1;\n", ebus);
                break;
            }
            case OP_GLOB_ADDR:
            case OP_STR_ADDR:
                v_printf("                w%u = 64'sd%d;\n", i, n->imm);
                break;
            case OP_EXTERN_CALL:
                v_printf("                w%u = 64'sd0;\n", i);
                break;
            case OP_ARG:
                if (has_tail) {
                    v_printf("                tail_arg_%u = ", (unsigned)(n->aux & 0xF));
                    emit_verilog_wire_ref(n->in0, b); v_printf(";\n");
                }
                break;
            case OP_CORE_TAIL:
                for (uint8_t p = 0; p < core->num_params; p++) {
                    v_printf("                next_ff_%u = tail_arg_%u;\n", (unsigned)p, (unsigned)p);
                }
                v_printf("                next_state = ST_BB1;\n");
                explicit_jump = true;
                break;
            case OP_CORE_CALL:
                v_printf("                call_%u_start = 1'b1;\n", (unsigned)n->imm);
                v_printf("                next_state = ST_CALL_%u;\n", i);
                explicit_jump = true;
                break;
            case OP_JMP:
                v_printf("                next_state = ST_BB%u;\n", s_lbl_to_bb[n->imm]);
                explicit_jump = true;
                break;
            case OP_BRZ: case OP_BRNZ:
                v_printf("                if ("); emit_verilog_wire_ref(n->in0, b);
                v_printf(" %s 0) next_state = ST_BB%u;\n",
                         n->op == OP_BRZ ? "==" : "!=", s_lbl_to_bb[n->imm]);
                if (b + 1 < num_bb) v_printf("                else next_state = ST_BB%u;\n", b + 2);
                else                v_printf("                else next_state = ST_DONE;\n");
                explicit_jump = true;
                break;
            case OP_BR_CMP: case OP_BR_CMP_IMM: {
                bool uns = false;
                const char *cc = v_cc_op(n->aux, &uns);
                v_printf("                if (");
                if (uns) v_printf("$unsigned(");
                emit_verilog_wire_ref(n->in0, b);
                if (uns) v_printf(")");
                v_printf(" %s ", cc);
                if (n->op == OP_BR_CMP) {
                    if (uns) v_printf("$unsigned(");
                    emit_verilog_wire_ref(n->in1, b);
                    if (uns) v_printf(")");
                } else {
                    v_printf("%s%u", uns ? "64'd" : "64'sd", (unsigned)n->next);
                }
                v_printf(") next_state = ST_BB%u;\n", s_lbl_to_bb[n->imm]);
                if (b + 1 < num_bb) v_printf("                else next_state = ST_BB%u;\n", b + 2);
                else                v_printf("                else next_state = ST_DONE;\n");
                explicit_jump = true;
                break;
            }
            case OP_RET:
                if (n->in0 != WIRE_NONE) {
                    v_printf("                next_result = "); emit_verilog_wire_ref(n->in0, b); v_printf(";\n");
                }
                v_printf("                next_state = ST_DONE;\n");
                explicit_jump = true;
                break;
            default:
                fprintf(stderr, "cfabric: verilog HLS: unsupported IR opcode %u in core '%s' (node %u)\n",
                        (unsigned)n->op, core->name, i);
                v_printf("                /* UNSUPPORTED IR opcode %u (node %u) */\n", (unsigned)n->op, i);
                break;
            }
        }
        if (!explicit_jump) {
            if (b + 1 < num_bb) v_printf("                next_state = ST_BB%u;\n", b + 2);
            else                v_printf("                next_state = ST_DONE;\n");
        }
        v_printf("            end\n");
    }

    for (uint32_t k = 0; k < num_call_nodes; k++) {
        uint32_t ci = call_nodes[k];
        uint32_t cb = call_node_bb[k];
        uint32_t cid = (uint32_t)g_cf.nodes[ci].imm;
        v_printf("            ST_CALL_%u: begin\n", ci);
        if (core_uses_mem(cid)) {
            v_printf("                mem_addr  = call_%u_mem_addr;\n", cid);
            v_printf("                mem_wdata = call_%u_mem_wdata;\n", cid);
            v_printf("                mem_we    = call_%u_mem_we;\n", cid);
        }
        v_printf("                if (call_%u_done) begin\n", cid);
        v_printf("                    w%u = call_%u_result;\n", ci, cid);
        if (cb + 1 < num_bb) {
            v_printf("                    next_state = ST_BB%u;\n", cb + 2);
        } else {
            v_printf("                    next_state = ST_DONE;\n");
        }
        v_printf("                end\n");
        v_printf("            end\n");
    }
    if (num_div_nodes > 0) {
        uint8_t W = max_div_bits;
        v_printf("            ST_DIV: begin\n");
        v_printf("                div_trial = {1'b0, div_rem[%u:0], div_q[%u]} - {1'b0, div_divisor};\n",
                 (unsigned)(W - 2), (unsigned)(W - 1));
        v_printf("                if (!div_trial[%u]) begin\n", (unsigned)W);
        v_printf("                    next_div_rem = div_trial[%u:0];\n", (unsigned)(W - 1));
        v_printf("                    next_div_q   = {div_q[%u:0], 1'b1};\n", (unsigned)(W - 2));
        v_printf("                end else begin\n");
        v_printf("                    next_div_rem = {div_rem[%u:0], div_q[%u]};\n",
                 (unsigned)(W - 2), (unsigned)(W - 1));
        v_printf("                    next_div_q   = {div_q[%u:0], 1'b0};\n", (unsigned)(W - 2));
        v_printf("                end\n");
        v_printf("                if (div_cnt == 7'd1) begin\n");
        v_printf("                    div_final  = div_is_mod ? (div_neg_r ? -next_div_rem : next_div_rem)\n");
        v_printf("                                            : (div_neg_q ? -next_div_q : next_div_q);\n");
        v_printf("                    next_state = div_ret_state;\n");
        v_printf("                end else begin\n");
        v_printf("                    next_div_cnt = div_cnt - 7'd1;\n");
        v_printf("                end\n");
        v_printf("            end\n");
    }
    v_printf("            ST_DONE: begin\n");
    if (use_stream) {
        if (fast_stream) {
            v_printf("                if (out_ready) begin\n");
            v_printf("                    if (in_valid) begin\n");
            for (uint8_t p = 0; p < core->num_params; p++) {
                v_printf("                        next_ff_%u = arg%u;\n", (unsigned)p, (unsigned)p);
            }
            v_printf("                        next_state = ST_BB1;\n");
            v_printf("                    end else begin\n");
            v_printf("                        next_state = ST_IDLE;\n");
            v_printf("                    end\n");
            v_printf("                end\n");
        } else {
            v_printf("                if (out_ready) next_state = ST_IDLE;\n");
        }
    } else {
        v_printf("                if (!start) next_state = ST_IDLE;\n");
    }
    v_printf("            end\n");
    v_printf("            default: next_state = ST_IDLE;\n");
    v_printf("        endcase\n");
    v_printf("    end\n\n");

    /* Process 2: Clocked Flip-Flop Bank */
    v_printf("    always @(posedge clk or negedge rst_n) begin\n");
    v_printf("        if (!rst_n) begin\n");
    v_printf("            state  <= ST_IDLE;\n");
    v_printf("            result <= "); v_emit_zero_lit(ret_bits, ret_uns); v_printf(";\n");
    if (!use_stream) v_printf("            done   <= 1'b0;\n");
    for (uint16_t f = 0; f < core->num_locals; f++) {
        v_printf("            ff_%u <= ", (unsigned)f);
        v_emit_zero_lit(s_ff_bits[f], s_ff_uns[f]);
        v_printf(";\n");
    }
    if (num_div_nodes > 0) {
        v_printf("            div_cnt       <= 7'd0;\n");
        v_printf("            div_q         <= %u'd0;\n", (unsigned)max_div_bits);
        v_printf("            div_rem       <= %u'd0;\n", (unsigned)max_div_bits);
        v_printf("            div_divisor   <= %u'd0;\n", (unsigned)max_div_bits);
        v_printf("            div_neg_q     <= 1'b0;\n");
        v_printf("            div_neg_r     <= 1'b0;\n");
        v_printf("            div_is_mod    <= 1'b0;\n");
        v_printf("            div_ret_state <= ST_IDLE;\n");
        v_printf("            div_target    <= 8'd0;\n");
    }
    for (uint32_t i = start; i < end; i++) {
        if (s_cross_bb[i]) {
            v_printf("            r_w%u <= ", i);
            v_emit_zero_lit(s_v_bits[i], s_v_uns[i]);
            v_printf(";\n");
        }
    }
    v_printf("        end else begin\n");
    v_printf("            state  <= next_state;\n");
    v_printf("            result <= next_result;\n");
    if (!use_stream) v_printf("            done   <= (next_state == ST_DONE);\n");
    if (use_local_bram) {
        v_printf("            if (lmem_we) lmem[lmem_addr[%u:3]] <= lmem_wdata;\n",
                 (unsigned)(lmem_aw + 2));
    }
    for (uint16_t f = 0; f < core->num_locals; f++) {
        v_printf("            ff_%u <= next_ff_%u;\n", (unsigned)f, (unsigned)f);
    }
    if (num_div_nodes > 0) {
        v_printf("            div_cnt       <= next_div_cnt;\n");
        v_printf("            div_q         <= next_div_q;\n");
        v_printf("            div_rem       <= next_div_rem;\n");
        v_printf("            div_divisor   <= next_div_divisor;\n");
        v_printf("            div_neg_q     <= next_div_neg_q;\n");
        v_printf("            div_neg_r     <= next_div_neg_r;\n");
        v_printf("            div_is_mod    <= next_div_is_mod;\n");
        v_printf("            div_ret_state <= next_div_ret_state;\n");
        v_printf("            div_target    <= next_div_target;\n");
        v_printf("            if (state == ST_DIV && div_cnt == 7'd1) begin\n");
        v_printf("                case (div_target)\n");
        for (uint32_t k = 0; k < num_div_nodes; k++) {
            uint32_t di = div_nodes[k];
            v_printf("                    8'd%u: r_w%u <= div_final[%u:0];\n",
                     k, di, (unsigned)(s_v_bits[di] - 1));
        }
        v_printf("                    default: ;\n");
        v_printf("                endcase\n");
        v_printf("            end\n");
    }
    for (uint32_t i = start; i < end; i++) {
        if (s_cross_bb[i]) {
            v_printf("            if (state == ST_BB%u) r_w%u <= w%u;\n", s_node_bb[i] + 1, i, i);
        }
        const Node *pn = &g_cf.nodes[i];
        if (!(pn->flags & FLAG_DEAD) && pn->op == OP_EXTERN_CALL &&
            strcmp(g_cf.externs[pn->imm].name, "printf") == 0) {
            /* Emit simulation-only $display for the first formatted argument (aux == 1). */
            for (uint32_t j = i; j > start; j--) {
                const Node *an = &g_cf.nodes[j - 1];
                if (s_node_bb[j - 1] != s_node_bb[i]) break;
                if (!(an->flags & FLAG_DEAD) && an->op == OP_ARG && (an->aux & 0x3Fu) == 1) {
                    v_printf("`ifndef SYNTHESIS\n");
                    v_printf("            // synthesis translate_off\n");
                    v_printf("            if (state == ST_BB%u) $display(\"PRINTF=%%0d\", ", s_node_bb[i] + 1);
                    emit_verilog_wire_ref(an->in0, s_node_bb[i]);
                    v_printf(");\n");
                    v_printf("            // synthesis translate_on\n");
                    v_printf("`endif\n");
                    break;
                }
            }
        }
        for (uint32_t k = 0; k < num_call_nodes; k++) {
            uint32_t ci = call_nodes[k];
            uint32_t cid = (uint32_t)g_cf.nodes[ci].imm;
            if (s_cross_bb[ci]) {
                v_printf("            if (state == ST_CALL_%u && call_%u_done) r_w%u <= call_%u_result;\n",
                         ci, cid, ci, cid);
            }
        }
    }
    v_printf("        end\n");
    v_printf("    end\n");
    v_printf("endmodule\n\n");
}

void cf_verilog_emit(int out_fd) {
    s_vfd  = out_fd;
    s_vlen = 0;
    v_printf("// Generated by CFabric HLS Verilog-2001 Backend\n");
    v_printf("// 2-Process Verilator-Clean FSMD (Combinational LUT/DSP/MUX + Clocked Flip-Flops)\n\n");

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || core->state == CF_CORE_PRUNED) continue;
        if (strcmp(core->name, "__cf_init_globals") == 0) continue;
        emit_verilog_core(core);
        core->state = CF_CORE_EMITTED;
    }
    cf_unit_transition(CF_UNIT_EMITTED);
    v_flush();
}

void cf_verilog_emit_tb(int out_fd) {
    s_vfd  = out_fd;
    s_vlen = 0;
    const IPCore *top = NULL;
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || core->state == CF_CORE_PRUNED) continue;
        if (strcmp(core->name, "__cf_init_globals") == 0) continue;
        if (core->hls_kernel) { top = core; break; }
        if (!top || strcmp(core->name, "main") == 0) top = core;
    }
    if (!top) return;

    uint8_t param_bits[MAX_CALL_ARGS];
    uint8_t param_uns[MAX_CALL_ARGS];
    uint8_t ret_bits = 64, ret_uns = 0;
    compute_core_widths(top, param_bits, param_uns, &ret_bits, &ret_uns);

    bool top_has_mem = core_uses_mem((uint32_t)(top - g_cf.cores));
    bool top_stream  = top->hls_stream || (g_cf.cli_flags & CLI_VERILOG_STREAM);
    v_printf("// Auto-generated Verilator-clean Testbench for %s\n", top->name);
    v_printf("module tb_%s;\n", top->name);
    v_printf("    reg clk;\n");
    v_printf("    reg rst_n;\n");
    if (top_stream) {
        v_printf("    reg in_valid;\n");
        v_printf("    wire in_ready;\n");
    } else {
        v_printf("    reg start;\n");
    }
    for (uint8_t p = 0; p < top->num_params; p++) {
        v_printf("    reg ");
        v_emit_decl_type(param_bits[p], param_uns[p]);
        v_printf(" arg%u;\n", (unsigned)p);
    }
    if (top_has_mem) {
        v_printf("    wire [63:0] mem_addr;\n");
        v_printf("    wire [63:0] mem_wdata;\n");
        v_printf("    wire        mem_we;\n");
        v_printf("    wire [63:0] mem_rdata;\n");
        v_printf("    reg  [63:0] mem [0:1023];\n");
        v_printf("    assign mem_rdata = mem[mem_addr[12:3]];\n");
        v_printf("    always @(posedge clk) if (mem_we) mem[mem_addr[12:3]] <= mem_wdata;\n");
    }
    if (top_stream) {
        v_printf("    wire out_valid;\n");
        v_printf("    reg  out_ready;\n");
    } else {
        v_printf("    wire done;\n");
    }
    v_printf("    wire ");
    v_emit_decl_type(ret_bits, ret_uns);
    v_printf(" result;\n");
    v_printf("    always #5 clk = ~clk;\n\n");
    v_printf("    %s dut (\n", top->name);
    v_printf("        .clk(clk),\n        .rst_n(rst_n),\n");
    if (top_stream) {
        v_printf("        .in_valid(in_valid),\n        .in_ready(in_ready),\n");
    } else {
        v_printf("        .start(start),\n");
    }
    for (uint8_t p = 0; p < top->num_params; p++) {
        v_printf("        .arg%u(arg%u),\n", (unsigned)p, (unsigned)p);
    }
    if (top_has_mem) {
        v_printf("        .mem_addr(mem_addr),\n        .mem_wdata(mem_wdata),\n");
        v_printf("        .mem_we(mem_we),\n        .mem_rdata(mem_rdata),\n");
    }
    if (top_stream) {
        v_printf("        .out_valid(out_valid),\n        .out_ready(out_ready),\n");
    } else {
        v_printf("        .done(done),\n");
    }
    v_printf("        .result(result)\n    );\n\n");
    v_printf("    initial begin\n");
    if (top_has_mem) {
        v_printf("        integer mi;\n");
        v_printf("        for (mi = 0; mi < 1024; mi = mi + 1) mem[mi] = 64'd0;\n");
        for (uint32_t off = 0; off < g_cf.data_used && (off >> 3) < 1024; off += 8) {
            uint64_t val = 0;
            uint32_t rem = g_cf.data_used - off;
            memcpy(&val, &g_cf.data_arena[off], rem < 8 ? rem : 8);
            if (val != 0) {
                v_printf("        mem[%u] = 64'h%016llx;\n", off >> 3, (unsigned long long)val);
            }
        }
    }
    v_printf("        clk = 0; rst_n = 0; %s = 0;%s\n",
             top_stream ? "in_valid" : "start",
             top_stream ? " out_ready = 1;" : "");
    for (uint8_t p = 0; p < top->num_params; p++) {
        v_printf("        arg%u = ", (unsigned)p);
        v_emit_zero_lit(param_bits[p], param_uns[p]);
        v_printf(";\n");
    }
    v_printf("        $dumpfile(\"%s.vcd\");\n", top->name);
    v_printf("        $dumpvars(0, tb_%s);\n", top->name);
    v_printf("        #12 rst_n = 1; %s = 1;\n", top_stream ? "in_valid" : "start");
    v_printf("        #10 %s = 0;\n", top_stream ? "in_valid" : "start");
    v_printf("        wait(%s);\n", top_stream ? "out_valid" : "done");
    v_printf("        #10 $display(\"RESULT=%%0d\", result);\n");
    v_printf("        $finish;\n");
    v_printf("    end\n");
    v_printf("endmodule\n");
    v_flush();
}
