#!/usr/bin/env python3
"""Language and direct IR regression tests for src/frontend/rust/."""

import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CF = os.path.join(ROOT, "cfabric")


def run_rs(src, expect_out=None, expect_fail=False):
    with tempfile.NamedTemporaryFile(mode="w", suffix=".rs", delete=False) as f:
        f.write(src)
        path = f.name
    try:
        res = subprocess.run([CF, path], capture_output=True, text=True)
        if expect_fail:
            assert res.returncode != 0, f"expected failure, got exit 0:\n{res.stdout}"
            return res.stderr
        assert res.returncode == 0, f"unexpected failure ({res.returncode}):\n{res.stderr}"
        if expect_out is not None:
            assert res.stdout.strip() == expect_out, (
                f"expected {expect_out!r}, got {res.stdout.strip()!r}"
            )
        return res.stdout
    finally:
        os.unlink(path)


def test_examples():
    for rel, expected in [
        ("examples/micro/rust/sum_sq.rs", "385"),
        ("examples/fpga/mimas_v2/vga_bars.rs", "538"),
    ]:
        res = subprocess.run([CF, os.path.join(ROOT, rel)], capture_output=True, text=True)
        assert res.returncode == 0, f"{rel} failed:\n{res.stderr}"
        assert res.stdout.strip() == expected, f"{rel}: {res.stdout!r} != {expected!r}"


def test_core_language():
    # Implicit tail return + forward call + precedence + hex/bin/underscore literals
    run_rs(
        """
        /* nested /* block */ comment */
        fn main() -> i32 {
            let x: i64 = compute(0x10, 0b1_010);
            println!("{}", x);
            0
        }
        fn compute(a: i64, b: i64) -> i64 {
            a + b * 2 - 1
        }
        """,
        expect_out="35",
    )

    # if/else expression, while, loop/break/continue, for ..= inclusive
    run_rs(
        """
        fn max2(a: i64, b: i64) -> i64 {
            if a > b { a } else { b }
        }
        fn main() -> i32 {
            let mut s: i64 = 0;
            for i in 1..=5 {
                s += i;
            }
            let mut w: i64 = 0;
            while w < 4 {
                w += 1;
            }
            let mut k: i64 = 0;
            loop {
                k += 1;
                if k == 2 { continue; }
                if k >= 5 { break; }
                s += k;
            }
            let r: i64 = max2(s, w) + (3.7 as i64);
            println!("{}", r);
            0
        }
        """,
        expect_out="26",
    )


def test_diagnostics():
    err = run_rs(
        "fn main() -> i32 {\n    let x: i32 = ;\n    0\n}\n",
        expect_fail=True,
    )
    assert "rust:" in err, f"expected rust diagnostic prefix, got: {err!r}"
    assert "2:" in err, f"expected line 2 in diagnostic, got: {err!r}"

    err = run_rs(
        "fn main() -> i32 {\n    let x: i64 = 1;\n    x = 2;\n    0\n}\n",
        expect_fail=True,
    )
    assert "immutable" in err, f"expected immutable diagnostic, got: {err!r}"

    err = run_rs(
        "fn main() -> i32 {\n    println!(\"{}\", missing);\n    0\n}\n",
        expect_fail=True,
    )
    assert "undefined variable" in err, f"expected undefined var diagnostic, got: {err!r}"

    err = run_rs(
        "fn add(a: i64, b: i64) -> i64 { a + b }\nfn main() -> i32 {\n    add(1);\n    0\n}\n",
        expect_fail=True,
    )
    assert "expects 2 argument" in err, f"expected arity diagnostic, got: {err!r}"

    err = run_rs(
        "struct Point { x: i32, y: i32 }\nfn main() -> i32 {\n    let p = Point { x: 1, z: 2 };\n    0\n}\n",
        expect_fail=True,
    )
    assert "no field 'z'" in err, f"expected unknown field diagnostic, got: {err!r}"

    err = run_rs(
        "enum Dir { Up, Down }\nfn main() -> i32 {\n    let d = Dir::Side;\n    0\n}\n",
        expect_fail=True,
    )
    assert "no variant 'Side'" in err, f"expected unknown variant diagnostic, got: {err!r}"

    err = run_rs(
        "fn main() -> i32 {\n    let x: i32 = 5;\n    println!(\"{}\", x[0]);\n    0\n}\n",
        expect_fail=True,
    )
    assert "non-array" in err, f"expected non-array index diagnostic, got: {err!r}"

    err = run_rs(
        "struct Counter { n: i32 }\n"
        "impl Counter {\n"
        "    fn add(&mut self, v: i32) { self.n += v; }\n"
        "    fn get(&self) -> i32 { self.n }\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    let mut c = Counter { n: 1 };\n"
        "    c.add(c.get());\n"
        "    0\n"
        "}\n",
        expect_fail=True,
    )
    assert "also borrowed" in err, f"expected aliasing borrow diagnostic, got: {err!r}"

    err = run_rs(
        "trait Score { fn score(&self) -> i32; }\n"
        "struct Plain { x: i32 }\n"
        "fn read_score<T: Score>(x: T) -> i32 { x.score() }\n"
        "fn main() -> i32 {\n"
        "    let p = Plain { x: 1 };\n"
        "    println!(\"{}\", read_score(p));\n"
        "    0\n"
        "}\n",
        expect_fail=True,
    )
    assert "does not implement trait 'Score'" in err, f"expected trait bound diagnostic, got: {err!r}"

    err = run_rs(
        "enum Light { Red, Yellow, Green }\n"
        "fn main() -> i32 {\n"
        "    let l = Light::Red;\n"
        "    let x: i32 = match l {\n"
        "        Light::Red => 1,\n"
        "        Light::Green => 2,\n"
        "    };\n"
        "    println!(\"{}\", x);\n"
        "    0\n"
        "}\n",
        expect_fail=True,
    )
    assert "non-exhaustive match" in err and "Yellow" in err, f"expected exhaustiveness diagnostic, got: {err!r}"

    err = run_rs(
        "fn main() -> i32 {\n"
        "    let b: bool = true;\n"
        "    let x: i32 = match b {\n"
        "        true => 1,\n"
        "    };\n"
        "    println!(\"{}\", x);\n"
        "    0\n"
        "}\n",
        expect_fail=True,
    )
    assert "non-exhaustive match on bool" in err and "false" in err, f"expected bool exhaustiveness diagnostic, got: {err!r}"


