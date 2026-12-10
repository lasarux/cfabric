/* ============================================================================
 * Minimal Digital PDP-11 CPU runner for CFabric compiler tests
 *
 * Loads a raw image at 01000, executes until HALT, and returns the low byte of
 * R0 as the process exit status (so a C program's `main` return value reaches
 * the test).  Console output goes through the real DL11 register addresses
 * (177560/2/4/6, i.e. 0xFFF0..0xFFF6 in the 16-bit address space), so images
 * built for this runner run unchanged under SIMH's `load` + `run`.
 *
 * Supports the integer instruction set the backend emits: the two-operand
 * group, the unary group, branches and SOB, JSR/RTS/JMP, and EIS
 * (MUL/DIV/ASH/ASHC/XOR).  Not supported: traps, the MMU, floating point and
 * privileged instructions.
 * ============================================================================ */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RAM_SIZE   0x10000u
#define LOAD_ADDR  0x1000u
#define MAX_STEPS  200000000ULL

static uint8_t  ram[RAM_SIZE];
static uint16_t R[8];
static bool     fl_N, fl_Z, fl_V, fl_C;
static bool     halted;
static int      exit_status;

#define PC R[7]
#define SP R[6]

static inline uint16_t rd16(uint32_t a) {
    a &= 0xFFFFu;
    return (uint16_t)(ram[a] | ((uint16_t)ram[(a + 1u) & 0xFFFFu] << 8));
}

static inline void wr16(uint32_t a, uint16_t v) {
    a &= 0xFFFFu;
    ram[a] = (uint8_t)(v & 0xFFu);
    ram[(a + 1u) & 0xFFFFu] = (uint8_t)(v >> 8);
}

static inline int console_in(void) {
    int c = getchar();
    return c == EOF ? 0 : c;
}

static inline uint8_t rd8(uint32_t a) {
    a &= 0xFFFFu;
    if (a == 0xFF70u) return 0x80u;                 /* RCSR: receiver done */
    if (a == 0xFF72u) return (uint8_t)console_in(); /* RBUF */
    if (a == 0xFF74u) return 0x80u;                 /* XCSR: transmitter ready */
    if (a == 0xFF76u) return 0x00u;                 /* XBUF */
    return ram[a];
}

static inline void wr8(uint32_t a, uint8_t v) {
    a &= 0xFFFFu;
    if (a == 0xFF76u) { putchar(v); fflush(stdout); return; }
    if (a >= 0xFF70u && a <= 0xFF76u) return;       /* ignore DL11 control writes */
    ram[a] = v;
}

static inline uint16_t fetch16(void) {
    uint16_t v = rd16(PC);
    PC = (uint16_t)(PC + 2u);
    return v;
}

static void set_nz16(uint16_t v) { fl_N = (v & 0x8000u) != 0; fl_Z = v == 0u; }
static void set_nz8(uint8_t v)   { fl_N = (v & 0x80u) != 0;   fl_Z = v == 0u; }

/* --- Operand addressing --------------------------------------------------- */
typedef struct {
    bool     is_reg;
    uint8_t  reg;
    uint16_t addr;
} Operand;

static Operand get_operand(uint8_t mode, uint8_t reg, bool byte) {
    Operand o = { false, reg, 0 };
    uint16_t step = byte ? 1u : 2u;

    switch (mode) {
    case 0: /* Rn */
        o.is_reg = true;
        return o;
    case 1: /* (Rn) */
        o.addr = R[reg];
        return o;
    case 2: /* (Rn)+ */
        o.addr = R[reg];
        R[reg] = (uint16_t)(R[reg] + (reg == 7 ? 2u : step));
        return o;
    case 3: /* @(Rn)+ */
        o.addr = rd16(R[reg]);
        R[reg] = (uint16_t)(R[reg] + 2u);
        return o;
    case 4: /* -(Rn) */
        R[reg] = (uint16_t)(R[reg] - (reg == 7 ? 2u : step));
        o.addr = R[reg];
        return o;
    case 5: /* @-(Rn) */
        R[reg] = (uint16_t)(R[reg] - 2u);
        o.addr = rd16(R[reg]);
        return o;
    case 6: { /* X(Rn): the displacement is relative to the extension word */
        uint16_t base = R[reg];
        int16_t  disp = (int16_t)fetch16();
        o.addr = (uint16_t)(base + (uint16_t)disp);
        return o;
    }
    default: { /* @X(Rn) */
        uint16_t base = R[reg];
        int16_t  disp = (int16_t)fetch16();
        o.addr = rd16((uint16_t)(base + (uint16_t)disp));
        return o;
    }
    }
}

