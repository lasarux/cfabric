#!/usr/bin/env python3
"""Verify the checked CFG fixture, execute its native code and simulate its RTL."""
import argparse
import math
import os
from pathlib import Path
import platform
import re
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time


TESTBENCH = """\
module testbench;
    reg clk = 0;
    reg rst_n = 0;
    reg start = 0;
    reg [63:0] arg = 0;
    wire [63:0] result;
    wire done;
    always #5 clk = ~clk;
    checked_join dut(.clk(clk), .rst_n(rst_n), .start(start),
                     .arg0(arg), .result(result), .done(done));

    task check;
        input [63:0] choice, expected;
        integer cycles;
        begin
            @(negedge clk);
            arg = 64'hfedcba9876543200 | choice;
            start = 1;
            @(posedge clk);
            #1;
            if (done) $fatal(1, "completed before executing");
            @(negedge clk);
            start = 0;
            cycles = 0;
            while (!done && cycles < 8) begin
                @(posedge clk);
                #1;
                cycles = cycles + 1;
            end
            if (!done || result !== expected)
                $fatal(1, "choice %0d produced %0d, expected %0d", choice, result, expected);
            $display("choice %0d took %0d cycles", choice, cycles);
            @(posedge clk);
            #1;
        end
    endtask

    initial begin
        repeat (2) @(negedge clk);
        rst_n = 1;
        check(64'd0, 64'd19);
        check(64'd1, 64'd23);
        $finish;
    end
endmodule
"""

CLEANUP_TESTBENCH = """\
module testbench;
    reg clk = 0;
    reg rst_n = 0;
    reg start = 0;
    reg clear_trace = 0;
    reg [63:0] arg = 0;
    reg [63:0] trace = 0;
    integer writes = 0;
    wire [63:0] result, addr, data;
    wire done, we;
    always #5 clk = ~clk;
    checked_cleanup dut(.clk(clk), .rst_n(rst_n), .start(start),
                        .arg0(arg), .arg1(64'd128), .result(result), .done(done),
                        .mem_addr(addr), .mem_wdata(data), .mem_we(we), .mem_rdata(trace));

    always @(posedge clk) begin
        if (!rst_n || clear_trace) begin
            trace <= 0;
            writes <= 0;
        end else if (we) begin
            if (addr !== 64'd128) $fatal(1, "wrong cleanup trace address");
            trace <= data;
            writes <= writes + 1;
        end
    end

    task check;
        input [63:0] choice, expected;
        input integer count;
        integer cycles;
        begin
            @(negedge clk);
            clear_trace = 1;
            @(negedge clk);
            clear_trace = 0;
            arg = 64'hfedcba9876543200 | choice;
            start = 1;
            @(posedge clk);
            #1;
            if (done) $fatal(1, "completed before cleanup");
            @(negedge clk);
            start = 0;
            cycles = 0;
            while (!done && cycles < 20) begin
                @(posedge clk);
                #1;
                cycles = cycles + 1;
            end
            if (!done || result !== 64'd77 || trace !== expected || writes != count)
                $fatal(1, "choice %0d, result %0d, trace %0d, writes %0d",
                          choice, result, trace, writes);
            $display("choice %0d took %0d cycles", choice, cycles);
            @(posedge clk);
            #1;
            if (writes != count) $fatal(1, "cleanup ran after completion");
        end
    endtask

    initial begin
        repeat (2) @(negedge clk);
        rst_n = 1;
        check(64'd0, 64'd{first}, {count});
        check(64'd1, 64'd{second}, {count});
        check(64'd0, 64'd{first}, {count});
        $finish;
    end
endmodule
"""

DIAGNOSTIC = "checked_join:8:12: read of possibly uninitialized place 'x'\n"
MOVE_DIAGNOSTIC = (
    "checked_join:8:12: read of possibly moved-from place 'x'\n"
    "checked_join:4:13: 'x' moved here\n"
)
C_JOIN = """\
long long checked_join(_Bool choice) {
    long long x;
    if (choice) {
        x = 23;
    } else {
        x = 19;
    }
    return x;
}
"""
C_NESTED = """\
long long checked_scope(_Bool outer, _Bool inner) {
    long long x = 4;
    if (outer) {
        long long x = 6;
        if (inner) return x;
    } else {
        x = 10;
    }
    return x;
}
long long checked_copy(void) {
    long long x = 23;
    long long copy = x;
    return x;
}
"""
NATIVE_TIMER = """\
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <time.h>
extern long long checked_join(_Bool choice);
static long long now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}
int main(void) {
    long long value = 0, start = now();
    for (unsigned i = 0; i < 10000000; i++) value += checked_join(i & 1);
    long long elapsed = now() - start;
    if (value != 210000000) return 1;
    printf("%lld\\n", elapsed);
    return 0;
}
"""