def test_tier3a_features():
    # Fixed-size arrays, repeat init [0; 4], indexing, mutation
    run_rs(
        """
        fn main() -> i32 {
            let a: [i32; 4] = [10, 20, 30, 40];
            let mut b = [0; 4];
            let mut sum: i32 = 0;
            for i in 0..4 {
                b[i] = a[i] + 1;
                sum += b[i];
            }
            println!("{}", sum);
            0
        }
        """,
        expect_out="104",
    )

    # C-style enum + match (variants, |, ..=, _) + impl associated fn
    run_rs(
        """
        enum Dir { North, East, South, West }
        struct Vec2 { x: i32, y: i32 }
        impl Vec2 {
            fn make(x: i32, y: i32) -> Vec2 {
                Vec2 { x: x, y: y }
            }
            fn score(v: Vec2, d: Dir) -> i32 {
                match d {
                    Dir::North | Dir::South => v.y,
                    Dir::East => v.x + 1,
                    _ => v.x - 1,
                }
            }
        }
        fn classify(n: i32) -> i32 {
            match n {
                0..=5 => 10,
                6 | 7 => 20,
                _ => 30,
            }
        }
        fn main() -> i32 {
            let v: Vec2 = Vec2::make(10, 5);
            let r: i32 = Vec2::score(v, Dir::East) + classify(4) + classify(7);
            println!("{}", r);
            0
        }
        """,
        expect_out="41",
    )


def test_tier2_features():
    # Lexical shadowing + inner block scope + constant folding (incl. if true)
    run_rs(
        """
        fn main() -> i32 {
            let x: i64 = 10;
            {
                let x: i64 = x + 5;
                println!("{}", x);
            }
            let folded: i64 = if (2 * 3 == 6) { x + (100 / 4) } else { 0 };
            println!("{}", folded);
            0
        }
        """,
        expect_out="15\n35",
    )

    # Struct definitions, literals, field reads, and mutable field writes
    run_rs(
        """
        struct Vec2 { x: i32, y: i32 }
        #[hw]
        fn dot2(a: Vec2, b: Vec2) -> i32 {
            a.x * b.x + a.y * b.y
        }
        fn main() -> i32 {
            let mut v = Vec2 { x: 3, y: 4 };
            v.x = 5;
            let w: Vec2 = Vec2 { x: 2, y: 10 };
            println!("{}", dot2(v, w));
            0
        }
        """,
        expect_out="50",
    )


def test_verilog():
    verilator = shutil.which("verilator")
    yosys = shutil.which("yosys")
    with tempfile.TemporaryDirectory() as tmp:
        for rel in [
            "examples/fpga/mimas_v2/vga_bars.rs",
            "examples/micro/rust/sum_sq.rs",
        ]:
            out_v = os.path.join(tmp, os.path.basename(rel).replace(".rs", ".v"))
            res = subprocess.run(
                [CF, "--verilog", "-o", out_v, os.path.join(ROOT, rel)],
                capture_output=True, text=True,
            )
            assert res.returncode == 0, f"--verilog {rel} failed:\n{res.stderr}"
            if verilator:
                vr = subprocess.run(
                    [verilator, "--lint-only", "-Wno-WIDTHEXPAND", "-Wno-WIDTHTRUNC", "-Wno-MULTITOP", out_v],
                    capture_output=True, text=True,
                )
                assert vr.returncode == 0, f"verilator failed on {rel}:\n{vr.stderr}"
            if yosys:
                yr = subprocess.run(
                    [yosys, "-q", "-p", f"read_verilog {out_v}; proc; check"],
                    capture_output=True, text=True,
                )
                assert yr.returncode == 0, f"yosys failed on {rel}:\n{yr.stderr}"

        # Tier 6-8 HLS regression: type alias, shorthand struct + ..base,
        # tuple destructuring, Option<T> prelude, and if let -> Verilog.
        hls_rs = os.path.join(tmp, "tier9_hls.rs")
        hls_v = os.path.join(tmp, "tier9_hls.v")
        with open(hls_rs, "w") as f:
            f.write(
                "type Word = i32;\n"
                "struct Pt { x: Word, y: Word }\n"
                "#[hw]\n"
                "fn compute(x: Word, y: Word) -> Word {\n"
                "    let p1 = Pt { x, y };\n"
                "    let p2 = Pt { x: x + 1, ..p1 };\n"
                "    let (a, b) = (p2.x, p2.y);\n"
                "    let mut acc: Word = a + b;\n"
                "    let opt: Option<i32> = Option::<i32>::Some(4);\n"
                "    if let Option::<i32>::Some(v) = opt {\n"
                "        acc += v;\n"
                "    }\n"
                "    acc\n"
                "}\n"
                "fn main() -> i32 { compute(1, 2) }\n"
            )
        res = subprocess.run([CF, "--verilog", "-o", hls_v, hls_rs], capture_output=True, text=True)
        assert res.returncode == 0, f"--verilog tier9_hls.rs failed:\n{res.stderr}"
        if verilator:
            vr = subprocess.run(
                [verilator, "--lint-only", "-Wno-WIDTHEXPAND", "-Wno-WIDTHTRUNC", "-Wno-MULTITOP", hls_v],
                capture_output=True, text=True,
            )
            assert vr.returncode == 0, f"verilator failed on tier9_hls.rs:\n{vr.stderr}"


