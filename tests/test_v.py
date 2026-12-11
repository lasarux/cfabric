#!/usr/bin/env python3
"""Exercise the native V frontend through the CLI and the hosted linker."""

import argparse
import os
import platform
import shutil
import subprocess
import sys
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

    assert "--help-v" in run(CFABRIC, "--help").stderr
    help_v = run(CFABRIC, "--help-v").stderr
    assert "CFabric V options" in help_v and "v env VROOT" in help_v, help_v
    source = "fn main() { $if prod && opt_size ? { println('size') } $else { println('default') } }"
    assert run(CFABRIC, "--lang=v", "-e", source).stdout == "default\n"
    assert run(CFABRIC, "--lang=v", "-Dprod", "-Dopt_size", "-e", source).stdout == "size\n"
    source = """
const timeout = $d('timeout', 10_000)
fn main() {
    println(timeout)
    println($d('label', 'default'))
    println($d('trace', false))
}
"""
    assert run(CFABRIC, "--lang=v", "-e", source).stdout == "10000\ndefault\nfalse\n"
    overridden = run(CFABRIC, "--lang=v", "-Dtimeout=0x10", "-Dlabel=two words", "-Dtrace=true", "-e", source)
    assert overridden.stdout == "16\ntwo words\ntrue\n"

    required = "struct Box { value int @[required] }\nstruct Outer { box Box }\n"
    run(CFABRIC, "--lang=v", "-e", required + "fn main() { assert Box{value: 42}.value == 42 }")
    failed = run(CFABRIC, "--lang=v", "-e", required + "fn main() { _ = Outer{} }", check=False)
    assert failed.returncode == 1 and "field 'Box.value' must be initialized" in failed.stderr, failed

    attrs = "@[inline; unsafe; manualfree]\nfn value() int { return 42 }\n"
    unsafe_call = run(CFABRIC, "--lang=v", "-e", attrs + "fn main() { assert value() == 42 }")
    assert "warning: V: call to 'value' requires an unsafe block" in unsafe_call.stderr, unsafe_call
    safe_call = run(CFABRIC, "--lang=v", "-e", attrs + "fn main() { assert unsafe { value() } == 42 }")
    assert safe_call.stderr == "", safe_call

    entry = "\nfn value() int { return 42 }\nfn main() { assert value() == 42 }"
    deprecated = run(CFABRIC, "--lang=v", "-e", "@[deprecated: 'use answer instead']" + entry)
    assert "function 'value' is deprecated, use answer instead" in deprecated.stderr, deprecated
    expired = run(
        CFABRIC, "--lang=v", "-e", "@[deprecated; deprecated_after: '2000-01-01']" + entry, check=False
    )
    assert expired.returncode and "has been deprecated since 2000-01-01" in expired.stderr, expired

    source = r'''
module main
/* outer /* nested */ comment */
fn main() {
    println('café\nnext')
    println("a tab:\t\$5"); println('')
}
'''
    assert run(CFABRIC, "--lang=vlang", "-e", source).stdout == "café\nnext\na tab:\t$5\n\n"

    multiline = r"""
fn template[T](value T) string {
    return 'value ${if true {
        /* braces in comments: } */ 'inner ${value}'
    } else { '}' }}'
}

fn main() {
    println('first
second')
}
"""
    assert run(CFABRIC, "--lang=v", "-e", multiline).stdout == "first\nsecond\n"
    bad_line = run(CFABRIC, "--lang=v", "-e", multiline.replace("second')", "second')\n    missing()"),
                   check=False)
    assert bad_line.returncode and "line 11: V: unknown function 'missing'" in bad_line.stderr, bad_line

    run(CFABRIC, "--lang=v", "-e", r"""
fn main() {
    assert `'` == 39 && `"` == 34 && `\t` == 9
    assert `🚀` == `\U0001f680` && `★` == `\u2605`
    assert `★` == `\xe2\x98\x85` && `★` == `\342\230\205`
}
""")
    invalid_rune = run(CFABRIC, "--lang=v", "-e", "fn main() { assert `ab` == 0 }", check=False)
    assert invalid_rune.returncode and "expected a single rune" in invalid_rune.stderr, invalid_rune
    invalid_octal_rune = run(CFABRIC, "--lang=v", "-e", r"fn main() { assert `\00` == 0 }", check=False)
    assert invalid_octal_rune.returncode and "invalid rune escape" in invalid_octal_rune.stderr, invalid_octal_rune

    run(CFABRIC, "--lang=v", "-e", """
fn main() {
    values := [10, 20, 30]
    mut total := 0
    for i in 0 .. values.len {
        total += values[i]
    }
    assert total == 60 && 'café'[3] == 195
}
""")
    for index in ("-1", "3"):
        invalid_index = run(
            CFABRIC, "--lang=v", "-e", f"fn main() {{ println([10, 20, 30][{index}]) }}", check=False
        )
        assert invalid_index.returncode == 1 and "index out of range" in invalid_index.stderr, invalid_index

    flow = EXAMPLES / "control_flow.v"
    assertions = EXAMPLES / "control_flow_test.v"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        assert run(CFABRIC, flow, env=env).stdout == "45\nwithin range\n"
        assert run(CFABRIC, assertions, env=env).stdout == ""
        for fixture in ("c_intrinsics_test.v", "channels_test.v", "closures_test.v",
                        "collection_methods_test.v", "constant_aliases_test.v",
                        "constant_maps_test.v",
                        "enums_test.v", "generics_test.v", "if_guards_test.v", "interfaces_test.v",
                        "multiple_returns_test.v", "nested_records_test.v",
                        "options_test.v", "option_pointers_test.v", "owned_arrays_test.v", "packed_records_test.v",
                        "record_arrays_test.v",
                        "record_pointers_test.v", "results_test.v", "runtime_collection_constants_test.v",
                        "static_locals_test.v", "static_methods_test.v", "string_escapes_test.v", "string_references_test.v",
                        "sum_types_test.v", "unions_test.v"):
            assert run(CFABRIC, EXAMPLES / fixture, env=env).stdout == ""
        compile_time = EXAMPLES / "compile_time.v"
        assert run(CFABRIC, compile_time, env=env).stdout == "Hello from V\n"
        traced = "greet called\nHello from V\ngreet called\nTracing is enabled\n"
        assert run(CFABRIC, "-D", "trace", compile_time, env=env).stdout == traced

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

        large = directory / "large.v"
        large.write_text("/*" + " " * (1024 * 1024) + "*/\nfn main() { println('loaded') }\n")
        failed = run(CFABRIC, large, check=False)
        assert failed.returncode and "source exceeds the 1 MiB static buffer" in failed.stderr, failed
        assert run(CFABRIC, "--grow-buffers", large).stdout == "loaded\n"

    print("PASS: native V control flow, tests, objects, executables, C linking and diagnostics")


def test_modules():
    with tempfile.TemporaryDirectory() as tmp:
        project = Path(tmp)
        files = {
            "v.mod": "Module { name: 'probe' base_url: 'src' dependencies: [] }\n",
            "app/main.v": (
                "module main\nimport geom as g { answer, Pair, Digits, marker, answer_id }\nimport probe\n"
                "import geom.scalar as _\nimport probe.util as _\n"
                "const public_id = g.answer_id\n"
                "const combined = g.answer_id + answer_id * 2\n"
                "const origin = g.Pair.make(0)\n"
                "const elapsed = g.Duration(250)\n"
                "const by_name = {'first': Pair{value: 7}}\n"
                "struct Bag {\n"
                "    entries Digits = g.make_digits(42)\n"
                "    empty Digits\n"
                "}\n"
                "fn make_bag() Bag { return Bag{} }\n"
                "fn echo(pair Pair) int { return pair.value }\n"
                "fn bounded[T g.Number](value T) T { return g.numeric[T](value) }\n"
                "fn main() {\n"
                "    bag := make_bag()\n"
                "    assert bag.entries.len == 2 && bag.entries[0] == 42 && bag.entries[1] == 17\n"
                "    assert bag.empty.len == 0 && Bag{entries: Digits([]u8{})}.entries.len == 0\n"
                "    assert public_id == 42 && marker == `!`\n"
                "    assert combined == 126\n"
                "    assert origin.value == 0 && Pair.make(3).value == 3\n"
                "    assert g.Pair.make(4).value == 4\n"
                "    pairs := [Pair{value: 5}]\n"
                "    assert pairs.head() == 5\n"
                "    assert by_name.head() == 7\n"
                "    assert bounded[int](3) == 3\n"
                "    assert i64(elapsed) == i64(250)\n"
                "    selected := $if feature ? { extra() } $else { 0 }\n"
                "    println(echo(Pair{value: answer()}) + correction() + probe.offset() + selected)\n"
                "}\n"
            ),
            "app/helpers.v": "module main\nfn correction() int { return -1 }\n",
            "app/skip_d_optional.v": "module main\nfn broken() { missing() }\n",
            "app/selected_d_feature.v": "module main\nfn extra() int { return 7 }\n",
            "app/selected_notd_feature.v": "module main\nfn extra() int { return 0 }\n",
            "app/skip_test.v": "module main\nfn test_skip() { assert false }\n",
            "geom/alias.v": "@[alias: '@VMODROOT/lib/geom']\nmodule geom\n",
            "lib/geom/value.v": (
                "module geom\nimport geom.scalar\npub struct Pair { pub: value int }\n"
                "pub fn Pair.make(value int) Pair { return Pair{value: value} }\n"
                "pub fn (pairs []Pair) head() int { return pairs[0].value }\n"
                "pub fn (pairs map[string]Pair) head() int { return pairs['first'].value }\n"
                "pub type Number = int | f64\n"
                "pub type Duration = i64\n"
                "pub fn numeric[T Number](value T) T { return value }\n"
                "pub type Digits = Bytes\ntype Bytes = []u8\n"
                "pub fn make_digits(initial u8) Digits { return Digits([initial, 17]) }\n"
                "pub const answer_id = 42\npub const marker = `!`\n"
                "pub fn answer() int { return scalar.value() }\n"
            ),
            "lib/geom/scalar/value.v": "module scalar\npub fn value() int { return 43 }\n",
            "src/probe.v": "module probe\nimport probe.util\npub fn offset() int { return util.offset() }\n",
            "util/offset.v": "module util\npub fn offset() int { return 8 }\n",
        }
        for name, source in files.items():
            path = project / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(source)
        assert run(CFABRIC, project / "app").stdout == "50\n"
        assert run(CFABRIC, "-Dfeature", project / "app").stdout == "57\n"
        assert run(CFABRIC, "--link", project / "app").stdout == "50\n"
        exe = project / "probe"
        run(CFABRIC, "-o", exe, project / "app")
        assert run(exe).stdout == "50\n"

        imported = project / "lib/geom/value.v"
        failed = run(CFABRIC, "-o", imported, project / "app", check=False)
        assert failed.returncode and "is an input file" in failed.stderr, failed
        assert imported.read_text() == files["lib/geom/value.v"]

        imported.write_text(files["lib/geom/value.v"].replace("pub fn Pair.make", "fn Pair.make"))
        failed = run(CFABRIC, project / "app", check=False)
        assert failed.returncode and "method 'make' is private" in failed.stderr, failed
        imported.write_text(files["lib/geom/value.v"])

        (project / "lib/geom/scalar/value.v").write_text("module scalar\nfn value() int { return 43 }\n")
        failed = run(CFABRIC, project / "app", check=False)
        assert failed.returncode and "function 'value' is private" in failed.stderr, failed


def test_tender_language_cases():
    with tempfile.TemporaryDirectory() as tmp:
        project = Path(tmp)
        (project / "v.mod").write_text("Module { name: 'probe' }")
        (project / "choice").mkdir()
        (project / "choice" / "value.v").write_text(
            "module choice\npub fn value() int { return 7 }\n"
        )
        main = project / "main.v"
        main.write_text("""
module main

$if missing ? {
    import unavailable as selected
} $else $if linux || macos {
    import choice as selected
} $else {
    import choice as selected
}

enum Operation {
    union
    difference
}

const operations = [Operation.union, .difference]!

struct Point {
    x int
}

fn (point &Point) count(steps int) int {
    if steps == 0 { return point.x }
    return point.count(steps - 1) + 1
}

fn count(point &Point) int {
    return point.count(2)
}

fn capture(point &Point) fn () int {
    return fn [point] () int { return point.x }
}

fn captured_value() fn () int {
    point := Point{42}
    return capture(&point)
}

fn number() f64 {
    return 1.25
}

fn identity[T](value T) T {
    return value
}

fn get(points []Point, i int) ?Point {
    return points[i] or { none }
}

fn main() {
    assert operations[0] == .union
    assert selected.value() == 7
    point := identity(Point{3})
    assert count(&point) == 5
    read := captured_value()
    assert read() == 42
    points := [point]
    assert point in points && Point{4} !in points
    assert get(points, 0) != none && get(points, 1) == none
    mut values := map[int][]int{}
    for i in 0 .. 10 { values[i % 3] << i }
    assert values[0] == [0, 3, 6, 9] && values[1] == [1, 4, 7]
    mut narrowed := f32(0)
    narrowed = number()
    assert narrowed == f32(1.25)
}
""")
        run(CFABRIC, main)
        missing = run(CFABRIC, "-Dmissing", main, check=False)
        assert missing.returncode and "cannot find module 'unavailable'" in missing.stderr, missing