def run(*cmd, env=None, cwd=None, check=True):
    result = subprocess.run(cmd, env=env, cwd=cwd, text=True, capture_output=True, timeout=90)
    if check and result.returncode:
        raise AssertionError(f"{cmd}: exit {result.returncode}\n{result.stdout}{result.stderr}")
    return result


def mode_env(optimized):
    env = dict(os.environ)
    if optimized:
        env.pop("CF_NO_OPT", None)
    else:
        env["CF_NO_OPT"] = "1"
    return env


def hosted_arm64():
    return platform.machine() in ("arm64", "aarch64") and sys.platform in ("darwin", "linux")


def simulate(rtl, bench=TESTBENCH):
    iverilog, vvp = shutil.which("iverilog"), shutil.which("vvp")
    verilator = shutil.which("verilator")
    if not ((iverilog and vvp) or verilator):
        return None
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        (directory / "join.v").write_text(rtl)
        (directory / "testbench.sv").write_text(bench)
        if iverilog and vvp:
            run(iverilog, "-g2012", "-s", "testbench", "-o", "sim", "join.v", "testbench.sv", cwd=tmp)
            return run(vvp, "sim", cwd=tmp).stdout
        run(verilator, "--binary", "--timing", "--top-module", "testbench",
            "join.v", "testbench.sv", cwd=tmp)
        return run(directory / "obj_dir/Vtestbench", cwd=tmp).stdout


def test(binary):
    for optimized in (True, False):
        env = mode_env(optimized)
        mode = "optimized" if optimized else "unoptimized"
        for name, flags, diagnostic in (("initialization", (), DIAGNOSTIC),
                                        ("move", ("--move",), MOVE_DIAGNOSTIC)):
            run(binary, *flags, env=env)
            for target in ((), ("--verilog",)):
                rejected = run(binary, *flags, *target, "--reject", env=env, check=False)
                assert (rejected.returncode, rejected.stdout, rejected.stderr) == (1, "", diagnostic), rejected
            rtl = run(binary, *flags, "--verilog", env=env).stdout
            assert "module checked_join (" in rtl and "UNSUPPORTED" not in rtl, rtl
            result = simulate(rtl)
            if result is None:
                print(f"{name}, {mode}: native, diagnostics and RTL emission passed (no Verilog simulator)")
            else:
                cycles = [line for line in result.splitlines() if line.startswith("choice ")]
                assert cycles == ["choice 0 took 3 cycles", "choice 1 took 3 cycles"], result
                print(f"{name}, {mode}: native and diagnostics passed, both RTL paths took 3 cycles")


def test_cleanup(binary):
    for optimized in (True, False):
        env = mode_env(optimized)
        mode = "optimized" if optimized else "unoptimized"
        for name, flags, first, second, count in (
            ("shared return", (), 21, 22, 1),
            ("direct returns", ("--direct",), 21, 22, 1),
            ("ordered drops", ("--ordered",), 8469, 8469, 2),
        ):
            run(binary, *flags, env=env)
            rtl = run(binary, *flags, "--verilog", env=env).stdout
            bench = CLEANUP_TESTBENCH.format(first=first, second=second, count=count)
            result = simulate(rtl, bench)
            if result is None:
                print(f"{name}, {mode}: native and RTL emission passed (no Verilog simulator)")
            else:
                cycles = [line for line in result.splitlines() if line.startswith("choice ")]
                assert len(cycles) == 3 and cycles[0] == cycles[2], result
                print(f"{name}, {mode}: native and RTL passed ({', '.join(cycles[:2])})")
        run(binary, "--never", env=env)
        assert "mem_we" not in run(binary, "--never", "--verilog", env=env).stdout