def test_tier3b_features():
    # const items + self / &self / &mut self methods + micro-grep-style byte matcher
    run_rs(
        """
        const BASE_SCORE: i32 = 10 * 2;
        enum Kind { Miss, Hit }
        struct Counter {
            hits: i32,
        }
        impl Counter {
            fn new() -> Counter {
                Counter { hits: 0 }
            }
            fn record(&mut self, k: Kind) {
                let inc: i32 = match k {
                    Kind::Hit => 1,
                    Kind::Miss => 0,
                };
                self.hits += inc;
            }
            fn total(&self) -> i32 {
                self.hits + BASE_SCORE
            }
            fn add_bonus(self, b: i32) -> i32 {
                self.hits + b
            }
        }
        fn main() -> i32 {
            // Byte stream representing "ababa" searched for 'a' (97)
            let buf: [u8; 5] = [97, 98, 97, 98, 97];
            let mut c = Counter::new();
            for i in 0..5 {
                let k: Kind = if buf[i] == 97 { Kind::Hit } else { Kind::Miss };
                c.record(k);
            }
            println!("{}", c.total() + c.add_bonus(5));
            0
        }
        """,
        expect_out="31",
    )


def test_tier4a_borrow_and_init():
    # Valid: initialized on both branches + moved variable restored by reassignment
    run_rs(
        """
        struct BoxVal { v: i32 }
        fn take(b: BoxVal) -> i32 { b.v }
        fn main() -> i32 {
            let mut x: i32;
            if 1 < 2 { x = 10; } else { x = 20; }
            let mut b = BoxVal { v: x };
            let r1: i32 = take(b);
            b = BoxVal { v: 5 };
            let r2: i32 = take(b);
            println!("{}", r1 + r2);
            0
        }
        """,
        expect_out="15",
    )

    # Error: uninitialized read
    err = run_rs(
        "fn main() -> i32 {\n    let x: i32;\n    println!(\"{}\", x);\n    0\n}\n",
        expect_fail=True,
    )
    assert "uninitialized" in err, f"expected uninitialized diagnostic, got: {err!r}"

    # Error: partial branch init
    err = run_rs(
        "fn main() -> i32 {\n    let mut x: i32;\n    if 1 < 2 { x = 1; }\n    println!(\"{}\", x);\n    0\n}\n",
        expect_fail=True,
    )
    assert "uninitialized" in err, f"expected partial-init diagnostic, got: {err!r}"

    # Error: use after move
    err = run_rs(
        """
        struct S { a: i32 }
        fn drop_s(s: S) -> i32 { s.a }
        fn main() -> i32 {
            let s = S { a: 7 };
            let r = drop_s(s);
            println!("{}", s.a + r);
            0
        }
        """,
        expect_fail=True,
    )
    assert "moved" in err, f"expected moved diagnostic, got: {err!r}"

    # Error: &mut self on immutable variable
    err = run_rs(
        """
        struct C { n: i32 }
        impl C {
            fn inc(&mut self) { self.n += 1; }
        }
        fn main() -> i32 {
            let c = C { n: 0 };
            c.inc();
            0
        }
        """,
        expect_fail=True,
    )
    assert "cannot borrow immutable" in err, f"expected mut-borrow diagnostic, got: {err!r}"


