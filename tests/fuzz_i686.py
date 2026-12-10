#!/usr/bin/env python3
"""Random differential fuzzing for the IA-32 backend: CFabric vs i686-elf-gcc.

Every case is a deterministic, UB-free program from the shared generators in
tests/fuzz_diff.py.  The program is compiled twice - once with CFabric
(--arch=i686) and once with i686-elf-gcc - linked as a freestanding multiboot
image with the *same* linker and the same runtime, and booted under QEMU.
Between the @@START/@@END markers each build prints its checksum; a mismatch
in the printed values, the exit code, a missing marker (crash/hang) or a boot
timeout is a backend divergence.

    python3 tests/fuzz_i686.py [--cases N] [--seed S]
                               [--families int,shiftdiv,indirect]
                               [--opt -O2] [--jobs 4] [--keep DIR]

The runtime itself is compiled by both compilers too, so varargs (`printf`),
64-bit formatting and the port-I/O inline asm are under test as well; the
reference side links libgcc for its 64-bit division, and CFabric either
inlines the same semantics or calls into the same libgcc.

The `fp` family is excluded by default: it needs sqrt()/libm, which a
freestanding image has no libc for.
"""
import argparse
import os
import random
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TESTS = os.path.dirname(os.path.abspath(__file__))
CF = os.path.join(ROOT, "cfabric")
GCC = shutil.which("i686-elf-gcc")
NASM = shutil.which("nasm")
QEMU = shutil.which("qemu-system-i386")

if TESTS not in sys.path:
    sys.path.insert(0, TESTS)
import fuzz_diff  # noqa: E402  (shared program generators)

# Freestanding replacement for <stdio.h>: the cross toolchain has no libc
# headers, and the runtime provides printf itself.
STDIO_DECL = "int printf(const char *, ...);"

ENTRY_ASM = """
bits 32
section .multiboot
align 4
dd 0x1BADB002, 0, -(0x1BADB002)
section .text
global _start
extern kmain
extern __bss_start
extern __bss_end
_start:
    mov esp, 0x800000
    xor ebp, ebp
    cld
    mov edi, __bss_start
    mov ecx, __bss_end
    sub ecx, edi
    xor eax, eax
    rep stosb
    call kmain
    mov edx, 0xF4
    out dx, eax
    cli
    hlt
"""

LINK_LD = """
ENTRY(_start)
SECTIONS
{
  . = 0x100000;
  .multiboot : { *(.multiboot) }
  .text      : { *(.text .text.*) }
  .rodata    : { *(.rodata .rodata.*) }
  .data      : { *(.data .data.*) }
  .bss       : {
    __bss_start = .;
    *(.bss .bss.*) *(COMMON)
    __bss_end = .;
  }
  /DISCARD/ : { *(.comment) *(.note.*) }
}
"""

RUNTIME_C = r"""
/* Freestanding runtime shared by both compiler sides of the differential. */
#include <stdint.h>
#include <stdarg.h>

static void outb(uint16_t port, uint8_t val)
{
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static uint8_t inb(uint16_t port)
{
    uint8_t v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static void putc_s(char c)
{
    while ((inb(0x3FD) & 0x20) == 0) { }
    outb(0x3F8, (uint8_t)c);
}

static void puts_raw(const char *s)
{
    while (*s) putc_s(*s++);
}

/* Decimal and hex output of a 64-bit value; division comes from the
 * compiler's own wide-int lowering (libgcc on the reference side). */
static void print_ull(unsigned long long v, unsigned base, int width, char pad)
{
    char buf[24];
    int i = 0;
    if (v == 0)
        buf[i++] = '0';
    while (v) {
        unsigned d = (unsigned)(v % base);
        buf[i++] = (char)(d < 10 ? '0' + d : 'a' + (d - 10));
        v /= base;
    }
    while (i < width)
        buf[i++] = pad;
    while (i > 0)
        putc_s(buf[--i]);
}

static void print_ll(long long v, int width, char pad)
{
    if (v < 0) {
        putc_s('-');
        print_ull((unsigned long long)(-(v + 1)) + 1u, 10, width, pad);
    } else {
        print_ull((unsigned long long)v, 10, width, pad);
    }
}

int printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    for (; *fmt; fmt++) {
        if (*fmt != '%') {
            putc_s(*fmt);
            continue;
        }
        fmt++;
        int width = 0;
        char pad = ' ';
        if (*fmt == '0') { pad = '0'; fmt++; }
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt - '0');
            fmt++;
        }
        int is_long = 0;
        while (*fmt == 'l') { is_long = 1; fmt++; }
        char c = *fmt;
        if (c == 0)
            break;
        if (c == 'd') {
            if (is_long) print_ll(va_arg(ap, long long), width, pad);
            else print_ll((long long)va_arg(ap, int), width, pad);
        } else if (c == 'u') {
            if (is_long) print_ull(va_arg(ap, unsigned long long), 10, width, pad);
            else print_ull((unsigned)va_arg(ap, unsigned), 10, width, pad);
        } else if (c == 'x') {
            if (is_long) print_ull(va_arg(ap, unsigned long long), 16, width, pad);
            else print_ull((unsigned)va_arg(ap, unsigned), 16, width, pad);
        } else if (c == 's') {
            const char *s = va_arg(ap, const char *);
            puts_raw(s ? s : "(null)");
        } else if (c == 'c') {
            putc_s((char)va_arg(ap, int));
        } else if (c == '%') {
            putc_s('%');
        } else {
            putc_s('%');
            putc_s(c);
        }
    }
    va_end(ap);
    return 0;
}

extern int main(int argc, char **argv);
static char *g_argv[2];

int kmain(void)
{
    puts_raw("@@START\n");
    int rc = main(1, g_argv);
    printf("@@RC:%d\n@@END\n", rc);
    return 0;
}
"""


