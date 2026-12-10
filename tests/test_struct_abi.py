#!/usr/bin/env python3
"""Struct-by-value ABI: CFabric and GCC must agree on how structs are passed.

Builds the same struct-passing code with CFabric and with i686-elf-gcc and
links every combination (CFabric+CFabric, GCC+GCC, CFabric caller -> GCC
callee, GCC caller -> CFabric callee). Each image boots under QEMU and returns
a bitmask of failed checks; the expected exit is (0 << 1) | 1 == 1.
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")

ENTRY_ASM = """
bits 32
section .multiboot
align 4
dd 0x1BADB002, 0, -(0x1BADB002)
section .text
global _start
extern kmain
_start:
    mov esp, 0x800000
    xor ebp, ebp
    cld
    call kmain
    mov edx, 0xF4
    out dx, eax
    cli
    hlt
"""

STRUCTS_H = """
#ifndef STRUCTS_H
#define STRUCTS_H
#include <stdint.h>
typedef struct { int a, b; } S8;
typedef struct { int a, b, c; } S12;
typedef struct { char c; int x; } SP;
typedef struct { short s; char c; } S3;
typedef struct { int v[5]; } S20;
typedef struct { unsigned long long q; int t; } SQ;
typedef struct { uint8_t a; uint16_t b; uint32_t c; } SMix;
int f8(S8 s); int f12(S12 s); int fp(SP s); int f3(S3 s);
int f20(S20 s); int fq(SQ s); int fmix(SMix s);
int many(int a, S8 s, int b, S12 t, int c);
#endif
"""

FUNCS_C = """
#include "structs.h"
int f8(S8 s) { return s.a * 10 + s.b; }
int f12(S12 s) { return s.a + s.b * 10 + s.c * 100; }
int fp(SP s) { return s.c + s.x; }
int f3(S3 s) { return s.s + s.c; }
int f20(S20 s) { int r = 0; for (int i = 0; i < 5; i++) r = r * 3 + s.v[i]; return r; }
int fq(SQ s) { return (int)s.q + s.t; }
int fmix(SMix s) { return s.a + s.b * 2 + (int)s.c; }
int many(int a, S8 s, int b, S12 t, int c) { return a + s.a * s.b + b + t.a + t.b + t.c + c; }
"""

MAIN_C = """
#include "structs.h"
int run_checks(void) {
    int fail = 0;
    S8 a = {3, 4};              if (f8(a) != 34) fail |= 1;
    S12 b = {1, 2, 3};           if (f12(b) != 321) fail |= 2;
    SP c = {'A', 7};            if (fp(c) != 72) fail |= 4;
    S3 d = {1000, 5};           if (f3(d) != 1005) fail |= 8;
    S20 e = {{1, 2, 3, 4, 5}};  if (f20(e) != ((((1*3+2)*3+3)*3+4)*3+5)) fail |= 16;
    SQ q = {1000000000ULL, 3};  if (fq(q) != 1000000003) fail |= 32;
    SMix m = {1, 2, 3};         if (fmix(m) != 8) fail |= 64;
    if (many(1, a, 2, b, 3) != 1 + 12 + 2 + 6 + 3) fail |= 128;
    return fail;
}
int kmain(void) { return run_checks(); }
"""

CFLAGS_BASE = ["-Os", "-ffreestanding", "-fno-builtin"]


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=180, **kw)


def main():
    tools = {name: shutil.which(name) for name in
             ("nasm", "qemu-system-i386", "i686-elf-gcc", "i686-elf-ld")}
    missing = [name for name, path in tools.items() if not path]
    if missing:
        print(f"[SKIP] missing tools: {', '.join(missing)}")
        return 77

    with tempfile.TemporaryDirectory() as td:
        def path(name):
            return os.path.join(td, name)

        for name, text in (("structs.h", STRUCTS_H), ("funcs.c", FUNCS_C),
                           ("main.c", MAIN_C), ("entry.asm", ENTRY_ASM)):
            with open(path(name), "w") as f:
                f.write(text)

        def compile_c(src, out, compiler):
            if compiler == "cf":
                return run([CF, "--arch=i686", "-c", *CFLAGS_BASE, "-I", td, src, "-o", out])
            return run([tools["i686-elf-gcc"], *CFLAGS_BASE, "-I", td, "-c", src, "-o", out])

        def link(out, objs):
            return run([tools["i686-elf-ld"], "-m", "elf_i386", "-Ttext=0x100000",
                        "-e", "_start", "-o", out, path("entry.o"), *objs])

        def boot(elf):
            r = run([tools["qemu-system-i386"], "-kernel", elf, "-nographic",
                     "-no-reboot", "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04"])
            return r.returncode

        r = run([tools["nasm"], "-f", "elf32", "entry.asm", "-o", "entry.o"], cwd=td)
        assert r.returncode == 0, r.stderr

        for src, out, comp in (("main.c", "main_cf.o", "cf"), ("main.c", "main_gcc.o", "gcc"),
                               ("funcs.c", "funcs_cf.o", "cf"), ("funcs.c", "funcs_gcc.o", "gcc")):
            r = compile_c(path(src), path(out), comp)
            assert r.returncode == 0, f"{out} ({comp}): {r.stderr}"

        cases = [
            ("cfabric+cfabric", ["main_cf.o", "funcs_cf.o"]),
            ("gcc+gcc",         ["main_gcc.o", "funcs_gcc.o"]),
            ("cfabric->gcc",    ["main_cf.o", "funcs_gcc.o"]),
            ("gcc->cfabric",    ["main_gcc.o", "funcs_cf.o"]),
        ]
        for label, objs in cases:
            elf = path(f"{label.replace('+', '_').replace('>', '_')}.elf")
            r = link(elf, [path(o) for o in objs])
            assert r.returncode == 0, f"{label}: link failed: {r.stderr}"
            rc = boot(elf)
            assert rc == 1, f"{label}: struct ABI mismatch (exit {rc}, failmask {(rc - 1) // 2})"
        print("[PASS] struct-by-value ABI agrees across CFabric and GCC (all 4 combinations)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