def test_tier5_roadmap():
    # Delayed immutable init (assigned once across both branches)
    run_rs(
        """
        fn main() -> i32 {
            let x: i32;
            if 1 < 2 { x = 10; } else { x = 20; }
            println!("{}", x);
            0
        }
        """,
        expect_out="10",
    )

    # Error: second assignment to delayed-init immutable variable
    err = run_rs(
        "fn main() -> i32 {\n    let x: i32;\n    x = 1;\n    x = 2;\n    0\n}\n",
        expect_fail=True,
    )
    assert "immutable" in err, f"expected double-init immutable diagnostic, got: {err!r}"

    # Struct array field + self.arr[i] = v;
    run_rs(
        """
        struct Buf { data: [i32; 4] }
        impl Buf {
            fn set(&mut self, i: usize, v: i32) {
                self.data[i] = v;
            }
            fn get(&self, i: usize) -> i32 {
                self.data[i]
            }
        }
        fn main() -> i32 {
            let mut b = Buf { data: [0; 4] };
            b.set(0, 12);
            b.set(3, 30);
            println!("{}", b.get(0) + b.get(3));
            0
        }
        """,
        expect_out="42",
    )

    # Tagged enum with payload + destructuring match
    run_rs(
        """
        enum OptI32 { None, Some(i32) }
        fn unwrap_or(o: OptI32, d: i32) -> i32 {
            match o {
                OptI32::Some(v) => v,
                OptI32::None => d,
            }
        }
        fn main() -> i32 {
            let a: OptI32 = OptI32::Some(40);
            let b: OptI32 = OptI32::None;
            println!("{}", unwrap_or(a, 0) + unwrap_or(b, 2));
            0
        }
        """,
        expect_out="42",
    )

    # Tuples: creation, function return, .0 / .1 indexing
    run_rs(
        """
        fn swap(a: i32, b: i32) -> (i32, i32) {
            (b, a)
        }
        fn main() -> i32 {
            let t: (i32, i32) = swap(10, 32);
            println!("{}", t.0 + t.1);
            0
        }
        """,
        expect_out="42",
    )

    # Slices: &[T], &arr coercion, s.len(), s[i]
    run_rs(
        """
        fn sum_slice(data: &[u8]) -> u32 {
            let mut acc: u32 = 0;
            let mut i: usize = 0;
            while i < data.len() {
                acc += data[i] as u32;
                i += 1;
            }
            acc
        }
        fn main() -> i32 {
            let buf: [u8; 4] = [10, 12, 8, 12];
            println!("{}", sum_slice(&buf));
            0
        }
        """,
        expect_out="42",
    )

    # Generic function monomorphization (inferred per concrete call site)
    run_rs(
        """
        fn max_of<T>(a: T, b: T) -> T {
            if a > b { a } else { b }
        }
        fn id<T>(x: T) -> T { x }
        fn main() -> i32 {
            let a: i32 = max_of(10i32, 32i32);
            let b: i64 = id(10i64);
            println!("{}", (a as i64) + b);
            0
        }
        """,
        expect_out="42",
    )

    # Traits + pub + impl Trait for Type
    run_rs(
        """
        pub trait Accum {
            fn add(&mut self, v: i32);
            fn value(&self) -> i32;
        }
        pub struct Sum { n: i32 }
        impl Accum for Sum {
            fn add(&mut self, v: i32) { self.n += v; }
            fn value(&self) -> i32 { self.n }
        }
        fn main() -> i32 {
            let mut s = Sum { n: 10 };
            s.add(32);
            println!("{}", s.value());
            0
        }
        """,
        expect_out="42",
    )

    # Error: missing trait method
    err = run_rs(
        """
        trait Foo {
            fn a(&self) -> i32;
            fn b(&self) -> i32;
        }
        struct Bar { x: i32 }
        impl Foo for Bar {
            fn a(&self) -> i32 { self.x }
        }
        fn main() -> i32 { 0 }
        """,
        expect_fail=True,
    )
    assert "missing method 'b'" in err, f"expected missing trait method diagnostic, got: {err!r}"

    # Byte-string literals (b"...") as &[u8] + inline mod / use
    run_rs(
        """
        mod bytes {
            pub fn first_and_len(s: &[u8]) -> u32 {
                (s[0] as u32) + (s.len() as u32)
            }
        }
        use bytes;
        fn main() -> i32 {
            let s: &[u8] = b"hello";
            println!("{}", first_and_len(s));
            0
        }
        """,
        expect_out="109",
    )

    # Non-capturing closures: || expr and |a: i32, b: i32| expr
    run_rs(
        """
        fn main() -> i32 {
            let base = || 10;
            let add = |a: i32, b: i32| -> i32 { a + b };
            println!("{}", (base() as i32) + add(12, 20));
            0
        }
        """,
        expect_out="42",
    )

    # Capturing closures + '?' early-return propagation on tagged enums
    run_rs(
        """
        enum OptI32 { None, Some(i32) }
        fn checked_add(a: OptI32, b: OptI32) -> OptI32 {
            let x: i32 = a?;
            let y: i32 = b?;
            OptI32::Some(x + y)
        }
        fn unwrap_or(o: OptI32, d: i32) -> i32 {
            match o {
                OptI32::Some(v) => v,
                OptI32::None => d,
            }
        }
        fn main() -> i32 {
            let bias: i32 = 2;
            let add_bias = |v: i32| -> i32 { v + bias };
            let r1: OptI32 = checked_add(OptI32::Some(10), OptI32::Some(30));
            let r2: OptI32 = checked_add(OptI32::Some(10), OptI32::None);
            println!("{}", add_bias(unwrap_or(r1, 0)) + unwrap_or(r2, 0));
            0
        }
        """,
        expect_out="42",
    )


