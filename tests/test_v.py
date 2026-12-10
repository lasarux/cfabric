#!/usr/bin/env python3
"""Exercise the native V frontend through the CLI and the hosted linker."""

import argparse
import os
import subprocess
import tempfile
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
CFABRIC = ROOT / "cfabric"
EXAMPLES = ROOT / "examples/v"
HELLO = EXAMPLES / "hello.v"

# Paths are relative to vlib/v/tests in the reference V checkout.
UPSTREAM = {
    "conditions/matches/match_expr_in_infix_expr_test.v": "false\ntrue\n",
    "conditions/matches/match_expr_skip_in_infix_expr_test.v": "false\nfalse\ntrue\ntrue\n",
    "conditions/matches/match_expr_with_if_or_match_expr_test.v": "1\n1\n",
    "conditions/matches/match_expr_with_non_last_if_expr_test.v": "a\n",
    "conditions/matches/match_expr_with_string_fn_test.v": "1\n",
    "conditions/matches/match_in_if_expression_test.v": "",
    "loops/for_c_init_with_var_assign_test.v": "2\n",
    "loops/for_c_multiple_expressions_in_increment_test.v": "",
}


def run(*args, check=True, env=None):
    result = subprocess.run(args, capture_output=True, text=True, timeout=30, env=env)
    if check and result.returncode:
        raise AssertionError(f"{args} exited {result.returncode}:\n{result.stderr}")
    return result


def test_examples():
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

        target = directory / "target.v"
        target.write_text("""
fn main() {
    $if windows && amd64 {
        println('v-target-windows-x64')
    } $else $if linux && arm64 {
        println('v-target-linux-arm64')
    } $else {
        println('v-target-other')
    }
}
""")
        run(CFABRIC, "--target=x86_64-windows", "-c", "-o", obj, target)
        artifact = obj.read_bytes()
        assert b"v-target-windows-x64\0" in artifact
        assert b"v-target-other\0" not in artifact
        run(CFABRIC, "--os=linux", "--arch=arm64", "-c", "-o", obj, target)
        artifact = obj.read_bytes()
        assert b"v-target-linux-arm64\0" in artifact
        assert b"v-target-windows-x64\0" not in artifact

        invalid = directory / "invalid.v"
        invalid.write_text("fn main() {\n    break\n}\n")
        failed = run(CFABRIC, invalid, check=False)
        assert failed.returncode != 0
        assert f"{invalid}:2: V: break and continue require an enclosing for loop" in failed.stderr

        invalid.write_text("fn main() {\n    assert 1 == 2, 'assertion sentinel'\n}\n")
        failed = run(CFABRIC, invalid, check=False)
        assert failed.returncode == 1
        assert failed.stderr == "assertion sentinel\n"

        invalid.write_text("fn main() {\n    defer { println('cleanup') }\n    panic('panic sentinel')\n}\n")
        failed = run(CFABRIC, invalid, check=False)
        assert failed.returncode == 1
        assert failed.stderr == "V panic: panic sentinel\n"
        assert failed.stdout == ""

        invalid.write_text("fn main() {\n    exit(7)\n}\n")
        assert run(CFABRIC, invalid, check=False).returncode == 7

    print("PASS: native V control flow, tests, objects, executables, C linking and diagnostics")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vroot", type=Path, help="run selected upstream tests from this V checkout")
    args = parser.parse_args()
    test_examples()
    if args.vroot:
        tests = args.vroot / "vlib/v/tests"
        for name, expected in UPSTREAM.items():
            fixture = tests / name
            if not fixture.is_file():
                parser.error(f"upstream fixture is missing: {fixture}")
            result = run(CFABRIC, fixture)
            assert result.stdout == expected, f"{fixture}: unexpected stdout {result.stdout!r}"
            print(f"PASS: upstream {name}")


if __name__ == "__main__":
    main()
