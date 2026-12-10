#!/usr/bin/env python3
"""Tests for C-to-Verilog-2001 HLS (Verilator lint) & Bare-Metal ARM64 + x86-64 QEMU boot."""
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")


def run(cmd, timeout=20):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)


def test_verilog():
    print("\n=== Verilog-2001 HLS Tests ===")
    c_src = """
    #include <stdint.h>
    int64_t poly_mac(int64_t a, int64_t b, int64_t c, int64_t d) {
        int64_t t1 = a * b + c;
        int64_t t2 = d - a * c;
        int64_t t3 = t1 + (b << 3);
        return t3 + t2 * 5;
    }
    int64_t gcd_rtl(int64_t a, int64_t b) {
        if (b == 0) return a;
        return gcd_rtl(b, a % b);
    }
    """
    with tempfile.TemporaryDirectory() as td:
        c_path = os.path.join(td, "accel.c")
        v_path = os.path.join(td, "accel.v")
        with open(c_path, "w") as f:
            f.write(c_src)

        r = run([CF, "--verilog", "-o", v_path, c_path])
        assert r.returncode == 0, f"verilog emit failed: {r.stderr}"
        vtxt = open(v_path).read()
        assert "module poly_mac" in vtxt and "module gcd_rtl" in vtxt
        print(f"  [PASS] emitted Verilog-2001 ({len(vtxt)} bytes)")

        # --parallel=N is spatial unrolling on the RTL targets: N datapath lanes
        # in one FSM state. The module must still lint, and the netlist must
        # actually grow with the lane count (otherwise it silently did nothing).
        lane_src = ("static int lanes(int n) {\n"
                    "    long acc = 0;\n"
                    "    for (int i = 0; i < n; i++) {\n"
                    "        long a = (long)i * 3 + 7;\n"
                    "        acc += (a * a) ^ (a >> 2);\n"
                    "    }\n"
                    "    return (int)acc;\n"
                    "}\n")
        lane_c = os.path.join(td, "lanes.c")
        with open(lane_c, "w") as f:
            f.write(lane_src)
        widths = {}
        for n in (1, 2, 4, 8):
            out = os.path.join(td, f"lanes{n}.v")
            flag = ["--verilog"] if n == 1 else ["--verilog", f"--parallel={n}"]
            rr = run([CF] + flag + ["-o", out, lane_c])
            assert rr.returncode == 0, f"verilog --parallel={n} failed: {rr.stderr}"
            widths[n] = open(out).read().count("reg signed [63:0] w")
            if verilator := shutil.which("verilator"):
                vl = run([verilator, "--lint-only", "-Wno-WIDTH",
                          "--top-module", "lanes", out])
                assert vl.returncode == 0, f"lint failed at {n} lanes:\n{vl.stderr}"
        assert widths[1] < widths[2] < widths[4] < widths[8], (
            f"lanes did not replicate the datapath: {widths}")
        print(f"  [PASS] --parallel=N unrolls RTL datapath: " +
              ", ".join(f"x{n}={widths[n]}w" for n in widths))
        if shutil.which("verilator"):
            print("  [PASS] verilator --lint-only on x1/x2/x4/x8 lanes")

        verilator = shutil.which("verilator")
        if verilator:
            for top in ("poly_mac", "gcd_rtl"):
                vl = run([verilator, "--lint-only", "-Wno-WIDTH", "--top-module", top, v_path])
                assert vl.returncode == 0, f"verilator lint failed for {top}:\n{vl.stderr}"
                print(f"  [PASS] verilator --lint-only --top-module {top}")
        else:
            print("  [SKIP] verilator not installed")

    nullability = """
    long read(long tag, long *p, long *q) __attribute__((nonnull(2)));
    long read(long tag, long *p, long *q) {
        if (!p) return -1;
        if (!q) return tag;
        return *p + *q;
    }
    long *identity(long *p) __attribute__((noinline, returns_nonnull));
    long *identity(long *p) { return p; }
    long result(long *p) {
        long *q = identity(p);
        if (!q) return -1;
        return *q;
    }
    long replaced(long *p, long *q) __attribute__((nonnull(1)));
    long replaced(long *p, long *q) {
        p = q;
        if (!p) return -1;
        return *p;
    }
    """
    emitted = run([CF, "--verilog", "--netlist", "-e", nullability])
    assert emitted.returncode == 0, emitted.stderr
    expected_checks = {"read": 1, "result": 0, "replaced": 1}
    for name, count in expected_checks.items():
        rtl = emitted.stdout.split(f"module {name} (", 1)[1].split("endmodule", 1)[0]
        assert rtl.count(") next_state = ST_BB") == count, rtl

    native = nullability + """
    void clear(long **p) { *p = 0; }
    long aliased(long *p) {
        if (!p) return -1;
        clear(&p);
        if (!p) return -2;
        return *p;
    }
    long joined(long *p, int skip) {
        if (!skip && !p) return -1;
        if (!p) return -2;
        return *p;
    }
    int main(void) {
        long value = 5;
        return !(read(7, &value, 0) == 7 && result(&value) == 5 &&
                 replaced(&value, 0) == -1 && aliased(&value) == -2 &&
                 joined(0, 1) == -2 && joined(0, 0) == -1);
    }
    """
    executed = run([CF, "-e", native])
    assert executed.returncode == 0, executed.stderr
    print("  [PASS] nullability contracts and reassignment in Verilog")