def test_tier6_generics_and_traits():
    # Generic structs and enums: Pair<T, U>, Opt<T>, Res<T, E> + '?'
    run_rs(
        """
        struct Pair<T, U> { a: T, b: U }
        enum Opt<T> { None, Some(T) }
        enum Res<T, E> { Err(E), Ok(T) }
        fn add_opts(a: Opt<i32>, b: Opt<i32>) -> Opt<i32> {
            let x: i32 = a?;
            let y: i32 = b?;
            Opt::<i32>::Some(x + y)
        }
        fn unwrap_opt(o: Opt<i32>) -> i32 {
            match o {
                Opt::<i32>::Some(v) => v,
                Opt::<i32>::None => 0,
            }
        }
        fn unwrap_res(r: Res<i32, i32>) -> i32 {
            match r {
                Res::<i32, i32>::Ok(v) => v,
                Res::<i32, i32>::Err(e) => e,
            }
        }
        fn main() -> i32 {
            let p: Pair<i32, bool> = Pair::<i32, bool> { a: 40, b: true };
            let r: Res<i32, i32> = Res::<i32, i32>::Ok(2);
            let o: Opt<i32> = add_opts(Opt::<i32>::Some(10), Opt::<i32>::Some(30));
            let base: i32 = if p.b { p.a } else { 0 };
            println!("{}", base + unwrap_res(r) + unwrap_opt(o) - 40);
            0
        }
        """,
        expect_out="42",
    )

    # Trait bounds on generic functions + concrete impl on generic enum
    run_rs(
        """
        trait Score { fn score(&self) -> i32; }
        struct Boxed { val: i32 }
        impl Score for Boxed {
            fn score(&self) -> i32 { self.val * 2 }
        }
        enum Opt<T> { None, Some(T) }
        impl Opt<i32> {
            fn unwrap_or(&self, d: i32) -> i32 {
                match self {
                    Opt::<i32>::Some(v) => v,
                    Opt::<i32>::None => d,
                }
            }
        }
        fn double_score<T: Score>(x: T) -> i32 {
            x.score()
        }
        fn main() -> i32 {
            let b = Boxed { val: 20 };
            let o: Opt<i32> = Opt::<i32>::Some(2);
            println!("{}", double_score(b) + o.unwrap_or(0));
            0
        }
        """,
        expect_out="42",
    )


def test_tier7_patterns_and_sugar():
    # Built-in Option<T> / Result<T, E> prelude + '?' with no enum declaration
    run_rs(
        """
        fn add_pair(a: Option<i32>, b: Option<i32>) -> Option<i32> {
            let x: i32 = a?;
            let y: i32 = b?;
            Option::<i32>::Some(x + y)
        }
        fn wrap_ok(v: i32) -> Result<i32, i32> {
            Result::<i32, i32>::Ok(v)
        }
        fn main() -> i32 {
            let r: i32 = match add_pair(Option::<i32>::Some(10), Option::<i32>::Some(30)) {
                Option::<i32>::Some(v) => v,
                Option::<i32>::None => 0,
            };
            let k: i32 = match wrap_ok(2) {
                Result::<i32, i32>::Ok(v) => v,
                Result::<i32, i32>::Err(e) => e,
            };
            println!("{}", r + k);
            0
        }
        """,
        expect_out="42",
    )

    # if let / while let with built-in Option<T> prelude
    run_rs(
        """
        fn next_val(n: i32) -> Option<i32> {
            if n > 0 { Option::<i32>::Some(n) } else { Option::<i32>::None }
        }
        fn main() -> i32 {
            let mut sum: i32 = 0;
            let mut cur: i32 = 5;
            while let Option::<i32>::Some(v) = next_val(cur) {
                sum += v;
                cur -= 1;
            }
            if let Option::<i32>::Some(x) = Option::<i32>::Some(27) {
                sum += x;
            } else {
                sum += 999;
            }
            if let Option::<i32>::Some(_) = Option::<i32>::None {
                sum += 999;
            }
            println!("{}", sum);
            0
        }
        """,
        expect_out="42",
    )

    # Built-in Option/Result helper methods: is_some/is_none/is_ok/is_err/unwrap/unwrap_or
    run_rs(
        """
        fn main() -> i32 {
            let a: Option<i32> = Option::<i32>::Some(20);
            let b: Option<i32> = Option::<i32>::None;
            let c: Result<i32, i32> = Result::<i32, i32>::Ok(10);
            let d: Result<i32, i32> = Result::<i32, i32>::Err(5);
            let mut total: i32 = 0;
            if a.is_some() { total += a.unwrap(); }
            if b.is_none() { total += b.unwrap_or(8); }
            if c.is_ok() { total += c.unwrap(); }
            if d.is_err() { total += d.unwrap_or(4); }
            println!("{}", total);
            0
        }
        """,
        expect_out="42",
    )

    # Tuple destructuring in let: let (a, mut b) = pair;
    run_rs(
        """
        fn make_pair(x: i32) -> (i32, i32) {
            (x, x + 2)
        }
        fn main() -> i32 {
            let (a, mut b) = make_pair(14);
            b += 10;
            let (c, _) = (2, 99);
            println!("{}", a + b + c);
            0
        }
        """,
        expect_out="42",
    )