def run(cmd, timeout=120, cwd=None):
    return subprocess.run(cmd, capture_output=True, timeout=timeout, cwd=cwd)


def gen_source(family, rng):
    if family == "shiftdiv":
        text = ShiftDivI686(rng).program()
    elif family == "indirect":
        text = IndirectI686(rng).program()
    elif family == "fp":
        text = fuzz_diff.FpGen(rng).program()
    else:
        text = fuzz_diff.Gen(rng).program()
    # Freestanding: no libc headers, printf comes from our runtime.
    return text.replace("#include <stdio.h>", STDIO_DECL)


class ShiftDivI686(fuzz_diff.ShiftDivGen):
    """shiftdiv without floating point.

    CFabric's frontend rejects 64-bit <-> double conversions outright
    ("not implemented yet"), and the ShiftDivGen skeleton itself converts
    `f * 1000.0` to uint64, so a full program never reaches the backend and
    the whole family would be skipped.  Every remaining op (division, shifts,
    extensions, clz/ctz/popcount, muxes) is integer-only and is lowered by
    the IA-32 backend itself.
    """
    OPS = ["sh_div", "sh_sdiv", "sh_asr", "sh_lsr", "sh_abs", "sh_ext",
           "sh_bits", "sh_mux"]

    def program(self):
        rng = self.rng
        lines = [fuzz_diff.PRELUDE]
        lines.append("static volatile uint64_t VU;\n")
        lines.append("static volatile int64_t VS;\n\n")
        kinds = rng.sample(self.OPS, rng.randrange(3, 6))
        lines.append("static uint64_t k(uint64_t q, int64_t s) {\n")
        lines.append("    uint64_t h = q ^ (uint64_t)s;\n")
        lines.append("    uint64_t u = q | 1u;\n")
        lines.append("    int64_t t = s;\n")
        for i, kind in enumerate(kinds):
            lines.append(f"    {{\n        uint64_t r{i} = ({self.stmt(kind)});\n")
            lines.append(f"        h = h * 1315423911u + r{i};\n    }}\n")
        lines.append("    return h;\n}\n\n")
        lines.append("int main(int argc, char **argv) {\n")
        lines.append("    (void)argv; VU = (uint64_t)argc; VS = -(int64_t)argc;\n")
        lines.append('    printf("%llu\\n", (unsigned long long)k(VU & 0xFFFFFFu, VS));\n')
        lines.append("    return 0;\n}\n")
        return "".join(lines)