def test_bare_metal_arm64():
    print("\n=== Bare-Metal ARM64 EL1 Kernel Test ===")
    src = os.path.join(ROOT, "examples", "c", "cos_kernel_arm64.c")
    with tempfile.TemporaryDirectory() as td:
        img = os.path.join(td, "cos_arm64.bin")
        r = run([CF, "--bare-metal", "--arch=arm64", "--stats", "-o", img, src])
        assert r.returncode == 0, f"bm arm64 build failed: {r.stderr}"
        data = open(img, "rb").read()
        assert data[0x38:0x3C] == b"ARM\x64", "missing ARM64 boot magic"
        print(f"  [PASS] emitted ARM64 EL1 image ({len(data)} bytes)")

        qemu = shutil.which("qemu-system-aarch64")
        if qemu:
            q = run([qemu, "-M", "virt", "-cpu", "cortex-a72", "-m", "128M",
                     "-nographic", "-kernel", img], timeout=15)
            assert "CFabric ARM64 EL1" in q.stdout and "sum=5050" in q.stdout, (
                f"unexpected QEMU ARM64 output:\nstdout={q.stdout!r}\nstderr={q.stderr!r}"
            )
            print("  [PASS] qemu-system-aarch64 EL1 boot & serial output verified!")
        else:
            print("  [SKIP] qemu-system-aarch64 not installed")


def test_bare_metal_x64():
    print("\n=== Bare-Metal x86-64 Long Mode Kernel Test ===")
    src = os.path.join(ROOT, "examples", "c", "cos_kernel_x64.c")
    with tempfile.TemporaryDirectory() as td:
        img = os.path.join(td, "cos_x64.elf")
        r = run([CF, "--bare-metal", "--arch=x64", "--stats", "-o", img, src])
        assert r.returncode == 0, f"bm x64 build failed: {r.stderr}"
        data = open(img, "rb").read()
        assert data[0:4] == b"\x7fELF", "missing ELF header"
        print(f"  [PASS] emitted x86-64 Multiboot1 ELF ({len(data)} bytes)")

        qemu = shutil.which("qemu-system-x86_64")
        if qemu:
            q = run([qemu, "-nographic", "-no-reboot", "-kernel", img], timeout=15)
            assert "CFabric x86-64 Long Mode" in q.stdout and "sum=5050" in q.stdout, (
                f"unexpected QEMU x86-64 output:\nstdout={q.stdout!r}\nstderr={q.stderr!r}"
            )
            print("  [PASS] qemu-system-x86_64 Long Mode boot & COM1 serial output verified!")
        else:
            print("  [SKIP] qemu-system-x86_64 not installed")


