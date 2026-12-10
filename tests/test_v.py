#!/usr/bin/env python3
"""Exercise the native V frontend through the CLI and the hosted linker."""

import subprocess
import tempfile
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
CFABRIC = ROOT / "cfabric"
HELLO = ROOT / "examples/v/hello.v"


def run(*args, check=True):
    result = subprocess.run(args, capture_output=True, text=True)
    if check and result.returncode:
        raise AssertionError(f"{args} exited {result.returncode}:\n{result.stderr}")
    return result


def main():
    expected = "Hello, world!\n"
    assert run(CFABRIC, HELLO).stdout == expected

    source = r'''
module main
/* outer /* nested */ comment */
fn main() {
    println('café\nnext')
    println("a tab:\t\$5"); println('')
}
'''
    assert run(CFABRIC, "--lang=vlang", "-e", source).stdout == "café\nnext\na tab:\t$5\n\n"

    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        obj = directory / "hello.o"
        exe = directory / "hello"
        run(CFABRIC, "-o", exe, HELLO)
        assert run(exe).stdout == expected
        run(CFABRIC, "-c", "-o", obj, HELLO)
        run("cc", obj, "-o", exe)
        assert run(exe).stdout == expected

        # A C object can supply the native symbol used by the V entry point.
        hook = directory / "hook.c"
        hook.write_text('#include <stdio.h>\nint puts(const char *text) { return printf("C: %s\\n", text); }\n')
        hook_obj = directory / "hook.o"
        run("cc", "-c", hook, "-o", hook_obj)
        run(CFABRIC, "-o", exe, HELLO, hook_obj)
        assert run(exe).stdout == "C: " + expected

        invalid = directory / "invalid.v"
        invalid.write_text("fn main() {\n    println(42)\n}\n")
        failed = run(CFABRIC, invalid, check=False)
        assert failed.returncode != 0
        assert f"{invalid}:2: V: println expects a string literal" in failed.stderr

    print("PASS: native V JIT, objects, executables, C linking and diagnostics")


if __name__ == "__main__":
    main()