def test_c_source_overrides():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        overrides = root / "overrides"
        overrides.mkdir()
        (overrides / "choose.v").write_text("""
module overrides
pub struct Item {}
@[export: 'probe_selected']
pub fn selected() int { return 11 }
pub fn common_only() int { return 3 }
pub fn (item Item) code() int { return 4 }
pub fn generic[T](item T) int { return 5 }
pub fn trace() { println('common') }
""")
        (overrides / "choose.c.v").write_text("""
module overrides
@[export: 'probe_selected']
pub fn selected(value int) int { return 22 + value }
pub fn (item Item) code() int { return 8 }
pub fn generic[T](item T) int { return 9 }
@[if feature ?]
pub fn trace() { println('specialized') }
""")
        main = root / "main.v"
        main.write_text("""
module main
import overrides
fn main() {
    item := overrides.Item{}
    assert overrides.selected(1) == 23 && overrides.common_only() == 3
    assert item.code() == 8 && overrides.generic[int](1) == 9
    overrides.trace()
}
""")
        assert run(CFABRIC, main).stdout == ""
        exe = root / "overrides-check"
        run(CFABRIC, "-Dfeature", "-o", exe, main)
        assert run(exe).stdout == "specialized\n"

        (overrides / "unrelated.c.v").write_text("module overrides\npub fn common_only() int { return 7 }\n")
        failed = run(CFABRIC, main, check=False)
        assert failed.returncode and "duplicate function 'common_only'" in failed.stderr, failed


def test_reachable_imports():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        helper = root / "helper"
        helper.mkdir()
        (helper / "constants.h").write_text("#define CF_HELPER_TOKEN 27\n")
        (helper / "constants.c.v").write_text('module helper\n#include "@DIR/constants.h"\n')
        (helper / "helper.v").write_text("""
module helper
const start = start_value()
pub const enabled = true
pub const fault = error('module fault')
pub struct Secret {
    value int
}
pub fn secret() Secret { return Secret{value: 42} }
fn start_value() int {
    print('constant ')
    return 5
}
fn init() { print('init ') }
fn value() int { return start }
pub fn callback() fn () int { return value }
pub fn unavailable() { missing_body_function() }
pub fn unused() {
""" + "    println('unused body')\n" * 24_000 + "}\n")
        main = root / "main.v"
        main.write_text("""
import helper
fn reveal[T](secret T) int {
    mut result := 0
    $for field in T.fields {
        result += secret.$(field.name)
    }
    return result
}
fn main() {
    assert C.CF_HELPER_TOKEN == 27
    assert helper.fault.msg() == 'module fault'
    assert reveal(helper.secret()) == 42
    callback := helper.callback()
    if helper.enabled { println(callback()) }
}
""")
        assert run(CFABRIC, "--grow-buffers", main).stdout == "constant init 5\n"
        exe = root / "reachable"
        run(CFABRIC, "-o", exe, main)
        assert run(exe).stdout == "constant init 5\n"
        main.write_text("import helper\nfn main() { helper.unavailable() }\n")
        failed = run(CFABRIC, main, check=False)
        assert failed.returncode and "unknown function 'missing_body_function'" in failed.stderr, failed


def test_platform_conditions():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        source = root / "main.v"
        source.write_text("""
fn main() {
    $if js || js_node || js_browser || js_freestanding {
        println('js-backend')
    } $else $if windows && !js {
        println('windows-platform')
    } $else $if dragonfly || termux || solaris || qnx || haiku || serenity || vinix || wasm32_emscripten {
        println('other-platform')
    } $else $if bsd {
        println('bsd-platform')
    } $else {
        println('default-platform')
    }
}
""")
        for platform, expected in (
            ("linux", b"default-platform"), ("freebsd", b"bsd-platform"), ("windows", b"windows-platform"),
        ):
            obj = root / f"{platform}.o"
            run(CFABRIC, f"--os={platform}", "--arch=x64", "-c", "-o", obj, source)
            artifact = obj.read_bytes()
            assert expected + b"\0" in artifact
            assert b"other-platform\0" not in artifact
            assert b"js-backend\0" not in artifact


def test_arch_source_overrides():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        overrides = root / "overrides"
        overrides.mkdir()
        (overrides / "choose.v").write_text("""
module overrides
pub fn selected() string { return 'portable-choice' }
pub fn common_only() string { return 'portable-helper' }
pub fn generic[T](item T) string { return 'portable-generic' }
""")
        for arch in ("arm64", "amd64"):
            (overrides / f"choose.{arch}.v").write_text(f"""
module overrides
pub fn selected() string {{ return '{arch}-choice' }}
pub fn generic[T](item T) string {{ return '{arch}-generic' }}
""")
        (overrides / "unsupported.riscv64.v").write_text("module overrides\nimport unavailable\n")
        main = root / "main.v"
        main.write_text("""
module main
import overrides
fn main() {
    println(overrides.selected())
    println(overrides.generic[int](1))
    println(overrides.common_only())
}
""")
        obj = root / "choose.o"
        for arch, selected, excluded in (
            ("arm64", b"arm64", b"amd64"),
            ("x64", b"amd64", b"arm64"),
        ):
            run(CFABRIC, "--os=linux", f"--arch={arch}", "-c", "-o", obj, main)
            artifact = obj.read_bytes()
            assert selected + b"-choice\0" in artifact and selected + b"-generic\0" in artifact
            assert excluded + b"-choice\0" not in artifact
            assert b"portable-choice\0" not in artifact and b"portable-helper\0" in artifact

        (overrides / "choose.c.v").write_text("""
module overrides
pub fn selected() string { return 'c-choice' }
""")
        assert run(CFABRIC, main).stdout.splitlines() in (
            ["c-choice", "arm64-generic", "portable-helper"],
            ["c-choice", "amd64-generic", "portable-helper"],
        )


def test_manifest_literal():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        main = root / "app/main.v"
        main.parent.mkdir()
        dependency = root / "dependency"
        dependency.mkdir()
        project = "Module { name: 'probe' version: '1.2.3' }\n"
        nested = "Module { name: 'dependency' version: '9.8.7' }\n"
        (root / "v.mod").write_text(project)
        (dependency / "v.mod").write_text(nested)
        (dependency / "dep.v").write_text("module dependency\npub fn manifest() string { return @VMOD_FILE }\n")
        main.write_text("""
import dependency
const manifest = @VMOD_FILE
fn main() {
    assert manifest == @VMOD_FILE
    print(manifest)
    print(dependency.manifest())
}
""")
        assert run(CFABRIC, main).stdout == project + nested
        exe = root / "probe"
        run(CFABRIC, "-o", exe, main)
        (root / "v.mod").unlink()
        (dependency / "v.mod").unlink()
        assert run(exe).stdout == project + nested
        main.write_text("fn main() { print(@VMOD_FILE) }\n")
        failed = run(CFABRIC, main, check=False)
        assert failed.returncode and "@VMOD_FILE requires a v.mod file" in failed.stderr, failed


def test_results():
    source = """
struct Manifest { version string }

fn decode(ok bool) !Manifest {
    if !ok { return error('invalid manifest') }
    return Manifest{version: '1.2.3'}
}

fn forwarded(ok bool) !Manifest {
    return decode(ok)
}

fn propagated(ok bool) !int {
    defer { print('cleanup ') }
    value := forwarded(ok)!
    return if value.version == '1.2.3' { 42 } else { 0 }
}

fn check(ok bool) ! {
    if !ok { return error('check failed') }
}

fn main() {
    manifest := forwarded(true) or { Manifest{version: 'fallback'} }
    assert manifest.version == '1.2.3'
    fallback := forwarded(false) or {
        assert err.msg() == 'invalid manifest'
        Manifest{version: 'fallback'}
    }
    assert fallback.version == 'fallback'
    assert (propagated(true) or { 0 }) == 42
    assert (propagated(false) or { 7 }) == 7
    check(true)!
    check(false) or { println(err.msg()) }
}
"""
    expected = "cleanup cleanup check failed\n"
    assert run(CFABRIC, "--lang=v", "-e", source).stdout == expected
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "results.v"
        exe = Path(tmp) / "results"
        path.write_text(source)
        run(CFABRIC, "-o", exe, path)
        assert run(exe).stdout == expected

        test = Path(tmp) / "fallible_test.v"
        test.write_text("fn test_success() ! { assert true }\n")
        run(CFABRIC, test)
        test.write_text("fn test_failure() ! { return error('failure') }\n")
        failed = run(CFABRIC, test, check=False)
        assert failed.returncode == 1 and failed.stderr == "V test failed: failure\n", failed


def test_manifest_constants():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "v.mod").write_text("Module { name: 'probe' version: '1.2.3' }\n")
        loader = root / "metadata"
        loader.mkdir()
        (loader / "metadata.v").write_text("""
module metadata

pub struct Manifest {
pub:
    version string
    license string
}

pub fn decode(contents string) !Manifest {
    if contents != @VMOD_FILE { return error('invalid manifest') }
    return Manifest{version: '1.2.3', license: 'MIT'}
}
""")
        main = root / "main.v"
        main.write_text("""
import metadata

const project_manifest = metadata.decode(@VMOD_FILE) or {
    metadata.Manifest{version: 'unknown'}
}
const broken = metadata.decode('invalid') or { metadata.Manifest{version: err.msg()} }
const license = project_manifest.license
const info = metadata.Manifest{version: version, license: license}
const version = project_manifest.version

fn main() {
    assert broken.version == 'invalid manifest'
    assert project_manifest.version == '1.2.3'
    assert info.version == version && info.license == license
    println(info.version)
    println(info.license)
}
""")
        expected = "1.2.3\nMIT\n"
        assert run(CFABRIC, main).stdout == expected
        exe = root / "probe"
        run(CFABRIC, "-o", exe, main)
        assert run(exe).stdout == expected


def test_wide_integer_constants():
    source = """
const duration_parse_limit = u64(1) << 63
const half = (u64(1) << 63) / u64(2)
const maximum = u64(18_446_744_073_709_551_615)
const sign = i64(-1) >> 63
const select_state_scanning = u32(4_294_967_295)
const int_bits = int(sizeof(int)) * 8
const upper_score = max_i64
const unsigned_limit = max_u64 - 1

struct TileNeighbor {
    score i64 = max_i64
    byte_limit u8 = max_u8
}

@[ignore_overflow; noinline]
fn wrap_add(left u64, right u64) u64 {
    return left + right
}

fn main() {
    assert duration_parse_limit > u64(9_223_372_036_854_775_807)
    assert half == u64(4_611_686_018_427_387_904)
    assert sign == -1
    mut value := duration_parse_limit
    value >>= 63
    assert value == 1
    assert maximum / u64(2) == duration_parse_limit - 1
    assert maximum % u64(2) == 1
    assert wrap_add(maximum, u64(1)) == u64(0)
    assert wrap_add(0xffff_ffff_ffff_ffff, 1) == 0
    pattern := u64(2) * 0x0101_0101_0101_0101
    assert pattern == 0x0202_0202_0202_0202
    assert (pattern & 0x8080_8080_8080_8080) == 0
    assert select_state_scanning == u32(0xffff_ffff)
    assert select_state_scanning == u32(-1)
    assert i64(select_state_scanning) == i64(4_294_967_295)
    assert TileNeighbor{}.score == i64(9_223_372_036_854_775_807)
    assert TileNeighbor{}.byte_limit == 255 && upper_score == max_i64
    assert unsigned_limit == maximum - 1 && min_i64 == -max_i64 - 1
    assert max_u32 == select_state_scanning && min_int == -max_int - 1
    assert int_bits == 32 && sizeof(u64) == u32(8) && sizeof(voidptr) == u32(8)
    println(duration_parse_limit)
}
"""
    assert run(CFABRIC, "--lang=v", "-e", source).stdout == "9223372036854775808\n"
    failed = run(CFABRIC, "--lang=v", "-e",
                 "const overflow = u64(1) << 64\nfn main() {}\n", check=False)
    assert failed.returncode and "shift count out of range in constant expression" in failed.stderr, failed
    failed = run(CFABRIC, "--lang=v", "-e",
                 "fn main() { value := 2147483648; println(value) }", check=False)
    assert failed.returncode and "integer literal does not fit int" in failed.stderr, failed


