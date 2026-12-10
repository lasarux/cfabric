#!/usr/bin/env python3
"""Golden-vector tests for src/arch/pdp11_enc.c.

There is no maintained assembler for the PDP-11 on the usual build hosts, so
the encoder is checked against instruction words taken from the PDP-11
handbook.  tests/pdp11_enc_probe.c encodes one instruction per line and this
script compares the resulting words, in memory order.

When `pdp11-aout-as`/`macro11` happen to be installed the same cases could be
cross-checked, but the golden table is the authoritative reference here.
"""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PROBE = os.path.join(ROOT, "tests", "pdp11_enc_probe.c")
ARCH = os.path.join(ROOT, "src", "arch")

# name -> words as they appear in memory (word-little-endian in the file, so
# the probe prints the assembled 16-bit value).
EXPECTED = {
    "mov_r0_r1":        ["1001"],
    "mov_imm_r0":       ["15c0", "0001"],
    "push_r0":          ["1026"],
    "pop_r1":           ["1581"],
    "mov_idx_r4_r0":    ["1d00", "fffc"],
    "mov_imm_idx":      ["15f3", "0005", "0002"],
    "mov_r0_idx":       ["1034", "fffc"],
    "add_r1_r0":        ["6040"],
    "add_idx_r0":       ["6d00", "fffe"],
    "sub_imm_r0":       ["e5c0", "000a"],
    "cmp_r1_r0":        ["2040"],
    "bis_imm_r0":       ["55c0", "0001"],
    "bic_r1_r0":        ["4040"],
    "bit_r1_r0":        ["3040"],
    "clr_r0":           ["0a00"],
    "com_r0":           ["0a40"],
    "inc_r0":           ["0a80"],
    "dec_r0":           ["0ac0"],
    "neg_r0":           ["0b00"],
    "adc_r0":           ["0b40"],
    "sbc_r0":           ["0b80"],
    "tst_r0":           ["0bc0"],
    "tstb_r0":          ["8bc0"],
    "ror_r0":           ["0c00"],
    "rol_r0":           ["0c40"],
    "asr_r0":           ["0c80"],
    "asl_r0":           ["0cc0"],
    "swab_r0":          ["00c0"],
    "sxt_r0":           ["0dc0"],
    "br_0":             ["0100"],
    "br_m2":            ["01fe"],
    "bne_4":            ["0204"],
    "blt_m1":           ["05ff"],
    "bhi_m3":           ["82fd"],
    "blos_7":           ["8307"],
    "bhis_1":           ["8601"],
    "blo_2":            ["8702"],
    "jsr_r5_pc":        ["0977", "0000"],
    "jsr_r4_ind_r3":    ["090b"],
    "rts_r5":           ["0085"],
    "halt":             ["0000"],
    "nop":              ["00a0"],
    "wait":             ["0001"],
    "mul_r1_r0":        ["7001"],
    "div_ind_r2_r4":    ["730a"],
    "ash_r0_r1":        ["7401"],
    "ashc_r2_r3":       ["7683"],
    "xor_r1_r0":        ["7801"],
    "sob_r1_1":         ["7e41"],
    "jmp_abs":          ["005f", "1000"],
    "jmp_idx_r5":       ["0075", "fffe"],
    "movb_ind_r0_r1":   ["9201"],
    "movb_r1_idx":      ["9074", "fffd"],
    "cmpb_imm_r0":      ["a5c0", "0000"],
    "bitb_imm_r0":      ["b5c0", "0001"],
    "emt_342":          ["88e2"],
    "trap_0":           ["8900"],
    "mov_inc_dec":      ["14a3"],
    "mov_incd_decd":    ["16ab"],
    "mov_abs_r0":       ["17c0", "2000"],
    # @X(R4): mode 7, register 4 -> 0o74; MOV is 0x1000 | (0o74 << 6)
    "mov_idxd_r0":      ["1f00", "fffc"],
    "movb_r1_idxd":     ["907c", "fffa"],
}


def main():
    with tempfile.TemporaryDirectory() as td:
        exe = os.path.join(td, "pdp11_enc_probe")
        cmd = ["cc", "-O2", "-Wall", "-Wextra", "-std=c99", "-I", ARCH,
               PROBE, os.path.join(ARCH, "pdp11_enc.c"), "-o", exe]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            print(r.stdout)
            print(r.stderr, file=sys.stderr)
            return 1
        out = subprocess.run([exe], capture_output=True, text=True, check=True).stdout

    seen = {}
    for line in out.splitlines():
        if not line.strip():
            continue
        name, _, rest = line.partition(":")
        seen[name.strip()] = rest.split()

    failures = 0
    for name, want in EXPECTED.items():
        got = seen.get(name)
        if got is None:
            print(f"test_pdp11_enc [{name}]: MISSING")
            failures += 1
        elif got != want:
            print(f"test_pdp11_enc [{name}]: got {' '.join(got)}, want {' '.join(want)}")
            failures += 1

    extra = sorted(set(seen) - set(EXPECTED))
    if extra:
        print(f"test_pdp11_enc: probe emitted unexpected cases: {', '.join(extra)}")
        failures += 1

    total = len(EXPECTED)
    if failures:
        print(f"test_pdp11_enc: {total - failures}/{total} golden vectors passed")
        return 1
    print(f"test_pdp11_enc: {total}/{total} golden vectors passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