static int sign6(uint16_t v) {
    int c = (int)(v & 0x3Fu);
    return (c & 0x20) ? c - 64 : c;
}

/* ASH: positive counts shift left, negative ones right. */
static uint16_t ash16(uint16_t v, int cnt, uint16_t *flag_c) {
    uint16_t c = 0;
    if (cnt > 15 || cnt < -16) {
        c = (uint16_t)((v & 0x8000u) != 0);
        *flag_c = c;
        return (cnt < 0) ? ((v & 0x8000u) ? 0xFFFFu : 0u) : 0u;
    }
    if (cnt >= 0) {
        if (cnt == 0) { *flag_c = 0; return v; }
        c = (uint16_t)((v >> (16 - cnt)) & 1u);
        *flag_c = c;
        return (uint16_t)(v << cnt);
    }
    int n = -cnt;
    c = (uint16_t)((v >> (n - 1)) & 1u);
    *flag_c = c;
    if (v & 0x8000u)
        return (uint16_t)((v >> n) | (uint16_t)(0xFFFFu << (16 - n)));
    return (uint16_t)(v >> n);
}

static uint32_t ashc32(uint32_t v, int cnt, uint16_t *flag_c) {
    if (cnt > 31 || cnt < -31) {
        *flag_c = (uint16_t)((v & 0x80000000u) != 0);
        return (cnt < 0) ? ((v & 0x80000000u) ? 0xFFFFFFFFu : 0u) : 0u;
    }
    if (cnt >= 0) {
        if (cnt == 0) { *flag_c = 0; return v; }
        *flag_c = (uint16_t)((v >> (32 - cnt)) & 1u);
        return v << cnt;
    }
    int n = -cnt;
    *flag_c = (uint16_t)((v >> (n - 1)) & 1u);
    if (v & 0x80000000u)
        return (v >> n) | (uint32_t)(0xFFFFFFFFu << (32 - n));
    return v >> n;
}

static uint16_t unary(uint16_t uop, uint16_t v, bool *keep) {
    *keep = false;
    switch (uop) {
    case 0x0A00u: fl_V = false; fl_C = false; return 0;               /* CLR */
    case 0x0A40u: fl_V = false; fl_C = true;  return (uint16_t)~v;    /* COM */
    case 0x0A80u: fl_V = v == 0x7FFFu;        return (uint16_t)(v + 1u); /* INC */
    case 0x0AC0u: fl_V = v == 0x8000u;        return (uint16_t)(v - 1u); /* DEC */
    case 0x0B00u: fl_V = v == 0x8000u; fl_C = v != 0; return (uint16_t)(0u - v); /* NEG */
    case 0x0B40u: /* ADC */
        fl_V = !fl_C && v == 0x7FFFu;
        return (uint16_t)(v + (fl_C ? 1u : 0u));
    case 0x0B80u: /* SBC */
        fl_V = fl_C && v == 0x8000u;
        return (uint16_t)(v - (fl_C ? 1u : 0u));
    case 0x0BC0u: fl_V = false; fl_C = false; return v;                /* TST */
    case 0x0C00u: { /* ROR */
        uint16_t nc = (uint16_t)(v & 1u);
        uint16_t r = (uint16_t)((v >> 1) | (fl_C ? 0x8000u : 0u));
        fl_C = nc != 0; fl_V = ((r ^ v) & 0x8000u) != 0;
        return r;
    }
    case 0x0C40u: { /* ROL */
        uint16_t nc = (uint16_t)((v >> 15) & 1u);
        uint16_t r = (uint16_t)((v << 1) | (fl_C ? 1u : 0u));
        fl_C = nc != 0; fl_V = ((r ^ v) & 0x8000u) != 0;
        return r;
    }
    case 0x0C80u: { uint16_t c; uint16_t r = ash16(v, -1, &c); fl_C = c != 0; return r; } /* ASR */
    case 0x0CC0u: { uint16_t c; uint16_t r = ash16(v, 1, &c);  fl_C = c != 0; return r; } /* ASL */
    case 0x0DC0u: fl_V = false; fl_Z = !fl_N; return fl_N ? 0xFFFFu : 0u; /* SXT */
    default: *keep = true; return v;
    }
}