def test_vroot():
    with tempfile.TemporaryDirectory() as tmp:
        scratch = Path(tmp).resolve()
        main = scratch / "app/main.v"
        files = {
            "app/main.v": (
                "import os\nimport math { clip, sqrtf }\n"
                "fn main() { assert sqrtf(25) == 5 && sqrtf(25) == math.sqrtf(25); "
                "assert clip(5, 1, 4) == 4 && math.clip(0, 1, 4) == 1; "
                "assert os.answer().test_import() == 84; println(os.answer()) }\n"
            ),
            "vcheckout/vlib/os/os.v": (
                "module os\nimport strings.parts\npub fn answer() int { return parts.number() }\n"
                "pub fn unit() int { return 1 }\n"
                "fn init() { print('os ') }\n"
            ),
            "vcheckout/vlib/strings/parts/platform_nix.c.v": (
                "@[has_globals]\nmodule parts\nimport os\nfn C.abs(x int) int\n"
                "fn init() { print('parts ') }\n"
                "@[inline; direct_array_access]\npub fn number() int { return C.abs(-41) + os.unit() }\n"
            ),
            "vcheckout/vlib/strings/parts/platform_default.v": "module parts\npub fn number() int { return 41 }\n",
            "vcheckout/vlib/strings/parts/skip_windows.c.v": "module parts\nfn broken() { missing() }\n",
            "vcheckout/vlib/strings/parts/skip_test.c.v": "module parts\nfn broken() { missing() }\n",
            "vcheckout/vlib/math/math.v": (
                "module math\n"
                "pub fn sqrtf(value f32) f32 { return value / 5 }\n"
                "pub fn clip[T](value T, low T, high T) T {\n"
                "    return if value < low { low } else if value > high { high } else { value }\n"
                "}\n"
            ),
            "vcheckout/vlib/math/bits/bits.v": "module bits\npub fn product() int { return 42 }\n",
            "vcheckout/vlib/math/bits/bits.arm64.v": "module bits\npub fn product() int { return 1 }\n",
            "vcheckout/vlib/math/bits/bits.amd64.v": "module bits\npub fn product() int { return 1 }\n",
            "vcheckout/vlib/builtin/int.v": (
                "module builtin\npub fn unrelated() { unknown() }\n"
                "pub fn int_min(a int, b int) int { return a - b }\n"
                "pub fn int_max(a int, b int) int { return a + b }\n"
            ),
            "vcheckout/vlib/builtin/extra.v": (
                "module builtin\n$if !skip_builtin_details ? {\n    import strings.parts as details\n}\n"
                "fn twice(value int) int { return value * 2 }\n"
                "pub fn (value int) test_scale(extra int) int { return twice(value) + extra }\n"
                "pub fn (value int) test_import() int { return value + details.number() }\n"
                "pub fn eprintln(value string) { assert value == 'failure' }\n"
                "pub fn short_buffer() []u8 { mut data := [u8(65), 66]; data.len = 1; return data }\n"
                "pub fn (values []u8) test_value() int { return int(values[0]) }\n"
                "pub fn (values []int) test_value() int { return values[0] + 1 }\n"
                "pub fn reject_allocation() { _memory_panic('malloc', -1) }\n"
                "pub fn wide_string_buffer(size u64) string {\n"
                "    unsafe {\n        mut buffer := malloc_string_buffer(size)\n"
                "        buffer[0] = 65\n        buffer[1] = 0\n        return tos(buffer, 1)\n    }\n}\n"
                "pub fn (value int) counter() CounterIterator { return CounterIterator{value: value} }\n"
            ),
            "vcheckout/vlib/builtin/iterator.v": (
                "module builtin\nstruct Unsupported { value MissingType }\n"
                "pub struct CounterIterator {\nmut:\nvalue int\n}\n"
                "pub fn (mut counter CounterIterator) next() int { counter.value++; return counter.value }\n"
            ),
            "vcheckout/vlib/builtin/cfns.c.v": (
                "module builtin\nfn C.getcwd(buf &char, size uint) &char\n"
                "@[markused; noalloc]\nfn C.free(voidptr)\n"
            ),
        }
        for name, source in files.items():
            path = scratch / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(source)
        empty_path = scratch / "empty"
        empty_path.mkdir()
        env = {**os.environ, "PATH": str(empty_path)}
        env.pop("VROOT", None)
        env.pop("VLIBROOT", None)
        failed = run(CFABRIC, main, env=env, check=False)
        assert failed.returncode and "put v on PATH" in failed.stderr, failed

        log = scratch / "v_calls"
        v = scratch / "bin" / "v"
        v.parent.mkdir()
        v.write_text(
            "#!/bin/sh\n"
            'test "$#" = 2 && test "$1" = env && test "$2" = VROOT || exit 1\n'
            'printf "%s\\n" "$*" >> "$CFABRIC_TEST_VROOT_LOG"\n'
            'printf "%s\\n" "$CFABRIC_TEST_DISCOVERED_VROOT"\n'
        )
        v.chmod(0o755)
        env.update(
            PATH=str(v.parent) + os.pathsep + os.environ.get("PATH", os.defpath),
            CFABRIC_TEST_VROOT_LOG=str(log),
            CFABRIC_TEST_DISCOVERED_VROOT=str(scratch / "vcheckout"),
        )
        assert run(CFABRIC, main, env=env).stdout == "parts os 42\n"
        assert log.read_text() == "env VROOT\n"

        env["VROOT"] = str(scratch / "missing")
        failed = run(CFABRIC, main, env=env, check=False)
        assert failed.returncode and f"'{scratch / 'missing' / 'vlib'}'" in failed.stderr, failed
        assert log.read_text() == "env VROOT\n"

        env["VLIBROOT"] = str(scratch / "vcheckout" / "vlib")
        assert run(CFABRIC, main, env=env).stdout == "parts os 42\n"
        del env["VLIBROOT"]

        env["VROOT"] = str(scratch / "vcheckout")
        exe = scratch / "probe"
        run(CFABRIC, "-o", exe, main, env=env)
        assert run(exe).stdout == "parts os 42\n"
        bits_main = main.with_name("bits_main.v")
        bits_main.write_text("import math.bits\nfn main() { println(bits.product()) }\n")
        assert run(CFABRIC, bits_main, env=env).stdout == "42\n"

        del env["VROOT"]
        local = main.parent / "os"
        local.mkdir()
        (local / "os.v").write_text("module os\npub fn answer() int { return 7 }\n")
        local_main = main.with_name("local_main.v")
        local_main.write_text("import os\nfn main() { println(os.answer()) }\n")
        assert run(CFABRIC, local_main, env=env).stdout == "7\n"
        assert log.read_text() == "env VROOT\n"

        archive = scratch / "vroot_literal.v"
        archive.write_text(
            "const archive = @VEXEROOT + '/vlib/time/tzdata/zoneinfo.zip'\n"
            f"fn main() {{ assert archive == '{scratch / 'vcheckout/vlib/time/tzdata/zoneinfo.zip'}' }}\n"
        )
        run(CFABRIC, archive, env=env)
        assert log.read_text() == "env VROOT\nenv VROOT\n"

        builtin_calls = scratch / "builtin_calls.v"
        builtin_calls.write_text("""
const total = int_max(12, 30)

fn main() {
    eprintln(error('failure'))
    assert short_buffer() == [u8(65)]
    assert short_buffer().test_value() == 65 && [3].test_value() == 4
    assert wide_string_buffer(u64(2)) == 'A'
    minimum := int_min
    assert minimum(50, 8) == 42
    assert int_max(20, 22) == 42 && total == 42
    assert total.test_scale(5) == 89
    mut counter := total.counter()
    assert counter.next() == 43 && counter.next() == 44
    directory := C.getcwd(0, 4096)
    assert directory != 0
    C.free(directory)
}
""")
        for compile_env in (env, {**env, "CF_NO_OPT": "1"}):
            run(CFABRIC, builtin_calls, env=compile_env)
        run(CFABRIC, "-o", exe, builtin_calls, env=env)
        run(exe)
        builtin_calls.write_text("fn main() { wide_string_buffer(u64(0x100000002)) }\n")
        failed = run(CFABRIC, builtin_calls, env=env, check=False)
        assert failed.returncode == 1 and failed.stderr == "V panic: V string buffer is too large\n", failed
        builtin_calls.write_text("fn main() { reject_allocation() }\n")
        failed = run(CFABRIC, builtin_calls, env=env, check=False)
        assert failed.returncode == 1 and failed.stderr == "malloc(-1)\nV panic: memory allocation failure\n", failed


def test_floats():
    source = """
module main
import math as m

const powers_of_10 = [u64(1e0), u64(1e1), u64(1e17), u64(1e19)]!
const wide_words = [u64(1), 0x45f306dc9c882a53, 0xf84eafa3ea69bb81]!
const rounded = int(-4.875)

@[noinline]
fn to_unsigned(value f64) u64 {
    return u64(value)
}

fn affine(gain f32, steps int, bias f64) f64 {
    mut result := bias
    result += gain * steps
    defer { result = 0.0 }
    return result
}

fn square_root(value f32) f32 {
    if value >= 0 {
        defer(fn) { assert value >= 0 }
    }
    return m.sqrtf(value)
}

fn main() {
    assert powers_of_10[0] == u64(1) && powers_of_10[1] == u64(10)
    assert wide_words[1] == u64(0x45f306dc9c882a53) && wide_words[2] == u64(0xf84eafa3ea69bb81)
    assert powers_of_10[2] == u64(100_000_000_000_000_000)
    assert powers_of_10[3] == u64(10_000_000_000_000_000_000)
    assert rounded == -4 && to_unsigned(1e19) == powers_of_10[3]
    assert affine(1.5, 3, 0.25) == 4.75
    assert square_root(25) == 5
    assert m.is_finite(m.max(f32(-1.25), m.abs(f32(-0.5))))
    assert m.min(f32(0.25), f32(0.5)) == 0.25
    assert f64(f32(1.5)) == 1.5 && int(4.875) == 4
    assert .5 == 5e-1
    nan := m.sqrt(-1.0)
    assert nan != nan && !(nan < 2) && !(nan == nan)
    assert !m.is_finite(nan)
}
"""
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, "--lang=v", "-e", source, env=env)
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "floats.v"
        path.write_text(source)
        exe = Path(tmp) / "floats"
        run(CFABRIC, "-o", exe, path)
        run(exe)
    failed = run(CFABRIC, "--lang=v", "-e",
                 "const overflow = u64(1e20)\nfn main() {}", check=False)
    assert failed.returncode and "constant cast overflows" in failed.stderr, failed


def test_records():
    source = """
module main

struct Point {
    x f32
    y f32
}

@[params]
struct Settings {
    count int = 8
    ratio f32 = -0.5
    enabled bool = true
    label string = 'default'
}

@[heap]
struct Letter {
    mark rune = `★`
}

struct Counter {
mut:
    value int
}

fn (mut c Counter) increment() {
    c.value++
}

fn set_counter(mut c Counter, value int) {
    c.value = value
}

fn configured(base int, settings Settings) int {
    return base + settings.count
}

fn (a Point) + (b Point) Point {
    return Point{a.x + b.x, a.y + b.y}
}

fn (a Point) * (b Point) Point {
    return Point{a.x * b.x, a.y * b.y}
}

fn (a Point) / (b Point) Point {
    return Point{a.x / b.x, a.y / b.y}
}

fn (a Point) % (b Point) Point {
    return Point{f32(int(a.x) % int(b.x)), f32(int(a.y) % int(b.y))}
}

fn (a Point) length_squared() f32 {
    return a.x * a.x + a.y * a.y
}

fn moved(a Point, dx f32) Point {
    mut result := Point{x: a.x + dx, y: a.y}
    defer { result = Point{} }
    return result
}

fn main() {
    mut counter := Counter{}
    counter.increment()
    assert counter.value == 1
    before := counter
    set_counter(mut counter, 42)
    assert counter.value == 42 && before.value == 1
    assert int(Letter{}.mark) == 9733
    assert configured(3) == 11
    assert configured(3, count: 4, enabled: false) == 7
    assert configured(3, Settings{count: 9}) == 12
    defaults := Settings{}
    override := Settings{ count: 2, label: 'custom' }
    assert defaults.count == 8 && defaults.ratio == -0.5
    assert defaults.enabled && defaults.label == 'default'
    assert override.count == 2 && override.enabled && override.label == 'custom'
    original := Point{3.0, 4.0}
    assert moved(original, 1).x == 4
    assert original.length_squared() == 25
    assert (original + Point{4.0, 3.0} * original).x == 15
    assert (original / Point{1.0, 2.0}).y == 2
    assert (original % Point{2.0, 3.0}).x == 1
    shifted := if original.x > 0 { original + Point{x: 2} } else { Point{} }
    assert shifted.x == 5 && shifted.y == 4
    mut a := original
    mut b := shifted
    a, b = b, a
    assert a.x == 5 && b.x == 3 && original.x == 3
    for i in 0 .. 3 {
        a = moved(a, i + 1)
    }
    assert a.x == 11 && b.x == 3
}
"""
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, "--lang=v", "-e", source, env=env)

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        main = root / "main.v"
        gate = root / "gate"
        gate.mkdir()
        (gate / "gate.v").write_text("""
module gate

@[noinit; params]
pub struct Handle {
pub:
    fd int = 7
}

pub fn open() Handle { return Handle{fd: 42} }
pub fn descriptor(handle Handle) int { return handle.fd }
""")
        main.write_text("""
import gate

fn main() {
    handle := gate.open()
    assert gate.descriptor(handle) == 42
    assert gate.descriptor() == 7
    assert gate.descriptor(fd: 9) == 9
}
""")
        run(CFABRIC, main)
        for imports, literal in (("import gate", "gate.Handle{}"),
                                 ("import gate { Handle }", "Handle{fd: 9}")):
            main.write_text(f"{imports}\nfn main() {{ handle := {literal}\nprintln(handle.fd) }}\n")
            failed = run(CFABRIC, main, check=False)
            assert failed.returncode and "@[noinit] struct 'Handle'" in failed.stderr, failed

    failed = run(CFABRIC, "--lang=v", "-e",
                 "struct Loop { child Loop }\nfn main() {}", check=False)
    assert failed.returncode and "recursive layout for 'Loop'" in failed.stderr, failed
    borrowed = "struct Inner { values []int }\nstruct Outer { inner Inner }\n"
    run(CFABRIC, "--lang=v", "-e", borrowed + """
fn make_outer() Outer { return Outer{inner: Inner{values: [42]}} }
fn main() { assert make_outer().inner.values[0] == 42 }
""")


def test_sum_types():
    cases = (
        ("fn main() { value := Answer(false) }", "'bool' is not a variant of 'Answer'"),
        ("const value = Answer(false)\nfn main() {}", "'bool' is not a variant of 'Answer'"),
        ("fn main() { value := Answer(1); match value { int {} } }", "match must cover every variant"),
        ("fn main() { value := Answer(1); match value { int {} int {} else {} } }", "duplicate match case"),
    )
    for source, diagnostic in cases:
        result = run(CFABRIC, "--lang=v", "-e", "type Answer = int | string\n" + source, check=False)
        assert result.returncode and diagnostic in result.stderr, result
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / "sum-types"
        run(CFABRIC, "-o", binary, EXAMPLES / "sum_types_test.v")
        run(binary)


def test_interpolation():
    source = EXAMPLES / "interpolation_test.v"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, source, env=env)
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / "interpolation"
        run(CFABRIC, "-o", binary, source)
        run(binary)
    args = "fn main() { println('arguments: ${arguments().len}') }"
    assert run(CFABRIC, "--lang=v", "-e", args).stdout == "arguments: 1\n"


def test_process_library_compatibility():
    run(CFABRIC, "--lang=v", "-e", """
enum PipeKind as u8 {
    input
    output
}

struct Process {
    fds [2]int
}

const outside_method = @METHOD

fn (process Process) read(kind PipeKind) string {
    return '${@METHOD} fd ${process.fds[kind]}'
}

fn Process.label() string {
    return @METHOD
}

fn main() {
    assert outside_method == ''
    assert @METHOD == 'main'
    assert Process.label() == 'Process.label'
    process := Process{fds: [3, 5]!}
    assert process.read(.output) == 'Process.read fd 5'
}
""")
    if os.name == "posix":
        run(CFABRIC, "--lang=v", "-e", """
fn main() {
    assert u64(C.FIONREAD) != 0
    entries := unsafe { &&char(voidptr(C.environ)) }
    assert entries != unsafe { nil }
    mut found := false
    for i := 0; ; i++ {
        entry := unsafe { entries[i] }
        if entry == 0 { break }
        if unsafe { cstring_to_vstring(entry) } == 'CFABRIC_TEST_ENVIRON=probe' {
            found = true
            break
        }
    }
    assert found
}
""", env={**os.environ, "CFABRIC_TEST_ENVIRON": "probe"})