def test_source(compiler, disabled):
    flags = (compiler, "--checked")
    if disabled:
        result = run(*flags, "--emit-only", "-e", C_JOIN, check=False)
        assert result.returncode == 1 and "checked C was disabled at build time" in result.stderr, result
        return

    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        source = directory / "join.c"
        rejected_output = directory / "reject.v"
        cc = os.environ.get("CC", "cc")
        for optimization in ("-O2", "-O0"):
            source.write_text(C_JOIN)
            netlist = run(*flags, optimization, "--emit-only", "--netlist", source, env=mode_env(True)).stderr
            assert bool(re.search(r"\bMUX\b", netlist)) == (optimization == "-O2"), netlist
            rtl = run(*flags, optimization, "--verilog", source).stdout
            assert "module checked_join (" in rtl and "UNSUPPORTED" not in rtl, rtl
            result = simulate(rtl)
            if result is not None:
                cycles = [line for line in result.splitlines() if line.startswith("choice ")]
                assert cycles == ["choice 0 took 3 cycles", "choice 1 took 3 cycles"], result

            if hosted_arm64():
                source.write_text(C_JOIN + C_NESTED)
                obj = directory / "join.o"
                harness = directory / "harness.c"
                harness.write_text(
                    "long long checked_join(_Bool);\n"
                    "long long checked_scope(_Bool, _Bool);\n"
                    "long long checked_copy(void);\n"
                    "int main(void) { return checked_join(0) != 19 || checked_join(1) != 23 ||\n"
                    "    checked_scope(1, 1) != 6 || checked_scope(1, 0) != 4 ||\n"
                    "    checked_scope(0, 0) != 10 || checked_copy() != 23; }\n"
                )
                run(*flags, optimization, "-c", "-o", obj, source)
                executable = directory / "native"
                run(cc, harness, obj, "-o", executable)
                run(executable)

            for assignment in ("x = 23;", "x = 19;"):
                source.write_text(C_JOIN.replace(assignment, ";"))
                targets = [(("--emit-only",), None), (("--verilog", "-o", rejected_output), rejected_output)]
                if hosted_arm64():
                    rejected_object = directory / "reject.o"
                    targets.append((("-c", "-o", rejected_object), rejected_object))
                for target, output in targets:
                    if output:
                        output.write_text("existing output\n")
                    result = run(*flags, optimization, *target, source, check=False)
                    assert result.returncode == 1 and not result.stdout, result
                    assert "line 8: read of possibly uninitialized place 'x'" in result.stderr, result
                    if output:
                        assert output.read_text() == "existing output\n"
            run(compiler, optimization, "--emit-only", source)

    for text, diagnostic in (
        ("long long f(void) { for (;;) {} return 0; }", "unsupported statement"),
        ("long long f(void) { long long x = x; return x; }", "uninitialized place 'x'"),
        ("long long f(_Bool p) { if (p) return 1; }", "without returning"),
        ("long long f(void) { return 9223372036854775808LL; }", "integer literal in range"),
    ):
        result = run(*flags, "--emit-only", "-e", text, check=False)
        assert result.returncode == 1 and diagnostic in result.stderr, result
    result = run(*flags, "--lang=vala", "--verilog", "-e", "void main() {}", check=False)
    assert result.returncode == 1 and "only supported by the C frontend" in result.stderr, result
    result = run(*flags, "--wasm", "-e", C_JOIN, check=False)
    assert result.returncode == 1 and "--checked requires" in result.stderr, result
    print("checked C source: native, diagnostics and RTL passed at -O2 and -O0")


def test_source_borrows(compiler):
    source = """\
long long shared(_Bool early, long long x) {
    long long value;
    {
        const long long *p = &x;
        const long long *alias = p;
        if (early) return *alias;
        value = *alias;
    }
    x = 7;
    return value;
}
"""
    invalid = source.replace("value = *alias;", "x = 7; value = *alias;")
    exclusive = """\
long long exclusive(_Bool early, long long x) {
    {
        long long *p = &x;
        *p = 13;
        if (early) return *p;
    }
    return x;
}
"""
    for mode in ("-O0", "-O2"):
        result = run(compiler, "--checked", mode, "--emit-only", "-e", invalid, check=False)
        assert result.returncode == 1 and "access conflicts with an active loan 'x'" in result.stderr, result
        assert "borrow starts at line 4" in result.stderr, result
        for bad, diagnostic in (
            (exclusive.replace("*p = 13;", "x = 7; *p = 13;"), "access conflicts with an active loan 'x'"),
            (exclusive.replace("*p = 13;", "long long *copy = p;"), "cannot copy an exclusive reference"),
            (exclusive.replace("*p = 13;", "const long long *other = &x;"), "access conflicts with an active loan 'x'"),
            (exclusive.replace("long long *p", "const long long *p"), "cannot write through a shared reference"),
        ):
            result = run(compiler, "--checked", mode, "--emit-only", "-e", bad, check=False)
            assert result.returncode == 1 and diagnostic in result.stderr, result
        if hosted_arm64():
            with tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                path, obj, harness = (root / name for name in ("shared.c", "shared.o", "main.c"))
                path.write_text(source + exclusive)
                harness.write_text(
                    "long long shared(_Bool, long long);\n"
                    "long long exclusive(_Bool, long long);\n"
                    "int main(void) { return shared(1, 21) != 21 || shared(0, 42) != 42 ||\n"
                    "    exclusive(1, 0) != 13 || exclusive(0, 0) != 13; }\n"
                )
                run(compiler, "--checked", mode, "-c", "-o", obj, path)
                run(os.environ.get("CC", "cc"), harness, obj, "-o", root / "shared")
                run(root / "shared")


