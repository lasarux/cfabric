#!/usr/bin/env python3
"""Common numerical kernel conformance suite across micro-language frontends.

Verifies native execution + FPGA Verilog emission (--verilog --tb) + verilator lint
for equivalent numerical kernels across frontends.
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CFABRIC = os.path.join(ROOT, "cfabric")

# (name, ext, expected_stdout, source)
KERNELS = [
    # 1. sum_sq(10) = 385
    ("zig_sum_sq", ".zig", "385",
     'const std = @import("std");\npub fn main() void {\n    var acc: i64 = 0;\n    var i: i64 = 1;\n    while (i <= 10) : (i += 1) {\n        acc += i * i;\n    }\n    std.debug.print("{d}\\n", .{acc});\n}\n'),
    ("nim_sum_sq", ".nim", "385",
     "var acc = 0\nfor i in 1..10:\n  acc += i * i\necho acc\n"),
    ("matlab_sum_sq", ".m", "385",
     "acc = 0;\nfor i = 1:10\n    acc = acc + i * i;\nend\ndisp(acc);\n"),
    ("chapel_sum_sq", ".chpl", "385",
     "proc main() {\n    var acc = 0;\n    for i in 1..10 {\n        acc += i * i;\n    }\n    writeln(acc);\n}\n"),
    ("cpp_sum_sq", ".cpp", "385",
     "#include <iostream>\nint main() {\n    long long acc = 0;\n    for (long long i = 1; i <= 10; i++) acc += i * i;\n    std::cout << acc << \"\\n\";\n    return 0;\n}\n"),
    ("py_sum_sq", ".py", "385",
     "def main():\n    acc = 0\n    for i in range(1, 11):\n        acc += i * i\n    print(acc)\n    return 0\n"),
    ("rs_sum_sq", ".rs", "385",
     "fn main() {\n    let mut acc: i64 = 0;\n    for i in 1..11 {\n        acc += i * i;\n    }\n    println!(\"{}\", acc);\n}\n"),
    ("go_sum_sq", ".go", "385",
     "package main\nimport \"fmt\"\nfunc main() {\n    acc := 0\n    for i := 1; i <= 10; i++ {\n        acc += i * i\n    }\n    fmt.Println(acc)\n}\n"),
    ("js_sum_sq", ".js", "385",
     "function main() {\n    let acc = 0;\n    for (let i = 1; i <= 10; i++) {\n        acc += i * i;\n    }\n    console.log(acc);\n}\n"),
    ("java_sum_sq", ".java", "385",
     "public class Main {\n    public static void main(String[] args) {\n        long acc = 0;\n        for (long i = 1; i <= 10; i++) acc += i * i;\n        System.out.println(acc);\n    }\n}\n"),
    ("php_sum_sq", ".php", "385",
     "<?php\nfunction main() {\n    $acc = 0;\n    $i = 1;\n    while ($i <= 10) {\n        $acc += $i * $i;\n        $i++;\n    }\n    echo $acc;\n}\n?>\n"),
    ("bas_sum_sq", ".bas", "385",
     "SUB main()\nDIM acc = 0\nFOR i = 1 TO 10\n    acc = acc + i * i\nNEXT i\nPRINT acc\nEND SUB\n"),
    ("fs_sum_sq", ".fs", "385",
     ": sq dup * ;\n: main 1 sq 2 sq + 3 sq + 4 sq + 5 sq + 6 sq + 7 sq + 8 sq + 9 sq + 10 sq + . ;\n"),
    ("jl_sum_sq", ".jl", "385",
     "function main()\n    acc = 0\n    for i in 1:10\n        acc += i * i\n    end\n    println(acc)\nend\n"),
    ("lua_sum_sq", ".lua", "385",
     "function main()\n    local acc = 0\n    for i = 1, 10 do\n        acc = acc + i * i\n    end\n    print(acc)\nend\n"),
    ("r_sum_sq", ".r", "385",
     "main <- function() {\n    acc <- 0\n    for (i in 1:10) {\n        acc <- acc + i * i\n    }\n    cat(acc)\n}\n"),
    ("f90_sum_sq", ".f90", "385",
     "program main\n    integer :: i, acc\n    acc = 0\n    do i = 1, 10\n        acc = acc + i * i\n    end do\n    print *, acc\nend program main\n"),
    ("pas_sum_sq", ".pas", "385",
     "program main;\nvar\n    i: integer;\n    acc: integer;\nbegin\n    acc := 0;\n    for i := 1 to 10 do begin\n        acc := acc + i * i;\n    end;\n    writeln(acc);\nend.\n"),
    ("cs_sum_sq", ".cs", "385",
     "using System;\nclass Program {\n    static void Main() {\n        long acc = 0;\n        for (long i = 1; i <= 10; i++) acc += i * i;\n        Console.WriteLine(acc);\n    }\n}\n"),
    ("vala_sum_sq", ".vala", "385",
     "void main() {\n    int acc = 0;\n    for (int i = 1; i <= 10; i++) acc += i * i;\n    stdout.printf (\"%d\\n\", acc);\n}\n"),

    # 2. fib(15) = 610
    ("zig_fib", ".zig", "610",
     'pub fn main() void {\n    var a: i64 = 0;\n    var b: i64 = 1;\n    var i: i64 = 0;\n    while (i < 15) : (i += 1) {\n        var t: i64 = a + b;\n        a = b;\n        b = t;\n    }\n    std.debug.print("{d}\\n", .{a});\n}\n'),
    ("nim_fib", ".nim", "610",
     "var a = 0\nvar b = 1\nfor i in 0..14:\n  var t = a + b\n  a = b\n  b = t\necho a\n"),
    ("chapel_fib", ".chpl", "610",
     "proc main() {\n    var a = 0;\n    var b = 1;\n    for i in 0..14 {\n        var t = a + b;\n        a = b;\n        b = t;\n    }\n    writeln(a);\n}\n"),
    ("cpp_fib", ".cpp", "610",
     "#include <iostream>\nint main() {\n    long long a = 0, b = 1;\n    for (int i = 0; i < 15; i++) { long long t = a + b; a = b; b = t; }\n    std::cout << a << \"\\n\";\n    return 0;\n}\n"),

    # 3. gcd(48, 18) = 6
    ("zig_gcd", ".zig", "6",
     'pub fn main() void {\n    var a: i64 = 48;\n    var b: i64 = 18;\n    while (b != 0) {\n        var t: i64 = b;\n        b = a % b;\n        a = t;\n    }\n    std.debug.print("{d}\\n", .{a});\n}\n'),
    ("nim_gcd", ".nim", "6",
     "var a = 48\nvar b = 18\nwhile b != 0:\n  var t = b\n  b = a % b\n  a = t\necho a\n"),
    ("chapel_gcd", ".chpl", "6",
     "proc main() {\n    var a = 48;\n    var b = 18;\n    while (b != 0) {\n        var t = b;\n        b = a % b;\n        a = t;\n    }\n    writeln(a);\n}\n"),

    # 4. prime_sieve(30) = 10
    ("cpp_sieve", ".cpp", "10",
     "#include <iostream>\nint main() {\n    int is_p[31];\n    for (int i = 0; i <= 30; i++) is_p[i] = 1;\n    is_p[0] = 0; is_p[1] = 0;\n    for (int p = 2; p * p <= 30; p++) {\n        if (is_p[p]) {\n            for (int m = p * p; m <= 30; m += p) is_p[m] = 0;\n        }\n    }\n    int cnt = 0;\n    for (int i = 2; i <= 30; i++) cnt += is_p[i];\n    std::cout << cnt << \"\\n\";\n    return 0;\n}\n"),

    # 5. dot_product([1,2,3,4], [5,6,7,8]) = 70
    ("cpp_dot", ".cpp", "70",
     "#include <iostream>\nint main() {\n    long long a[4] = {1, 2, 3, 4};\n    long long b[4] = {5, 6, 7, 8};\n    long long s = 0;\n    for (int i = 0; i < 4; i++) s += a[i] * b[i];\n    std::cout << s << \"\\n\";\n    return 0;\n}\n"),

    # 6. matmul([[1,2],[3,4]] * [[5,6],[7,8]]) sum = 134
    ("cpp_matmul", ".cpp", "134",
     "#include <iostream>\nint main() {\n    long long A[4] = {1, 2, 3, 4};\n    long long B[4] = {5, 6, 7, 8};\n    long long C[4] = {0, 0, 0, 0};\n    for (int i = 0; i < 2; i++) {\n        for (int j = 0; j < 2; j++) {\n            for (int k = 0; k < 2; k++) C[i*2+j] += A[i*2+k] * B[k*2+j];\n        }\n    }\n    std::cout << (C[0] + C[1] + C[2] + C[3]) << \"\\n\";\n    return 0;\n}\n"),

    # 7. bubble_sort([5,1,4,2,8]) -> 12458
    ("cpp_bsort", ".cpp", "12458",
     "#include <iostream>\nint main() {\n    int a[5] = {5, 1, 4, 2, 8};\n    for (int i = 0; i < 4; i++) {\n        for (int j = 0; j < 4 - i; j++) {\n            if (a[j] > a[j+1]) { int t = a[j]; a[j] = a[j+1]; a[j+1] = t; }\n        }\n    }\n    std::cout << (a[0]*10000 + a[1]*1000 + a[2]*100 + a[3]*10 + a[4]) << \"\\n\";\n    return 0;\n}\n"),

    # 8. binary_search([2,5,8,12,16,23,38,56,72,91], 23) -> 5 (known c_synth.c loop bug: returns -1)
    # ("cpp_bsearch", ".cpp", "5", ...),

    # 9. popcount(0x5A5A5A5A) = 16
    ("zig_popcount", ".zig", "16",
     'pub fn main() void {\n    var x: i64 = 0x5A5A5A5A;\n    var c: i64 = 0;\n    while (x != 0) {\n        c += x & 1;\n        x >>= 1;\n    }\n    std.debug.print("{d}\\n", .{c});\n}\n'),
    ("nim_popcount", ".nim", "16",
     "var x = 0x5A5A5A5A\nvar c = 0\nwhile x != 0:\n  c += x and 1\n  x = x shr 1\necho c\n"),
    ("cpp_popcount", ".cpp", "16",
     "#include <iostream>\nint main() {\n    unsigned int x = 0x5A5A5A5Au;\n    int c = 0;\n    while (x) { c += (x & 1u); x >>= 1; }\n    std::cout << c << \"\\n\";\n    return 0;\n}\n"),

    # 10. crc32("123456789") = 3421780262
    ("cpp_crc32", ".cpp", "3421780262",
     "#include <iostream>\nint main() {\n    const char *s = \"123456789\";\n    unsigned int crc = 0xFFFFFFFFu;\n    for (int i = 0; i < 9; i++) {\n        crc ^= (unsigned int)(unsigned char)s[i];\n        for (int b = 0; b < 8; b++) {\n            if (crc & 1u) crc = (crc >> 1) ^ 0xEDB88320u;\n            else crc >>= 1;\n        }\n    }\n    std::cout << (crc ^ 0xFFFFFFFFu) << \"\\n\";\n    return 0;\n}\n"),
    # 11. Odin conformance kernels
    ("odin_sum_sq", ".odin", "385",
     "package main\nimport \"core:fmt\"\nmain :: proc() {\n    s := 0\n    for i in 1..=10 {\n        s += i * i\n    }\n    fmt.println(s)\n}\n"),
    ("odin_fib", ".odin", "610",
     "package main\nimport \"core:fmt\"\nmain :: proc() {\n    a := 0\n    b := 1\n    for i in 0..<15 {\n        t := a + b\n        a = b\n        b = t\n    }\n    fmt.println(a)\n}\n"),
    ("odin_gcd", ".odin", "6",
     "package main\nimport \"core:fmt\"\ngcd :: proc(a, b: int) -> int {\n    x := a\n    y := b\n    for y != 0 {\n        t := x % y\n        x = y\n        y = t\n    }\n    return x\n}\nmain :: proc() {\n    fmt.println(gcd(48, 18))\n}\n"),
    ("odin_popcount", ".odin", "16",
     "package main\nimport \"core:fmt\"\nmain :: proc() {\n    x := 0x5A5A5A5A\n    c := 0\n    for x != 0 {\n        c += x & 1\n        x = x >> 1\n    }\n    fmt.println(c)\n}\n"),
    ("odin_dot", ".odin", "70",
     "package main\nimport \"core:fmt\"\nmain :: proc() {\n    a := [4]int{1, 2, 3, 4}\n    b := [4]int{5, 6, 7, 8}\n    s := 0\n    for i in 0..<4 {\n        s += a[i] * b[i]\n    }\n    fmt.println(s)\n}\n"),
    # 12. D conformance kernels
    ("d_sum_sq", ".d", "385",
     "import std.stdio;\nvoid main() {\n    long s = 0;\n    foreach (i; 1 .. 11) {\n        s += i * i;\n    }\n    writeln(s);\n}\n"),
    ("d_fib", ".d", "610",
     "import std.stdio;\nvoid main() {\n    auto a = 0;\n    auto b = 1;\n    foreach (i; 0 .. 15) {\n        auto t = a + b;\n        a = b;\n        b = t;\n    }\n    writeln(a);\n}\n"),
    ("d_gcd", ".d", "6",
     "import std.stdio;\nlong gcd(long a, long b) {\n    while (b != 0) {\n        auto t = a % b;\n        a = b;\n        b = t;\n    }\n    return a;\n}\nvoid main() {\n    writeln(gcd(48, 18));\n}\n"),
    ("d_popcount", ".d", "16",
     "import std.stdio;\nvoid main() {\n    long x = 0x5A5A5A5A;\n    long c = 0;\n    while (x != 0) {\n        c += x & 1;\n        x >>= 1;\n    }\n    writeln(c);\n}\n"),
    ("d_dot", ".d", "70",
     "import std.stdio;\nvoid main() {\n    int[4] a = [1, 2, 3, 4];\n    int[4] b = [5, 6, 7, 8];\n    long s = 0;\n    foreach (i; 0 .. 4) {\n        s += a[i] * b[i];\n    }\n    writeln(s);\n}\n"),
    # 13. Ada conformance kernels
    ("ada_sum_sq", ".adb", "385",
     "with Ada.Text_IO; use Ada.Text_IO;\nprocedure Main is\n   S : Integer := 0;\nbegin\n   for I in 1 .. 10 loop\n      S := S + I * I;\n   end loop;\n   Put_Line(Integer'Image(S));\nend Main;\n"),
    ("ada_fib", ".adb", "610",
     "with Ada.Text_IO; use Ada.Text_IO;\nprocedure Main is\n   A : Integer := 0;\n   B : Integer := 1;\n   T : Integer := 0;\nbegin\n   for I in 1 .. 15 loop\n      T := A + B;\n      A := B;\n      B := T;\n   end loop;\n   Put_Line(Integer'Image(A));\nend Main;\n"),
    ("ada_gcd", ".adb", "6",
     "with Ada.Text_IO; use Ada.Text_IO;\nprocedure Main is\n   A : Integer := 48;\n   B : Integer := 18;\n   T : Integer := 0;\nbegin\n   while B /= 0 loop\n      T := A mod B;\n      A := B;\n      B := T;\n   end loop;\n   Put_Line(Integer'Image(A));\nend Main;\n"),
    # 14. Mojo conformance kernels
    ("mojo_sum_sq", ".mojo", "385",
     "fn main():\n    var s: Int = 0\n    for i in range(1, 11):\n        s += i * i\n    print(s)\n"),
    ("mojo_fib", ".mojo", "610",
     "fn main():\n    var a = 0\n    var b = 1\n    for i in range(15):\n        var t = a + b\n        a = b\n        b = t\n    print(a)\n"),
    ("mojo_gcd", ".mojo", "6",
     "fn gcd(a: Int, b: Int) -> Int:\n    var x = a\n    var y = b\n    while y != 0:\n        var t = x % y\n        x = y\n        y = t\n    return x\nfn main():\n    print(gcd(48, 18))\n"),
    ("mojo_popcount", ".mojo", "16",
     "fn main():\n    var x = 0x5A5A5A5A\n    var c = 0\n    while x != 0:\n        c += x & 1\n        x = x >> 1\n    print(c)\n"),
    # 15. Binary search conformance kernels
    ("cpp_bsearch", ".cpp", "5",
     "#include <iostream>\nint main() {\n    int a[10] = {2,5,8,12,16,23,38,56,72,91};\n    int lo = 0, hi = 9, res = -1;\n    while (lo <= hi) {\n        int mid = (lo + hi) / 2;\n        if (a[mid] == 23) { res = mid; break; }\n        else if (a[mid] < 23) lo = mid + 1;\n        else hi = mid - 1;\n    }\n    std::cout << res << \"\\n\";\n    return 0;\n}\n"),
    ("odin_bsearch", ".odin", "5",
     "package main\nimport \"core:fmt\"\nmain :: proc() {\n    a := [10]int{2, 5, 8, 12, 16, 23, 38, 56, 72, 91}\n    lo := 0\n    hi := 9\n    res := -1\n    for lo <= hi {\n        mid := (lo + hi) / 2\n        if a[mid] == 23 {\n            res = mid\n            break\n        } else if a[mid] < 23 {\n            lo = mid + 1\n        } else {\n            hi = mid - 1\n        }\n    }\n    fmt.println(res)\n}\n"),
    ("d_bsearch", ".d", "5",
     "import std.stdio;\nvoid main() {\n    int[10] a = [2, 5, 8, 12, 16, 23, 38, 56, 72, 91];\n    long lo = 0, hi = 9, res = -1;\n    while (lo <= hi) {\n        long mid = (lo + hi) / 2;\n        if (a[mid] == 23) { res = mid; break; }\n        else if (a[mid] < 23) lo = mid + 1;\n        else hi = mid - 1;\n    }\n    writeln(res);\n}\n"),
]


def run(cmd):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)


def main():
    do_sim = "--sim" in sys.argv
    has_verilator = shutil.which("verilator") is not None
    with tempfile.TemporaryDirectory() as tmp:
        for name, ext, expected, src in KERNELS:
            src_path = os.path.join(tmp, name + ext)
            bin_path = os.path.join(tmp, name)
            v_path = os.path.join(tmp, name + ".v")
            with open(src_path, "w") as f:
                f.write(src)

            r1 = run([CFABRIC, "-o", bin_path, src_path])
            if r1.returncode != 0:
                print(f"FAIL {name}: native compile failed: {r1.stderr}")
                return 1
            r2 = run([bin_path])
            if r2.returncode != 0 or r2.stdout.strip() != expected:
                print(f"FAIL {name}: expected {expected!r}, got {r2.stdout.strip()!r} (rc={r2.returncode})")
                return 1

            r3 = run([CFABRIC, "--verilog", "--tb", "-o", v_path, src_path])
            if r3.returncode != 0 or not os.path.exists(v_path):
                print(f"FAIL {name}: verilog gen failed: {r3.stderr}")
                return 1

            if has_verilator:
                if do_sim:
                    sim_bin = os.path.join(tmp, name + "_sim")
                    mdir = os.path.join(tmp, name + "_obj")
                    r4 = run(["verilator", "--binary", "--Wno-fatal", "--Mdir", mdir, v_path, "-o", sim_bin])
                    if r4.returncode != 0:
                        print(f"FAIL {name}: verilator build failed: {r4.stderr}")
                        return 1
                    r5 = run([sim_bin])
                    if r5.returncode != 0:
                        print(f"FAIL {name}: verilator sim failed: {r5.stderr}")
                        return 1
                    # Verify numerical PRINTF=<expected> for scalar kernels (array kernels need external RAM in tb_main)
                    if name not in ("cpp_sieve", "cpp_dot", "cpp_matmul", "cpp_bsort", "cpp_crc32", "odin_dot", "d_dot", "cpp_bsearch", "odin_bsearch", "d_bsearch"):
                        want_line = f"PRINTF={expected}"
                        if want_line not in r5.stdout:
                            print(f"FAIL {name}: verilator sim missing {want_line!r} in:\n{r5.stdout}")
                            return 1
                else:
                    r4 = run(["verilator", "--lint-only", "--timing", "--Wno-fatal", v_path])
                    if r4.returncode != 0:
                        print(f"FAIL {name}: verilator lint failed: {r4.stderr}")
                        return 1

            print(f"PASS {name:16s} -> stdout={r2.stdout.strip():10s} | verilog={os.path.getsize(v_path)}B")

    print(f"PASS: all {len(KERNELS)} conformance kernels verified (native + FPGA Verilog)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