def test_exit_callbacks():
    failed = run(CFABRIC, "--lang=v", "-e",
                 "fn main() { panic(error_with_code('callback failed', 42)) }", check=False)
    assert failed.returncode == 1 and failed.stderr == "V panic: callback failed; code: 42\n", failed
    source = EXAMPLES / "exit_callbacks.v"
    expected = "main second second first"
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "exit-callbacks"
        run(CFABRIC, "-o", exe, source)
        for args in ((CFABRIC, source), (exe,)):
            assert run(*args).stdout == expected
            explicit = run(*args, "exit", check=False)
            assert explicit.returncode == 7 and explicit.stdout == expected, explicit


def test_array_sort():
    source = EXAMPLES / "array_sort_test.v"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, source, env=env)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "array-sort"
        run(CFABRIC, "-o", exe, source)
        run(exe)
    for declaration, expr, diagnostic in (
        ("values := [1]", "", "requires a mutable array"),
        ("mut values := [1]", "a == b", "requires a '<' or '>' comparison"),
        ("mut values := [1]", "a < a", "must compare 'a' and 'b'"),
    ):
        failed = run(CFABRIC, "--lang=v", "-e", f"fn main() {{ {declaration}\nvalues.sort({expr}) }}", check=False)
        assert failed.returncode and diagnostic in failed.stderr, failed


def test_string_search():
    source = EXAMPLES / "string_search_test.v"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, source, env=env)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "string-search"
        run(CFABRIC, "-o", exe, source)
        run(exe)
        builtin = Path(tmp) / "builtin"
        builtin.mkdir()
        builtin_source = builtin / "string.v"
        builtin_source.write_text(
            """module builtin
import unrelated
pub const sample_space = internal_space
const internal_space = 36 + adjustment
const adjustment = 6
enum ByteClass as u8 {
    space
    unknown
}
fn classify_byte(value u8, class ByteClass) bool {
    return class == .space && value == internal_space
}
pub fn (value u8) is_space() bool { return classify_byte(value, .space) }
pub fn (value string) to_lower_ascii() string { return value }
pub fn (value string) to_upper_ascii() string {
    unsafe {
        mut out := malloc_string_buffer(value.len + 1)
        for i in 0 .. value.len {
            out[i] = value.str[i]
        }
        out[value.len - 1] = 90
        out[value.len] = 0
        return tos(out, value.len)
    }
}
pub fn (value string) repeat(count int) string {
    mut result := ''
    for _ in 0 .. count {
        result += value
    }
    return result
}
pub fn (value string) first_bytes() []u8 {
    return [value[0], value[1]]
}
pub fn unrelated_function() { unsupported_statement() }
"""
        )
        (builtin / "cfns.c.v").write_text("""
module builtin
$if false {
    fn C.strlen() int
} $else $if true {
    $if true {
        fn C.strlen(&char) u64
        fn C.write(i32, voidptr, uint) C.ptrdiff_t
    }
}
$if unknown_flag {
    fn C.unused() int
}
""")
        env = {**os.environ, "VLIBROOT": tmp}
        program = """
const probe = sample_space
fn main() {
    assert probe == 42
    assert u8(probe).is_space() && !u8(32).is_space() && u8(49).is_digit()
    assert C.strlen(c'clock') == u64(5)
    $if !windows {
        assert C.write(-1, c'x', u64(1)) == i64(-1)
    }
}
"""
        run(CFABRIC, "--lang=v", "-e", program, env=env)
        failed = run(CFABRIC, "--lang=v", "-e", program.replace("probe == 42", "probe == internal_space"),
                     env=env, check=False)
        assert failed.returncode and "unknown variable 'internal_space'" in failed.stderr, failed
        failed = run(CFABRIC, "--lang=v", "-o", builtin_source, "-e", program, env=env, check=False)
        assert failed.returncode and "is an input file" in failed.stderr, failed
        cases = Path(tmp) / "vlib_case.v"
        cases.write_text("""
fn main() {
    mut raw := [u8(97), 0, 98, 0]!
    text := unsafe { tos(&raw[0], 3) }
    lower := text.to_lower_ascii()
    upper := text.to_upper_ascii()
    assert lower.len == 3 && lower[2] == 98
    assert upper.len == 3 && upper[0] == 97 && upper[1] == 0 && upper[2] == 90
    assert unsafe { upper.str[3] } == 0
    repeated := text.repeat(2)
    assert repeated.len == 6 && repeated[1] == 0 && repeated[4] == 0 && repeated[5] == 98
    assert unsafe { repeated.str[6] } == 0
    assert text.repeat(0).len == 0
    bytes := text.first_bytes()
    assert bytes.len == 2 && bytes[0] == 97 && bytes[1] == 0
}
""")
        for case_env in (env, {**env, "CF_NO_OPT": "1"}):
            run(CFABRIC, cases, env=case_env)
        run(CFABRIC, "-o", exe, cases, env=env)
        run(exe)
        failed = run(CFABRIC, "--lang=v", "-e", "fn main() { _ = 'ab'.repeat(1073741824) }",
                     env=env, check=False)
        assert failed.returncode and "V string is too long" in failed.stderr, failed
    failed = run(CFABRIC, "--lang=v", "-e", "fn main() { text := 'a'\nprintln(text[..2]) }", check=False)
    assert failed.returncode and "slice out of range" in failed.stderr, failed
    cases = (
        ("_ = c'hello'.vstring_with_len(3)", "vstring_with_len requires unsafe"),
        ("_ = unsafe { c'hello'.vstring_with_len(-1) }", "negative V string length"),
        ("_ = unsafe { malloc_noscan(1).vstring_with_len(2) }", "V string length exceeds buffer size"),
        ("bytes := [u8(65)]!\n_ = unsafe { (&bytes[0]).vstring() }", "V string has no terminator within its buffer"),
        ("text := 'hello'\ntext.free()", "string.free requires unsafe"),
        ("_ = unsafe { tos(nil, 0) }", "nil V string buffer"),
        ("mut bytes := [u8(65)]!\n_ = unsafe { tos(&bytes[0], 2) }", "V string length exceeds buffer size"),
        ("_ = unsafe { memdup_noscan(nil, 1) }", "nil memory copy source"),
        ("bytes := [u8(65)]\n_ = unsafe { memdup_noscan(bytes.data, 2) }", "memory copy length exceeds buffer size"),
        ("bytes := [u8(65)]\n_ = vmemset(bytes.data, 0, 1)", "vmemset requires unsafe"),
        ("bytes := [u8(65)]\n_ = unsafe { vmemset(bytes.data, 0, 2) }", "memory fill length exceeds buffer size"),
        ("bytes := [u8(65)]\n_ = unsafe { vmemset(bytes.data, 0, -1) }", "negative byte count"),
        ("_ = vmemcmp(c'a', c'b', 1)", "vmemcmp requires unsafe"),
        ("bytes := [u8(65)]\n_ = unsafe { vmemcmp(bytes.data, c'AB', 2) }", "memory compare length exceeds buffer size"),
        ("bytes := [u8(65)]\n_ = unsafe { vmemcmp(c'AB', bytes.data, 2) }", "memory compare length exceeds buffer size"),
        ("_ = unsafe { vmemcmp(c'a', c'b', -1) }", "negative byte count"),
    )
    for action, diagnostic in cases:
        failed = run(CFABRIC, "--lang=v", "-e", f"fn main() {{ {action} }}", check=False)
        assert failed.returncode and diagnostic in failed.stderr, failed
    for action, diagnostic in (
        ("pointer += 1", "byte pointer arithmetic requires unsafe"),
        ("unsafe { pointer += 1.5 }", "byte pointer offset must be an integer"),
        ("unsafe { pointer *= 2 }", "byte pointer arithmetic requires addition or subtraction"),
    ):
        failed = run(
            CFABRIC, "--lang=v", "-e",
            f"fn main() {{ bytes := [u8(65)]\nmut pointer := unsafe {{ &u8(bytes.data) }}\n{action} }}",
            check=False,
        )
        assert failed.returncode and diagnostic in failed.stderr, failed
    run(CFABRIC, "--lang=v", "-e", """
fn main() {
    mut stack := [5]u8{}
    borrowed := unsafe { utf32_to_str_no_malloc(65, mut &stack[0]) }
    unsafe { borrowed.free() }
    assert borrowed == 'A' && stack[0] == 65
    literal := 'literal'
    unsafe { literal.free() }
    assert literal == 'literal'
    mut raw := unsafe { malloc_noscan(2) }
    adopted := unsafe {
        raw[0] = 66
        raw[1] = 0
        raw.vstring_with_len(1)
    }
    assert adopted == 'B'
    unsafe { adopted.free() }
    assert adopted.len == 0
    mut exact := [u8(67), 68]!
    copied := unsafe { tos(&exact[0], 2) }
    exact[0] = 69
    assert copied == 'CD' && copied.len == 2
    assert unsafe { copied.str[2] } == 0
}
""")


