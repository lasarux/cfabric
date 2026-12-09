#!/usr/bin/env python3
"""IA-32 ELF32 relocatable objects: compile two TUs with cfabric, link them with
the ordinary i686-elf toolchain, and boot the result under QEMU.

Exercises cross-TU calls, extern data, .bss, .rodata strings and pointer
initializers through real R_386_32 / R_386_PC32 relocations.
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

LINK_LD = """
ENTRY(_start)
SECTIONS {
  . = 0x100000;
  .text : { *(.multiboot) *(.text*) }
  .rodata : { *(.rodata*) }
  .data : { *(.data*) }
  .bss : { *(.bss*) *(COMMON) }
}
"""

A_C = """
int g = 7;
const char *msg = "hi";
int add(int a, int b) { return a + b; }
"""

B_C = """
extern int g;
extern const char *msg;
int add(int a, int b);
static int sarr[8];
int kmain(void) {
    sarr[0] = add(g, 3) + msg[0];
    return sarr[0];
}
"""


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=60, **kw)


def main():
    tools = {name: shutil.which(name) for name in
             ("i686-elf-ld", "nasm", "qemu-system-i386")}
    missing = [name for name, path in tools.items() if not path]
    if missing:
        print(f"[SKIP] missing tools: {', '.join(missing)}")
        return 77

    with tempfile.TemporaryDirectory() as td:
        def path(name):
            return os.path.join(td, name)

        for name, text in (("a.c", A_C), ("b.c", B_C), ("entry.asm", ENTRY_ASM),
                           ("link.ld", LINK_LD)):
            with open(path(name), "w") as f:
                f.write(text)

        for name in ("a", "b"):
            r = run([CF, "--arch=i686", "-c", "-o", path(name + ".o"), path(name + ".c")])
            assert r.returncode == 0, f"{name}.c: {r.stderr}"
        r = run([tools["nasm"], "-f", "elf32", "entry.asm", "-o", "entry.o"], cwd=td)
        assert r.returncode == 0, r.stderr

        r = run([tools["i686-elf-ld"], "-T", "link.ld", "-o", "k.elf",
                 "entry.o", "a.o", "b.o"], cwd=td)
        assert r.returncode == 0, r.stderr

        r = run([tools["qemu-system-i386"], "-kernel", path("k.elf"), "-nographic",
                 "-no-reboot", "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04"])
        # kmain() == add(7, 3) + 'h' == 114; QEMU exits with (114 << 1) | 1.
        assert r.returncode == (114 << 1) | 1, (
            f"unexpected exit {r.returncode} (wanted {(114 << 1) | 1})\n"
            f"stdout={r.stdout!r}\nstderr={r.stderr!r}")
        print("[PASS] IA-32 ELF32 objects link with i686-elf-ld and boot in QEMU")
    return 0


if __name__ == "__main__":
    sys.exit(main())