def test_source_last_use(compiler):
    source = """\
long long branch(_Bool read, long long x) {
    const long long *p = &x;
    const long long *alias = p;
    long long value = 0;
    if (read) {
        value = *alias;
    } else {
        x = 42;
        value = x;
    }
    x = 7;
    return value;
}

long long loop(_Bool more, long long x) {
    const long long *p = &x;
    const long long *alias = p;
    long long value = 0;
    while (more) {
        value = *alias;
        more = false;
    }
    x = 8;
    return value;
}

long long fresh(_Bool more, _Bool again, long long x) {
    long long value = 0;
    while (more) {
        const long long *p = &x;
        value = *p;
        x = 9;
        more = again;
        again = false;
    }
    return value;
}
"""
    after_join = source.replace("x = 7;\n    return value;", "x = 7;\n    return *alias;")
    across_loop = source.replace("more = false;", "x = 8; more = false;")
    chunks = source.split("\n\n")
    for mode in ("-O0", "-O2"):
        for bad in (after_join, across_loop):
            # Compile only the mutated function.  Off hosted ARM64 the checked
            # frontend cannot lower references at all, so a *valid* earlier
            # function would abort the translation unit before the verifier
            # ever reaches the function carrying the loan conflict.
            for original, mutated in zip(chunks, bad.split("\n\n")):
                if original == mutated:
                    continue
                rejected = run(compiler, "--checked", mode, "--emit-only", "-e", mutated, check=False)
                assert rejected.returncode == 1 and "access conflicts with an active loan 'x'" in rejected.stderr, rejected
        if not hosted_arm64():
            continue
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path, obj, harness = (root / name for name in ("last_use.c", "last_use.o", "main.c"))
            path.write_text(source)
            harness.write_text(
                "long long branch(_Bool, long long), loop(_Bool, long long), fresh(_Bool, _Bool, long long);\n"
                "int main(void) { return branch(1, 21) != 21 || branch(0, 0) != 42 ||\n"
                "    loop(1, 23) != 23 || loop(0, 23) != 0 ||\n"
                "    fresh(1, 1, 21) != 9 || fresh(1, 0, 21) != 21; }\n"
            )
            run(compiler, "--checked", mode, "-c", "-o", obj, path)
            run(os.environ.get("CC", "cc"), harness, obj, "-o", root / "last_use")
            run(root / "last_use")


def test_source_slices(compiler):
    source = """\
long long checked_buffer(long long count, long long grown, long long index) {
    __checked_slice owner;
    if (__checked_alloc_slice(owner, count)) {
        __checked_mut_view writer = &owner;
        writer[0] = 42;
        if (__checked_resize_slice(owner, grown)) {
            const long long *entry = &owner[index];
            long long value = *entry;
            __checked_release_slice(owner);
            return value;
        } else {
            __checked_view old = &owner;
            return old[index];
        }
    }
    return -1;
}
"""
    invalid = source.replace("writer[0] = 42;", "__checked_release_slice(owner); writer[0] = 42;")
    resize = source.replace("writer[0] = 42;", "if (__checked_resize_slice(owner, grown)) writer[0] = 42;")
    entry_mutation = source.replace("long long value = *entry;",
                                    "__checked_mut_view alias = &owner; alias[0] = 1; long long value = *entry;")
    for mode in ("-O0", "-O2"):
        for bad in (invalid, resize, entry_mutation):
            rejected = run(compiler, "--checked", mode, "--emit-only", "-e", bad, check=False)
            assert rejected.returncode == 1 and "access conflicts with an active loan 'owner'" in rejected.stderr, rejected
        if not hosted_arm64():
            continue
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path, obj, harness = (root / name for name in ("slice.c", "slice.o", "main.c"))
            path.write_text(source)
            harness.write_text(
                "long long checked_buffer(long long, long long, long long);\n"
                "int main(void) { return checked_buffer(2, 4, 0) != 42 ||\n"
                "    checked_buffer(2, 4, 3) != 0 || checked_buffer(2, -1, 0) != 42 ||\n"
                "    checked_buffer(0, 4, 0) != -1; }\n"
            )
            run(compiler, "--checked", mode, "-c", "-o", obj, path)
            run(os.environ.get("CC", "cc"), harness, obj, "-o", root / "slice")
            run(root / "slice")
            harness.write_text(
                "#include <stdlib.h>\n"
                "long long checked_buffer(long long, long long, long long);\n"
                "int main(int argc, char **argv) { (void)argc; return checked_buffer(2, 4, atol(argv[1])); }\n"
            )
            run(os.environ.get("CC", "cc"), harness, obj, "-o", root / "bounds")
            for index in ("-1", "4"):
                assert run(root / "bounds", index, cwd=root, check=False).returncode < 0


