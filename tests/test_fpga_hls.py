#!/usr/bin/env python3
"""
CFabric Milestone 5: FPGA High-Level Synthesis (HLS) Verilator test suite.
Validates representative DSP, matrix, bitwise, signed/unsigned, fixed-point,
and control-flow C kernels compiled to Verilog-2001 and simulated with Verilator.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CFABRIC = os.path.join(ROOT, "cfabric")

# (name, c_source, expected_printf)
KERNELS = [
    (
        "dsp_fir",
        """
        #include <stdio.h>
        int main(void) {
            long acc = 0;
            long i;
            for (i = 0; i < 8; i = i + 1) {
                long x = i + 1;
                long h = (i & 1) ? 3 : 2;
                acc = acc + x * h;
            }
            printf("%ld\\n", acc);
            return 0;
        }
        """,
        "92",
    ),
    (
        "matrix_dot_2x2",
        """
        #include <stdio.h>
        int main(void) {
            long a00 = 1, a01 = 2, a10 = 3, a11 = 4;
            long b00 = 5, b01 = 6, b10 = 7, b11 = 8;
            long c00 = a00 * b00 + a01 * b10;
            long c01 = a00 * b01 + a01 * b11;
            long c10 = a10 * b00 + a11 * b10;
            long c11 = a10 * b01 + a11 * b11;
            printf("%ld\\n", c00 + c01 + c10 + c11);
            return 0;
        }
        """,
        "134",
    ),
    (
        "bitwise_popcount",
        """
        #include <stdio.h>
        int main(void) {
            unsigned long x = 0x123456789ABCDEF0UL;
            long cnt = 0;
            while (x != 0) {
                cnt = cnt + (long)(x & 1UL);
                x = x >> 1;
            }
            printf("%ld\\n", cnt);
            return 0;
        }
        """,
        "32",
    ),
    (
        "fixed_point_q8",
        """
        #include <stdio.h>
        int main(void) {
            long a = 384; /* 1.5 in Q8.8 */
            long b = 640; /* 2.5 in Q8.8 */
            long prod = (a * b) >> 8; /* 3.75 in Q8.8 = 960 */
            printf("%ld\\n", prod);
            return 0;
        }
        """,
        "960",
    ),
    (
        "control_gcd",
        """
        #include <stdio.h>
        int main(void) {
            long a = 252, b = 105;
            while (b != 0) {
                long t = a % b;
                a = b;
                b = t;
            }
            printf("%ld\\n", a);
            return 0;
        }
        """,
        "21",
    ),
    (
        "signed_div_guard",
        """
        #include <stdio.h>
        int main(void) {
            long a = -42, b = 5;
            long q = a / b;
            long r = a % b;
            printf("%ld\\n", q * 10 + r);
            return 0;
        }
        """,
        "-82",
    ),
]


def main():
    if not shutil.which("verilator"):
        print("SKIP: verilator not found")
        return 0

    passed = 0
    failed = 0
    with tempfile.TemporaryDirectory() as tmpdir:
        for name, src, expected in KERNELS:
            c_path = os.path.join(tmpdir, f"{name}.c")
            v_path = os.path.join(tmpdir, f"{name}.v")
            with open(c_path, "w") as f:
                f.write(src)

            res = subprocess.run(
                [CFABRIC, "--verilog", "--tb", "-o", v_path, c_path],
                capture_output=True,
                text=True,
            )
            if res.returncode != 0 or not os.path.exists(v_path):
                print(f"FAIL {name}: cfabric failed: {res.stderr}")
                failed += 1
                continue

            obj_dir = os.path.join(tmpdir, f"obj_{name}")
            sim = subprocess.run(
                [
                    "verilator",
                    "--binary",
                    "--Wno-lint",
                    "--Mdir",
                    obj_dir,
                    "-o",
                    f"sim_{name}",
                    v_path,
                ],
                capture_output=True,
                text=True,
            )
            if sim.returncode != 0:
                print(f"FAIL {name}: verilator compile failed:\n{sim.stderr}")
                failed += 1
                continue

            run = subprocess.run(
                [os.path.join(obj_dir, f"sim_{name}")],
                capture_output=True,
                text=True,
            )
            m = re.search(rf"PRINTF={re.escape(expected)}\b", run.stdout)
            if not m:
                print(f"FAIL {name}: expected PRINTF={expected}, got:\n{run.stdout}")
                failed += 1
            else:
                print(f"PASS {name:20s} -> PRINTF={expected}")
                passed += 1

    print(f"\nFPGA HLS Summary: {passed}/{passed + failed} passed")
    return 1 if failed else 0


MICRO_HLS_KERNELS = [
    (
        "rust_q8_8_hw",
        ".rs",
        """
        #[hw]
        #[pipeline(1)]
        fn q8_mac(a: i16, b: i16, acc: i16) -> i16 {
            let p: i16 = cf_q8_8_mul(a, b);
            return cf_q15_sat_add(p, acc);
        }
        fn main() {
            let r: i16 = q8_mac(384, 640, 256);
            println!("{}", r);
        }
        """,
        "1216",
        ["module q8_mac", "signed [15:0] arg0", "signed [15:0] result", "`ifndef SYNTHESIS"],
    ),
    (
        "zig_gcd16_hw",
        ".zig",
        """
        // @hls kernel
        pub fn gcd16(a: i16, b: i16) i16 {
            var x: i16 = a;
            var y: i16 = b;
            while (y != 0) {
                var t: i16 = x % y;
                x = y;
                y = t;
            }
            return x;
        }
        pub fn main() void {
            var g: i16 = gcd16(252, 105);
            std.debug.print("{d}\\n", .{g});
        }
        """,
        "21",
        ["module gcd16", "signed [15:0] arg0", "signed [15:0] result", "ST_DIV"],
    ),
    (
        "py_dot_i32_hw",
        ".py",
        """
        @hw
        def mac_i16(a: i16, b: i16, acc: i32) -> i32:
            p: i32 = a * b
            return acc + p

        def main() -> i32:
            r: i32 = mac_i16(12, 10, 5)
            print(r)
            return 0
        """,
        "125",
        ["module mac_i16", "signed [15:0] arg0", "signed [31:0] arg2", "signed [31:0] result"],
    ),
    (
        "matlab_fir_i16",
        ".m",
        """
        % @hls kernel
        acc = int16(0);
        for i = 1:4
            acc = acc + i * 2;
        end
        disp(acc);
        """,
        "20",
        ["module main", "signed [31:0] result"],
    ),
]


def run_micro_hls_tests(tmpdir):
    passed = 0
    failed = 0
    for name, ext, src, expected, must_contain in MICRO_HLS_KERNELS:
        src_path = os.path.join(tmpdir, f"{name}{ext}")
        v_path = os.path.join(tmpdir, f"{name}.v")
        with open(src_path, "w") as f:
            f.write(src)

        res = subprocess.run(
            [CFABRIC, "--verilog", "--tb", "-o", v_path, src_path],
            capture_output=True,
            text=True,
        )
        if res.returncode != 0 or not os.path.exists(v_path):
            print(f"FAIL {name}: cfabric failed: {res.stderr}")
            failed += 1
            continue

        with open(v_path) as f:
            verilog_text = f.read()
        missing = [pat for pat in must_contain if pat not in verilog_text]
        if missing:
            print(f"FAIL {name}: missing RTL patterns {missing}")
            failed += 1
            continue

        # Also compile & run natively to verify identical numeric result
        exe_path = os.path.join(tmpdir, f"{name}_nat")
        nat = subprocess.run([CFABRIC, "-o", exe_path, src_path], capture_output=True, text=True)
        if nat.returncode != 0:
            print(f"FAIL {name}: native compile failed: {nat.stderr}")
            failed += 1
            continue
        nat_run = subprocess.run([exe_path], capture_output=True, text=True)
        if nat_run.stdout.strip() != expected:
            print(f"FAIL {name}: native expected {expected}, got {nat_run.stdout!r}")
            failed += 1
            continue

        # Compile & simulate Verilog with Verilator
        tb_match = re.search(r"module\s+(tb_\w+)\s*;", verilog_text)
        top_mod = tb_match.group(1) if tb_match else "tb_main"
        obj_dir = os.path.join(tmpdir, f"obj_{name}")
        sim = subprocess.run(
            ["verilator", "--binary", "--Wno-lint", "--top-module", top_mod,
             "--Mdir", obj_dir, "-o", f"sim_{name}", v_path],
            capture_output=True,
            text=True,
        )
        if sim.returncode != 0:
            print(f"FAIL {name}: verilator failed:\n{sim.stderr}")
            failed += 1
            continue
        sim_run = subprocess.run([os.path.join(obj_dir, f"sim_{name}")], capture_output=True, text=True)
        if not sim_run.stdout.strip():
            print(f"FAIL {name}: empty verilator output")
            failed += 1
            continue
        print(f"PASS {name:20s} -> native={expected} | RTL patterns={len(must_contain)}/{len(must_contain)}")
        passed += 1
    return passed, failed


if __name__ == "__main__":
    rc = main()
    if rc == 0 and shutil.which("verilator"):
        with tempfile.TemporaryDirectory() as td:
            mp, mf = run_micro_hls_tests(td)
            print(f"Micro FPGA HLS Summary: {mp}/{mp + mf} passed")
            if mf:
                rc = 1
    sys.exit(rc)
