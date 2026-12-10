/* ============================================================================
 * CFabric — Debug netlist dump
 *
 * One line per live node, grouped by IP core.  This used to live in main.c,
 * where it could only ever see the state left by the last compilation.  Moving
 * it here lets the linker dump each translation unit as it is compiled
 * (`CF_LINK_NETLIST=<path>`, see src/link_api.c), which is what
 * tools/netlist_graph.py needs to draw a whole linked program like Doom.
 *
 * The format is a de-facto interface (tests/test_tooling.py and the tools parse
 * it), so keep it byte-compatible with the original.
 * ============================================================================ */
#include "cfabric_ir.h"

#include <stdio.h>
#include <string.h>

const char *cf_op_name(uint8_t op) {
    static const char *names[] = {
        "NOP","CONST","COPY","ADD","SUB","MUL","SDIV","SMOD","UDIV","UMOD",
        "AND","OR","XOR","SHL","ASR","LSR","NEG","BITNOT","LNOT","ABS","POPCNT","CTZ","CMP",
        "SXTB","SXTH","SXTW","UXTB","UXTH","UXTW",
        "MUX","MUX_CMP_IMM","MUX_TST1","DSP_MADD","DSP_MSUB","DSP_ADD_SHL","DSP_ADD_ASR","SMULH","MULHI32",
        "SHL_IMM","ASR_IMM","LSR_IMM","AND_IMM","ADD_IMM","SUB_IMM","CMP_IMM",
        "FADD","FSUB","FMUL","FDIV","FNEG","FABS","FSQRT","FFLOOR","FMIN","FMAX","FCMP",
        "DSP_FMADD","DSP_FMSUB","ITOF","UTOF","FTOI","FTOU","F32_TO_F64","F64_TO_F32",
        "FFLOP_RD","FFLOP_WR","STACK_ADDR","GLOB_ADDR","STR_ADDR","CORE_ADDR","MEM_LD","MEM_ST",
        "LABEL","JMP","BRZ","BRNZ","BR_CMP","BR_CMP_IMM","BR_FCMP",
        "ARG","CORE_CALL","CORE_TAIL","EXTERN_CALL","CALL_IND","RET","VA_BASE",
        "VLOAD","VSTORE","VSPLAT","VADD","VSUB","VMUL","VFMA","VBIT","VMIN","VMAX","VCMPEQZ","VHSUM","VPADAL",
        "PEEK8","PEEK32","PEEK64","POKE8","POKE32","POKE64",
        "INB","OUTB","OUTW","TIMER_TICKS","TIMER_FREQ","WFI","POWEROFF",
        "LABEL_ADDR","JMP_IND","SWITCH_TBL","ATOMIC_LD","ATOMIC_ST","ATOMIC_ADD","COMPILER_BARRIER","BREAKPOINT","CLZ","ALLOCA",
        "ATOMIC_RMW","ATOMIC_CAS","ATOMIC_FENCE","TLS_ADDR","MEM_BLOCK","ASM_FIXED","ARM64_ASM_REG",
        "ASM_BYTES","X86_ASM_STAGE","X86_ASM_STORE","RET_ADDR",
        "X87","ARM64_PTRAUTH"
    };
    /* A positional table silently misattributes every name after a missing
     * entry, which is exactly how VMIN/VMAX/SWITCH_TBL went unnoticed.
     * Dividing by zero here is a compile-time error if they ever drift. */
    enum { cf_op_names_match_enum = 1 / (sizeof(names) / sizeof(names[0]) == OP_COUNT) };
    return (op < OP_COUNT && names[op]) ? names[op] : "?";
}

void cf_fmt_reg(uint8_t reg, int arch, char *buf) {
    static const char *x64_gpr[16] = {
        "rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi",
        "r8","r9","r10","r11","r12","r13","r14","r15"
    };
    static const char *rv_gpr[32] = {
        "zero","ra","sp","gp","tp","t0","t1","t2",
        "s0","s1","a0","a1","a2","a3","a4","a5",
        "a6","a7","s2","s3","s4","s5","s6","s7",
        "s8","s9","s10","s11","t3","t4","t5","t6"
    };
    static const char *rv_fpr[32] = {
        "ft0","ft1","ft2","ft3","ft4","ft5","ft6","ft7",
        "fs0","fs1","fa0","fa1","fa2","fa3","fa4","fa5",
        "fa6","fa7","fs2","fs3","fs4","fs5","fs6","fs7",
        "fs8","fs9","fs10","fs11","ft8","ft9","ft10","ft11"
    };
    if (reg == REG_NONE)    { strcpy(buf, "-"); return; }
    if (reg == REG_SPILLED) { strcpy(buf, "SPILL"); return; }
    if (REG_IS_FP(reg)) {
        unsigned fn = (unsigned)REG_FP_NUM(reg);
        if (arch == ARCH_ARM64)     sprintf(buf, "d%u", fn);
        else if (arch == ARCH_RV64) strcpy(buf, (fn < 32) ? rv_fpr[fn] : "?");
        else                        sprintf(buf, "xmm%u", fn);
        return;
    }
    if (arch == ARCH_ARM64)     sprintf(buf, "x%u", (unsigned)reg);
    else if (arch == ARCH_RV64) strcpy(buf, (reg < 32) ? rv_gpr[reg] : "?");
    else                        strcpy(buf, (reg < 16) ? x64_gpr[reg] : "?");
}