def test_source_strong_handles(compiler):
    source = """\
long long checked_ref(long long input, _Bool keep) {
    __checked_ref owner;
    __checked_ref alias;
    __checked_ref moved;
    if (__checked_alloc_ref(owner, input)) {
        alias = __checked_retain(owner);
        __checked_release_ref(owner);
        if (keep) {
            moved = __checked_move_ref(alias);
            const long long *view = &moved;
            long long value = *view;
            __checked_release_ref(moved);
            return value;
        }
    }
    return -1;
}
"""
    invalid = (
        (source.replace("long long value = *view;\n            __checked_release_ref(moved);",
                        "__checked_release_ref(moved);\n            long long value = *view;"),
         "access conflicts with an active loan 'moved'"),
        (source.replace("const long long *view", "long long *view"),
         "a strong handle permits only"),
        (source.replace("__checked_move_ref(alias)", "__checked_retain(owner)"),
         "read of possibly released owner"),
        (source.replace("moved = __checked_move_ref(alias);",
                        "alias = __checked_retain(alias); moved = __checked_move_ref(alias);"),
         "write would replace a possibly live owner"),
    )
    for mode in ("-O0", "-O2"):
        for bad, diagnostic in invalid:
            result = run(compiler, "--checked", mode, "--emit-only", "-e", bad, check=False)
            assert result.returncode == 1 and diagnostic in result.stderr, result
        if not hosted_arm64():
            continue
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path, obj, harness = (root / name for name in ("ref.c", "ref.o", "main.c"))
            path.write_text(source)
            harness.write_text(
                "#include <limits.h>\n"
                "long long checked_ref(long long, _Bool);\n"
                "int main(void) { return checked_ref(LLONG_MIN, 1) != LLONG_MIN ||\n"
                "    checked_ref(42, 0) != -1; }\n"
            )
            run(compiler, "--checked", mode, "-c", "-o", obj, path)
            run(os.environ.get("CC", "cc"), harness, obj, "-o", root / "ref")
            run(root / "ref")