def test_array_fields():
    source = EXAMPLES / "array_fields_test.v"
    fixed = EXAMPLES / "fixed_arrays_test.v"
    buffers = EXAMPLES / "mutable_arrays_test.v"
    initializers = EXAMPLES / "array_initializer_test.v"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, source, env=env)
        run(CFABRIC, fixed, env=env)
        run(CFABRIC, EXAMPLES / "callbacks_test.v", env=env)
        run(CFABRIC, buffers, env=env)
        run(CFABRIC, initializers, env=env)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "array-fields"
        run(CFABRIC, "-o", exe, source)
        run(exe)
        run(CFABRIC, "-o", exe, fixed)
        run(exe)
        run(CFABRIC, "-o", exe, EXAMPLES / "callbacks_test.v")
        run(exe)
        run(CFABRIC, "-o", exe, buffers)
        run(exe)
        run(CFABRIC, "-o", exe, initializers)
        run(exe)

    failed = run(CFABRIC, "--lang=v", "-e", """
fn escape() &int {
    numbers := [4, 8]
    reference := &numbers[0]
    return reference
}
fn main() { escape() }
""", check=False)
    assert failed.returncode and "a local array element reference can only be dereferenced" in failed.stderr, failed

    run(
        CFABRIC, "--lang=v", "-e",
        "struct Table { rows [][]string }\nfn create() Table { return Table{rows: [['x']]} }\n"
        "fn main() { assert create().rows[0][0] == 'x' }",
    )
    failed = run(
        CFABRIC, "--lang=v", "-e", "type First = Second\ntype Second = []First\nfn main() {}",
        check=False,
    )
    assert failed.returncode and "circular type alias" in failed.stderr, failed
    failed = run(CFABRIC, "--lang=v", "-e", """
struct Table { rows []int }
fn append_row(mut table Table) { table.rows << 1 }
fn main() {}
""", check=False)
    assert failed.returncode and "field 'rows' is immutable" in failed.stderr, failed
    run(
        CFABRIC, "--lang=v", "-e",
        "fn replace(mut values []int) { values = [1] }\n"
        "fn main() { mut values := [0, 0]\nreplace(mut values)\nassert values == [1] }",
    )
    run(CFABRIC, "--lang=v", "-e", """
fn main() {
    mut first := []int{}
    first << 1
    before := first
    mut second := first
    second << 2
    first << 3
    assert before.len == 1 && before[0] == 1
    assert second.len == 2 && second[1] == 2
    assert first.len == 2 && first[1] == 3
}
""")
    for source, diagnostic in (
        ("fn main() { values := [1]\nvalues << 2 }", "cannot append to immutable"),
        ("fn main() { mut values := [1]!\nvalues << 2 }", "cannot append to a fixed array"),
        ("fn main() { mut values := [1]\nvalues << [2, 3]! }", "expected int, got [2]int"),
        ("fn main() { mut values := [u8(1)]\nvalues << [2, 3] }", "expected u8, got []int"),
        ("fn main() { values := [1]\nvalues.clear() }", "clear requires a mutable dynamic array"),
        ("fn main() { values := [1]\n_ = values.pop() }", "pop requires a mutable dynamic array"),
        ("fn main() { mut values := []int{}\n_ = values.pop() }", "array.pop: array is empty"),
        ("fn main() { mut values := []int{}\nvalues.delete_last() }", "array.delete_last: array is empty"),
        ("fn main() { values := []int{}\n_ = values.first() }", "array.first: array is empty"),
        ("fn main() { values := []int{}\n_ = values.last() }", "array.last: array is empty"),
        ("fn main() { values := [1]\nvalues.trim(0) }", "trim requires a mutable dynamic array"),
        ("fn main() { mut values := [1]\nvalues.trim(-1) }", "negative array trim length"),
        ("fn main() { values := [1]\nvalues.ensure_cap(8) }", "ensure_cap requires a mutable dynamic array"),
        ("fn main() { _ = [1].filter(it + 1) }", "expected bool, got int"),
        (
            "fn take_number(value u8) {}\nfn main() { value := 256\ntake_number(value) }",
            "expected u8, got int",
        ),
        ("fn main() { _ = voidptr(0).vbytes(0) }", "vbytes requires unsafe"),
        ("fn main() { mut pointer := unsafe { &u8(nil) }\npointer = nil }", "nil requires unsafe"),
        ("fn main() { _ = unsafe { voidptr(nil).vbytes(-1) } }", "negative vbytes length"),
        ("fn main() { _ = unsafe { voidptr(nil).vbytes(1) } }", "nil vbytes buffer"),
        (
            "fn main() { mut bytes := [u8(1)]!\n_ = unsafe { (&bytes[0]).vbytes(2) } }",
            "vbytes length exceeds buffer size",
        ),
        (
            "fn predicate(i int) bool { return i > 0 }\n"
            "fn factory(n int) fn (int) bool { return predicate }\n"
            "fn main() { _ = [1].filter(factory(it)) }",
            "a filter callback expression cannot refer to 'it'",
        ),
        ("fn main() { mut values := [1]\nvalues.flags.set(.nogrow)\nvalues.ensure_cap(8) }", "array cannot grow"),
        ("fn main() { mut values := [1]\nvalues.flags += .noslices }", "array flags support only bitwise operations"),
        ("fn main() { mut values := [1]!\nvalues.flags |= .noslices }", "assigning array flags requires a mutable dynamic array"),
        ("fn main() { mut values := [1]\nvalues.flags.set(.nogrow)\nvalues.grow_cap(1) }", "array cannot grow"),
        ("fn main() { mut values := [1]\nvalues.grow_cap(2147483647) }", "array capacity is too large"),
        ("fn main() { mut values := [1]\nvalues.free() }", "array.free requires unsafe"),
        ("fn main() { values := [1]\nvalues.free() }", "array.free requires unsafe"),
        ("fn main() { mut values := []int{}\nvalues.flags.set(.nogrow)\nvalues << 1 }", "array cannot grow"),
        ("fn main() { values := [1]\nvalues.flags.clear(.noslices) }", "changing array flags requires a mutable array"),
    ):
        failed = run(CFABRIC, "--lang=v", "-e", source, check=False)
        assert failed.returncode and diagnostic in failed.stderr, failed
    failed = run(
        CFABRIC, "--lang=v", "-e",
        "fn change(mut values []int) { values[0] = 2 }\nfn main() { values := [1]\nchange(mut values[..]) }",
        check=False,
    )
    assert failed.returncode and "mut argument must be a mutable variable" in failed.stderr, failed
    failed = run(
        CFABRIC, "--lang=v", "-e", "fn main() { mut values := [1]\nvalues[1] = 2 }", check=False,
    )
    assert failed.returncode and "index out of range" in failed.stderr, failed
    failed = run(
        CFABRIC, "--lang=v", "-e", "fn main() { bytes := []u8{cap: -1}\nassert bytes.len == 0 }", check=False,
    )
    assert failed.returncode and "negative array length or capacity" in failed.stderr, failed
    failed = run(CFABRIC, "--lang=v", "-e", "fn main() { a := []int{cap: 2, init: 1} }", check=False)
    assert failed.returncode and "array init requires len" in failed.stderr, failed
    failed = run(
        CFABRIC, "--lang=v", "-e",
        "fn read(bytes &[]u8) u8 { return bytes[0] }\nfn main() {}",
        check=False,
    )
    assert failed.returncode and "indexing an array pointer requires unsafe" in failed.stderr, failed
    failed = run(
        CFABRIC, "--lang=v", "-e",
        "fn main() { mut bytes := [u8(1)]\n_ = *bytes }",
        check=False,
    )
    assert failed.returncode and "dereferencing requires a typed reference" in failed.stderr, failed
    for action, diagnostic in (
        ("bytes.len = 1", "assigning an array length requires unsafe"),
        ("unsafe { bytes.len += 1 }", "array length out of capacity"),
        ("unsafe { bytes.len = -1 }", "array length out of capacity"),
        ("bytes.push_many(bytes.data, 1)", "push_many requires unsafe"),
        ("bytes.flags.set(.nogrow)\nunsafe { bytes.push_many(bytes.data, 1) }", "array cannot grow"),
    ):
        failed = run(
            CFABRIC, "--lang=v", "-e", f"fn main() {{ mut bytes := [u8(1)]\n{action} }}",
            check=False,
        )
        assert failed.returncode and diagnostic in failed.stderr, failed
    failed = run(
        CFABRIC, "--lang=v", "-e",
        "fn main() { mut bytes := [5]u8{}\n_ = unsafe { utf32_to_str_no_malloc(65, mut &bytes[1]) } }",
        check=False,
    )
    assert failed.returncode and "UTF-8 output buffer is too small" in failed.stderr, failed
    failed = run(
        CFABRIC, "--lang=v", "-e",
        "fn read(bytes &u8) {}\nfn main() { text := 'a'\nread(&text) }",
        check=False,
    )
    assert failed.returncode and "expected &u8, got &string" in failed.stderr, failed
    for comparison in ("pointer == 1", "pointer == number"):
        failed = run(
            CFABRIC, "--lang=v", "-e",
            f"fn compare(pointer voidptr, number int) bool {{ return {comparison} }}\nfn main() {{}}",
            check=False,
        )
        assert failed.returncode and "expected voidptr, got int" in failed.stderr, failed
    run(CFABRIC, "--lang=v", "-e", """
fn main() {
    mut bytes := []u8{cap: 8}
    seed := [u8(1), 2]
    unsafe {
        bytes.push_many(seed.data, seed.len)
        ptr := &u8(bytes.data)
        ptr[2] = 3
        ptr[3] = 4
        bytes.push_many(ptr + 1, 3)
    }
    assert bytes == [u8(1), 2, 2, 3, 4]
}
""")
    run(CFABRIC, "--lang=v", "-e", """
fn main() {
    mut bytes := []u8{cap: 8}
    bytes << u8(1)
    view := unsafe { bytes[..] }
    unsafe { bytes.free() }
    assert bytes.data == 0 && bytes.len == 0 && bytes.cap == 0
    bytes << u8(2)
    assert bytes[0] == 2 && view.len == 1 && view[0] == 1
}
""")
    failed = run(
        CFABRIC, "--lang=v", "-e", """
interface IntReader { read() int }
interface TextReader { read() string }
interface Conflicting { IntReader; TextReader }
fn main() {}
""", check=False,
    )
    assert failed.returncode and "conflicting signatures for interface method 'read'" in failed.stderr, failed
    failed = run(
        CFABRIC, "--lang=v", "-e",
        "fn accept(values [2]int) {}\nfn main() { accept([1, 2, 3]!) }",
        check=False,
    )
    assert failed.returncode and "expected [2]int, got [3]int" in failed.stderr, failed
    for outside in ("256", "-1"):
        failed = run(CFABRIC, "--lang=v", "-e",
                     f"const table = [u8(0), {outside}]!\nfn main() {{}}", check=False)
        assert failed.returncode and "constant array element overflows u8" in failed.stderr, failed
    for bounds in ("-1..1", "2..1", "1..4"):
        failed = run(
            CFABRIC, "--lang=v", "-e", f"fn main() {{ println([1, 2, 3][{bounds}].len) }}", check=False
        )
        assert failed.returncode == 1 and "slice out of range" in failed.stderr, failed


def test_record_table_growth():
    # Cross several allocation blocks and exercise type IDs above one byte.
    declarations = "\n".join(f"struct Data{i} {{ value int = {i} }}" for i in range(300))
    source = declarations + """
struct Pair {
    first Data0
    last Data299
}
fn get_last(pair Pair) ?Data299 { return pair.last }
fn main() {
    pair := Pair{}
    last := get_last(pair) or { panic('missing record') }
    assert pair.first.value == 0 && last.value == 299
}
"""
    run(CFABRIC, "--lang=v", "-e", source)


def test_variadic_functions():
    source = EXAMPLES / "variadic_test.v"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, source, env=env)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "variadic"
        run(CFABRIC, "-o", exe, source)
        run(exe)

    cases = (
        ("fn f(values ...int, last int) {}\nfn main() {}", "variadic parameter must be last"),
        ("fn f(values ...int) {}\nfn main() { f(1, ...[2]) }", "spread must supply all variadic arguments"),
    )
    for source, diagnostic in cases:
        failed = run(CFABRIC, "--lang=v", "-e", source, check=False)
        assert failed.returncode and diagnostic in failed.stderr, failed


def test_option_pointers():
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "option-pointers"
        run(CFABRIC, "-o", exe, EXAMPLES / "option_pointers_test.v")
        run(exe)

    failed = run(
        CFABRIC, "--lang=v", "-e",
        "fn reset(field &?rune) { *field = none }\nfn main() {}",
        check=False,
    )
    assert failed.returncode and "assignment through a pointer requires unsafe" in failed.stderr, failed
    failed = run(
        CFABRIC, "--lang=v", "-e",
        "fn reset(field &?rune) {}\nfn absent() ?&rune { return none }\nfn main() { reset(absent()) }",
        check=False,
    )
    assert failed.returncode and "expected &?rune, got ?&rune" in failed.stderr, failed


def test_wide_calls():
    parameters = [f"p{i} int" for i in range(125)]
    arguments = [str(i) for i in range(125)]
    parameters[65] = "mut state Counter"
    arguments[65] = "mut state"
    signature = ", ".join(parameters)
    args = ", ".join(arguments)
    source = f"""
struct Counter {{
mut:
    value int
}}

@[noinline]
fn wide({signature}) ![]int {{
    state.value++
    return [p0, p7, p8, p64, state.value, p124]
}}

fn main() {{
    mut state := Counter{{}}
    direct := wide({args}) or {{ panic(err.msg()) }}
    assert direct[0] == 0 && direct[1] == 7 && direct[2] == 8
    assert direct[3] == 64 && direct[4] == 1 && direct[5] == 124
    callback := wide
    indirect := callback({args}) or {{ panic(err.msg()) }}
    assert indirect[3] == 64 && indirect[4] == 2 && indirect[5] == 124
    assert state.value == 2
}}
"""
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        program = root / "wide.v"
        program.write_text(source)
        for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
            run(CFABRIC, EXAMPLES / "wide_calls_test.v", env=env)
            run(CFABRIC, program, env=env)
        exe = root / "wide"
        run(CFABRIC, "-o", exe, program)
        run(exe)
        run(CFABRIC, "--os=linux", "--arch=x64", "-c", "-o", root / "wide-x64.o", program)

    failed = run(
        CFABRIC, "--lang=v", "-e", source.replace("mut state, 66", "state, 66"), check=False
    )
    assert failed.returncode and "mutable parameter requires a mut argument" in failed.stderr, failed
    too_many = f"fn wide({signature}, extra int) ![]int {{ return []int{{}} }}\n"
    failed = run(CFABRIC, "--lang=v", "-e", "struct Counter {}\n" + too_many + "fn main() {}", check=False)
    assert failed.returncode and "too many parameters with implicit return storage" in failed.stderr, failed


def test_generic_constraints():
    declarations = """
type Number = int | f64
type Count = int
struct Box[T Number] { value T }
fn identity[T Number](value T) T { return value }
"""
    for body, actual in (
        ("identity[string]('text')", "string"),
        ("identity[Count](Count(1))", "Count"),
        ("identity[Number](Number(1))", "Number"),
        ("assert Box[string]{value: 'text'}.value == 'text'", "string"),
    ):
        failed = run(CFABRIC, "--lang=v", "-e", declarations + f"fn main() {{ {body} }}", check=False)
        assert failed.returncode and f"type '{actual}' does not satisfy constraint 'Number'" in failed.stderr, failed


def test_comparison_methods():
    source = EXAMPLES / "comparison_methods_test.v"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, source, env=env)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "comparison-methods"
        run(CFABRIC, "-o", exe, source)
        run(exe)

    for declaration in (
        "fn (a Time) == (b Time) int { return 0 }",
        "fn (a &Time) == (b Time) bool { return true }",
        "fn (a Time) < (b &Time) bool { return true }",
    ):
        failed = run(CFABRIC, "--lang=v", "-e", f"struct Time {{}}\n{declaration}\nfn main() {{}}", check=False)
        assert failed.returncode and "a comparison method requires two operands of the same type" in failed.stderr, failed


def test_mutable_maps():
    source = EXAMPLES / "mutable_maps_test.v"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, source, env=env)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "mutable-maps"
        run(CFABRIC, "-o", exe, source)
        run(exe)

    failed = run(
        CFABRIC, "--lang=v", "-e",
        "const data = {'key': 1}\nfn main() { for _, mut value in data { value = 2 } }",
        check=False,
    )
    assert failed.returncode and "mutable iteration requires a mutable array or map" in failed.stderr, failed
    failed = run(CFABRIC, "--lang=v", "-e", "fn main() { data := map[string]int{}\ndata['key'] = 2 }", check=False)
    assert failed.returncode and "cannot assign to immutable" in failed.stderr, failed


def test_untyped_array_views():
    source = """
type Words = []u16
fn C.memcmp(voidptr, &char, u64) int

fn write_file_array(path string, buffer array) ! {
    assert path == 'output'
    assert buffer.len == 2 && buffer.cap == 2 && buffer.element_size == 2
    unsafe {
        assert C.memcmp(buffer.data, c'ABCD', uint(buffer.len * buffer.element_size)) == 0
    }
}

fn capacity(buffer array) int {
    assert buffer.len == 0 && buffer.element_size == 1
    return buffer.cap
}

fn main() {
    words := Words([u16(0), 0x4241, 0x4443])
    write_file_array('output', words[1..])!
    assert capacity([]u8{cap: 17}) == 17
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "array-view.v"
        path.write_text(source)
        run(CFABRIC, path)
        exe = Path(tmp) / "array-view"
        run(CFABRIC, "-o", exe, path)
        run(exe)

    failed = run(
        CFABRIC, "--lang=v", "-e",
        "fn escape() array { return [1, 2] }\nfn main() {}",
        check=False,
    )
    assert failed.returncode and "an untyped array view cannot be returned" in failed.stderr, failed


def test_array_type_growth():
    fields = "\n".join(f"    length_{n} [{n}]u8" for n in range(1, 385))
    source = f"""
struct Layout {{
{fields}
}}

const first = [1]u8{{init: u8(7)}}
const last = [384]u8{{init: u8(21)}}

fn endpoints(values [384]u8) int {{
    return int(values[0]) + int(values[383])
}}

fn main() {{
    assert int(sizeof(Layout)) == 384 * 385 / 2
    assert first[0] == 7 && endpoints(last) == 42
    assert last[382..].len == 2 && last[382..][1] == 21
}}
"""
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "array_types.v"
        path.write_text(source)
        exe = Path(tmp) / "array-types"
        run(CFABRIC, path)
        run(CFABRIC, "-o", exe, path)
        run(exe)


def test_large_record_fields():
    fields = "\n".join(f"    field_{i} int = {i}" for i in range(300))
    positional = ", ".join(str(i + 1) for i in range(300))
    source = f"""
