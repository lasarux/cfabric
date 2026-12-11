#!/usr/bin/env python3
"""FFI surface audit: the compiler's libc facade must stay consistent.

CFabric has no stdlib implementation; it has two hand-maintained lists that
must agree:

  * the virtual headers emitted by src/frontend/c/c_virtual_headers.c (extern declarations), and
  * the pre-bound dlsym-avoiding table in src/runtime.c.

The getenv bug was exactly this drift: a libc function absent from the headers
compiled through an implicit zero-parameter signature and segfaulted at
runtime. This audit makes that class of failure a test failure instead.

Checks:
  1. every pre-bound name is declared in the virtual headers (table ⊆ headers);
  2. every declared non-intrinsic function actually resolves on this host --
     a generated probe references each as a value, so an unresolvable symbol
     fails at COMPILE time with CFabric's clear error, not at runtime;
  3. advisory coverage report: declared functions never exercised anywhere in
     tests/, so untested surface is visible at a glance.
"""
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# Math functions c_synth.c turns into pure ops instead of extern calls; they
# are intrinsics, not symbols, so the value-reference probe skips them.
INTRINSICS = {"sqrt", "sqrtf", "fabs", "fabsf", "floor", "floorf", "abs",
              # GPU thread index: lowered by the GPU emitter, no host symbol.
              "__cf_tid"}

# Symbols the *compiler* itself calls (pre-bound in cf_resolve_extern), never
# declared in a source header the user can include: the auto-parallel runtime.
RUNTIME_INTRINSICS = {"cf_run_parallel"}

# Present only in the Darwin virtual headers.
DARWIN_ONLY = {"__error", "fstatfs", "mach_absolute_time", "mach_timebase_info",
               "pthread_jit_write_protect_np", "statfs", "sys_icache_invalidate"}
LINUX_ONLY = {"__errno_location", "clock_nanosleep", "explicit_bzero", "malloc_usable_size", "ptrace",
              "pthread_condattr_setclock", "syscall"}

# glibc supplies atexit at link time. Probe sigsetjmp through its public name.
JIT_PROBE_SKIP = {"atexit", "__sigsetjmp"}


def find_in(path, pattern):
    with open(path) as f:
        return re.findall(pattern, f.read())


# src/frontend/c/c_virtual_headers.c carries a second, target-gated declaration set for
# --target=x86_64-windows: MSVC's CRT entry points (__acrt_iob_func) and the
# underscore-prefixed _open/_read/... aliases.  They are intentionally absent
# from a POSIX host libc, so the target-agnostic textual scan below must not
# treat them as part of the host facade.
WINDOWS_HEADER_BEGIN = "static bool cf_pp_inject_windows_header"
WINDOWS_HEADER_END = "bool cf_pp_inject_virtual_header"


def host_header_text():
    path = os.path.join(ROOT, "src", "frontend", "c", "c_virtual_headers.c")
    with open(path) as f:
        text = f.read()
    if sys.platform != "win32":
        start = text.find(WINDOWS_HEADER_BEGIN)
        end = text.find(WINDOWS_HEADER_END, start + 1)
        if start >= 0 and end > start:
            text = text[:start] + text[end:]
    return text


def declared_functions():
    """Extern declarations from the host-facing virtual-header strings."""
    names = {}
    for lit in re.findall(r'"extern[^"]*?"', host_header_text()):
        # Drop the escaped newline from each C string literal.
        decl = lit.strip('"').replace("\\n", "").strip().rstrip(";")
        # Function prototypes *and* extern variables (stdout, stderr, errno):
        # both are part of the host surface and must be declared.
        head = decl[: decl.index("(")] if "(" in decl else decl
        head = head.strip()
        m = re.match(r"^extern\s+(.*)$", head)
        if not m:
            continue
        toks = re.split(r"[\s\*]+", m.group(1).strip())
        name = toks[-1] if toks else None
        if name and re.match(r"^[A-Za-z_]\w*$", name):
            names[name] = decl.replace("\\n", "")
    return names


def prebound_names():
    runtime = os.path.join(ROOT, "src", "runtime.c")
    return set(find_in(runtime, r'strcmp\(name, "([A-Za-z_]\w*)"\)'))


def exercised_names():
    """names mentioned anywhere in tests/ or bench/ (rough call coverage)."""
    blob = []
    for base in ("tests", "bench"):
        for r, _, files in os.walk(os.path.join(ROOT, base)):
            for fn in files:
                if fn.endswith((".c", ".py")):
                    with open(os.path.join(r, fn), errors="ignore") as f:
                        blob.append(f.read())
    return "\n".join(blob)