def test_tier8_to_11_ergonomics():
    # Struct shorthand init (Point { x, y }), struct update (..p), type aliases, char literals
    run_rs(
        """
        type Coord = i32;
        struct Point { x: Coord, y: Coord }
        fn main() -> i32 {
            let x: Coord = 10;
            let y: Coord = 12;
            let p1 = Point { x, y };
            let p2 = Point { x: 20, ..p1 };
            let ch: i32 = 'A' - 55;
            println!("{}", p2.x + p2.y + ch);
            0
        }
        """,
        expect_out="42",
    )

    # Byte literal b'A', exhaustive bool match, and multi-file `mod helper;`
    with tempfile.TemporaryDirectory() as tmp:
        with open(os.path.join(tmp, "helper.rs"), "w") as f:
            f.write("pub fn add_bias(v: u8) -> i32 { (v as i32) - 25 }\n")
        main_rs = os.path.join(tmp, "main.rs")
        with open(main_rs, "w") as f:
            f.write(
                "mod helper;\n"
                "fn main() -> i32 {\n"
                "    let b: u8 = b'A';\n"
                "    let flag: bool = true;\n"
                "    let bonus: i32 = match flag { true => 2, false => 0 };\n"
                "    println!(\"{}\", add_bias(b) + bonus);\n"
                "    0\n"
                "}\n"
            )
        res = subprocess.run([CF, main_rs], capture_output=True, text=True)
        assert res.returncode == 0, f"mod helper failed:\n{res.stderr}"
        assert res.stdout.strip() == "42", f"expected '42', got {res.stdout.strip()!r}"

    # Integer wrapping_*/rotate_*/min/max methods + assert!/assert_eq!
    run_rs(
        """
        fn main() -> i32 {
            let x: u32 = 1;
            let r: u32 = x.rotate_left(4).rotate_right(1);
            assert_eq!(r, 8);
            let w: u32 = x.wrapping_add(10).wrapping_mul(3).wrapping_sub(1);
            assert!(w == 32);
            let m: i32 = 10.min(4) + 2.max(6);
            assert_eq!(m, 10);
            println!("{}", r + w + (m as u32) - 8);
            0
        }
        """,
        expect_out="42",
    )
    run_rs(
        """
        fn main() -> i32 {
            assert_eq!(1, 2);
            0
        }
        """,
        expect_fail=True,
    )

    # for x in slice, assert_ne!, and count_ones/leading_zeros/trailing_zeros
    run_rs(
        """
        fn main() -> i32 {
            let arr: [i32; 4] = [2, 3, 4, 5];
            let s: &[i32] = &arr;
            let mut sum: i32 = 0;
            for x in s {
                sum += x;
            }
            assert_eq!(sum, 14);
            assert_ne!(sum, 0);
            let b: u32 = 0x0f;
            let ones: u32 = b.count_ones();
            let tz: u32 = (8 as u32).trailing_zeros();
            let lz: u32 = (0x01000000 as u32).leading_zeros();
            assert_eq!(ones, 4);
            assert_eq!(tz, 3);
            assert_eq!(lz, 7);
            println!("{}", sum + (ones as i32) + (tz as i32) + (lz as i32) + 14);
            0
        }
        """,
        expect_out="42",
    )


def test_tier12_13_drop_labels_macros():
    # Drop / RAII LIFO destructors, labeled loops, unsafe {}, and common attributes
    run_rs(
        """
        #[derive(Copy, Clone)]
        struct Guard { id: i32 }
        impl Drop for Guard {
            fn drop(&mut self) {
                println!("{}", self.id);
            }
        }
        #[inline]
        #[allow(dead_code)]
        fn search() -> i32 {
            let mut found: i32 = 0;
            'outer: for i in 1..6 {
                for j in 1..6 {
                    if i * j == 12 {
                        found = i * 10 + j;
                        break 'outer;
                    }
                }
            }
            unsafe {
                let g1 = Guard { id: 1 };
                let g2 = Guard { id: 2 };
                let _ = g1.id + g2.id;
            }
            found
        }
        fn main() -> i32 {
            let v: i32 = search();
            println!("{}", v);
            0
        }
        """,
        expect_out="2\n1\n34",
    )

    # Move-aware Drop (no double-drop) + minimal single-arm macro_rules!
    run_rs(
        """
        macro_rules! sq {
            ($x:expr) => { ($x) * ($x) };
        }
        macro_rules! add2 {
            ($a:expr, $b:expr) => { ($a) + ($b) };
        }
        struct Tok { id: i32 }
        impl Drop for Tok {
            fn drop(&mut self) {
                println!("{}", self.id);
            }
        }
        fn take(t: Tok) {
            let _ = t.id;
        }
        fn main() -> i32 {
            let t = Tok { id: 99 };
            take(t);
            let v: i32 = add2!(sq!(6), 6);
            println!("{}", v);
            0
        }
        """,
        expect_out="99\n42",
    )


def test_tier14_features():
    # loop returning a value via `break expr;` + multi-arm macro_rules! + panic!/todo!
    run_rs(
        """
        macro_rules! sum {
            () => { 0 };
            ($a:expr) => { $a };
            ($a:expr, $b:expr) => { ($a) + ($b) };
        }
        fn main() -> i32 {
            let mut i: i32 = 0;
            let x: i32 = loop {
                i += 1;
                if i == 7 {
                    break i * 5;
                }
            };
            let y: i32 = sum!() + sum!(2) + sum!(2, 3);
            println!("{}", x + y);
            0
        }
        """,
        expect_out="42",
    )
    run_rs(
        """
        fn main() -> i32 {
            panic!("boom");
            0
        }
        """,
        expect_fail=True,
    )


def test_tier15_features():
    # print! (no newline), matches! macro, const fn, and static items
    run_rs(
        """
        static BASE: i32 = 40;
        const fn add(a: i32, b: i32) -> i32 { a + b }
        fn main() -> i32 {
            let x: i32 = add(BASE, 2);
            if matches!(x, 40..=45) {
                print!("{}", 4);
                println!("{}", 2);
            }
            0
        }
        """,
        expect_out="42",
    )


def test_tier16_mut_slices():
    # &mut [T] slices, indexed mutation s[i] = v, and sub-slicing &arr[lo..hi]
    run_rs(
        """
        fn reverse_slice(s: &mut [i32]) {
            let mut l: usize = 0;
            let mut r: usize = s.len();
            while l + 1 < r {
                r -= 1;
                let tmp: i32 = s[l];
                s[l] = s[r];
                s[r] = tmp;
                l += 1;
            }
        }
        fn main() -> i32 {
            let mut arr: [i32; 5] = [1, 10, 20, 12, 99];
            reverse_slice(&mut arr[1..4]);
            let win: &[i32] = &arr[1..4];
            println!("{}", win[0] + win[1] + win[2]);
            0
        }
        """,
        expect_out="42",
    )