struct Wide {{
mut:
{fields}
}}

struct Wrapper {{
    child Wide
{fields}
}}

const table = [Wrapper{{child: Wide{{{positional}}}, field_299: 700}}]

fn main() {{
    original := Wrapper{{child: Wide{{field_299: 400}}, field_299: 500}}
    mut child := original.child
    child.field_299 = 600
    assert child.field_299 == 600 && original.child.field_299 == 400
    assert original.field_299 == 500 && original.child.field_255 == 255
    assert table[0].field_299 == 700 && table[0].child.field_299 == 300
}}
"""
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "wide.v"
        path.write_text(source)
        exe = Path(tmp) / "wide"
        run(CFABRIC, path)
        run(CFABRIC, "-o", exe, path)
        run(exe)


def test_native_batches():
    checks = "\n    assert value == 7" * 28
    functions = "\n".join(
        f"fn check_{i}(value int) int {{{checks}\n    return echo_value(value)\n}}"
        for i in range(260)
    )
    calls = "\n".join(f"    assert check_{i}(7) == 7" for i in range(260))
    with tempfile.TemporaryDirectory() as tmp:
        path, exe = Path(tmp) / "batches.v", Path(tmp) / "batches"
        path.write_text(
            '#include <stdio.h>\n#include <stdlib.h>\nfn C.abs(int) int\nfn C.fileno(&C.FILE) int\n'
            "fn echo_value(value int) int {\n"
            "    assert C.fileno(C.stdin) == 0 && C.fileno(C.stdout) == 1 && C.fileno(C.stderr) == 2\n"
            "    assert C.fileno(&C.FILE(voidptr(C.stdin))) == 0\n"
            "    assert C.abs(value > 0) == 1 && C.abs(value < 0) == 0\n"
            f"    return C.abs(value)\n}}\n{functions}\n"
            f"fn main() {{\n{calls}\n    println(7)\n}}\n"
        )
        assert run(CFABRIC, path).stdout == "7\n"
        run(CFABRIC, "-o", exe, path)
        assert run(exe).stdout == "7\n"


def test_constant_initialization():
    source = """
const saved = capture()
const copy = saved
const dependency = prepare()
const chunk = (128 * (1024 + 1)) - (1 << 7)
const words = [['desktop', 'help'], []string{}, ['version']]
const magic = u32(0xf000)
const missing = $if freestanding || syscalls { 2 } $else $if windows { 2 } $else { int(C.ENOENT) }
const seconds_per_hour = 60 * seconds_per_minute
const hour = seconds_per_hour
const seconds_per_minute = 60
const seconds_per_day = 24 * hour
const time_units = [[seconds_per_minute, seconds_per_hour]!, [seconds_per_day, 1]!]!
const comma_free_units = [
    seconds_per_minute
    /* A comment between elements. */
    seconds_per_hour
]!
const negative_hour = i64(-seconds_per_hour)
const selected = $if native { seconds_per_hour } $else { 0 }
const reciprocal_2_23rd = 1.0 / f64(u32(1) << 23)
const reciprocal_2_52nd = 1.0 / f64(u64(1) << 52)
const half = 1.0 / 2.0
const rounded = f32(16777216) + half * 2.0
const widened = f32(16777216) + f64(1.0)

fn prepare() int {
    print('prepare ')
    return 40
}

fn capture() int {
    print('capture ')
    return dependency + 2
}

fn init() {
    print('init ')
}

fn main() {
    assert copy == 42 && saved == 42 && dependency == 40 && chunk == 131072
    assert words[0][1] == 'help' && words[1].len == 0 && words[2][0] == 'version'
    assert int(magic) == 61440
    assert missing == 2 && C.O_RDONLY == 0
    assert (C.LOCK_EX | C.LOCK_NB) != C.LOCK_SH && C.LOCK_UN != C.LOCK_EX
    assert time_units[0][0] == 60 && time_units[0][1] == 3600 && time_units[1][0] == 86400
    assert comma_free_units[0] == 60 && comma_free_units[1] == 3600
    local_units := [
        [1, 2]!,
        [3
         4]!
    ]!
    assert local_units[0][1] == 2 && local_units[1][0] == 3
    assert negative_hour == i64(-3600) && selected == 3600
    assert reciprocal_2_23rd * f64(u32(1) << 23) == 1.0
    assert reciprocal_2_52nd * f64(u64(1) << 52) == 1.0
    assert f64(u64(1) << 63) == 9223372036854775808.0
    assert rounded == f32(16777216) && widened == f64(16777217)
    println(saved)
}
"""
    expected = "prepare capture init 42\n"
    assert run(CFABRIC, "--lang=v", "-e", source).stdout == expected
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "constants.v"
        exe = Path(tmp) / "constants"
        path.write_text(source)
        run(CFABRIC, "-o", exe, path)
        assert run(exe).stdout == expected
        run(CFABRIC, "-o", exe, EXAMPLES / "runtime_collection_constants_test.v")
        run(exe)

    failed = run(
        CFABRIC, "--lang=v", "-e",
        "const start = make()\nfn make() int { return start }\nfn main() {}",
        check=False,
    )
    assert failed.returncode == 1 and "circular constant initialization" in failed.stderr, failed
    failed = run(
        CFABRIC, "--lang=v", "-e",
        "const start = next + 1\nconst next = start\nfn main() {}",
        check=False,
    )
    assert failed.returncode == 1 and "circular reference in constant 'start'" in failed.stderr, failed
    failed = run(CFABRIC, "--lang=v", "-e", "const invalid = 1.0 / 0.0\nfn main() {}", check=False)
    assert failed.returncode == 1 and "division by zero in constant expression" in failed.stderr, failed


def test_program_arguments():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        main = root / "main.v"
        main.write_text("""
import launch
fn main() {
    assert arguments().len == 3
    flags := launch.args[1..]
    assert flags.len == 2 && flags[0] == 'hello there'
    assert flags[1] == ''
    println(flags[0])
}
""")
        mod = root / "launch"
        mod.mkdir()
        (mod / "args.v").write_text("module launch\n@[markused]\npub const args = arguments()\n")
        argv = ("hello there", "")
        assert run(CFABRIC, main, *argv).stdout == "hello there\n"
        exe = root / "app"
        run(CFABRIC, "-o", exe, main)
        assert run(exe, *argv).stdout == "hello there\n"

    marked = run(CFABRIC, "--netlist", "--lang=v", "-e", """
const borrowed = arguments()
@[markused]
const args = borrowed
fn main() {}
""")
    assert "GLOB_ADDR" in marked.stderr, marked


def test_instrumentation_attributes():
    source = """
@[no_profile; no_trace]
fn quiet(value int) int {
    if value > 0 { return value + 1 }
    return 0
}

@[noinline]
fn counted(value int) int {
    return quiet(value)
}

fn main() {
    assert counted(41) == 42
}
"""
    run(CFABRIC, "--lang=v", "-e", source)
    if platform.machine() not in ("arm64", "aarch64"):
        return
    with tempfile.TemporaryDirectory() as tmp:
        profile = Path(tmp) / "v.cfprof"
        run(CFABRIC, f"--profile-gen={profile}", "--lang=v", "-e", source)
        counters = profile.read_text()
        assert "CORE counted 1\n" in counters, counters
        assert " quiet " not in counters, counters


def test_conditional_functions():
    source = """
struct Receiver {
    value int
}

@[if hooks ?]
fn hook(value int) { println(value) }

@[if hooks ?]
fn (r Receiver) hook(value int) { println(r.value + value) }

fn receiver() Receiver {
    println('receiver')
    return Receiver{20}
}

fn argument() int {
    println('argument')
    return 2
}

fn main() {
    hook(argument())
    receiver().hook(argument())
    callback := hook
    callback(9)
    println('done')
}
"""
    assert run(CFABRIC, "--lang=v", "-e", source).stdout == "done\n"
    enabled = run(CFABRIC, "-Dhooks", "--lang=v", "-e", source)
    assert enabled.stdout == "argument\n2\nreceiver\nargument\n22\n9\ndone\n"
    failed = run(CFABRIC, "--lang=v", "-e",
                 "@[if hooks ?]\nfn hook(value int) {}\nfn main() { hook('x') }",
                 check=False)
    assert failed.returncode and "expected int, got string" in failed.stderr, failed


def test_noreturn_functions():
    source = """
struct ExitStatus {
    code int
}

@[noreturn]
fn C._Exit(int)

@[noreturn]
fn (status ExitStatus) stop() {
    C._Exit(status.code)
}

@[noreturn]
fn stop_forever() {
    for {}
}

fn fail() !int {
    return error('unavailable')
}

fn recoverable(ok bool) int {
    return if ok {
        42
    } else {
        fail() or { ExitStatus{23}.stop() }
    }
}

fn required_result() int {
    status := ExitStatus{23}
    status.stop()
}

fn main() {
    assert recoverable(true) == 42
    required_result()
}
"""
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        result = run(CFABRIC, "--lang=v", "-e", source, check=False, env=env)
        assert result.returncode == 23 and result.stderr == "", result
        branch = source.replace("    required_result()\n", "    recoverable(false)\n")
        result = run(CFABRIC, "--lang=v", "-e", branch, check=False, env=env)
        assert result.returncode == 23 and result.stderr == "", result

    for body, diagnostic in (
        ("if flag { exit(1) }", "can reach the end"),
        ("for { break }", "can reach the end"),
        ("return", "functions cannot return"),
    ):
        invalid = f"@[noreturn]\nfn stop(flag bool) {{ {body} }}\nfn main() {{}}"
        result = run(CFABRIC, "--lang=v", "-e", invalid, check=False)
        assert result.returncode and diagnostic in result.stderr, result


def test_source_linker_inputs():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        main = root / "main.v"
        (root / "c helper.c").write_text("int answer(void) { return ANSWER; }\n")
        main.write_text("""
#flag windows @VMODROOT/missing.o
#flag -DANSWER=42
#flag "@VMODROOT/c helper.o"
fn C.answer() int

fn main() {
    assert arguments()[1] == 'argument'
    println(C.answer())
    exit(7)
}
""")
        exe = root / "app"
        direct = run(CFABRIC, main, "argument", check=False)
        assert direct.returncode == 7 and direct.stdout == "42\n", direct
        run(CFABRIC, "-o", exe, main)
        hosted = run(exe, "argument", check=False)
        assert hosted.returncode == 7 and hosted.stdout == "42\n", hosted

        headers = root / "include dir"
        headers.mkdir()
        (headers / "dep.h").write_text("int source_dep(void);\n")
        dep = root / "dep.c"
        dep.write_text("int source_dep(void) { return 38; }\n")
        obj = root / "dep.o"
        library = root / "libcfabric_v_flag_probe.a"
        run("cc", "-fPIC", "-c", "-o", obj, dep)
        run("ar", "rcs", library, obj)
        binding = """
#flag -I "@DIR/include dir" -DDELTA=4
#flag -L@DIR -l cfabric_v_flag_probe
#include "dep.h"
#define CF_ANSWER() (source_dep() + DELTA)
fn C.CF_ANSWER() int

@[export: 'cf_flag_answer']
fn answer() int { return C.CF_ANSWER() }
"""
        main.write_text(binding + "\nfn main() { assert answer() == 42 }\n")
        run(CFABRIC, main)
        run(CFABRIC, "-o", exe, main)
        run(exe)

        main.write_text(binding)
        shared = root / ("libflag_probe.dylib" if sys.platform == "darwin" else "libflag_probe.so")
        run(CFABRIC, "-shared", "-o", shared, main)
        consumer = root / "client.c"
        consumer.write_text("int cf_flag_answer(void);\nint main(void) { return cf_flag_answer() != 42; }\n")
        run("cc", "-o", exe, consumer, shared)
        run(exe)

        (root / "cfabric_v_flag_probe.pc").write_text("""
Name: CFabric V flag probe
Description: private library and compile flags
Version: 2.0
Cflags: -I"${pcfiledir}/include dir" -DDELTA=4
Libs: -L"${pcfiledir}"
Libs.private: -lcfabric_v_flag_probe
""")
        packages = """
$if $pkgconfig('cfabric_v_flag_probe >= 3.0') {
    #include "@DIR/missing.h"
} $else $if $pkgconfig('cfabric_v_flag_probe') {
    #pkgconfig --cflags cfabric_v_flag_probe
    #pkgconfig --static --libs cfabric_v_flag_probe
} $else {
    #include "@DIR/missing.h"
}
#pkgconfig cfabric_v_missing_package
"""
        pkg_binding = packages + binding[binding.index('#include'):]
        env = {**os.environ, "PKG_CONFIG_PATH": str(root), "PKG_CONFIG_LIBDIR": str(root)}
        main.write_text(pkg_binding + "\nfn main() { assert answer() == 42 }\n")
        run(CFABRIC, main, env=env)
        main.write_text(pkg_binding)
        run(CFABRIC, "-shared", "-o", shared, main, env=env)
        run("cc", "-o", exe, consumer, shared)
        run(exe)


def test_global_array_storage():
    source = """
@[has_globals]
module main

fn C.memset(dest voidptr, value int, length usize) voidptr
__global buffer = [16]u64{}

fn buffer_ptr() voidptr {
    return unsafe { voidptr(&buffer[0]) }
}

fn main() {
    assert buffer.len == 16 && buffer[0] == 0
    length := buffer.len / 2
    C.memset(buffer_ptr(), 1, length)
    assert int(buffer[0]) == 0x01010101 && buffer[1] == 0
    assert buffer[1..3].len == 2
}
"""
    run(CFABRIC, "--lang=v", "-e", source)
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        path, exe = root / "globals.v", root / "globals"
        path.write_text(source)
        run(CFABRIC, "-o", exe, path)
        run(exe)

    dynamic = EXAMPLES / "global_arrays_test.v"
    for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
        run(CFABRIC, dynamic, env=env)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "global-arrays"
        run(CFABRIC, "-o", exe, dynamic)
        run(exe)


def test_scalar_global_storage():
    source = """
@[has_globals]
module main