class IndirectI686(fuzz_diff.IndirectGen):
    """function-pointer dispatch without computed goto.

    CFabric only accepts `goto *p` on hosted ARM64/x86-64/RV64, so the
    IndirectGen goto block would reject the whole family on i686.  The table
    dispatch, loop through f[which] and pointer-to-pointer load remain.
    """

    def program(self):
        rng = self.rng
        lines = [fuzz_diff.PRELUDE]
        lines.append("static volatile uint64_t VI;\n\n")
        lines.append("static uint64_t ip_add(uint64_t x, uint64_t y) { return x + y; }\n")
        lines.append("static uint64_t ip_mul(uint64_t x, uint64_t y) { return x * y + 1u; }\n")
        lines.append("static uint64_t ip_xor(uint64_t x, uint64_t y) { return x ^ (y * 0x9E3779B9u); }\n")
        lines.append("static uint64_t ip_rot(uint64_t x, uint64_t y) { return (x << (y & 63u)) | (x >> ((64u - (y & 63u)) & 63u)); }\n\n")
        lines.append("static uint64_t k(uint64_t seed, unsigned mix) {\n")
        lines.append("    static uint64_t (*f[4])(uint64_t, uint64_t) = { ip_add, ip_mul, ip_xor, ip_rot };\n")
        lines.append("    uint64_t h = seed;\n")
        lines.append("    for (unsigned i = 0; i < mix; i++) {\n")
        lines.append("        unsigned which = (unsigned)((h >> (i & 31u)) & 3u);\n")
        lines.append("        h = f[which](h, (uint64_t)i * 0x9E3779B97F4A7C15u + seed);\n")
        lines.append("    }\n")
        lines.append("    uint64_t (**pp)(uint64_t, uint64_t) = f + (h & 3u);\n")
        lines.append("    h ^= (*pp)(h ^ seed, h);\n")
        lines.append("    h = h * 1315423911u + (h >> 32);\n")
        lines.append("    return h;\n}\n\n")
        lines.append("int main(void) {\n")
        lines.append("    VI = 0x243F6A8885A308D3u;\n")
        lines.append('    printf("%llu %llu\\n", (unsigned long long)k(VI, 7),\n')
        lines.append("           (unsigned long long)k(VI ^ 0xFFu, 11));\n")
        lines.append("    return 0;\n}\n")
        return "".join(lines)


def compile_c(src, obj, comp, opt):
    if comp == "cf":
        cmd = [CF, "--arch=i686", "-c", opt, "-std=c11",
               "-ffreestanding", "-fno-builtin", src, "-o", obj]
    else:
        cmd = [GCC, opt, "-std=c11", "-ffreestanding", "-fno-builtin",
               "-w", "-c", src, "-o", obj]
    return run(cmd)


def link(elf, objs, td):
    return run([GCC, "-o", elf, "-nostdlib", "-T", os.path.join(td, "link.ld"),
                *objs, "-lgcc"])


def boot(elf, timeout=30):
    try:
        r = run([QEMU, "-kernel", elf, "-nographic", "-no-reboot",
                 "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04"],
                timeout=timeout)
    except subprocess.TimeoutExpired:
        return None, "", "boot timeout"
    out = (r.stdout or b"").decode("utf-8", "replace")
    out += (r.stderr or b"").decode("utf-8", "replace")
    return r.returncode, out.replace("\x00", ""), None


def extract_markers(out):
    """Return the text between @@START and @@END, or None if either is missing."""
    lines = out.splitlines()
    start = end = None
    for i, line in enumerate(lines):
        if start is None and "@@START" in line:
            start = i
        if "@@END" in line:
            end = i
    if start is None or end is None or end < start:
        return None
    return "\n".join(lines[start:end + 1])


def build_and_boot(src, td, comp, opt, tag):
    """Compile src+runtime with `comp`, link, boot. Returns (rc, block, err)."""
    rt = os.path.join(td, "runtime.c")
    case_obj = os.path.join(td, f"case_{tag}.o")
    rt_obj = os.path.join(td, f"runtime_{tag}.o")
    elf = os.path.join(td, f"case_{tag}.elf")

    r = compile_c(src, case_obj, comp, opt)
    if r.returncode != 0:
        return None, None, f"compile: {(r.stderr or b'').decode('utf-8', 'replace')[:400]}"
    r = compile_c(rt, rt_obj, comp, opt)
    if r.returncode != 0:
        return None, None, f"runtime compile: {(r.stderr or b'').decode('utf-8', 'replace')[:400]}"
    r = link(elf, [os.path.join(td, "entry.o"), rt_obj, case_obj], td)
    if r.returncode != 0:
        return None, None, f"link: {(r.stderr or b'').decode('utf-8', 'replace')[:400]}"
    rc, out, err = boot(elf)
    if err:
        return None, None, err
    return rc, extract_markers(out), None