def main():
    print("\n=== FFI surface audit ===")
    subprocess.run([sys.executable, os.path.join(ROOT, "tools", "gen_virtual_decls.py"),
                    "--check"], check=True)
    header, table = declared_functions(), prebound_names()
    print(f"  virtual-header externs: {len(header)}   pre-bound: {len(table)}   "
          f"intrinsics: {len(INTRINSICS)}")
    fails = 0

    # 1. table ⊆ headers
    drift = sorted(table - set(header) - RUNTIME_INTRINSICS)
    if drift:
        print(f"  [FAIL] pre-bound but never declared: {', '.join(drift)}")
        fails += 1
    else:
        print("  [PASS] every pre-bound function is declared in the headers")

    # 2. compile-time resolution probe (skip intrinsics: they are pure ops)
    probe_lines = ["#include <stdio.h>", "#include <stdlib.h>", "#include <string.h>",
                   "#include <math.h>", "#include <time.h>", "#include <stdint.h>",
                   "#include <ctype.h>", "#include <errno.h>",
                   "#include <unistd.h>", "#include <pwd.h>", "#include <grp.h>", "#include <fcntl.h>",
                   "#include <sys/stat.h>", "#include <dirent.h>",
                   "#include <sys/time.h>", "#include <sys/mman.h>", "#include <sys/file.h>",
                   "#include <sys/utsname.h>", "#include <sys/resource.h>", "#include <sys/socket.h>",
                   "#include <arpa/inet.h>", "#include <sys/ioctl.h>", "#include <netdb.h>",
                   "#include <net/if.h>", "#include <poll.h>", "#include <sys/uio.h>", "#include <sys/shm.h>",
                   "#include <sys/xattr.h>",
                   "#include <dlfcn.h>", "#include <pthread.h>",
                   "#include <sys/wait.h>", "#include <setjmp.h>", "#include <signal.h>",
                   "#include <semaphore.h>", "#include <spawn.h>", "#include <termios.h>",
                   "#include <wchar.h>"]
    if sys.platform == "darwin":
        # Declared only on Darwin (the compiler picks platform values when it is
        # built), so including them elsewhere would make the probe fail.
        probe_lines += ["#include <mach/mach_time.h>",
                        "#include <libkern/OSCacheControl.h>",
                        "#include <sys/mount.h>"]
    if sys.platform == "linux":
        probe_lines += ["#include <malloc.h>", "#include <sys/ptrace.h>"]
    probe_lines.append("int main(void) {")
    # extern *variables* (stdout, stderr, errno) are checked by rule 1; taking
    # their value here would test the object's contents, not its address.
    funcs = sorted(n for n in header if n not in INTRINSICS | JIT_PROBE_SKIP and "(" in header[n])
    if sys.platform != "darwin":
        try:
            glibc = os.confstr("CS_GNU_LIBC_VERSION")
        except (ValueError, OSError):
            glibc = None
        if not glibc or tuple(map(int, glibc.split()[-1].split("."))) < (2, 36):
            funcs.remove("arc4random_uniform")
    if os.uname().machine not in ("aarch64", "arm64"):
        funcs = [n for n in funcs if n not in {"ldexpl", "frexpl", "fabsl"}]
    if sys.platform != "darwin":
        # The declaration scan is textual, so it also sees names inside the
        # lexer's #ifdef __APPLE__ blocks that this build never emits.
        funcs = [n for n in funcs if n not in DARWIN_ONLY]
    if sys.platform != "linux":
        funcs = [n for n in funcs if n not in LINUX_ONLY]
    other_errno_accessor = "__errno_location" if hasattr(sys, "getandroidapilevel") else "__errno"
    funcs = [n for n in funcs if n != other_errno_accessor]
    for i, n in enumerate(funcs):
        probe_lines.append(f"    void *p{i} = (void *){n}; if (p{i} == 0) return {i + 1};")
    probe_lines.append("    return 0;\n}")
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "probe.c")
        with open(src, "w") as f:
            f.write("\n".join(probe_lines))
        r = subprocess.run([os.path.join(ROOT, "cfabric"), src],
                           capture_output=True, text=True, cwd=ROOT)
        if r.returncode != 0:
            print(f"  [FAIL] unresolved or unreferenceable declaration: "
                  f"{(r.stderr or r.stdout).strip()[:400]}")
            fails += 1
        else:
            print(f"  [PASS] all {len(funcs)} JIT declarations resolve on this host")

    # 3. coverage (advisory)
    used = exercised_names()
    quiet = sorted(n for n in header if not re.search(r"\b%s\b" % n, used))
    if quiet:
        print(f"  note: {len(quiet)} declared functions are not exercised by any "
              f"test: {', '.join(quiet)}")
    else:
        print("  note: every declared function is exercised by at least one test")

    if fails:
        print(f"\nFFI audit: {fails} failure(s)")
        return 1
    print("  FFI surface consistent")
    return 0


if __name__ == "__main__":
    sys.exit(main())
