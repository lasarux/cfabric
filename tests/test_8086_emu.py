#!/usr/bin/env python3
"""End-to-end Intel 8086 / MS-DOS .COM execution tests.

Each C program is compiled with `cfabric --arch=8086 -o prog.com`, placed on a
1.44 MB floppy image behind a small boot sector (tests/i8086_dos_boot.asm) that
installs a minimal INT 21h, and run under qemu-system-i386 in real mode.  The
program's `main` return value comes back through DOS AH=4Ch, which the boot
shim forwards to QEMU's isa-debug-exit device.

Requires nasm and qemu-system-i386; skips (77) when either is missing.
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CFABRIC = os.path.join(ROOT, "cfabric")
BOOT_ASM = os.path.join(ROOT, "tests", "i8086_dos_boot.asm")
PAYLOAD_SECTORS = 16          # must match tests/i8086_dos_boot.asm
FLOPPY_BYTES = 1474560        # 1.44 MB, 18 sectors/track, 2 heads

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
int main(void) { return puts_like("DOS16"); }
""", 5, ""),
    ("putchar", """
int putchar(int c);
int main(void) {
    putchar('8'); putchar('0'); putchar('8'); putchar('6'); putchar('\\n');
    return 42;
}
""", 42, "8086\n"),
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
const char *msg = "DOS!";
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


def read_exit_and_stdout(run):
    return run.returncode, run.stdout


def main():
    tools = {name: shutil.which(name) for name in ("nasm", "qemu-system-i386")}
    missing = [name for name, path in tools.items() if not path]
    if missing:
        print(f"[SKIP] missing tools: {', '.join(missing)}")
        return 77

    with tempfile.TemporaryDirectory() as td:
        boot_bin = os.path.join(td, "boot.bin")
        r = subprocess.run([tools["nasm"], "-f", "bin", "-o", boot_bin, BOOT_ASM],
                           capture_output=True, text=True)
        if r.returncode != 0:
            print(r.stderr, file=sys.stderr)
            return 1
        boot = open(boot_bin, "rb").read()
        assert len(boot) == 512, f"boot sector is {len(boot)} bytes, expected 512"

        passed = 0
        for name, src, exp_exit, exp_out in TESTS:
            c_path = os.path.join(td, f"{name}.c")
            with open(c_path, "w") as f:
                f.write(src)
            for opt_name, opt_env in (("O2", None), ("O0", {"CF_NO_OPT": "1"})):
                com_path = os.path.join(td, f"{name}-{opt_name}.com")
                img_path = os.path.join(td, f"{name}-{opt_name}.img")
                env = dict(os.environ)
                if opt_env:
                    env.update(opt_env)
                r = subprocess.run([CFABRIC, "--arch=8086", "-o", com_path, c_path],
                                   capture_output=True, text=True, env=env)
                if r.returncode != 0:
                    print(f"FAIL {name} [{opt_name}]: compile failed\n{r.stderr}",
                          file=sys.stderr)
                    return 1
                com = open(com_path, "rb").read()
                if len(com) > PAYLOAD_SECTORS * 512:
                    print(f"FAIL {name} [{opt_name}]: .COM is {len(com)} bytes (boot shim loads "
                          f"{PAYLOAD_SECTORS * 512})", file=sys.stderr)
                    return 1

                img = bytearray(FLOPPY_BYTES)
                img[0:512] = boot
                img[512:512 + len(com)] = com
                with open(img_path, "wb") as f:
                    f.write(img)

                r = subprocess.run(
                    [tools["qemu-system-i386"], "-machine", "pc", "-boot", "a",
                     "-drive", f"if=floppy,format=raw,file={img_path}",
                     "-display", "none", "-serial", "stdio",
                     "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04",
                     "-no-reboot"],
                    input=b"", capture_output=True, timeout=60)
                want_rc = (exp_exit << 1) | 1
                got_out = r.stdout.decode("latin-1")
                if r.returncode != want_rc or got_out != exp_out:
                    print(f"FAIL {name} [{opt_name}]: exit={r.returncode} (wanted {want_rc}), "
                          f"stdout={got_out!r} (wanted {exp_out!r})\n"
                          f"qemu stderr={r.stderr.decode('latin-1')!r}", file=sys.stderr)
                    return 1
            print(f"test_8086_emu [{name}]: exit={exp_exit}, output={exp_out!r} (PASS, O2+O0)")
            passed += 1

        print(f"test_8086_emu: {passed}/{len(TESTS)} tests passed (optimized and -O0)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