def test_source_threads(compiler):
    child = """\
__checked_worker void fill(__checked_mut_view data, long long count) {
    data[0] = 42;
    data[1] = count;
}
"""
    read_joined = """\
            __checked_join_thread(handle, owner);
            __checked_view result = &owner;
            return result[index];
"""
    source = child + """\
long long checked_thread(long long count, long long index) {
    __checked_slice owner;
    __checked_thread handle;
    if (__checked_alloc_slice(owner, count)) {
        __checked_mut_view writer = &owner;
        writer[0] = 17;
        if (__checked_spawn_thread(handle, owner, fill)) {
""" + read_joined + """\
        } else {
            __checked_view retained = &owner;
            return retained[0];
        }
    }
    return -1;
}

long long checked_rejoin(long long count) {
    __checked_slice owner;
    __checked_slice joined;
    __checked_thread handle;
    if (__checked_alloc_slice(owner, count)) {
        if (__checked_spawn_thread(handle, owner, fill)) {
            __checked_join_thread(handle, joined);
            if (__checked_spawn_thread(handle, joined, fill)) {
                __checked_join_thread(handle, joined);
            }
            __checked_view result = &joined;
            return result[0];
        }
    }
    return -1;
}
"""
    shared = """\
__checked_worker void inspect(__checked_view data, long long count) {
    long long index = data[0];
    long long value = data[index];
}
long long checked_shared_workers(long long count) {
    __checked_slice owner;
    __checked_shared_thread first;
    __checked_shared_thread second;
    if (__checked_alloc_slice(owner, count)) {
        __checked_mut_view before = &owner;
        before[0] = 1;
        if (__checked_spawn_thread(first, owner, inspect)) {
            if (__checked_spawn_thread(second, owner, inspect)) {
                __checked_view reader = &owner;
                long long saved = reader[0];
                __checked_join_thread(first);
                __checked_join_thread(second);
            } else {
                __checked_join_thread(first);
            }
        }
        __checked_mut_view after = &owner;
        after[0] = 42;
        return after[0];
    }
    return -1;
}

long long checked_shared_origin(_Bool use_left) {
    __checked_slice left;
    __checked_slice right;
    __checked_shared_thread choice;
    if (__checked_alloc_slice(left, 2)) {
        if (__checked_alloc_slice(right, 2)) {
            if (use_left) {
                if (__checked_spawn_thread(choice, left, inspect)) {} else return 17;
            } else {
                if (__checked_spawn_thread(choice, right, inspect)) {} else return 17;
            }
            __checked_join_thread(choice);
            __checked_mut_view result = &right;
            result[0] = 42;
            return result[0];
        }
    }
    return -1;
}
"""
    atomic = """\
__checked_worker void publish(__checked_atomic_view data, long long count) {
    data[0] = 42;
    long long value = data[0];
    data[1] = value;
}
long long checked_atomic_workers() {
    __checked_atomic_slice owner;
    __checked_shared_thread handle;
    if (__checked_alloc_slice(owner, 2)) {
        __checked_atomic_view view = &owner;
        if (__checked_spawn_thread(handle, owner, publish)) {
            view[0] = 42;
            __checked_join_thread(handle);
            return view[1];
        } else {
            view[0] = 17;
            return view[0];
        }
    }
    return -1;
}
"""
    join = "__checked_join_thread(handle, owner);"
    for mode in ("-O0", "-O2"):
        for bad, diagnostic in (
            (source.replace(read_joined, "            return 0;\n"), "return with a possibly unjoined thread"),
            (source.replace(join, "long long saved = writer[0]; " + join), "access conflicts with an active loan"),
            (source.replace(join, "__checked_view early = &owner; " + join), "uninitialized place 'owner'"),
            (source.replace(join, join + " " + join), "join requires a live thread handle"),
            (source.replace("__checked_view retained = &owner;", join + " __checked_view retained = &owner;"),
             "join requires a live thread handle"),
            (source.replace("handle, owner, fill", "handle, writer, fill"),
             "spawn requires a thread handle and an owned slice"),
            (source.replace("fill(__checked_mut_view", "fill(__checked_view"),
             "cannot write through a shared reference"),
            (shared.replace("__checked_join_thread(second);", "return 0;"),
             "return with a possibly unjoined thread"),
            (shared.replace("__checked_join_thread(second);",
                            "__checked_mut_view illegal = &owner; __checked_join_thread(second);"),
             "access conflicts with an unjoined shared worker"),
            (shared.replace("__checked_join_thread(second);",
                            "__checked_release_slice(owner); __checked_join_thread(second);"),
             "access conflicts with an unjoined shared worker"),
            (shared.replace("__checked_join_thread(second);",
                            "if (__checked_resize_slice(owner, count)) {} __checked_join_thread(second);"),
             "access conflicts with an unjoined shared worker"),
            (shared.replace("__checked_join_thread(second);",
                            "__checked_join_thread(first); __checked_join_thread(second);"),
             "join requires a live thread handle"),
            (shared.replace("inspect(__checked_view", "inspect(__checked_mut_view"),
             "thread handle and worker must agree on slice access"),
            (shared.replace("long long saved = reader[0];", "long long saved = before[0];"),
             "access conflicts with an active loan"),
            *((shared.replace("__checked_join_thread(choice);",
                              f"__checked_release_slice({owner}); __checked_join_thread(choice);"),
               "access conflicts with an unjoined shared worker") for owner in ("left", "right")),
            (atomic.replace("__checked_atomic_view view", "__checked_mut_view view"),
             "borrow requires a matching local"),
            (atomic.replace("return view[1];", "return 42;").replace("view[0] = 42;",
                            "__checked_release_slice(owner);"),
             "access conflicts with an unjoined shared worker"),
        ):
            rejected = run(compiler, "--arch=arm64", "--checked", mode, "--emit-only", "-e", bad, check=False)
            assert rejected.returncode == 1 and diagnostic in rejected.stderr, rejected
        if not hosted_arm64():
            continue
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path, obj, harness = (root / name for name in ("thread.c", "thread.o", "main.c"))
            path.write_text(source + shared + atomic)
            harness.write_text("""\
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>

static int fail_start, fail_join;
int pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*entry)(void *), void *arg) {
    if (fail_start) return EAGAIN;
    int (*create)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *) =
        dlsym(RTLD_NEXT, "pthread_create");
    return create(thread, attr, entry, arg);
}

int pthread_join(pthread_t thread, void **result) {
    if (fail_join) return EINVAL;
    int (*join)(pthread_t, void **) = dlsym(RTLD_NEXT, "pthread_join");
    return join(thread, result);
}

long long checked_thread(long long, long long);
long long checked_rejoin(long long);
long long checked_shared_workers(long long);
long long checked_shared_origin(_Bool);
long long checked_atomic_workers(void);
int main(int argc, char **argv) {
    (void)argv;
    if (argc > 1) {
        fail_join = 1;
        return checked_thread(2, 0) != 42;
    }
    for (int i = 0; i < 30; i++) {
        if (checked_thread(2, 0) != 42 || checked_thread(2, 1) != 2) return 1;
    }
    if (checked_rejoin(2) != 42 || checked_shared_workers(2) != 42 ||
        checked_shared_origin(0) != 42 || checked_shared_origin(1) != 42 || checked_atomic_workers() != 42) return 1;
    fail_start = 1;
    return checked_thread(2, 0) != 17 || checked_thread(0, 0) != -1 ||
           checked_rejoin(2) != -1 || checked_shared_workers(2) != 42 ||
           checked_shared_origin(0) != 17 || checked_shared_origin(1) != 17 || checked_atomic_workers() != 17;
}
""")
            emitted = run(compiler, "--checked", mode, "--netlist", "-c", "-o", obj, path)
            assert "ATOMIC_LD" in emitted.stderr and "ATOMIC_ST" in emitted.stderr, emitted.stderr
            libs = ["-ldl"] if sys.platform == "linux" else []
            run(os.environ.get("CC", "cc"), harness, obj, "-pthread", *libs, "-o", root / "thread")
            run(root / "thread")
            failed_join = run(root / "thread", "--fail-join", cwd=root, check=False)
            assert failed_join.returncode == -signal.SIGTRAP, failed_join