def test_tier17_const_generics():
    # const generics on structs: FixedBuf<T, const N: usize> { data: [T; N] }
    run_rs(
        """
        struct FixedBuf<T, const N: usize> {
            data: [T; N],
            len: usize,
        }
        fn main() -> i32 {
            let mut b: FixedBuf<i32, 4> = FixedBuf::<i32, 4> { data: [10, 12, 20, 0], len: 3 };
            let mut sum: i32 = 0;
            for i in 0..b.len {
                sum += b.data[i];
            }
            println!("{}", sum);
            0
        }
        """,
        expect_out="42",
    )


def test_tier18_raw_ptrs():
    # *const T, *mut T, deref read/write, p.add(n), size_of::<T>()
    run_rs(
        """
        fn main() -> i32 {
            let mut arr: [i32; 3] = [10, 20, 0];
            let s: &mut [i32] = &mut arr;
            let p: *mut i32 = s.as_mut_ptr();
            let mut out: i32 = 0;
            unsafe {
                let q: *mut i32 = p.add(2);
                *q = 4;
                let r: *const i32 = s.as_ptr();
                out = *r + *r.add(1) + *r.add(2) + (size_of::<u64>() as i32);
            }
            println!("{}", out);
            0
        }
        """,
        expect_out="42",
    )


def test_tier19_match_guards():
    # match guards (if cond) and tuple patterns (a, b)
    run_rs(
        """
        fn eval_opt(o: Option<i32>) -> i32 {
            match o {
                Option::<i32>::Some(x) if x > 10 => x,
                Option::<i32>::Some(x) => x + 1,
                Option::<i32>::None => 0,
            }
        }
        fn eval_pair(p: (i32, i32)) -> i32 {
            match p {
                (0, y) => y,
                (x, y) if x == y => x + y,
                (x, y) => x * y,
            }
        }
        fn main() -> i32 {
            let a: i32 = eval_opt(Option::<i32>::Some(20));
            let b: i32 = eval_opt(Option::<i32>::Some(4));
            let c: i32 = eval_pair((0, 7));
            let d: i32 = eval_pair((5, 5));
            println!("{}", a + b + c + d);
            0
        }
        """,
        expect_out="42",
    )


def test_tier20_self_where_assoc():
    # Self type, where clauses, and associated constants on impl
    run_rs(
        """
        trait Score {
            fn score(&self) -> i32;
        }
        struct Vec2 { x: i32, y: i32 }
        impl Vec2 {
            const BASE: i32 = 10;
            fn new(x: i32, y: i32) -> Self {
                Self { x: x, y: y }
            }
        }
        impl Score for Vec2 {
            fn score(&self) -> i32 {
                self.x + self.y
            }
        }
        fn eval<T>(v: T) -> i32 where T: Score {
            v.score()
        }
        fn main() -> i32 {
            let v: Vec2 = Vec2::new(12, 20);
            println!("{}", eval(v) + Vec2::BASE);
            0
        }
        """,
        expect_out="42",
    )


def test_tier21_core_methods():
    # from_le_bytes/from_be_bytes, swap_bytes, saturating_add/sub, abs, clamp, slice swap/is_empty/first/last
    run_rs(
        """
        fn main() -> i32 {
            let b: [u8; 4] = [0x01, 0x02, 0x03, 0x04];
            let le: u32 = u32::from_le_bytes(b);
            let be: u32 = u32::from_be_bytes(b);
            assert_eq!(le, 0x04030201);
            assert_eq!(be, 0x01020304);
            assert_eq!(le.swap_bytes(), be);
            let le_b: [u8; 4] = le.to_le_bytes();
            let be_b: [u8; 4] = be.to_be_bytes();
            assert_eq!(u32::from_le_bytes(le_b), le);
            assert_eq!(u32::from_be_bytes(be_b), be);
            let s1: u8 = (250 as u8).saturating_add(10);
            let s2: u8 = (5 as u8).saturating_sub(10);
            assert_eq!(s1, 255);
            assert_eq!(s2, 0);
            assert_eq!((-7 as i32).abs(), 7);
            assert_eq!((100 as i32).clamp(0, 42), 42);
            let mut arr: [i32; 3] = [10, 20, 32];
            let s: &mut [i32] = &mut arr;
            assert!(!s.is_empty());
            s.swap(0, 2);
            let o: Option<i32> = s.first();
            println!("{}", o.unwrap() + s.last().unwrap());
            0
        }
        """,
        expect_out="42",
    )


def test_tier22_i128_u128():
    # Two-word i128/u128 arithmetic, shifts, and casts
    run_rs(
        """
        fn main() -> i32 {
            let a: u128 = (1 as u128) << 64;
            let b: u128 = 42 as u128;
            let c: u128 = a + b;
            let lo: u64 = c as u64;
            let hi: u64 = (c >> 64) as u64;
            assert_eq!(lo, 42);
            assert_eq!(hi, 1);
            let p: u128 = (6 as u128) * (7 as u128);
            assert_eq!(p as i32, 42);
            let q: u128 = ((1 as u128) << 64) / (1000000000 as u128);
            assert_eq!(q as u64, 18446744073);
            let r: u128 = ((1 as u128) << 64) % (1000000000 as u128);
            assert_eq!(r as u64, 709551616);
            let neg: i128 = -10 as i128;
            let pos: i128 = 52 as i128;
            assert_eq!(((-84 as i128) / (2 as i128)) as i32, -42);
            println!("{}", (neg + pos) as i32);
            0
        }
        """,
        expect_out="42",
    )