def test_bare_metal_x86():
    print("\n=== Bare-Metal IA-32 (i686) Multiboot Test ===")
    cases = (
        ("""
        static int add(int a, int b) { return a + b; }
        int g = 5;
        int kmain(void) {
            int arr[4];
            int s = 0;
            for (int i = 0; i < 4; i++) arr[i] = i * 3;
            for (int i = 0; i < 4; i++) s += arr[i];
            s += add(g, 7);
            if (s > 100) s = 100;
            return s;
        }
        """, 30),
        ("""
        int fib(int n) { return n < 2 ? n : fib(n-1) + fib(n-2); }
        int kmain(void) { return fib(10); }
        """, 55),
        ("""
        struct P { int x; char c; short s; };
        int garr[3] = {1, 2, 3};
        char msg[] = "abc";
        int kmain(void) {
            struct P p = {10, 'A', 300};
            int sum = p.x + p.c + p.s;
            sum += garr[0] + garr[2];
            sum += msg[1];
            int *q = &garr[1];
            *q = 7;
            sum += garr[1];
            return sum & 0x7f;
        }
        """, 100),
        ("""
        int kmain(void) {
            double a = 1.5, b = 2.25;
            double c = a * b + 1.0;
            return (int)(c * 8.0);
        }
        """, 35),
        ("""
        int kmain(void) {
            double a = 3.5, b = 2.0;
            int r = 0;
            if (a > b) r += 1;
            if (a < b) r += 2;
            if (a == 3.5) r += 4;
            if (a != b) r += 8;
            float f = 1.25f;
            double d = f;
            r += (int)(d * 8.0);
            r += (int)(10.0 / 4.0);
            return r;
        }
        """, 25),
        ("""
        typedef __builtin_va_list va_list;
        int sum(int n, ...) {
            va_list ap;
            va_start(ap, n);
            int s = 0;
            for (int i = 0; i < n; i++) s += va_arg(ap, int);
            va_end(ap);
            return s;
        }
        int kmain(void) { return sum(3, 10, 20, 12); }
        """, 42),
        ("""
        static inline unsigned char inb(unsigned short port) {
            unsigned char r;
            __asm__ volatile ("inb %1, %0" : "=a"(r) : "Nd"(port));
            return r;
        }
        static inline void outb(unsigned short port, unsigned char v) {
            __asm__ volatile ("outb %0, %1" : : "a"(v), "Nd"(port));
        }
        int kmain(void) {
            unsigned a, b, c, d;
            outb(0x80, 0x42);
            __asm__ volatile ("movl $0, %%eax\\n\\t"
                              "cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : : "cc", "memory");
            unsigned long cr0;
            __asm__ volatile ("mov %%cr0, %0" : "=r"(cr0));
            __asm__ volatile ("mov %0, %%cr0" : : "r"(cr0) : "memory");
            /* multi-statement asm; note a real `cli; hlt` here would stop
             * the guest before the exit device is reached. */
            __asm__ volatile ("cld; pause");
            return (int)(a & 0);
        }
        """, 0),
        ("""
        /* struct + array + pointer + string through the cdecl ABI */
        struct P { int x; char c; short s; };
        static int scale(int v) { return v * 3; }
        int kmain(void) {
            struct P p = {10, 'A', 300};
            int arr[3] = {1, 2, 3};
            int *q = &arr[1];
            *q = 7;
            return (p.x + p.c + p.s + arr[0] + arr[1] + arr[2] - scale(1)) & 0x7f;
        }
        """, 127),
        ("""
        /* 64-bit integers: literals, arithmetic, carry, shifts, compare,
         * multiply, division, modulo, and wide arguments/results. */
        unsigned long long mix(unsigned long long a, unsigned long long b) {
            unsigned long long c = a * 3ull + b;
            return (c << 4) ^ (c >> 8);
        }
        int kmain(void) {
            unsigned long long a = 0xF0000000ull, b = 0x20000000ull;
            unsigned long long sum = a + b;                 /* carries into bit 32 */
            unsigned long long q = 100000ull / 7ull;
            unsigned long long r = 100000ull % 7ull;
            unsigned long long m = mix(2ull, 5ull);
            int ok = (sum >> 32) == 1 && q == 14285ull && r == 5ull && sum > b;
            return (ok + (int)(m & 1)) & 0x7f;
        }
        """, 1),
        ("""
        /* signed 64-bit division: the quotient takes the dividend's sign and
         * the remainder keeps the dividend's sign, as C requires. */
        int kmain(void) {
            long long a = -100ll, b = 7ll;
            long long q = a / b;          /* -14 */
            long long r = a % b;          /* -2  */
            long long p = 100ll / -7ll;   /* -14 */
            long long s = -100ll / -7ll;  /*  14 */
            int ok = q == -14ll && r == -2ll && p == -14ll && s == 14ll;
            return ok;
        }
        """, 1),
        ("""
        /* constant-divisor strength reduction at the 32-bit word width:
         * the magic multiply must be computed for 32 bits on ILP32, not
         * borrowed from the 64-bit path. */
        int kmain(void) {
            int bits = 0, ok;
            ok = 1;
            for (int v = -1000; v <= 1000; v++) {
                int q = v / 100, r = v % 100;
                int q2 = 0, rr = v;
                while (rr >= 100) { rr -= 100; q2++; }
                while (rr <= -100) { rr += 100; q2--; }
                if (q != q2 || r != rr) ok = 0;
            }
            bits |= ok;
            ok = 1;
            for (int v = -1000; v <= 1000; v++) {
                int q = v / 7, r = v % 7;
                int q2 = 0, rr = v;
                while (rr >= 7) { rr -= 7; q2++; }
                while (rr <= -7) { rr += 7; q2--; }
                if (q != q2 || r != rr) ok = 0;
            }
            bits |= ok << 1;
            return bits;
        }
        """, 3),
    )
    qemu = shutil.which("qemu-system-i386")
    with tempfile.TemporaryDirectory() as td:
        for num, (src, expected) in enumerate(cases):
            c_path = os.path.join(td, f"k32_{num}.c")
            img = os.path.join(td, f"k32_{num}.elf")
            with open(c_path, "w") as f:
                f.write(src)
            r = run([CF, "--bare-metal", "--arch=i686", "--stats", "-o", img, c_path])
            assert r.returncode == 0, f"bm i686 build failed: {r.stderr}"
            data = open(img, "rb").read()
            assert data[0:4] == b"\x7fELF", "missing ELF header"
            assert data[4] == 1, "not ELFCLASS32"
            e_machine = int.from_bytes(data[0x12:0x14], "little")
            assert e_machine == 3, f"not EM_386 (got {e_machine})"
            if not qemu:
                continue
            q = run([qemu, "-nographic", "-no-reboot", "-kernel", img,
                     "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04"], timeout=15)
            assert q.returncode == (expected << 1) | 1, (
                f"case {num}: IA-32 exit code {q.returncode} "
                f"(wanted {(expected << 1) | 1} for kmain()=={expected})\n"
                f"stdout={q.stdout!r}\nstderr={q.stderr!r}"
            )
        print(f"  [PASS] emitted IA-32 Multiboot ELF32")
        if qemu:
            print(f"  [PASS] qemu-system-i386 boot & {len(cases)} return values verified!")
        else:
            print("  [SKIP] qemu-system-i386 not installed")


