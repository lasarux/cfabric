#!/usr/bin/env python3
"""#include lookup and size limits.

CFabric reads included files into a fixed buffer (256 KB as of the 64 KB
truncation fix). A header larger than the buffer must be rejected with a clear
error, and a header just over the old 64 KB limit must be read completely.

The padding is made of block comments: they consume buffer space, create no
macros or IR, and a truncated comment is still parseable, so the only thing a
truncation can break is the payload at the end of the header.
"""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")


def write_header(path, target_bytes, tail_line):
    lines = []
    size = 0
    i = 0
    while size < target_bytes:
        line = f"/* pad {i:06d} " + "x" * 40 + " */\n"
        lines.append(line)
        size += len(line)
        i += 1
    lines.append(tail_line + "\n")
    with open(path, "w") as f:
        f.write("".join(lines))
    return os.path.getsize(path)


def run(args, cwd=ROOT):
    return subprocess.run(args, cwd=cwd, capture_output=True, text=True, timeout=120)


def main():
    print("\n=== Preprocessor include lookup and limits ===")
    if not os.path.exists(CF):
        print("  [SKIP] cfabric binary not built")
        return 0
    fails = 0
    with tempfile.TemporaryDirectory() as td:
        inc = os.path.join(td, "inc")
        os.makedirs(inc)

        # 1. A header larger than the old 64 KB buffer must be read in full.
        big = os.path.join(inc, "big.h")
        size = write_header(big, 70 * 1024, "#define TAIL_MAGIC 4242")
        src = os.path.join(td, "main.c")
        with open(src, "w") as f:
            f.write('#include "big.h"\n'
                    "#include <stdio.h>\n"
                    "int main(void) { printf(\"%d\\n\", TAIL_MAGIC); return 0; }\n")
        r = run([CF, "-I", inc, src])
        ok = r.returncode == 0 and r.stdout.strip() == "4242"
        print(f"  [{'PASS' if ok else 'FAIL'}] {size}-byte include is read completely"
              f" (got {r.stdout.strip()!r})")
        if not ok:
            print(f"         rc={r.returncode} stderr={r.stderr.strip()[:200]}")
            fails += 1

        # 2. A header beyond the buffer must error, not truncate.
        huge = os.path.join(inc, "huge.h")
        hsize = write_header(huge, 300 * 1024, "#define TAIL_MAGIC 7")
        src2 = os.path.join(td, "main2.c")
        with open(src2, "w") as f:
            f.write('#include "huge.h"\n'
                    "#include <stdio.h>\n"
                    "int main(void) { printf(\"%d\\n\", TAIL_MAGIC); return 0; }\n")
        r = run([CF, "-I", inc, src2])
        low = r.stderr.lower()
        ok = r.returncode != 0 and "exceeds" in low
        print(f"  [{'PASS' if ok else 'FAIL'}] {hsize}-byte include is rejected, "
              f"not truncated")
        if not ok:
            print(f"         rc={r.returncode} stderr={r.stderr.strip()[:200]}")
            fails += 1

        # 3. An angled project header finds its quoted sibling on both passes.
        sub = os.path.join(inc, "sub")
        os.mkdir(sub)
        for directory, value in ((td, 1), (inc, 2), (sub, 41)):
            with open(os.path.join(directory, "b.h"), "w") as f:
                f.write(f"#define B_VAL {value}\n")
        with open(os.path.join(sub, "a.h"), "w") as f:
            f.write('#include "b.h"\n#define A_VAL (B_VAL + 1)\n')
        src3 = os.path.join(td, "main3.c")
        with open(src3, "w") as f:
            f.write("#include <sub/a.h>\n#undef B_VAL\n#include <sub/a.h>\n"
                    "#include <stdio.h>\n"
                    'int main(void) { printf("%d\\n", A_VAL); return 0; }\n')
        r = run([CF, "-I", inc, src3])
        ok = r.returncode == 0 and r.stdout.strip() == "42"
        print(f"  [{'PASS' if ok else 'FAIL'}] angled include resolves its quoted sibling")
        if not ok:
            print(f"         rc={r.returncode} stderr={r.stderr.strip()[:200]}")
            fails += 1
    if fails:
        print(f"\n{fails} include-limit test(s) FAILED")
        return 1
    print("  all include-limit tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
