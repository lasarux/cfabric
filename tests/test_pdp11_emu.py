#!/usr/bin/env python3
"""End-to-end Digital PDP-11 execution tests.

Each C program is compiled with `cfabric --arch=pdp11 -o prog.bin` and run by
tests/pdp11_run.c, a small in-tree PDP-11 interpreter that implements the DL11
console registers at their real addresses (177560..177566).  `main`'s return
value comes back as the process exit status, exactly like the 8086 suite's DOS
AH=4Ch path.

The C integer subset is the same one the 8086 target covers, so the corpus is
shared.  Runs every program at the default optimization level and at -O0.
"""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CFABRIC = os.path.join(ROOT, "cfabric")
RUNNER_SRC = os.path.join(ROOT, "tests", "pdp11_run.c")

TESTS = [
    ("arith", "int main(void) { int a = 10; int b = 32; return a + b; }", 42, ""),
    ("sub_neg", "int main(void) { int a = 50; int b = 8; return (a - b) - 2; }", 40, ""),
    ("mul_div", "int main(void) { int a = 7 * 6; int b = a / 2; return b + (a % 5); }", 23, ""),
    ("shifts", "int main(void) { int a = 3 << 4; return a >> 2; }", 12, ""),
    ("loop_sum", """
int main(void) {
    int s = 0;
    for (int i = 1; i <= 10; i++) s += i;
    return s;
}
""", 55, ""),
    ("while_do", """
int main(void) {
    int i = 0, s = 0;
    do { s += 2; i++; } while (i < 5);
    while (i > 0) { s++; i--; }
    return s; /* 10 + 5 */
}
""", 15, ""),
    ("rec_fact", """
int fact(int n) { if (n <= 1) return 1; return n * fact(n - 1); }
int main(void) { return fact(5); }
""", 120, ""),
    ("signed_cmp", """
int main(void) {
    int a = -7, b = 3;
    int x = a < b ? 20 : 30;
    int y = a >= -7 ? 4 : 5;
    return x + y; /* 24 */
}
""", 24, ""),
    ("globals", """
int g_arr[4] = {10, 20, 30, 40};
int g_total;
int sum(void) { int s = 0; for (int i = 0; i < 4; i++) s += g_arr[i]; return s; }
int main(void) { g_total = sum(); return g_total; /* 100 */ }
""", 100, ""),
    ("char_array", """
int puts_like(const char *s) {
    int n = 0;
    while (s[n]) n++;
    return n;
}
int main(void) { return puts_like("PDP11"); }
""", 5, ""),
    ("putchar", """
int putchar(int c);
int main(void) {
    putchar('P'); putchar('D'); putchar('P'); putchar('\\n');
    return 42;
}
""", 42, "PDP\n"),
    ("func_ptr", """
int inc(int x) { return x + 1; }
int main(void) {
    int (*fp)(int) = inc;
    return fp(41);
}
""", 42, ""),
    ("local_array", """
int main(void) {
    int buf[4];
    for (int i = 0; i < 4; i++) buf[i] = i * 10 + 1;
    return buf[0] + buf[1] + buf[2] + buf[3]; /* 64 */
}
""", 64, ""),
    ("short_circuit", """
int main(void) {
    int a = 0, b = 5;
    int x = (a && b) ? 1 : 2;
    int y = (a || b) ? 10 : 20;
    return x + y + (a != 0) * 7; /* 12 */
}
""", 12, ""),
    ("hex_ops", """
int main(void) {
    unsigned int x = 0xF0F0;
    unsigned int y = 0x0FF0;
    unsigned int a = x & y;     /* 0x00F0 */
    unsigned int o = x | y;     /* 0xFFF0 */
    unsigned int z = x ^ y;     /* 0xFF00 */
    return (int)((a >> 4) + ((o >> 8) & 0x0F) + ((z >> 8) >> 4)); /* 45 */
}
""", 45, ""),
    ("multi_arg", """
int add3(int a, int b, int c) { return a + b + c; }
int main(void) { return add3(10, 20, 12); }
""", 42, ""),
    ("var_shift", """
int main(void) {
    int x = 1;
    for (int n = 0; n < 6; n++) x = x << 1;
    return x >> 1; /* 32 */
}
""", 32, ""),
    ("global_ptr", """
int g = 7;
int *p = &g;
int main(void) { *p += 35; return g; }
""", 42, ""),
    ("global_string", """
const char *msg = "PDP!";
int main(void) {
    int n = 0;
    while (msg[n]) n++;
    return n + 38; /* 4 + 38 */
}
""", 42, ""),
    ("struct_member", """
struct P { char a; int b; };
int main(void) {
    struct P p;
    p.a = 2; p.b = 40;
    return p.a + p.b;
}
""", 42, ""),
    ("switch_small", """
int f(int x) {
    switch (x) {
        case 0: return 10;
        case 1: return 20;
        default: return 12;
    }
}
int main(void) { return f(1) + f(0); }
""", 30, ""),
    ("div_neg", """
int main(void) {
    int a = -100;
    int q = a / 7;   /* -14 */
    int r = a % 7;   /* -2  */
    return q + r + 58; /* 42 */
}
""", 42, ""),
    ("unsigned_cmp", """
int main(void) {
    unsigned int big = 0xFFFF;
    unsigned int one = 1;
    int a = big > one;
    int b = big < one;
    return 40 + a + b; /* 41 */
}
""", 41, ""),
    ("ptr_walk", """
int g[5] = {1, 2, 3, 4, 30};
int main(void) {
    int *p = g;
    int s = 0;
    for (int i = 0; i < 5; i++) s += p[i];
    return s; /* 40 */
}
""", 40, ""),
    ("call_loop", """
int step(int x) { return x * 2 + 1; }
int main(void) {
    int s = 0;
    for (int i = 0; i < 3; i++) s += step(i);
    return s; /* 1 + 3 + 5 = 9 */
}
""", 9, ""),
    ("char_signed", """
int main(void) {
    char c = -1;
    return (c < 0 ? 40 : 1) + (sizeof(char) == 1 ? 2 : 0); /* 42 */
}
""", 42, ""),
    ("putchar_loop", """
int putchar(int c);
int main(void) {
    for (char c = 'A'; c < 'E'; c++) putchar(c);
    return 42;
}
""", 42, "ABCD"),
    ("uchar_zext", """
int main(void) {
    unsigned char c = 200;
    int x = c;
    return (x == 200) ? 42 : 1;
}
""", 42, ""),
    ("short_neg", """
int main(void) {
    short s = -5;
    return (s < 0) ? 42 : 1;
}
""", 42, ""),
    ("exit_call", """
void exit(int status);
int main(void) {
    exit(7);
    return 42; /* unreachable */
}
""", 7, ""),
    ("arg_order", """
int sub(int a, int b) { return a - b; }
int sub3(int a, int b, int c) { return a - b - c; }
int main(void) { return sub(50, 8) + sub3(55, 10, 5); }
""", 82, ""),
    ("putchar_ret", """
int putchar(int c);
int main(void) {
    int r = putchar('X');
    return r == 'X' ? 42 : 1;
}
""", 42, "X"),
    ("ilp16_sizes", """
int main(void) {
    return (sizeof(void *) == 2 && sizeof(size_t) == 2 &&
            sizeof(short) == 2 && sizeof(long) == 4) ? 42 : 1;
}
""", 42, ""),
    ("div_const", """
int main(void) {
    int a = 2121;
    int b = a / 100;   /* 21 */
    int c = a / 1000;  /* 2  */
    int d = a % 100;   /* 21 */
    return b + c + d;  /* 44 */
}
""", 44, ""),
    ("big_local", """
int main(void) {
    char buf[300];
    int s = 0;
    for (int i = 0; i < 300; i++) buf[i] = (char)(i & 0x7F);
    for (int i = 0; i < 300; i++) s += buf[i];
    return s & 0x7F; /* 17202 mod 128 = 50 */
}
""", 50, ""),
]