static bool trace_on;
static unsigned long trace_left;

static void run(void) {
    uint64_t steps = 0;

    while (!halted) {
        if (++steps > MAX_STEPS) {
            fprintf(stderr, "pdp11_run: step limit reached at PC=%04X\n", PC);
            exit(3);
        }
        uint16_t IR = fetch16();
        uint8_t  reg  = (uint8_t)(IR & 7u);
        uint8_t  mode = (uint8_t)((IR >> 3) & 7u);
        if (trace_on && trace_left--) {
            fprintf(stderr, "PC=%04X IR=%06o R0=%04X R1=%04X R4=%04X R6=%04X NZVC=%d%d%d%d\n",
                    PC - 2u, IR, R[0], R[1], R[4], R[6], fl_N, fl_Z, fl_V, fl_C);
        }

        /* 000000-000777: HALT, JMP, RTS, SWAB, NOP and the branches. */
        if (IR < 0x0100u) {
            if (IR == 0x0000u) { halted = true; exit_status = R[0] & 0xFF; return; }
            if (IR <= 0x0006u) continue;                    /* WAIT/RTI/BPT/IOT/RESET/RTT */
            if (IR == 0x00A0u) continue;                    /* NOP */
            uint16_t sub = (uint16_t)(IR & 0x0FC0u);
            if (sub == 0x0040u) {                           /* JMP */
                Operand o = get_operand(mode, reg, false);
                PC = o.is_reg ? R[o.reg] : o.addr;
                continue;
            }
            if (sub == 0x0080u) {                           /* RTS R */
                uint16_t target = R[reg];
                R[reg] = rd16(SP);
                if (reg != 6) SP = (uint16_t)(SP + 2u);
                PC = target;
                continue;
            }
            if (sub == 0x00C0u) {                           /* SWAB */
                Operand o = get_operand(mode, reg, false);
                uint16_t v = o.is_reg ? R[o.reg] : rd16(o.addr);
                uint16_t r = (uint16_t)((v << 8) | (v >> 8));
                if (o.is_reg) R[o.reg] = r; else wr16(o.addr, r);
                fl_N = (r & 0x8000u) != 0; fl_Z = (r & 0xFFu) == 0;
                fl_V = false; fl_C = false;
                continue;
            }
            fprintf(stderr, "pdp11_run: unknown opcode %06o at PC=%04X\n", IR, PC - 2u);
            exit(2);
        }

        if (IR < 0x0800u) {                                 /* branches */
            bool take = false;
            switch (IR & 0x0700u) {
            case 0x0100u: take = true; break;                                  /* BR  */
            case 0x0200u: take = !fl_Z; break;                                 /* BNE */
            case 0x0300u: take = fl_Z; break;                                  /* BEQ */
            case 0x0400u: take = fl_N == fl_V; break;                          /* BGE */
            case 0x0500u: take = fl_N != fl_V; break;                          /* BLT */
            case 0x0600u: take = !fl_Z && (fl_N == fl_V); break;               /* BGT */
            default:      take = fl_Z || (fl_N != fl_V); break;                /* BLE */
            }
            if (take) PC = (uint16_t)(PC + (int16_t)(int8_t)(IR & 0xFFu) * 2);
            continue;
        }

        if (IR < 0x0A00u) {                                 /* JSR reg, dst */
            uint8_t jreg = (uint8_t)((IR >> 6) & 7u);
            Operand d = get_operand(mode, reg, false);
            uint16_t target = d.is_reg ? R[d.reg] : d.addr;
            SP = (uint16_t)(SP - 2u);
            wr16(SP, R[jreg]);
            R[jreg] = PC;
            PC = target;
            continue;
        }

        if (IR < 0x1000u) {                                 /* unary group */
            uint16_t uop = (uint16_t)(IR & 0xFFC0u);
            Operand o = get_operand(mode, reg, false);
            uint16_t v = o.is_reg ? R[o.reg] : rd16(o.addr);
            bool keep = false;
            uint16_t r = unary(uop, v, &keep);
            if (keep) {
                fprintf(stderr, "pdp11_run: unknown opcode %06o at PC=%04X\n", IR, PC - 2u);
                exit(2);
            }
            if (o.is_reg) R[o.reg] = r; else wr16(o.addr, r);
            set_nz16(r);
            continue;
        }

        switch (IR & 0xF000u) {
        case 0x9000u: case 0xA000u: case 0xB000u: case 0xC000u: case 0xD000u: {
            /* Byte forms: MOVB, CMPB, BITB, BICB, BISB. */
            uint16_t base = (uint16_t)(IR & 0xF000u);
            uint8_t s_mode = (uint8_t)((IR >> 9) & 7u);
            uint8_t s_reg  = (uint8_t)((IR >> 6) & 7u);
            Operand s = get_operand(s_mode, s_reg, true);
            Operand d = get_operand(mode, reg, true);
            uint8_t sv = s.is_reg ? (uint8_t)R[s.reg] : rd8(s.addr);
            uint8_t dv = d.is_reg ? (uint8_t)R[d.reg] : rd8(d.addr);
            uint8_t r = dv;

            switch (base) {
            case 0x9000u: /* MOVB: sign-extends into a register */
                if (d.is_reg) R[d.reg] = (uint16_t)(int16_t)(int8_t)sv;
                else          wr8(d.addr, sv);
                set_nz8(sv); fl_V = false;
                break;
            case 0xA000u: { /* CMPB: src - dst (source minus destination) */
                r = (uint8_t)(sv - dv);
                fl_C = sv < dv;
                fl_V = ((sv ^ dv) & (sv ^ r) & 0x80u) != 0;
                set_nz8(r);
                break;
            }
            case 0xB000u: /* BITB */
                r = (uint8_t)(dv & sv);
                set_nz8(r); fl_V = false;
                break;
            case 0xC000u: /* BICB */
                r = (uint8_t)(dv & (uint8_t)~sv);
                if (d.is_reg) R[d.reg] = (uint16_t)(int16_t)(int8_t)r;
                else          wr8(d.addr, r);
                set_nz8(r); fl_V = false;
                break;
            default: /* BISB */
                r = (uint8_t)(dv | sv);
                if (d.is_reg) R[d.reg] = (uint16_t)(int16_t)(int8_t)r;
                else          wr8(d.addr, r);
                set_nz8(r); fl_V = false;
                break;
            }
            continue;
        }

        case 0x1000u: case 0x2000u: case 0x3000u:
        case 0x4000u: case 0x5000u: case 0x6000u: case 0xE000u: {
            /* MOV, CMP, BIT, BIC, BIS, ADD, SUB */
            uint16_t base = (uint16_t)(IR & 0xF000u);
            uint8_t s_mode = (uint8_t)((IR >> 9) & 7u);
            uint8_t s_reg  = (uint8_t)((IR >> 6) & 7u);
            Operand s = get_operand(s_mode, s_reg, false);
            Operand d = get_operand(mode, reg, false);
            uint16_t sv = s.is_reg ? R[s.reg] : rd16(s.addr);
            uint16_t dv = d.is_reg ? R[d.reg] : rd16(d.addr);
            uint16_t r = dv;

            switch (base) {
            case 0x1000u: /* MOV: does not touch the flags except N/Z/V */
                if (d.is_reg) R[d.reg] = sv; else wr16(d.addr, sv);
                set_nz16(sv); fl_V = false;
                break;
            case 0x2000u: { /* CMP: src - dst (source minus destination) */
                uint32_t w = (uint32_t)sv + (uint16_t)~dv + 1u;
                r = (uint16_t)w;
                fl_C = sv < dv;
                fl_V = ((sv ^ dv) & (sv ^ r) & 0x8000u) != 0;
                set_nz16(r);
                break;
            }
            case 0x3000u: /* BIT */
                r = (uint16_t)(dv & sv);
                set_nz16(r); fl_V = false;
                break;
            case 0x4000u: /* BIC */
                r = (uint16_t)(dv & (uint16_t)~sv);
                if (d.is_reg) R[d.reg] = r; else wr16(d.addr, r);
                set_nz16(r); fl_V = false;
                break;
            case 0x5000u: /* BIS */
                r = (uint16_t)(dv | sv);
                if (d.is_reg) R[d.reg] = r; else wr16(d.addr, r);
                set_nz16(r); fl_V = false;
                break;
            case 0x6000u: { /* ADD */
                uint32_t w = (uint32_t)dv + sv;
                r = (uint16_t)w;
                fl_C = w > 0xFFFFu;
                fl_V = ((dv ^ r) & (sv ^ r) & 0x8000u) != 0;
                if (d.is_reg) R[d.reg] = r; else wr16(d.addr, r);
                set_nz16(r);
                break;
            }
            default: { /* SUB */
                r = (uint16_t)(dv - sv);
                fl_C = dv < sv;
                fl_V = ((dv ^ sv) & (dv ^ r) & 0x8000u) != 0;
                if (d.is_reg) R[d.reg] = r; else wr16(d.addr, r);
                set_nz16(r);
                break;
            }
            }
            continue;
        }

        case 0x7000u: {                                     /* EIS */
            uint16_t eop = (uint16_t)(IR & 0xFE00u);
            uint8_t  rreg = (uint8_t)((IR >> 6) & 7u);

            if (eop == 0x7000u || eop == 0x7200u || eop == 0x7800u) {
                Operand s = get_operand(mode, reg, false);
                uint16_t sv = s.is_reg ? R[s.reg] : rd16(s.addr);
                if (eop == 0x7000u) {                       /* MUL */
                    uint32_t p = (uint32_t)R[rreg] * sv;
                    R[rreg] = (uint16_t)(p >> 16);
                    R[(rreg + 1) & 7] = (uint16_t)(p & 0xFFFFu);
                    fl_N = (p & 0x80000000u) != 0;
                    fl_Z = p == 0;
                    fl_V = false; fl_C = false;
                    continue;
                }
                if (eop == 0x7200u) {                       /* DIV */
                    uint32_t dividend = ((uint32_t)R[rreg] << 16) | R[(rreg + 1) & 7];
                    if (sv == 0) {
                        fprintf(stderr, "pdp11_run: divide by zero at PC=%04X\n", PC);
                        exit(4);
                    }
                    uint32_t q = dividend / sv;
                    uint32_t rem = dividend % sv;
                    if (q > 0xFFFFu) {
                        fprintf(stderr, "pdp11_run: divide overflow at PC=%04X\n", PC);
                        exit(4);
                    }
                    R[rreg] = (uint16_t)q;
                    R[(rreg + 1) & 7] = (uint16_t)rem;
                    fl_N = (q & 0x8000u) != 0;
                    fl_Z = q == 0;
                    fl_V = false; fl_C = false;
                    continue;
                }
                R[rreg] = (uint16_t)(R[rreg] ^ sv);         /* XOR */
                set_nz16(R[rreg]); fl_V = false;
                continue;
            }

            if (eop == 0x7400u) {                           /* ASH */
                uint16_t c;
                R[rreg] = ash16(R[rreg], sign6(R[reg]), &c);
                fl_C = c != 0;
                set_nz16(R[rreg]);
                fl_V = false;
                continue;
            }
            if (eop == 0x7600u) {                           /* ASHC */
                uint16_t c;
                uint32_t v = ((uint32_t)R[rreg] << 16) | R[(rreg + 1) & 7];
                v = ashc32(v, sign6(R[reg]), &c);
                R[rreg] = (uint16_t)(v >> 16);
                R[(rreg + 1) & 7] = (uint16_t)(v & 0xFFFFu);
                fl_C = c != 0;
                fl_N = (v & 0x80000000u) != 0;
                fl_Z = v == 0;
                fl_V = false;
                continue;
            }
            if (eop == 0x7E00u) {                           /* SOB */
                uint8_t off = (uint8_t)(IR & 0x3Fu);
                R[rreg] = (uint16_t)(R[rreg] - 1u);
                if (R[rreg] != 0) PC = (uint16_t)(PC - 2u * off);
                continue;
            }
            fprintf(stderr, "pdp11_run: unknown opcode %06o at PC=%04X\n", IR, PC - 2u);
            exit(2);
        }

        default:                                            /* 0x8000: branch/byte */
            if (IR < 0x8800u) {                             /* BPL..BCS */
                bool take = false;
                switch (IR & 0x0700u) {
                case 0x0000u: take = !fl_N; break;                        /* BPL */
                case 0x0100u: take = fl_N; break;                         /* BMI */
                case 0x0200u: take = !fl_C && !fl_Z; break;               /* BHI */
                case 0x0300u: take = fl_C || fl_Z; break;                 /* BLOS */
                case 0x0400u: take = !fl_V; break;                        /* BVC */
                case 0x0500u: take = fl_V; break;                         /* BVS */
                case 0x0600u: take = !fl_C; break;                        /* BHIS/BCC */
                default:      take = fl_C; break;                         /* BLO/BCS */
                }
                if (take) PC = (uint16_t)(PC + (int16_t)(int8_t)(IR & 0xFFu) * 2);
                continue;
            }
            if (IR < 0x8900u) {                             /* EMT: RT-11 monitor call */
                switch (IR & 0xFFu) {
                case 0341u:                             /* .TTYOUT: character in R0 */
                    putchar((int)(R[0] & 0xFFu));
                    fflush(stdout);
                    break;
                case 0340u:                             /* .TTYIN: character into R0 */
                    R[0] = (uint16_t)console_in();
                    break;
                case 0350u:                             /* .EXIT */
                    halted = true;
                    exit_status = R[0] & 0xFF;
                    return;
                default:
                    break;
                }
                continue;
            }
            if (IR < 0x8A00u) {                             /* TRAP */
                halted = true; exit_status = 0;
                return;
            }
            if (IR < 0x8E00u) {                             /* byte unary group */
                uint16_t uop = (uint16_t)(IR & 0xFFC0u);
                Operand o = get_operand(mode, reg, true);
                uint8_t v = o.is_reg ? (uint8_t)R[o.reg] : rd8(o.addr);
                if (uop == 0x8BC0u) {                       /* TSTB */
                    set_nz8(v); fl_V = false; fl_C = false;
                    continue;
                }
                fprintf(stderr, "pdp11_run: unknown byte opcode %06o at PC=%04X\n", IR, PC - 2u);
                exit(2);
            }
            fprintf(stderr, "pdp11_run: unknown opcode %06o at PC=%04X\n", IR, PC - 2u);
            exit(2);
        }
    }
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: pdp11_run <image.bin>\n");
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 2; }

    /* An RT-11 memory image starts with the load address and the length in
     * 512-byte blocks; a raw image is just the bytes loaded at 01000. */
    const char *dot = strrchr(argv[1], '.');
    bool sav = dot && (strcmp(dot, ".sav") == 0 || strcmp(dot, ".SAV") == 0);
    uint16_t load_addr = LOAD_ADDR;
    if (sav) {
        uint8_t hdr[4];
        if (fread(hdr, 1, 4, f) != 4) { fclose(f); return 2; }
        load_addr = (uint16_t)(hdr[0] | ((uint16_t)hdr[1] << 8));
        uint32_t blocks = (uint32_t)hdr[2] | ((uint32_t)hdr[3] << 8);
        size_t want = (size_t)blocks * 512u - 4u;
        if (want > RAM_SIZE - load_addr) want = RAM_SIZE - load_addr;
        (void)fread(ram + load_addr, 1, want, f);
    } else {
        (void)fread(ram + LOAD_ADDR, 1, RAM_SIZE - LOAD_ADDR, f);
    }
    fclose(f);

    trace_on = getenv("PDP11_TRACE") != NULL;
    trace_left = trace_on ? 4000 : 0;
    PC = load_addr;
    SP = 0xE000u;   /* top of RAM; 160000..177777 is the I/O page */
    run();
    return exit_status;
}
