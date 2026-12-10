#!/usr/bin/env python3
"""MS-DOS .COM and MZ .EXE smoke tests under DOSBox.

Compiles the same programs as both flat `.COM` images and small-model MZ
`.EXE` images, mounts the temporary directory as C: in DOSBox, runs each with
output redirected to a file, and checks the text it produced.  This exercises
the real MS-DOS INT 21h path rather than the QEMU boot shim used by
test_8086_emu.py, and it also verifies the MZ header and a ~70 KiB image that
exceeds the .COM's single 64 KiB segment.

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
    ("local_global_ptr", """
int putchar(int c);
int g;
int main(void) {
    int x = 5;
    int *p = &g;
    int *q = &x;
    *p = 37;
    if (*q == 5 && *p == 37 && (int)p != 0) { putchar('O'); putchar('K'); }
    else                                    { putchar('B'); putchar('A'); putchar('D'); }
    putchar('\\r'); putchar('\\n');
    return 0;
}
""", "OK\r\n"),
    ("func_ptr", """
int putchar(int c);
int inc(int x) { return x + 1; }
int dec(int x) { return x - 1; }
int main(void) {
    int (*fp)(int) = inc;
    int (*fq)(int) = dec;
    if (fp(41) == 42 && fq(43) == 42) { putchar('O'); putchar('K'); }
    else                              { putchar('B'); putchar('A'); putchar('D'); }
    putchar('\\r'); putchar('\\n');
    return 0;
}
""", "OK\r\n"),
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
    minalloc = u16(data, 10)
    assert cp == (len(data) + 511) // 512, (cp, len(data))
    assert cblp == len(data) % 512, (cblp, len(data))
    assert crlc == 0, "EXE stub derives segment bases at run time"
    assert cparhdr == 2, cparhdr
    assert lfarlc >= 28, lfarlc
    assert cs == 0 and ip == 0, (cs, ip)
    assert ss > 0 and sp > 0, (ss, sp)
    # SS is the data segment: it must start inside the module (after code),
    # and the stack top must be covered by the image plus minalloc.
    module_paras = (len(data) - cparhdr * 16 + 15) // 16
    assert ss <= module_paras, (ss, module_paras)
    assert ss + (sp + 15) // 16 <= module_paras + minalloc, (
        ss, sp, module_paras, minalloc)


def big_data_source():
    """Code (~18 KiB) plus data (50 KiB) exceeds the .COM's single segment.

    The small-model .EXE has separate code and data/stack segments, so it
    still fits; the .COM writer must reject it.
    """
    funcs = "\n".join(f"int f{i}(void) {{ return {i % 7}; }}" for i in range(700))
    return f"""int putchar(int c);
char big[50000];
{funcs}
int main(void) {{
    big[0] = 1;
    big[49999] = 2;
    if (big[0] + big[49999] + f699() - f699() == 3) {{
        putchar('O'); putchar('K');
    }} else {{
        putchar('B'); putchar('A'); putchar('D');
    }}
    putchar('\\r'); putchar('\\n');
    return 0;
}}
"""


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

        # Small model: code+data exceed one 64 KiB segment.  The .COM writer
        # must reject the image; the .EXE splits code from data+stack.
        total += 1
        big_c = os.path.join(td, "BIG.C")
        with open(big_c, "w") as f:
            f.write(big_data_source())
        big_com = os.path.join(td, "BIG.COM")
        r = subprocess.run([CFABRIC, "--arch=8086", "-o", big_com, big_c],
                           capture_output=True, text=True)
        if r.returncode == 0:
            print("FAIL big_data [COM]: compiler accepted a >64 KiB .COM image",
                  file=sys.stderr)
            return 1
        big_exe = os.path.join(td, "BIG.EXE")
        r = subprocess.run([CFABRIC, "--arch=8086", "-o", big_exe, big_c],
                           capture_output=True, text=True)
        if r.returncode != 0:
            print(f"FAIL big_data [EXE]: compile failed\n{r.stderr}", file=sys.stderr)
            return 1
        try:
            check_mz(big_exe)
        except AssertionError as e:
            print(f"FAIL big_data [EXE]: bad MZ header: {e}", file=sys.stderr)
            return 1
        if os.path.getsize(big_exe) <= 0x10000:
            print(f"FAIL big_data [EXE]: image is only {os.path.getsize(big_exe)} bytes",
                  file=sys.stderr)
            return 1
        out_path = os.path.join(td, "OUT.TXT")
        if os.path.exists(out_path):
            os.unlink(out_path)
        try:
            r = run_dosbox(dosbox, td, "BIG.EXE > OUT.TXT", 60)
        except subprocess.TimeoutExpired:
            print("FAIL big_data [EXE]: DOSBox timed out", file=sys.stderr)
            return 1
        got = open(out_path, "rb").read().decode("latin-1") if os.path.exists(out_path) else ""
        if got != "OK\r\n":
            print(f"FAIL big_data [EXE]: output={got!r} (wanted 'OK\\r\\n')",
                  file=sys.stderr)
            return 1
        print(f"test_8086_dosbox [big_data EXE]: {got!r} (PASS, "
              f"{os.path.getsize(big_exe)} bytes)")
        passed += 1

        print(f"test_8086_dosbox: {passed}/{total} tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