def test_bare_metal_rv64():
    print("\n=== Bare-Metal RISC-V 64-bit M-Mode Kernel Test ===")
    src = os.path.join(ROOT, "examples", "c", "cos_kernel_riscv64.c")
    with tempfile.TemporaryDirectory() as td:
        img = os.path.join(td, "cos_rv64.elf")
        r = run([CF, "--bare-metal", "--arch=rv64", "--stats", "-o", img, src])
        assert r.returncode == 0, f"bm rv64 build failed: {r.stderr}"
        data = open(img, "rb").read()
        assert data[0:4] == b"\x7fELF", "missing ELF header"
        assert data[4] == 2, "not ELFCLASS64"
        e_machine = int.from_bytes(data[0x12:0x14], "little")
        e_entry = int.from_bytes(data[0x18:0x20], "little")
        e_flags = int.from_bytes(data[0x30:0x34], "little")
        assert e_machine == 243, f"not EM_RISCV (got {e_machine})"
        assert e_entry == 0x80000000, f"unexpected entry point 0x{e_entry:x}"
        assert e_flags == 0x4, f"not EF_RISCV_FLOAT_ABI_DOUBLE (got 0x{e_flags:x})"
        print(f"  [PASS] emitted RV64 ELF64 (EM_RISCV) kernel ({len(data)} bytes)")

        qemu = shutil.which("qemu-system-riscv64")
        if qemu:
            q = run([qemu, "-M", "virt", "-bios", "none", "-m", "128M",
                     "-nographic", "-kernel", img], timeout=15)
            assert "CFabric RISC-V 64-bit" in q.stdout and "sum=5050" in q.stdout, (
                f"unexpected QEMU RISC-V output:\nstdout={q.stdout!r}\nstderr={q.stderr!r}"
            )
            print("  [PASS] qemu-system-riscv64 M-Mode boot & NS16550A serial output verified!")
        else:
            print("  [SKIP] qemu-system-riscv64 not installed")