fn C.pthread_self() voidptr

const anchor = make_anchor()
__global (
    count i64 = 40
    ready bool
    thread_id = current_thread()
)

fn make_anchor() int { return 1 }
fn current_thread() u64 { return u64(C.pthread_self()) }
fn init() {
    assert thread_id == current_thread()
    count += anchor
    ready = true
}

fn main() {
    assert ready && count == 41
    count++
    assert count == 42
    println(count)
}
"""
    assert run(CFABRIC, "--lang=v", "-e", source).stdout == "42\n"
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        path, exe = root / "globals.v", root / "globals"
        path.write_text(source)
        run(CFABRIC, "-o", exe, path)
        assert run(exe).stdout == "42\n"


def test_c_imports():
    source = """
fn C.strlen(text &char) uint
@[trusted]
fn C.strcmp(&char, &char) int
fn C.getenv(&char) &char

fn main() {
    assert C.strlen(c'hello') == 5
    assert C.strcmp(c'hello', c'hello') == 0
    assert C.getenv(c'CFABRIC_V_MISSING_ENV_FOR_TEST') == unsafe { nil }
}
"""
    env = os.environ.copy()
    env.pop("CFABRIC_V_MISSING_ENV_FOR_TEST", None)
    run(CFABRIC, "--lang=v", "-e", source, env=env)
    variadic = r"""
fn C.printf(&char, ...voidptr) int
fn main() {
    C.printf(c'%s %d %.1f\n', c'V', u8(7), f32(1.5))
}
"""
    assert run(CFABRIC, "--lang=v", "-e", variadic).stdout == "V 7 1.5\n"
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        provider = root / "typed.c"
        provider.write_text(
            "#include <stdint.h>\n"
            "static unsigned short word = 42;\n"
            "unsigned short *borrow_word(void) { return &word; }\n"
            "int read_word(unsigned short *value) { return *value; }\n"
            "typedef struct { int value; } Box;\n"
            "Box *borrow_box(void) { static Box box = {42}; return &box; }\n"
            "int read_box(Box *value) { return value->value; }\n"
            "int64_t wide_delta(int64_t value) { return value + 25; }\n"
            "int sum11(int a, int b, int c, int d, int e, int f, int g, int h, int i, int j, int k) {\n"
            "    return a + 2*b + 3*c + 4*d + 5*e + 6*f + 7*g + 8*h + 9*i + 10*j + 11*k;\n"
            "}\n"
        )
        (root / "typed.h").write_text("#define sum11(...) (-1)\n#define header_only(x) ((x) + 1)\n")
        main = root / "typed.v"
        main.write_text("""
fn C.borrow_word() &u16
fn C.read_word(value &u16) int
@[typedef]
struct C.Box {}
fn C.borrow_box() &C.Box
fn C.read_box(value &C.Box) int
type C.WideWord = i64
type C.WideDelta = C.WideWord
fn C.wide_delta(C.WideDelta) C.WideWord

#include "@DIR/typed.h"
fn C.sum11(int, int, int, int, int, int, int, int, int, int, int) int
@[c_extern]
fn C.sum11(int, int, int, int, int, int, int, int, int, int, int) int
fn C.header_only(int) int

const big_negative = i64(-9_000_000_000)

fn main() {
    assert C.read_word(C.borrow_word()) == 42
    assert C.read_box(C.borrow_box()) == 42
    wide := C.wide_delta(C.WideWord(big_negative))
    assert wide == i64(-8_999_999_975)
    assert wide < -1 && wide - 25 == big_negative
    assert -wide == i64(8_999_999_975)
    assert i64(-9_223_372_036_854_775_808) >> 62 == -2
    assert int(C.wide_delta(17)) == 42
    assert C.sum11(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11) == 506
    assert C.header_only(41) == 42
}
""")
        obj, exe = root / "typed.o", root / "typed"
        run("cc", "-c", "-o", obj, provider)
        run(CFABRIC, "-o", exe, main, obj)
        run(exe)
        main.write_text(variadic)
        run(CFABRIC, "-o", exe, main)
        assert run(exe).stdout == "V 7 1.5\n"

    failed = run(
        CFABRIC, "--lang=v", "-e",
        "fn C.read_word(&u16) int\nfn main() { assert C.read_word(c'x') == 0 }",
        check=False,
    )
    assert failed.returncode and "expected &u16, got &char" in failed.stderr, failed
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "imports.v"
        path.write_text(source)
        exe = Path(tmp) / "imports"
        run(CFABRIC, "-o", exe, path)
        run(exe, env=env)
    failed = run(
        CFABRIC, "--lang=v", "-e",
        "fn C.strlen(&char) usize\nfn C.strlen(&char) int\nfn main() {}\n",
        check=False,
    )
    assert failed.returncode and "conflicting C ABI signatures for 'strlen'" in failed.stderr, failed
    pages = run(CFABRIC, "--lang=v", "-e", """
fn C.sysconf(i32) i64
fn main() {
    size := C.sysconf(C._SC_PAGESIZE)
    assert size > 0 && (size & (size - 1)) == 0
    assert int(size) > 0
}
""")
    assert pages.stdout == ""


def test_c_headers():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        bindings = root / "binding.c.v"
        bindings.write_text("""
module main

$if windows {
    #insert "@DIR/missing.h"
} $else {
    #include <stdint.h>
    #include <sys/socket.h>
    #include windows <missing-windows-header.h>
    #include macos "@DIR/poll helper.h"
    #include linux "@DIR/poll helper.h"
    $if !macos && !linux {
        #include "@DIR/poll helper.h"
    }
    #insert "@DIR/pointer delta.h"
    fn C.header_delta(i16) i16
    fn C.header_mode(u16) u16
    fn C.header_wide(C.ptrdiff_t) C.ptrdiff_t
    fn C.header_socket() int
    @[markused]
    fn C.header_ticks() u64
    pub const C.HEADER_DELTA i16
    pub const C.HEADER_OFFSET C.ptrdiff_t
}

enum SocketKind {
    datagram = C.SOCK_DGRAM
    stream = C.SOCK_STREAM
}

@[export: 'poll_probe']
fn poll_probe(value i16) i16 {
    return C.header_delta(value)
}

@[export: 'mode_probe']
fn mode_probe(value u16) u16 {
    return C.header_mode(value)
}

@[export: 'wide_probe']
fn wide_probe(value i64) i64 {
    return C.header_wide(value)
}

@[params]
struct HeaderOptions {
    offset i16 = C.HEADER_DELTA
    wide i64 = C.HEADER_OFFSET
}

@[export: 'default_probe']
fn default_probe() i64 {
    options := HeaderOptions{}
    return options.wide + i64(options.offset)
}
""")
        (root / "poll helper.h").write_text("""
enum { HEADER_DELTA = 7 };
static inline int16_t header_delta(int16_t input) { return input - HEADER_DELTA; }
static inline uint16_t header_mode(uint16_t input) { return input | 0x8000; }
static inline uint64_t header_ticks(void) { static uint64_t ticks; return ++ticks; }
static inline int32_t header_socket(void) { return SOCK_DGRAM; }
""")
        (root / "pointer delta.h").write_text(
            "#include <stddef.h>\n"
            "#define HEADER_OFFSET INT64_C(0x100000000)\n"
            "static inline ptrdiff_t header_wide(ptrdiff_t input) { return input - HEADER_OFFSET; }"
        )
        (root / "macros.c.v").write_text(r"""
module main

#define INCREMENT(value) \
    ((value) + 1)

fn C.INCREMENT(input int) int

fn macro_probe(value int) int {
    return C.INCREMENT(value)
}
""")
        main = root / "main.v"
        main.write_text("""
module main

const initial_tick = C.header_ticks()

fn main() {
    assert C.header_ticks() == u64(2) && initial_tick == u64(1)
    assert C.header_ticks() == u64(3) && initial_tick == u64(1)
    assert poll_probe(i16(-11)) == -18
    assert mode_probe(u16(511)) == 33279
    assert mode_probe(u16(u32(0x10200))) == 33280
    assert u16(-1) == 65535
    assert wide_probe(1) == i64(-4_294_967_295)
    assert poll_probe(C.HEADER_DELTA) == 0
    assert wide_probe(C.HEADER_OFFSET) == 0
    assert macro_probe(41) == 42
    assert int(SocketKind.datagram) == C.header_socket()
    assert default_probe() == i64(4_294_967_303)
    assert HeaderOptions{offset: i16(2)}.offset == 2
    println(poll_probe(i16(9)))
}
""")
        assert run(CFABRIC, root).stdout == "2\n"
        exe = root / "app"
        run(CFABRIC, "-o", exe, root)
        assert run(exe).stdout == "2\n"

        obj = root / "bindings.o"
        archive = root / "libbindings.a"
        shared = root / ("libbindings.dylib" if sys.platform == "darwin" else "libbindings.so")
        run(CFABRIC, "-c", "-o", obj, bindings)
        run("ar", "rcs", archive, obj)
        run(CFABRIC, "-shared", "-o", shared, bindings)
        client = root / "client.c"
        client.write_text("""
#include <stdint.h>

int16_t poll_probe(int16_t input);
uint16_t mode_probe(uint16_t input);
int64_t wide_probe(int64_t input);
int64_t default_probe(void);

int main(void) {
    return poll_probe(-11) != -18 || poll_probe(9) != 2 || mode_probe(511) != 33279 ||
        wide_probe(1) != -INT64_C(4294967295) || default_probe() != INT64_C(4294967303);
}
""")
        for library in (archive, shared):
            run("cc", "-o", exe, client, library)
            run(exe)


def test_c_global_initializers():
    if sys.platform == "win32":
        return
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "config.h").write_text("""
struct Config { int value; };
#define CONFIG_INITIALIZER {41}
static inline int step_config(struct Config *config) { return ++config->value; }
""")
        source = root / "globals.c.v"
        source.write_text("""
@[has_globals]
module main

#flag -lpthread
@[typedef]
struct C.pthread_mutex_t {}
@[cinit]
__global mutex C.pthread_mutex_t = C.PTHREAD_MUTEX_INITIALIZER
fn C.pthread_mutex_lock(&C.pthread_mutex_t) int
fn C.pthread_mutex_unlock(&C.pthread_mutex_t) int

#include "@DIR/config.h"
struct C.Config {}
@[cinit]
__global config C.Config = C.CONFIG_INITIALIZER
fn C.step_config(&C.Config) int

fn main() {
    assert C.pthread_mutex_lock(&mutex) == 0
    assert C.step_config(&config) == 42
    assert C.step_config(&config) == 43
    assert C.pthread_mutex_unlock(&mutex) == 0
}
""")
        run(CFABRIC, source)
        exe = root / "cinit"
        run(CFABRIC, "-o", exe, source)
        run(exe)


def test_c_record_storage():
    if sys.platform == "win32":
        return
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "layout.h").write_text("""
#include <pthread.h>
#include <stdint.h>
#include <stdatomic.h>
struct Embedded { uint8_t prefix; pthread_mutex_t mutex; uint32_t tail; atomic_uintptr_t flag; };
struct SignedFields { int64_t wide; int32_t narrow; };
#define CF_NATIVE_NEGATIVE (-9000000000LL)
enum ProbeValues { CF_NATIVE_ANSWER = 42 };
static int32_t read_narrow(const void *value) {
    return ((const struct SignedFields *)value)->narrow;
}
static int correct_layout(void *address, pthread_mutex_t *mutex, size_t size) {
    struct Embedded *value = address;
    return &value->mutex == mutex && size == sizeof(*value) && value->prefix == 7 && value->tail == 42;
}
static uintptr_t update_flag(atomic_uintptr_t *flag) {
    atomic_init(flag, 41);
    return atomic_fetch_add(flag, 1) + 1;
}
""")
        source = root / "layout.c.v"
        source.write_text("""
#flag -lpthread
#include "@DIR/layout.h"
@[typedef]
pub struct C.pthread_mutex_t {}
@[typedef]
pub struct C.atomic_uintptr_t {}
fn C.correct_layout(voidptr, &C.pthread_mutex_t, usize) int
fn C.update_flag(&C.atomic_uintptr_t) usize
fn C.pthread_mutex_init(&C.pthread_mutex_t, voidptr) int
fn C.pthread_mutex_lock(&C.pthread_mutex_t) int
fn C.pthread_mutex_unlock(&C.pthread_mutex_t) int
fn C.pthread_mutex_destroy(&C.pthread_mutex_t) int
fn C.read_narrow(voidptr) int

struct C.SignedFields {
    wide i64
    narrow i32
}
struct NativeFields {
    wide i64
    narrow i32
}
const native_answer = C.CF_NATIVE_ANSWER

struct Embedded {
    prefix u8 = 7
    mutex C.pthread_mutex_t
    tail u32 = 42
    flag C.atomic_uintptr_t
}

fn main() {
    value := Embedded{}
    signed := C.SignedFields{wide: u64(42), narrow: u64(17)}
    assert signed.wide == i64(42) && signed.narrow == 17
    assert C.read_narrow(voidptr(&signed)) == 17
    native := NativeFields{wide: i64(42), narrow: 23}
    assert C.read_narrow(voidptr(&native)) == 23
    assert native_answer == 42 && C.CF_NATIVE_NEGATIVE == i64(-9000000000)
    unsafe {
        mutex := &value.mutex
        assert C.correct_layout(&value, mutex, usize(sizeof(Embedded))) == 1
        assert C.pthread_mutex_init(mutex, nil) == 0
        assert C.pthread_mutex_lock(mutex) == 0
        assert C.pthread_mutex_unlock(mutex) == 0
        assert C.pthread_mutex_destroy(mutex) == 0
        assert C.update_flag(&value.flag) == usize(42)
    }
}
""")
        run(CFABRIC, source)
        exe = root / "layout"
        run(CFABRIC, "-o", exe, source)
        run(exe)

        (root / "layout_probe.h").write_text("""
#pragma once
#include <stdint.h>
typedef struct { uint64_t hidden; uint32_t count; } CFTestRecord;
static CFTestRecord *touch_record(CFTestRecord *record) {
    if (record->hidden != 0) return 0;
    record->count = 431;
    return record;
}
""")
        opaque = root / "opaque"
        opaque.mkdir()
        (opaque / "opaque.c.v").write_text("""
