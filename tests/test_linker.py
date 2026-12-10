#!/usr/bin/env python3
"""CFabric's own static linker: compile IA-32 TUs, link them with
`cfabric --linker=cfabric` (no GNU ld), and boot the result under QEMU.

Covers cross-TU calls, extern data, .bss, .rodata strings, pointer
initializers, ar archive members, linker-defined symbols (--defsym),
--gc-sections, and lazy archive extraction.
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
extern __bss_start
_start:
    mov esp, 0x800000
    xor ebp, ebp
    cld
    mov ecx, __bss_start
    call kmain
    mov edx, 0xF4
    out dx, eax
    cli
    hlt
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

# Same symbol as A_C's `add`, so the member must only be pulled if needed.
DUP_C = """
int add(int a, int b) { return a - b; }
"""

DEFSYM = "--defsym=__bss_start=.bss"
KEEP_MB = "--keep-section=.multiboot"


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=120, **kw)


def boot(tools, elf):
    r = run([tools["qemu-system-i386"], "-kernel", elf, "-nographic",
             "-no-reboot", "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04"])
    # kmain() == add(7, 3) + 'h' == 114; QEMU exits with (114 << 1) | 1.
    want = (114 << 1) | 1
    assert r.returncode == want, (
        f"unexpected exit {r.returncode} (wanted {want})\n"
        f"stdout={r.stdout!r}\nstderr={r.stderr!r}")


def main():
    tools = {name: shutil.which(name) for name in
             ("nasm", "qemu-system-i386")}
    readelf = next((shutil.which(n) for n in
                    ("readelf", "i686-elf-readelf", "llvm-readelf") if shutil.which(n)), None)
    # The host `ar` rejects non-Mach-O members on macOS, so prefer a
    # cross/LLVM archiver that accepts ELF objects.
    ar = next((shutil.which(n) for n in
               ("i686-elf-ar", "llvm-ar", "ar") if shutil.which(n)), None)
    missing = [name for name, path in tools.items() if not path]
    if missing or not readelf or not ar:
        print(f"[SKIP] missing tools: {', '.join(missing + ([] if readelf else ['readelf']) + ([] if ar else ['ar']))}")
        return 77

    with tempfile.TemporaryDirectory() as td:
        def path(name):
            return os.path.join(td, name)

        for name, text in (("a.c", A_C), ("b.c", B_C), ("dup.c", DUP_C),
                           ("entry.asm", ENTRY_ASM)):
            with open(path(name), "w") as f:
                f.write(text)

        for name in ("a", "b", "dup"):
            r = run([CF, "--arch=i686", "-c", "-o", path(name + ".o"), path(name + ".c")])
            assert r.returncode == 0, f"{name}.c: {r.stderr}"
        r = run([tools["nasm"], "-f", "elf32", "entry.asm", "-o", "entry.o"], cwd=td)
        assert r.returncode == 0, r.stderr

        # 1. Plain object link with a linker-defined symbol.
        r = run([CF, "--linker=cfabric", "--arch=i686", DEFSYM, "-o", path("k.elf"),
                 path("entry.o"), path("a.o"), path("b.o")])
        assert r.returncode == 0, f"cfabric link failed: {r.stderr}"
        hdr = run([readelf, "-h", path("k.elf")]).stdout
        assert "EXEC" in hdr, hdr
        syms = run([readelf, "-s", path("k.elf")]).stdout
        assert "__bss_start" in syms, syms
        boot(tools, path("k.elf"))

        # 2. Archive member link: a.o through liba.a.
        r = run([ar, "rcs", path("liba.a"), path("a.o")])
        assert r.returncode == 0, r.stderr
        r = run([CF, "--linker=cfabric", "--arch=i686", DEFSYM, "-o", path("ka.elf"),
                 path("entry.o"), path("liba.a"), path("b.o")])
        assert r.returncode == 0, f"cfabric archive link failed: {r.stderr}"
        boot(tools, path("ka.elf"))

        # 3. Lazy archive extraction: dup.o redefines `add`, but a.o already
        #    satisfies it, so pulling every member would be a duplicate error.
        r = run([ar, "rcs", path("libdup.a"), path("a.o"), path("dup.o")])
        assert r.returncode == 0, r.stderr
        r = run([CF, "--linker=cfabric", "--arch=i686", DEFSYM, KEEP_MB, "--gc-sections",
                 "-o", path("kd.elf"), path("entry.o"), path("libdup.a"), path("b.o")])
        assert r.returncode == 0, f"lazy archive extraction failed: {r.stderr}"
        boot(tools, path("kd.elf"))

        # 4. --gc-sections keeps the program working.
        r = run([CF, "--linker=cfabric", "--arch=i686", DEFSYM, KEEP_MB, "--gc-sections",
                 "-o", path("kg.elf"), path("entry.o"), path("a.o"), path("b.o")])
        assert r.returncode == 0, f"gc link failed: {r.stderr}"
        boot(tools, path("kg.elf"))

        # 5. Undefined symbols are diagnosed, not silently zeroed.
        r = run([CF, "--linker=cfabric", "--arch=i686", DEFSYM, "-o", path("bad.elf"),
                 path("entry.o"), path("b.o")])
        assert r.returncode != 0, "link with missing definitions should fail"
        assert "undefined symbol" in r.stderr, r.stderr

        # 6. A missing --defsym is an undefined reference too.
        r = run([CF, "--linker=cfabric", "--arch=i686", "-o", path("bad2.elf"),
                 path("entry.o"), path("a.o"), path("b.o")])
        assert r.returncode != 0, "link without __bss_start should fail"
        assert "__bss_start" in r.stderr, r.stderr

        print("[PASS] CFabric universal linker links IA-32 objects/archives and boots in QEMU")
    return 0


if __name__ == "__main__":
    sys.exit(main())
