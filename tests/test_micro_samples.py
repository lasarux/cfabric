#!/usr/bin/env python3
"""Verify all 13 micro-language samples: native binary + stdout + Verilog --tb."""
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CFABRIC = os.path.join(ROOT, "cfabric")
SAMPLES_DIR = os.path.join(ROOT, "examples", "micro")

CASES = [
    ("fib.py",      "385"),
    ("sum_sq.rs",   "385"),
    ("dot.go",      "385"),
    ("fir.js",      "385"),
    ("matmul.java", "385"),
    ("gcd.php",     "385"),
    ("sum.bas",     "385"),
    ("fact.fs",     "385"),
    ("tri.jl",      "385"),
    ("ema.lua",     "385"),
    ("stats.r",     "385"),
    ("stencil.f90", "385"),
    ("tri.pas",     "385"),
    ("fib.cpp",     "385"),
    ("sum.cs",      "385"),
    ("tri.vala",    "385"),
    ("sum_sq.zig",  "385"),
    ("sum_sq.nim",  "385"),
    ("sum_sq.m",    "385"),
    ("sum_sq.chpl", "385"),
]

def run(cmd):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

def main():
    has_verilator = shutil.which("verilator") is not None
    for fname, expected in CASES:
        src = os.path.join(SAMPLES_DIR, fname)
        bin_path = f"/tmp/cf_micro_{fname.replace('.', '_')}"
        v_path = f"/tmp/cf_micro_{fname.replace('.', '_')}.v"

        # 1. Native binary compilation & stdout check
        cmd = [CFABRIC]
        if fname.endswith(".vala"):
            cmd.append("--profile=libc")
        cmd.extend(["-o", bin_path, src])
        r = run(cmd)
        if r.returncode != 0:
            print(f"FAIL compile {fname}: {r.stderr}")
            sys.exit(1)
        r_run = run([bin_path])
        if r_run.returncode != 0 or r_run.stdout.strip() != expected:
            print(f"FAIL run {fname}: rc={r_run.returncode} got={r_run.stdout.strip()!r} expected={expected!r}")
            sys.exit(1)

        # 2. FPGA Verilog + Testbench emission
        rv = run([CFABRIC, "--verilog", "--tb", "-o", v_path, src])
        if rv.returncode != 0 or not os.path.exists(v_path):
            print(f"FAIL verilog {fname}: {rv.stderr}")
            sys.exit(1)
        if has_verilator:
            rl = run(["verilator", "--lint-only", "--timing", "-Wall", "-Wno-BLKSEQ", "-Wno-DECLFILENAME", "-Wno-UNUSED", "-Wno-WIDTH", "-Wno-MULTITOP", "-Wno-PINMISSING", v_path])
            if rl.returncode != 0:
                print(f"FAIL verilator lint {fname}: {rl.stderr}")
                sys.exit(1)

        print(f"PASS {fname:14s} -> stdout={r_run.stdout.strip():4s} | verilog={os.path.getsize(v_path)}B")

    print(f"PASS: all {len(CASES)} micro-language samples verified (native + FPGA Verilog)")

if __name__ == "__main__":
    main()