def test_firmware_function_collection():
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "gc.c")
        with open(src, "w") as f:
            f.write("""
                static int inc(int x) { return x + 1; }
                int unused(int x) { return x + 99; }
                int main(void) { return inc(2); }
            """)
        for arch in ("arm64", "x64", "rv64", "xtensa", "z80", "gb", "6502", "m68k"):
            out = os.path.join(td, "gc.gb" if arch == "gb" else "gc.bin")
            args = [CF, "--bare-metal", f"--arch={arch}", "--stats", "-o", out]
            sizes = []
            for flags in ([], ["--gc-functions"]):
                result = run([*args, *flags, src])
                assert result.returncode == 0, (arch, result.stderr)
                sizes.append(int(re.search(r"code=(\d+) B", result.stderr)[1]))
            assert sizes[1] < sizes[0], (arch, sizes)
        print("  [PASS] function collection shrinks firmware on all eight targets")


def test_firmware_callback_initialization():
    cases = (
        ("arm64", "aarch64", ["-M", "virt", "-cpu", "cortex-a72", "-m", "128M"]),
        ("x64", "x86_64", ["-no-reboot"]),
        ("riscv64", "riscv64", ["-M", "virt", "-bios", "none", "-m", "128M"]),
    )
    with tempfile.TemporaryDirectory() as td:
        for arch, machine, qemu_flags in cases:
            qemu = shutil.which(f"qemu-system-{machine}")
            if not qemu:
                continue
            src = os.path.join(td, f"{arch}.c")
            out = os.path.join(td, f"{arch}.bin")
            example = os.path.join(ROOT, "examples", "c", f"cos_kernel_{arch}.c")
            with open(example) as f:
                source = f.read().replace("int kmain(void)", """
                    static uint64_t identity(uint64_t x) { return x; }
                    static uint64_t (*callback)(uint64_t) = identity;
                    int kmain(void)
                """).replace("sum += i;", "sum += callback(i);")
            with open(src, "w") as f:
                f.write(source)
            result = run([CF, "--bare-metal", f"--arch={arch}", "--gc-functions", "-o", out, src])
            assert result.returncode == 0, (arch, result.stderr)
            result = run([qemu, *qemu_flags, "-nographic", "-kernel", out])
            assert "sum=5050" in result.stdout, (arch, result.stdout, result.stderr)
            print(f"  [PASS] retained callback initialized at boot on {arch}")


def main():
    test_verilog()
    test_bare_metal_arm64()
    test_bare_metal_x64()
    test_bare_metal_x86()
    test_bare_metal_rv64()
    test_firmware_function_collection()
    test_firmware_callback_initialization()
    print("\nAll Verilog & Bare-Metal tests passed!")


if __name__ == "__main__":
    main()