def main():
    with tempfile.TemporaryDirectory() as td:
        runner = os.path.join(td, "pdp11_run")
        r = subprocess.run(["cc", "-O2", "-std=c99", RUNNER_SRC, "-o", runner],
                           capture_output=True, text=True)
        if r.returncode != 0:
            print(r.stderr, file=sys.stderr)
            return 1

        failures = []
        for opt_name, opt_env in (("O2", None), ("O0", {"CF_NO_OPT": "1"})):
            for name, src, exp_exit, exp_out in TESTS:
                c_path = os.path.join(td, f"{name}.c")
                with open(c_path, "w") as f:
                    f.write(src)
                bin_path = os.path.join(td, f"{name}.bin")

                env = dict(os.environ)
                if opt_env:
                    env.update(opt_env)
                r = subprocess.run([CFABRIC, "--arch=pdp11", "-o", bin_path, c_path],
                                   capture_output=True, text=True, env=env)
                if r.returncode != 0:
                    print(f"FAIL {name} [{opt_name}]: compile failed\n{r.stderr}",
                          file=sys.stderr)
                    failures.append(name)
                    continue

                run = subprocess.run([runner, bin_path], capture_output=True, text=True,
                                     timeout=120)
                got_out = run.stdout.replace("\r\n", "\n")
                if run.returncode != exp_exit or got_out != exp_out:
                    print(f"FAIL {name} [{opt_name}]: exit={run.returncode} "
                          f"(want {exp_exit}) output={got_out!r} (want {exp_out!r})",
                          file=sys.stderr)
                    failures.append(name)
                else:
                    print(f"test_pdp11_emu [{name} {opt_name}]: PASS")

    if failures:
        print(f"test_pdp11_emu: {len(failures)} failure(s): {', '.join(failures)}")
        return 1
    print(f"test_pdp11_emu: {len(TESTS)}/{len(TESTS)} tests passed (optimized and -O0)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
