#!/usr/bin/env python3
"""MS-DOS .COM smoke test under DOSBox.

Compiles a few programs with `cfabric --arch=8086 -o prog.com`, mounts the
temporary directory as C: in DOSBox, runs the program with output redirected
to a file, and checks the text it produced.  This exercises the real MS-DOS
INT 21h path rather than the QEMU boot shim used by test_8086_emu.py.

Uses SDL's dummy video/audio drivers so it works without a display.  Skips
(77) when `dosbox` is not installed.
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CFABRIC = os.path.join(ROOT, "cfabric")

TESTS = [
    ("arith", """
int putchar(int c);
int main(void) {
    int a = 6 * 7;
    if (a == 42) { putchar('O'); putchar('K'); }
    else         { putchar('B'); putchar('A'); putchar('D'); }
    putchar('\\r'); putchar('\\n');
    return a;
}
""", "OK\r\n"),
    ("loop_call", """
int putchar(int c);
int fact(int n) { return n <= 1 ? 1 : n * fact(n - 1); }
int step(int x) { return x * 2 + 1; }
int main(void) {
    int s = 0;
    for (int i = 0; i < 3; i++) s += step(i);
    if (s == 9 && fact(4) == 24) { putchar('O'); putchar('K'); }
    else                         { putchar('B'); putchar('A'); putchar('D'); }
    putchar('\\r'); putchar('\\n');
    return 0;
}
""", "OK\r\n"),
    ("globals_string", """
int putchar(int c);
const char *msg = "DOS";
int g[3] = {10, 20, 12};
int main(void) {
    for (int i = 0; msg[i]; i++) putchar(msg[i]);
    int s = g[0] + g[1] + g[2];
    if (s == 42) { putchar(' '); putchar('O'); putchar('K'); }
    else         { putchar(' '); putchar('B'); putchar('A'); putchar('D'); }
    putchar('\\r'); putchar('\\n');
    return 0;
}
""", "DOS OK\r\n"),
]


def run_dosbox(dosbox, workdir, command, timeout):
    env = dict(os.environ)
    env.setdefault("SDL_VIDEODRIVER", "dummy")
    env.setdefault("SDL_AUDIODRIVER", "dummy")
    cmd = [dosbox,
           "-c", f"mount c {workdir}",
           "-c", "c:",
           "-c", command,
           "-c", "exit",
           "-exit"]
    return subprocess.run(cmd, env=env, cwd=workdir,
                          stdin=subprocess.DEVNULL, capture_output=True,
                          timeout=timeout)


FORMATS = (("COM", "", ".COM"), ("EXE", "E", ".EXE"))


def u16(data, off):
    return data[off] | (data[off + 1] << 8)


def check_mz(path):
    """Structural check of the writer's MZ header, independent of DOSBox."""
    data = open(path, "rb").read()
    assert data[0:2] == b"MZ", "missing MZ magic"
    cblp = u16(data, 2)
    cp = u16(data, 4)
    crlc = u16(data, 6)
    cparhdr = u16(data, 8)
    ss = u16(data, 14)
    sp = u16(data, 16)
    ip = u16(data, 20)
    cs = u16(data, 22)
    lfarlc = u16(data, 24)
    assert cp == (len(data) + 511) // 512, (cp, len(data))
    assert cblp == len(data) % 512, (cblp, len(data))
    assert crlc == 0, "single-segment EXE should not need relocations"
    assert cparhdr == 2, cparhdr
    assert lfarlc >= 28, lfarlc
    assert cs == 0 and ip == 0, (cs, ip)
    assert ss > 0 and sp > 0, (ss, sp)
    # The stack must start after the loaded image (header + module).
    module_paras = (len(data) - cparhdr * 16 + 15) // 16
    assert ss >= module_paras, (ss, module_paras)


def main():
    dosbox = shutil.which("dosbox") or shutil.which("dosbox-staging")
    if not dosbox:
        print("[SKIP] dosbox not installed")
        return 77

    passed = 0
    total = len(TESTS) * len(FORMATS)
    with tempfile.TemporaryDirectory() as td:
        for index, (name, src, expected) in enumerate(TESTS, 1):
            c_path = os.path.join(td, f"{name}.c")
            with open(c_path, "w") as f:
                f.write(src)
            for fmt, tag, ext in FORMATS:
                dos_name = f"T{index}{tag}"
                exe_path = os.path.join(td, f"{dos_name}{ext}")
                out_path = os.path.join(td, "OUT.TXT")
                if os.path.exists(out_path):
                    os.unlink(out_path)
                r = subprocess.run([CFABRIC, "--arch=8086", "-o", exe_path, c_path],
                                   capture_output=True, text=True)
                if r.returncode != 0:
                    print(f"FAIL {name} [{fmt}]: compile failed\n{r.stderr}",
                          file=sys.stderr)
                    return 1
                if fmt == "EXE":
                    try:
                        check_mz(exe_path)
                    except AssertionError as e:
                        print(f"FAIL {name} [{fmt}]: bad MZ header: {e}",
                              file=sys.stderr)
                        return 1
                try:
                    r = run_dosbox(dosbox, td, f"{dos_name}{ext} > OUT.TXT", 40)
                except subprocess.TimeoutExpired:
                    print(f"FAIL {name} [{fmt}]: DOSBox timed out", file=sys.stderr)
                    return 1
                if not os.path.exists(out_path):
                    print(f"FAIL {name} [{fmt}]: DOSBox produced no OUT.TXT "
                          f"(rc={r.returncode})\nstderr={r.stderr.decode('latin-1')}",
                          file=sys.stderr)
                    return 1
                got = open(out_path, "rb").read().decode("latin-1")
                if got != expected:
                    print(f"FAIL {name} [{fmt}]: output={got!r} (wanted {expected!r})",
                          file=sys.stderr)
                    return 1
                print(f"test_8086_dosbox [{name} {fmt}]: {got!r} (PASS)")
                passed += 1
        print(f"test_8086_dosbox: {passed}/{total} tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