module opaque
#include "@DIR/../layout_probe.h"
@[typedef]
pub struct C.CFTestRecord {}
pub fn record_size() int {
    return sizeof(C.CFTestRecord)
}
""")
        probe = root / "probe.c.v"
        probe.write_text("""
import opaque

#include "@DIR/layout_probe.h"
@[typedef]
struct C.CFTestRecord {
    count u32
}
fn C.touch_record(&C.CFTestRecord) &C.CFTestRecord
struct Envelope {
    payload C.CFTestRecord
}
fn main() {
    mut envelope := Envelope{}
    assert sizeof(C.CFTestRecord) == 16 && opaque.record_size() == 16
    address := unsafe { C.touch_record(&envelope.payload) }
    assert address != unsafe { nil }
    assert address.count == 431 && envelope.payload.count == 431
}
""")
        run(CFABRIC, probe)

        for fixture in ("poll_records.c.v", "clock_records.c.v"):
            source = EXAMPLES / fixture
            run(CFABRIC, source)
            exe = root / source.stem
            run(CFABRIC, "-o", exe, source)
            run(exe)


def test_channel_handoff():
    if sys.platform == "win32":
        return
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "handoff.h").write_text("""
#include <pthread.h>
#include <stdlib.h>
static pthread_t worker;
static void (*receive)(void);
static void *run_reader(void *arg) { (void)arg; receive(); return 0; }
static void start_reader(void (*callback)(void)) {
    receive = callback;
    if (pthread_create(&worker, 0, run_reader, 0)) abort();
}
static void join_reader(void) { if (pthread_join(worker, 0)) abort(); }
""")
        source = root / "handoff.c.v"
        source.write_text("""
#include "@DIR/handoff.h"
fn C.start_reader(fn())
fn C.join_reader()
__global handoff = ?chan int(none)
__global received int
fn reader() {
    queue := handoff or { panic('missing channel') }
    buffer := chan int{cap: 1}
    item := <-queue
    buffer <- item
    received = <-buffer
}
fn main() {
    queue := chan int{}
    handoff = queue
    C.start_reader(reader)
    buffer := chan int{cap: 1}
    buffer <- 42
    item := <-buffer
    queue <- item
    C.join_reader()
    assert received == 42 && queue.len == 0
}
""")
        exe = root / "handoff"
        for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
            run(CFABRIC, "-o", exe, source, env=env)
            run(exe)


def test_c_callbacks():
    failed = run(CFABRIC, "--lang=v", "-e", """
fn C.atexit(handler fn ()) int

fn main() {
    value := 42
    callback := fn [value] () { println(value) }
    C.atexit(callback)
}
""", check=False)
    assert failed.returncode == 1 and "cannot cross the C callback ABI" in failed.stderr, failed
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        bindings = root / "bindings.c.v"
        bindings.write_text("""
module main

fn C.invoke_event(EventHandler, i32) i32
fn C.capture_signal(i32)
fn C.caught_signal() i32
fn C.signal_number() i32
fn C.raise(i32) i32

#include "@DIR/callbacks.h"
#define SET_HANDLER(sig, handler) signal((sig), (void (*)(int))(handler))

fn C.SET_HANDLER(sig i32, handler SignalHandler) voidptr
fn C.blend(Blend) f64
fn C.get_blend() Blend
fn C.default_blend(f32, i32) f64
fn C.transform(fn (&u8) &u8) u8
fn C.call_count(fn (uint) i32) i32
fn C.count_native(uint) i32
""")
        (root / "callbacks.h").write_text("""
#include <stddef.h>
typedef double (*Blend)(float, int32_t);
typedef int32_t (*CountCallback)(size_t);
static inline int32_t call_count(CountCallback callback) { return callback(42); }
static inline int32_t count_native(size_t count) { return (int32_t)count; }
static inline double blend(Blend callback) { return callback(1.25f, 40); }
static inline double default_blend(float a, int32_t b) { return a + b; }
static inline Blend get_blend(void) { return default_blend; }
static inline uint8_t transform(uint8_t *(*callback)(uint8_t *)) {
    uint8_t data[] = {7, 42};
    return *callback(data);
}
""")
        (root / "main.v").write_text("""
module main

enum Event { ready = 7 }
type EventHandler = fn (Event) i32
type SignalHandler = fn (Event)
type Blend = fn (f32, i32) f64

fn handle(event Event) i32 { return int(event) * 6 }
fn trap(event Event) { C.capture_signal(int(event)) }

fn main() {
    assert C.invoke_event(handle, 7) == 42
    assert C.blend(fn (gain f32, value i32) f64 { return f64(gain) + value }) == 41.25
    from_c := C.get_blend()
    assert from_c(f32(0.5), 4) == 4.5
    assert C.blend(C.default_blend) == 41.25
    direct := C.default_blend
    assert direct(f32(0.5), 4) == 4.5
    pointer_callback := fn (bytes &u8) &u8 { return unsafe { bytes + 1 } }
    assert C.transform(pointer_callback) == 42
    assert C.call_count(C.count_native) == 42

    number := C.signal_number()
    previous := SignalHandler(C.SET_HANDLER(number, trap))
    assert C.raise(number) == 0
    assert C.caught_signal() == number
    C.SET_HANDLER(number, previous)
}
""")
        provider = root / "callbacks.c"
        provider.write_text("""
#include <signal.h>
#include <stdint.h>

static volatile sig_atomic_t caught;
int32_t invoke_event(int32_t (*handler)(int32_t), int32_t event) { return handler(event); }
void capture_signal(int32_t value) { caught = value; }
int32_t caught_signal(void) { return caught; }
int32_t signal_number(void) { return SIGUSR1; }
""")
        obj, exe = root / "callbacks.o", root / "app"
        run("cc", "-c", "-o", obj, provider)
        run(CFABRIC, "-o", exe, root, obj)
        run(exe)

    failed = run(CFABRIC, "--lang=v", "-e", """
struct Record { field int }
type Invalid = fn (Record)
fn C.invalid(Invalid)
fn main() {}
""", check=False)
    assert failed.returncode and "unsupported C ABI type" in failed.stderr, failed


def test_c_exports():
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        provider = directory / "api.v"
        provider.write_text("""
module native_api

@[export: 'cf_v_add']
pub fn add(a int, b int) int { return a + b }

@[export: 'cf_v_toggle']
fn toggle(value bool) bool { return !value }

@[export: 'cf_v_affine']
fn affine(gain f32, delta int, base f64) f64 { return base + gain * delta }

@[export: 'cf_v_greeting']
fn greeting() &char { return c'hello from V' }

@[export: 'cf_v_identity']
fn identity(handle voidptr) voidptr { return handle }

@[export: 'cf_v_size']
fn size(value usize) usize { return value }

@[export: 'cf_v_alloc_bytes']
fn alloc_bytes(size int) &u8 {
    unsafe {
        buffer := malloc_noscan(size)
        C.memset(buffer, 42, uint(size))
        if size > 0 {
            assert buffer[0] == 42
            buffer[size - 1] = 7
        }
        return buffer
    }
}
""")
        object_file = directory / "api.o"
        archive = directory / "libvapi.a"
        shared = directory / ("libvapi.dylib" if sys.platform == "darwin" else "libvapi.so")
        run(CFABRIC, "-c", "-o", object_file, provider)
        run("ar", "rcs", archive, object_file)
        run(CFABRIC, "-shared", "-o", shared, provider)

        c_client = directory / "client.c"
        c_client.write_text("""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

int cf_v_add(int a, int b);
bool cf_v_toggle(bool value);
double cf_v_affine(float gain, int delta, double base);
const char *cf_v_greeting(void);
void *cf_v_identity(void *handle);
size_t cf_v_size(size_t value);
unsigned char *cf_v_alloc_bytes(int size);

int main(void) {
    int payload = 42;
    assert(cf_v_add(-8, 50) == 42);
    assert(cf_v_toggle(false) && !cf_v_toggle(true));
    assert(cf_v_affine(1.25f, 4, 0.5) == 5.5);
    assert(strcmp(cf_v_greeting(), "hello from V") == 0);
    assert(cf_v_identity(&payload) == &payload);
    assert(cf_v_size((size_t)1 << 40) == ((size_t)1 << 40));
    unsigned char *bytes = cf_v_alloc_bytes(8);
    assert(bytes);
    assert(bytes[0] == 42 && bytes[7] == 7);
    free(bytes);
    free(cf_v_alloc_bytes(0));
    return 0;
}
""")
        v_client = directory / "client.v"
        v_client.write_text("""
fn C.cf_v_add(int, int) int
fn C.cf_v_toggle(bool) bool
fn C.cf_v_affine(f32, int, f64) f64
fn C.cf_v_greeting() &char
fn C.cf_v_identity(voidptr) voidptr
fn C.cf_v_size(usize) usize
fn C.strcmp(&char, &char) int

fn main() {
    assert C.cf_v_add(-8, 50) == 42
    assert C.cf_v_toggle(false) && !C.cf_v_toggle(true)
    assert C.cf_v_affine(1.25, 4, 0.5) == 5.5
    assert C.strcmp(C.cf_v_greeting(), c'hello from V') == 0
    assert C.cf_v_identity(unsafe { nil }) == unsafe { nil }
    assert C.cf_v_size(42) == 42
}
""")
        executable = directory / "client"
        for link_args in ([archive], [shared, f"-Wl,-rpath,{directory}"]):
            run("cc", "-o", executable, c_client, *link_args)
            run(executable)
            run(CFABRIC, "-o", executable, v_client, *link_args)
            run(executable)

        rejected = directory / "bad_export.v"
        rejected.write_text("@[export: 'bad']\nfn bad() string { return 'native string' }\n")
        failed = run(CFABRIC, "-c", "-o", object_file, rejected, check=False)
        assert failed.returncode and "unsupported C export result type 'string'" in failed.stderr, failed

    for allocation, diagnostic in (
        ("malloc_noscan(1)", "malloc_noscan requires unsafe"),
        ("unsafe { malloc_noscan(-1) }", "negative allocation size"),
    ):
        failed = run(CFABRIC, "--lang=v", "-e", f"fn main() {{ _ = {allocation} }}", check=False)
        assert failed.returncode and diagnostic in failed.stderr, failed
    run(CFABRIC, "--lang=v", "-e", """
fn main() {
    unsafe {
        buffer := malloc_noscan(1)
        buffer[0] = 65
        free(buffer)
        free(nil)
    }
}
""")
    failed = run(CFABRIC, "--lang=v", "-e", """
fn main() {
    unsafe {
        buffer := malloc_noscan(2)
        buffer[0] = 65
        buffer[1] = 0
        text := buffer.vstring_with_len(1)
        assert text == 'A'
        free(buffer)
    }
}
""", check=False)
    assert failed.returncode and "cannot free a buffer adopted by a V string" in failed.stderr, failed
    for action in ("_ = buffer[0]", "buffer[0] = 1"):
        source = f"fn main() {{ buffer := unsafe {{ malloc_noscan(1) }}\n{action} }}"
        failed = run(CFABRIC, "--lang=v", "-e", source, check=False)
        assert failed.returncode and "indexing a byte pointer requires unsafe" in failed.stderr, failed


def test_v3d(checkout):
    with tempfile.TemporaryDirectory() as tmp:
        project = Path(tmp)
        for name in ("v.mod", "v3d/alias.v", "lib/v3d/vector.v"):
            source = checkout / name
            if not source.is_file():
                raise AssertionError(f"v3d input is missing: {source}")
            path = project / name
            path.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, path)
        app = project / "app"
        app.mkdir()
        (app / "main.v").write_text("""
module main
import v3d

fn main() {
    x := v3d.vec3(1, 0, 0)
    y := v3d.Vec3{y: 1}
    z := x.cross(y)
    assert z.x == 0 && z.y == 0 && z.z == 1
    assert x.dot(y) == 0
    assert (x + y - x).y == 1
    diagonal := v3d.vec3(3, 4, 0)
    assert diagonal.length() == 5
    assert diagonal.normalized().x == f32(0.6)
    println('v3d Vec3 ok')
}
""")
        for env in (None, {**os.environ, "CF_NO_OPT": "1"}):
            assert run(CFABRIC, app, env=env).stdout == "v3d Vec3 ok\n"
        binary = project / "vec3"
        run(CFABRIC, "-o", binary, app)
        assert run(binary).stdout == "v3d Vec3 ok\n"
    print("PASS: v3d Vec3 with its original module alias and vector source")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vroot", type=Path, help="run selected upstream tests from this V checkout")
    parser.add_argument("--v3d", type=Path, help="run the Vec3 probe using this v3d checkout")
    args = parser.parse_args()
    test_examples()
    test_modules()
    test_tender_language_cases()
    test_c_source_overrides()
    test_arch_source_overrides()
    test_reachable_imports()
    test_platform_conditions()
    test_manifest_literal()
    test_results()
    test_manifest_constants()
    test_wide_integer_constants()
    test_vroot()
    test_floats()
    test_records()
    test_sum_types()
    test_interpolation()
    test_process_library_compatibility()
    test_exit_callbacks()
    test_array_sort()
    test_string_search()
    test_array_fields()
    test_variadic_functions()
    test_option_pointers()
    test_wide_calls()
    test_generic_constraints()
    test_comparison_methods()
    test_mutable_maps()
    test_untyped_array_views()
    test_record_table_growth()
    test_array_type_growth()
    test_large_record_fields()
    test_native_batches()
    test_constant_initialization()
    test_program_arguments()
    test_instrumentation_attributes()
    test_conditional_functions()
    test_noreturn_functions()
    test_source_linker_inputs()
    test_global_array_storage()
    test_scalar_global_storage()
    test_c_imports()
    test_c_headers()
    test_c_global_initializers()
    test_c_record_storage()
    test_channel_handoff()
    test_c_callbacks()
    test_c_exports()
    if args.v3d:
        test_v3d(args.v3d)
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