void cf_netlist_dump(FILE *f, const char *tu_label) {
    if (!f) return;
    if (tu_label)
        fprintf(f, "=== TU: %s ===\n", tu_label);
    if (g_cf.cli_flags & CLI_TIMING) cf_compute_timing();
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (!cf_core_has_body(core)) continue;
        if (g_cf.cli_flags & CLI_HEATMAP) cf_compute_core_heat(core);
        fprintf(f, "=== IP Core: %s (int_flops=%u fp_flops=%u spills=%u stack=%uB) ===\n",
                core->name, core->num_int_flops, core->num_fp_flops, core->num_spills,
                core->local_mem_bytes);
        for (uint32_t i = core->start_node; i < core->end_node; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            char rbuf[16];
            cf_fmt_reg(n->reg, g_cf.target_arch, rbuf);
            fprintf(f, "  w%-4u %-13s in=(", i, cf_op_name(n->op));
            if (n->in0 == WIRE_NONE) fprintf(f, "-,"); else fprintf(f, "%u,", n->in0);
            if (n->in1 == WIRE_NONE) fprintf(f, "-,"); else fprintf(f, "%u,", n->in1);
            if (n->in2 == WIRE_NONE) fprintf(f, "-)"); else fprintf(f, "%u)", n->in2);
            fprintf(f, " reg=%-5s", rbuf);
            if (n->op == OP_CONST && !(n->flags & FLAG_FLOAT)) {
                fprintf(f, " val=%lld", (long long)g_cf.consts[n->imm]);
            } else if (n->op == OP_FFLOP_RD || n->op == OP_FFLOP_WR) {
                fprintf(f, " slot=%d", n->imm);
            } else if (n->op == OP_CMP_IMM || n->op == OP_MUX_CMP_IMM) {
                fprintf(f, " k=%lld cc=%u", (long long)n->imm, n->aux);
            } else if (n->op == OP_LABEL || n->op == OP_JMP || n->op == OP_BRZ ||
                       n->op == OP_BRNZ || n->op == OP_BR_CMP ||
                       n->op == OP_BR_CMP_IMM || n->op == OP_BR_FCMP) {
                fprintf(f, " L%d", n->imm);
                if (n->op == OP_BR_CMP_IMM)
                    fprintf(f, " k=%lld cc=%u", (long long)(uint16_t)n->next, n->aux);
            } else if (n->op == OP_EXTERN_CALL) {
                fprintf(f, " extern=%s", g_cf.externs[n->imm].name);
            } else if (n->op == OP_CORE_CALL || n->op == OP_CORE_TAIL) {
                fprintf(f, " core=%s", g_cf.cores[n->imm].name);
            }
            if (g_cf.cli_flags & CLI_HEATMAP) {
                uint32_t lat = cf_op_latency(n->op);
                fprintf(f, " heat=%u cost=%u", g_cf_node_heat[i], g_cf_node_heat[i] * lat);
            }
            if (g_cf.cli_flags & CLI_TIMING) {
                uint32_t sh = cf_timing_short(i);
                if (sh == CF_TIMING_NONE) fprintf(f, " long=%u short=-", cf_timing_long(i));
                else fprintf(f, " long=%u short=%u", cf_timing_long(i), sh);
            }
            fprintf(f, "\n");
        }
    }
}

bool cf_ir_validate(const char *stage) {
    if (g_cf.node_count > MAX_NODES) {
        fprintf(stderr, "[cfabric IR error] (%s) node_count %u exceeds MAX_NODES %u\n",
                stage ? stage : "unknown", g_cf.node_count, MAX_NODES);
        return false;
    }
    if (g_cf.core_count > MAX_CORES) {
        fprintf(stderr, "[cfabric IR error] (%s) core_count %u exceeds MAX_CORES %u\n",
                stage ? stage : "unknown", g_cf.core_count, MAX_CORES);
        return false;
    }
    for (uint32_t i = 0; i < g_cf.node_count; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_CONST) {
            if (n->imm < 0 || (uint32_t)n->imm >= g_cf.const_count) {
                fprintf(stderr, "[cfabric IR error] (%s) node %u OP_CONST imm=%d out of range [0, %u)\n",
                        stage ? stage : "unknown", i, n->imm, g_cf.const_count);
                return false;
            }
        } else if (n->op == OP_CORE_CALL || n->op == OP_CORE_TAIL) {
            if (n->imm < 0 || (uint32_t)n->imm >= g_cf.core_count) {
                fprintf(stderr, "[cfabric IR error] (%s) node %u %s imm=%d out of range [0, %u)\n",
                        stage ? stage : "unknown", i, cf_op_name(n->op), n->imm, g_cf.core_count);
                return false;
            }
        } else if (n->op == OP_EXTERN_CALL) {
            if (n->imm < 0 || (uint32_t)n->imm >= g_cf.extern_count) {
                fprintf(stderr, "[cfabric IR error] (%s) node %u OP_EXTERN_CALL imm=%d out of range [0, %u)\n",
                        stage ? stage : "unknown", i, n->imm, g_cf.extern_count);
                return false;
            }
        }
    }
    return true;
}
