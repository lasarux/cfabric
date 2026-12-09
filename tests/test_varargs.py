#!/usr/bin/env python3
"""C99 varargs: user-defined variadic functions and forwarding a va_list.

Darwin/ARM64 uses a pointer to stack arguments. Linux/ARM64 uses the AAPCS64
record with general and SIMD register save areas and a stack overflow cursor.
Check both list traversal and forwarding to the host's vsnprintf.
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")

SRC = r"""
#include <stdio.h>
#include <string.h>
#include <stdarg.h>

static int sum(int n, ...) {
    va_list ap;
    va_start(ap, n);
    int s = 0;
    for (int i = 0; i < n; i++) s += va_arg(ap, int);
    va_end(ap);
    return s;
}

static double dsum(int n, ...) {
    va_list ap;
    va_start(ap, n);
    double s = 0;
    for (int i = 0; i < n; i++) s += va_arg(ap, double);
    va_end(ap);
    return s;
}

/* mix integer, pointer and double varargs in one list: the layout must be the
 * platform's (8 bytes per slot), not something we invented */
static int describe(char *out, int cap, int n, ...) {
    va_list ap, copy;
    va_start(ap, n);
    va_copy(copy, ap);
    const char *tag = va_arg(ap, const char *);
    double d = va_arg(ap, double);
    int k = va_arg(ap, int);
    long long big = va_arg(ap, long long);
    int out_n = snprintf(out, (size_t)cap, "%s|%.2f|%d|%lld|%d", tag, d, k, big, sum(2, 3, 4));
    /* the copy still points at the start */
    int first = (int)strlen(va_arg(copy, const char *));
    va_end(ap);
    va_end(copy);
    return out_n + first;
}

/* Doom's shape exactly: a variadic wrapper forwards its va_list to a
 * non-variadic helper that takes one, which forwards to the host. */
static int my_vsnprintf(char *buf, int cap, const char *f, va_list args) {
    va_list copy;
    va_copy(copy, args);
    int (*format)(char *, size_t, const char *, va_list) = vsnprintf;
    int len = format(buf, (size_t)cap, f, copy);
    va_end(copy);
    return len;
}

static int vfmt(char *buf, int cap, const char *f, ...) {
    va_list ap;
    va_start(ap, f);
    int r = my_vsnprintf(buf, cap, f, ap);
    va_end(ap);
    return r;
}

static int next_int(va_list *ap) { return va_arg(*ap, int); }

double spill(int n, double initial, ...) {
    va_list ap;
    va_start(ap, initial);
    double result = initial;
    for (int i = 0; i < n; i++) {
        int x = next_int(&ap);
        double d = va_arg(ap, double);
        result += x * (i + 1) + d;
    }
    va_end(ap);
    return result;
}

int after_named(int a, int b, int c, int d, int e, int f, int g, int h, int ninth, ...) {
    va_list ap;
    char large[560];
    large[559] = ninth;
    va_start(ap, ninth);
    int result = large[559] + va_arg(ap, int);
    va_end(ap);
    return result;
}

int main(void) {
    char line[128];
    char fmt[64];
    printf("%d\n", sum(5, 1, 2, 3, 4, 5));
    printf("%.3f\n", dsum(4, 0.5, 1.25, 2.0, 3.0));
    printf("%d\n", describe(line, sizeof(line), 4, "tag", 2.5, 7, 1234567890123LL));
    printf("%s\n", line);
    vfmt(fmt, sizeof(fmt), "<%s:%d:%c>", "id", 99, 'z');
    printf("%s\n", fmt);
    printf("%zu %.2f\n", sizeof(va_list),
           spill(11, 0.25, 1, 0.5f, 2, 1.0, 3, 1.5, 4, 2.0, 5, 2.5, 6, 3.0,
                 7, 3.5, 8, 4.0, 9, 4.5, 10, 5.0, 11, 5.5));
    return 0;
}
"""


def run(cmd, timeout=120):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)


def main():
    print("\n=== C99 varargs (va_list ABI) ===")
    if sys.platform not in ("darwin", "linux") or os.uname().machine not in ("arm64", "aarch64"):
        print("  skipped: native ARM64 is required")
        return 0

    clang = shutil.which("clang") or shutil.which("cc")
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "va.c")
        with open(src, "w") as f:
            f.write(SRC)

        ours = run([CF, src])
        if ours.returncode != 0:
            print("  [FAIL] cfabric: %s" % (ours.stderr or ours.stdout).strip()[:300])
            return 1

        ref = os.path.join(td, "ref")
        built = run([clang, "-w", "-o", ref, src])
        if built.returncode != 0:
            print("  [FAIL] clang could not build the reference")
            return 1
        want = run([ref])

        if ours.stdout != want.stdout:
            print("  [FAIL] output differs from clang")
            print("    cfabric: %r" % ours.stdout)
            print("    clang:   %r" % want.stdout)
            return 1
        print("  [PASS] variadic functions match clang byte for byte")

        if sys.platform == "linux":
            obj, exe = os.path.join(td, "va.o"), os.path.join(td, "va")
            driver = os.path.join(td, "driver.c")
            with open(driver, "w") as f:
                f.write("""
                    int cf_varargs_main(void);
                    double spill(int, double, ...);
                    int after_named(int, int, int, int, int, int, int, int, int, ...);
                    int main(void) {
                        if (spill(2, 0.25, 4, 0.5, 6, 1.25) != 18.0 ||
                            after_named(1,2,3,4,5,6,7,8,35,7) != 42) return 1;
                        return cf_varargs_main();
                    }
                """)
            for cmd in ([CF, "-c", "-fPIC", "-Dmain=cf_varargs_main", src, "-o", obj],
                        [clang, driver, obj, "-o", exe]):
                r = run(cmd)
                if r.returncode != 0:
                    print(f"  [FAIL] object build: {r.stderr.strip()[:300]}")
                    return 1
            linked = run([exe])
            if linked.returncode != 0 or linked.stdout != want.stdout:
                print(f"  [FAIL] linked object output: {linked.stdout!r} vs {want.stdout!r}")
                return 1
            print("  [PASS] linked object forwards the native va_list")

        # x86-64 has a varargs ABI in the JIT: it must match clang, not reject.
        x64 = os.path.join(ROOT, "cfabric-x64")
        if os.path.exists(x64):
            ref_x64 = os.path.join(td, "ref-x64")
            built = run([clang, "-arch", "x86_64", "-w", "-o", ref_x64, src])
            if built.returncode != 0:
                print("  [FAIL] clang could not build the x64 reference")
                return 1
            want_x64 = run([ref_x64])
            r = run([x64, src])
            if r.returncode != 0 or r.stdout != want_x64.stdout:
                print("  [FAIL] x64 varargs output: %r vs %r"
                      % (r.stdout, want_x64.stdout))
                return 1
            print("  [PASS] x64 matches clang byte for byte")

        # RV64 has no varargs ABI: reject loudly, never miscompile.
        r = run([CF, "--arch=rv64", "--emit-only", src])
        msg = (r.stderr or "") + (r.stdout or "")
        if r.returncode == 0 or "variadic" not in msg:
            print("  [FAIL] rv64 did not reject varargs clearly: rc=%d %s"
                  % (r.returncode, msg.strip()[:160]))
            return 1
        print("  [PASS] rv64 rejects variadic definitions with a clear message")
    return 0


if __name__ == "__main__":
    sys.exit(main())