def measure(binary, move_baseline=None, cleanup_fixture=None):
    if cleanup_fixture:
        cases = (("before, scalar", move_baseline, ("--move-copy",)),
                 ("after, scalar", binary, ("--move-copy",)),
                 ("after, direct cleanup", cleanup_fixture, ("--direct",)),
                 ("after, conditional cleanup", cleanup_fixture, ()))
    elif move_baseline:
        cases = (("before, copy", move_baseline, ("--move-copy",)),
                 ("after, copy", binary, ("--move-copy",)),
                 ("after, move", binary, ("--move",)))
    else:
        cases = (("legacy C", binary, ("--legacy",)), ("checked IR", binary, ()))
    warmups, samples = 5, 25
    for optimized in (True, False):
        env = mode_env(optimized)
        readings = [[] for _ in cases]
        for sample in range(warmups + samples):
            for index in range(len(cases)):
                kind = (sample + index) % len(cases)
                _, executable, flags = cases[kind]
                data = tuple(map(int, run(executable, "--measure", *flags, env=env).stdout.split()))
                if sample >= warmups:
                    readings[kind].append(data)
        print("optimized" if optimized else "unoptimized")
        for (label, _, _), rows in zip(cases, readings):
            compile_ns, exec_ns, emitted, scratch, verify_ns = map(sorted, zip(*rows))
            tail = math.ceil(samples * .95) - 1
            print(f"  {label}: compile {statistics.median(compile_ns) / 1000:.3f} us "
                  f"(p95 {compile_ns[tail] / 1000:.3f}), "
                  f"execute {statistics.median(exec_ns) / 1e6:.3f} ms "
                  f"(p95 {exec_ns[tail] / 1e6:.3f}), "
                  f"{emitted[0]} code bytes, {scratch[0]} caller scratch bytes")
            if verify_ns[-1]:
                print(f"    verifier alone {statistics.median(verify_ns):.1f} ns "
                      f"(p95 {verify_ns[tail]})")


def measure_source(before, after):
    modes = (("before, legacy", (before,)), ("after, legacy", (after,)),
             ("after, checked", (after, "--checked")))
    warmups, samples = 5, 25
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        source, harness, obj = (directory / name for name in ("join.c", "timer.c", "join.o"))
        source.write_text(C_JOIN)
        harness.write_text(NATIVE_TIMER)
        for optimization in ("-O2", "-O0"):
            environments = [mode_env(optimization == "-O2")] * 2 + [mode_env(True)]
            executables, timings = [], [[] for _ in modes]
            for kind, (_, args) in enumerate(modes):
                executable = directory / f"native_{kind}"
                run(*args, optimization, "-c", "-o", obj, source, env=environments[kind])
                run(os.environ.get("CC", "cc"), "-O2", harness, obj, "-o", executable)
                executables.append(executable)
            for i in range(warmups + samples):
                for j in range(len(modes)):
                    kind = (i + j) % len(modes)
                    args = modes[kind][1]
                    start = time.perf_counter_ns()
                    result = run(*args, optimization, "--stats", "--emit-only", source,
                                 env=environments[kind])
                    wall_ns = time.perf_counter_ns() - start
                    stats = re.search(r"compile=([\d.]+) us \| code=(\d+) B", result.stderr)
                    assert stats, result.stderr
                    exec_ns = int(run(executables[kind]).stdout)
                    if i >= warmups:
                        timings[kind].append((wall_ns, float(stats[1]), exec_ns, int(stats[2])))
            print(optimization)
            for (name, _), rows in zip(modes, timings):
                wall, compile_us, execute, code = map(sorted, zip(*rows))
                tail = math.ceil(samples * .95) - 1
                print(f"  {name}: wall {statistics.median(wall) / 1e6:.3f} ms "
                      f"(p95 {wall[tail] / 1e6:.3f}), "
                      f"compiler {statistics.median(compile_us):.1f} us (p95 {compile_us[tail]:.1f}), "
                      f"execute {statistics.median(execute) / 1e6:.3f} ms (p95 {execute[tail] / 1e6:.3f}), "
                      f"{code[0]} code bytes")


