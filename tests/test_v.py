#!/usr/bin/env python3
"""Exercise the native V frontend through the CLI and the hosted linker."""

import os
import subprocess
import tempfile
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
CFABRIC = ROOT / "cfabric"
EXAMPLES = ROOT / "examples/v"
HELLO = EXAMPLES / "hello.v"


def run(*args, check=True, env=None):
    result = subprocess.run(args, capture_output=True, text=True, timeout=30, env=env)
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

    flow = EXAMPLES / "control_flow.v"
    assertions = EXAMPLES / "control_flow_test.v"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        assert run(CFABRIC, flow, env=env).stdout == "45\nwithin range\n"
        assert run(CFABRIC, assertions, env=env).stdout == ""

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

        run(CFABRIC, "-o", exe, assertions)
        assert run(exe).stdout == ""

        invalid = directory / "invalid.v"
        invalid.write_text("fn main() {\n    break\n}\n")
        failed = run(CFABRIC, invalid, check=False)
        assert failed.returncode != 0
        assert f"{invalid}:2: V: break and continue require an enclosing for loop" in failed.stderr

        invalid.write_text("fn main() {\n    assert 1 == 2, 'assertion sentinel'\n}\n")
        failed = run(CFABRIC, invalid, check=False)
        assert failed.returncode == 1
        assert failed.stdout == "assertion sentinel\n"

    print("PASS: native V control flow, tests, objects, executables, C linking and diagnostics")


if __name__ == "__main__":
    main()