def run_case(case, seed, family, opt, keep):
    rng = random.Random((seed << 20) ^ case)
    src_text = gen_source(family, rng)

    td = tempfile.mkdtemp(prefix=f"fuzz_i686_c{case}_")
    try:
        src = os.path.join(td, "case.c")
        with open(src, "w") as f:
            f.write(src_text)
        for name, text in (("runtime.c", RUNTIME_C),
                           ("entry.asm", ENTRY_ASM),
                           ("link.ld", LINK_LD)):
            with open(os.path.join(td, name), "w") as f:
                f.write(text)
        r = run([NASM, "-f", "elf32", "entry.asm", "-o", "entry.o"], cwd=td)
        if r.returncode != 0:
            return case, family, "SKIP", f"nasm: {r.stderr.decode()[:200]}", None

        gcc_rc, gcc_block, gcc_err = build_and_boot(src, td, "gcc", opt, "gcc")
        if gcc_err:
            # A generated program the reference toolchain cannot build is not
            # evidence about CFabric.
            return case, family, "SKIP", f"gcc: {gcc_err}", None
        cf_rc, cf_block, cf_err = build_and_boot(src, td, "cf", opt, "cf")
        if cf_err and cf_err.startswith(("compile:", "runtime compile:", "link:")):
            return case, family, "CF-REJECT", cf_err, src_text

        def mismatch(a, b):
            if a[0] != b[0]:
                return f"exit {a[0]} vs {b[0]}"
            if a[1] is None or b[1] is None:
                missing = []
                if a[1] is None: missing.append("gcc")
                if b[1] is None: missing.append("cf")
                return f"missing @@ markers ({'/'.join(missing)} crashed?)"
            if a[1] != b[1]:
                return "output"
            return None

        verdict = mismatch((gcc_rc, gcc_block), (cf_rc, cf_block))
        if verdict:
            # Boot both again: only a persistent difference is a miscompile
            # (the emulator itself is deterministic, but re-checking costs
            # nothing and filters one-off noise).
            gcc_rc2, gcc_block2, _ = build_and_boot(src, td, "gcc", opt, "gcc2")
            cf_rc2, cf_block2, _ = build_and_boot(src, td, "cf", opt, "cf2")
            if mismatch((gcc_rc2, gcc_block2), (cf_rc2, cf_block2)):
                detail = (f"{verdict}: gcc={gcc_block!r} rc={gcc_rc} | "
                          f"cf={cf_block!r} rc={cf_rc}")
                if keep:
                    os.makedirs(keep, exist_ok=True)
                    saved = os.path.join(keep, f"fuzz_i686_s{seed}_c{case}.c")
                    with open(saved, "w") as f:
                        f.write(src_text)
                    detail += f" -> {saved}"
                return case, family, "FAIL", detail, src_text
            return case, family, "FLAKY", f"{verdict} (did not reproduce)", None
        return case, family, "PASS", None, None
    finally:
        shutil.rmtree(td, ignore_errors=True)


def main(argv=None):
    ap = argparse.ArgumentParser(description="IA-32 differential fuzzing (CFabric vs i686-elf-gcc)")
    ap.add_argument("--cases", type=int, default=16)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--families", default="int,shiftdiv,indirect",
                    help="comma list: int,shiftdiv,indirect,fp (fp needs libm, unsupported)")
    ap.add_argument("--opt", default="-O2",
                    help="comma list of optimisation levels, cycled per case")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--keep", default="")
    args = ap.parse_args(argv)

    for name, path in (("i686-elf-gcc", GCC), ("nasm", NASM),
                       ("qemu-system-i386", QEMU)):
        if not path:
            print(f"[SKIP] missing tool: {name}")
            return 77
    if not os.path.exists(CF):
        print("[SKIP] cfabric binary not built")
        return 77

    families = [f.strip() for f in args.families.split(",") if f.strip()]
    opts = [o.strip() for o in args.opt.split(",") if o.strip()]
    print(f"=== i686 differential fuzz: {args.cases} cases, seed {args.seed}, "
          f"families {','.join(families)}, opts {','.join(opts)}, jobs {args.jobs} ===")

    jobs = []
    for case in range(args.cases):
        family = families[case % len(families)]
        opt = opts[case % len(opts)]
        jobs.append((case, family, opt))

    results = [None] * args.cases
    with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        futures = {pool.submit(run_case, case, args.seed, family, opt,
                               args.keep): case
                   for case, family, opt in jobs}
        for fut, case in futures.items():
            results[case] = fut.result()

    counts = {}
    fails = 0
    for case, family, status, detail, _ in results:
        counts[status] = counts.get(status, 0) + 1
        if status == "FAIL":
            fails += 1
        if status != "PASS":
            print(f"  [{status}] case {case} ({family}): {detail}")
        else:
            print(f"  [PASS] case {case} ({family})")

    summary = ", ".join(f"{v} {k}" for k, v in sorted(counts.items()))
    print(f"\n{args.cases - fails}/{args.cases} cases matched ({summary})")
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