def test_source_coroutines(compiler):
    task = """\
__checked_coroutine long long counter(long long length) {
    __checked_slice owner;
    __checked_slice second;
    if (__checked_alloc_slice(owner, length)) {
        __checked_mut_view seed = &owner;
        seed[0] = 17;
        if (__checked_alloc_slice(second, length)) {
            __checked_yield();
            __checked_release_slice(second);
            __checked_mut_view write = &owner;
            write[0] = 42;
            __checked_yield();
            __checked_view result = &owner;
            return result[0];
        }
    }
    return -1;
}
"""
    caller = """\
void *counter_start(long long);
_Bool counter_resume(void *, long long *);
void counter_cancel(void *);
int main(void) {
    long long value = -8;
    void *first = counter_start(1);
    if (!first) return 1;
    counter_cancel(first);
    for (int steps = 1; steps <= 2; steps++) {
        void *pending = counter_start(1);
        if (!pending) return 2;
        for (int i = 0; i < steps; i++) {
            if (counter_resume(pending, &value) || value != -8) return 3;
        }
        counter_cancel(pending);
    }
    void *done = counter_start(1);
    if (!done || counter_resume(done, &value) || counter_resume(done, &value)) return 4;
    if (!counter_resume(done, &value) || value != 42) return 5;
    void *no_buffer = counter_start(-1);
    return !no_buffer || !counter_resume(no_buffer, &value) || value != -1;
}
"""
    for mode in ("-O0", "-O2"):
        for source, error in (
            (task.replace("return result[0];", "return seed[0];"), "borrow is live across coroutine suspension"),
            (task.replace("__checked_coroutine ", ""), "__checked_yield requires a checked coroutine"),
            (task.replace("long long length)", "_Bool length)").replace(", length)", ", 1)"),
             "checked coroutine requires one i64 input"),
        ):
            result = run(compiler, "--arch=arm64", "--checked", mode, "--emit-only", "-e", source, check=False)
            assert result.returncode == 1 and error in result.stderr, result
        if hosted_arm64():
            with tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                source, obj, harness, binary = (root / name for name in ("task.c", "task.o", "main.c", "task"))
                source.write_text(task)
                harness.write_text(caller)
                run(compiler, "--checked", mode, "-c", "-o", obj, source)
                run(os.environ.get("CC", "cc"), harness, obj, "-o", binary)
                run(binary)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fixture", type=Path)
    parser.add_argument("--bench", action="store_true")
    parser.add_argument("--compiler", type=Path)
    parser.add_argument("--disabled", action="store_true")
    parser.add_argument("--baseline", type=Path, help="measure checked C against a baseline compiler")
    parser.add_argument("--move-baseline", type=Path, help="measure moves against a baseline IR fixture")
    parser.add_argument("--cleanup-fixture", type=Path)
    parser.add_argument("--heap-fixture", type=Path)
    args = parser.parse_args()
    if args.baseline:
        if not args.compiler or not hosted_arm64():
            parser.error("--baseline requires --compiler and a hosted ARM64 system")
        measure_source(args.baseline.resolve(), args.compiler.resolve())
        return
    if args.move_baseline:
        cleanup = args.cleanup_fixture.resolve() if args.cleanup_fixture else None
        measure(args.fixture.resolve(), args.move_baseline.resolve(), cleanup)
        return
    (measure if args.bench else test)(args.fixture.resolve())
    if args.cleanup_fixture and not args.bench:
        test_cleanup(args.cleanup_fixture.resolve())
    if args.heap_fixture and not args.bench:
        for optimized in (True, False):
            heap = args.heap_fixture.resolve()
            env = mode_env(optimized)
            run(heap, env=env)
            if hosted_arm64():
                for case in ("--negative-index", "--past-end"):
                    result = run(heap, case, env=env, check=False)
                    assert result.returncode == -signal.SIGTRAP, result
    if args.compiler and not args.bench:
        test_source(args.compiler.resolve(), args.disabled)
        if not args.disabled:
            test_source_borrows(args.compiler.resolve())
            test_source_last_use(args.compiler.resolve())
            test_source_slices(args.compiler.resolve())
            test_source_strong_handles(args.compiler.resolve())
            test_source_threads(args.compiler.resolve())
            test_source_coroutines(args.compiler.resolve())


if __name__ == "__main__":
    main()