def test_direct_ir():
    # C keywords are ordinary Rust identifiers. Neither the C lexer nor
    # the C synthesizer should run for any of the Rust language aliases.
    src = """
        fn switch(typedef: i32) -> i32 { typedef + 2 }
        fn main() { let auto = 40; println!("{}%", switch(auto)); }
    """
    for lang in ("rust", "rs", "microrust"):
        res = subprocess.run(
            [CF, "--lang=" + lang, "-"], input=src, text=True, capture_output=True,
            env={**os.environ, "CF_JIT_TRACE": "1"},
        )
        assert res.returncode == 0 and res.stdout == "42%\n", res
        assert "[step] lex" not in res.stderr and "[step] synth" not in res.stderr, res.stderr

    # A moved return value must outlive the callee. Each exit drops only
    # the objects that are still live, including a failed '?' and continue.
    run_rs("""
        struct Guard { id: i32 }
        impl Drop for Guard {
            fn drop(&mut self) { println!("drop {}", self.id); }
        }
        fn make(id: i32) -> Guard { let g = Guard { id }; g }
        fn consume(g: Guard) { println!("take {}", g.id); }
        fn maybe(take: bool) {
            let g = make(1);
            if take { consume(g); }
        }
        fn early(o: Option<i32>) -> Option<i32> {
            let g = make(2);
            let x = o?;
            Option::<i32>::Some(x + g.id)
        }
        fn main() {
            maybe(true);
            maybe(false);
            let x = early(Option::<i32>::None);
            for i in 3..6 {
                let g = make(i);
                if i == 3 { continue; }
                break;
            }
        }
    """, expect_out="take 1\ndrop 1\ndrop 1\ndrop 2\ndrop 3\ndrop 4")

    # Recursive aggregate returns use caller-owned storage. Branches with
    # early returns do not contribute a value to the join.
    run_rs("""
        fn pair(n: i32) -> (i32, i32) {
            if n == 0 { return (0, 1); } else {
                let p = pair(n - 1);
                (p.1, p.0 + p.1)
            }
        }
        fn f(n: i32) -> i32 { if n > 0 { return 7; } else { 6 } }
        fn side() -> bool { println!("unexpected"); true }
        fn main() {
            let p = pair(10);
            let a = false && side();
            let b = true || side();
            println!("{} {} {} {}", p.0, p.1, f(1), f(0));
        }
    """, expect_out="55 89 7 6")

    # Packed loads must snapshot the array before the source is modified.
    # A returned u32 also exercises ARM64 byte reversal followed by UXTW.
    run_rs("""
        fn read(s: &mut [u8], i: usize) -> u32 {
            let b: [u8; 4] = [s[i], s[i+1], s[i+2], s[i+3]];
            s[i] = 0;
            u32::from_be_bytes(b)
        }
        fn main() {
            let mut bytes: [u8; 5] = [9, 1, 2, 3, 4];
            let x = read(&mut bytes, 1);
            let a = [1, 2];
            let mut b: [i64; 2] = a;
            b[0] = 3;
            println!("{} {} {} {}", x, bytes[1], a[0], b[0]);
        }
    """, expect_out="16909060 0 1 3")

    run_rs("""
        struct Point { x: i32, y: i32 }
        fn mixed(x: f32, y: i32, z: f64) -> f64 {
            let mut a: f32 = x;
            a += 1.25f32;
            (a as f64) + (y as f64) + z
        }
        fn main() {
            let mut p = Point { x: 1, y: 2 };
            p = Point { x: p.y, y: p.x };
            println!("{} {} {}", p.x, p.y, mixed(2.5f32, 4, 0.5));
            println!("{} {}", 0xffffffffffffffffu64 / 4u64, 0xffffffffffffffffu64 > 1u64);
            let a: u128 = (1u128 << 80) + 1u128;
            println!("{} {}", (a >> 80) as u64, size_of::<[u32; 3]>());
        }
    """, expect_out="2 1 8.25\n4611686018427387903 1\n1 12")

    err = run_rs("""
        fn set(s: &mut [i32]) { s[0] = 9; }
        fn main() {
            let a: [i32; 2] = [1, 2];
            let s: &[i32] = &a;
            set(s);
        }
    """, expect_fail=True)
    assert "mutable slice" in err, err


def main():
    test_examples()
    test_core_language()
    test_tier2_features()
    test_tier3a_features()
    test_tier3b_features()
    test_tier4a_borrow_and_init()
    test_tier5_roadmap()
    test_tier6_generics_and_traits()
    test_tier7_patterns_and_sugar()
    test_tier8_to_11_ergonomics()
    test_tier12_13_drop_labels_macros()
    test_tier14_features()
    test_tier15_features()
    test_tier16_mut_slices()
    test_tier17_const_generics()
    test_tier18_raw_ptrs()
    test_tier19_match_guards()
    test_tier20_self_where_assoc()
    test_tier21_core_methods()
    test_tier22_i128_u128()
    test_diagnostics()
    test_direct_ir()
    test_verilog()
    print("microrust/rust Tiers 1-22: all tests passed")


if __name__ == "__main__":
    main()
