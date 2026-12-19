# Rust Frontend (`src/frontend/rust/`)

The Rust frontend (`CF_FRONTEND_RUST`) lowers the checked Rust AST directly into CFabric's netlist IR. Files ending in `.rs` and the language names `rust`, `rs`, and `microrust` all use this pipeline. It skips C source generation, preprocessing, and C parsing.

## Quick Start

```sh
./cfabric examples/micro/rust/sum_sq.rs
./cfabric --verilog -o vga_bars.v examples/fpga/mimas_v2/vga_bars.rs
./cfabric --lang=rust bench/rust/micro_grep.rs

make test-rust
python3 bench/bench_rust_vs_rustc.py
```

To build and test just the Rust frontend, run `make FRONTENDS=rust test-rust` in a clean checkout. This build excludes the C frontend and legacy micro-language translators.

## Architecture

The type checker resolves each variable to a lexical binding, each field to an index, and each user call to a concrete function. The borrow checker tracks initialization and moves by binding. Lowering uses these annotations to keep immutable scalars on wires, allocate slots for mutable values, and run `Drop` only for live owners at scope exits.

The lowerer declares all function signatures before emitting bodies, so forward calls and recursion share the same calling convention. Slices use an address and length. Multiword results use caller-owned storage. The shared optimizer and backends consume the resulting netlist directly.

| File | Role |
| :--- | :--- |
| `src/frontend/rust/internal.h` | Shared token, span, AST, type, and module structs |
| `src/frontend/rust/lex.c` | Tokenizer with line/column spans, nested comments, numeric/byte-string literals |
| `src/frontend/rust/ast.c` | Arena allocator, struct/enum/const/trait/tuple/slice interning, `rs_ast_dump()` |
| `src/frontend/rust/parse.c` | Recursive-descent parser with precedence climbing and HLS attributes |
| `src/frontend/rust/mono.c` | Generic function monomorphization (`fn max_of<T>(...)` → `max_of__i32`) |
| `src/frontend/rust/check.c` | Scopes, shadowing, type inference, arity, trait impl completeness, field/index checks |
| `src/frontend/rust/borrow.c` | Branch-sensitive init analysis, delayed immutable init, use after move, `&mut self` checks |
| `src/frontend/rust/fold.c` | Shadow-aware `const` propagation and constant folding |
| `src/frontend/rust/lower.c` | Data layout, bindings, statements, control flow, and netlist construction |
| `src/frontend/rust/lower_expr.inc` | Expressions, matches, aggregate literals, and slice operations |
| `src/frontend/rust/lower_numeric.inc` | Width conversions, arithmetic, and integer methods |
| `src/frontend/rust/lower_calls.inc` | Signatures, calls, HLS attributes and helpers, returns, and cleanup |
| `src/frontend/rust/rust.c` | `rust_compile_pipeline()` runs frontend passes and hands the IR to `cf_codegen()` |

## Supported Subset

- **Types**: `i8`–`i64`, `u8`–`u64`, `isize`, `usize`, `i128` / `u128` (two 64-bit wires), `f32`, `f64`, `bool`, `()`, `type` aliases, `char` literals (`'a'`, `'\n'`, `'\x41'`), fixed arrays `[T; N]` (with literal pool storage for immutable integer tables), immutable & mutable slices `&[T]` / `&mut [T]` (with sub-slicing `&arr[lo..hi]`, `&mut arr[lo..hi]`, `.len()`, `.is_empty()`, `.swap(i, j)`, `.first()`, `.last()`, `.as_ptr()`, `.as_mut_ptr()`), raw pointers `*const T` / `*mut T` (deref read/write, `.add(n)`, `.offset(n)`, `size_of::<T>()`), tuples `(T0, T1, ...)`, structs (with shorthand `Point { x, y }` and update `..p`), C-style enums, and single-payload tagged enums.
- **Control flow**: `if`/`else if`/`else` (statement & value), `if let`, `while`, `while let`, `for i in a..b` / `a..=b`, `for x in slice`, `loop` (including `let x = loop { break v; };`), labeled loops (`'outer:`), `break`/`continue`, `return`, `unsafe { }`, implicit tail expressions, tuple destructuring `let (a, mut b) = ...;`, and exhaustive `match` (literals, `|`, `..=`, `_`, payload destructuring, tuple patterns `(a, b)`, and `if` match guards).
- **Items & abstractions**: `fn`, `const fn`, generic `fn<T>` / `fn<T: Trait>` (with instantiation-time trait-bound checking and `where T: Trait` clauses), generic `struct<T>` / `struct<T, const N: usize>` / `enum<T>` (with turbofish `Opt::<i32>::Some(x)` and concrete `impl Opt<i32>`), `Self` type inside `impl`, associated constants (`impl T { const C: i32 = ...; }`), built-in `Option<T>` / `Result<T, E>` prelude (with `.is_some()` / `.is_none()` / `.is_ok()` / `.is_err()` / `.unwrap()` / `.unwrap_or(d)`), endian conversions (`u32`/`u64::from_le_bytes`, `from_be_bytes`, `.to_le_bytes()`, `.to_be_bytes()`, with single-use `[u8; 4/8]` SROA forwarding), integer methods (`.wrapping_add` / `.wrapping_sub` / `.wrapping_mul` / `.wrapping_neg` / `.saturating_add` / `.saturating_sub` / `.rotate_left` / `.rotate_right` / `.swap_bytes` / `.abs` / `.clamp` / `.count_ones` / `.leading_zeros` / `.trailing_zeros` / `.min` / `.max`), `const`, `static`, `struct`, `enum`, `trait`, `impl` / `impl Trait for Type` (`self`, `&self`, `&mut self`), `pub`, inline `mod` / multi-file `mod foo;` / `use`, capturing & non-capturing closures (`let f = |a: i32| a + bias;`), `?` early-return propagation on tagged enums, `print!`, `println!`, `matches!`, `assert!`, `assert_eq!`, `assert_ne!`, byte literals `b'a'`, and byte-string literals `b"..."`.
- **Ownership / safety**: Lexical scoping & shadowing, `mut` tracking, delayed single-assignment immutable `let`, branch-sensitive uninitialized-read checks, use after move for non-Copy structs, `&mut self` mutability enforcement, `&mut self` receiver/argument aliasing checks, and deterministic move-aware LIFO `Drop` / RAII destructors.
- **HLS directives**: `#[hw]`, `#[pipeline]`, `#[unroll]`, `#[stream]`, and `cf_q8_8_mul` / `cf_q16_16_mul` / `cf_q15_sat_add`.

## Historical benchmark vs. `rustc 1.100.1`

The following measurements and optimization notes describe the former C99 emitter. Run `python3 bench/bench_rust_vs_rustc.py` to measure the current pipeline.

All 15 unmodified zero-crate workloads in `bench/rust/` produced byte-for-byte identical stdout across `cfabric` JIT, `cfabric -o`, `rustc -C opt-level=0`, and `rustc -O` (`-C overflow-checks=no`) on Apple Silicon (warmed-up median of 5 runs):

| Workload | Output | `cfabric` compile | `rustc -O` compile | `cfabric` run | `rustc -O` run | Ratio (`cf/rsO`) | `cf` / `rsO` bin |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| `crc32.rs` | `2611773908` | 5.4 ms | 102.3 ms | 11.6 ms | 7.8 ms | 1.49× | 48 KB / 426 KB |
| `chacha20.rs` | `2260440712` | 6.5 ms | 109.1 ms | 49.4 ms | 27.2 ms | 1.82× | 48 KB / 426 KB |
| `bf.rs` | `22000` | 5.3 ms | 106.5 ms | 5.8 ms | 7.2 ms | 0.81× | 48 KB / 426 KB |
| `fnv1a.rs` | `2128` | 6.4 ms | 104.6 ms | 2.9 ms | 7.3 ms | 0.40× | 48 KB / 426 KB |
| `adler32.rs` | `14416` | 6.5 ms | 104.0 ms | 3.9 ms | 7.2 ms | 0.54× | 48 KB / 426 KB |
| `sha256.rs` | `451577199` | 6.5 ms | 116.6 ms | 24.4 ms | 22.0 ms | 1.11× | 48 KB / 426 KB |
| `micro_grep.rs` | `10000` | 5.4 ms | 102.9 ms | 6.0 ms | 6.7 ms | 0.91× | 48 KB / 426 KB |
| `lz77_mini.rs` | `9275000` | 6.9 ms | 106.5 ms | 6.3 ms | 7.4 ms | 0.85× | 48 KB / 426 KB |
| `base64.rs` | `3713215344` | 6.4 ms | 104.3 ms | 6.3 ms | 6.7 ms | 0.93× | 48 KB / 426 KB |
| `md5.rs` | `3147008614` | 6.3 ms | 113.0 ms | 10.7 ms | 9.9 ms | 1.08× | 48 KB / 426 KB |
| `quicksort.rs` | `1918917466` | 5.6 ms | 107.1 ms | 10.2 ms | 10.6 ms | 0.96× | 48 KB / 426 KB |
| `le_codec.rs` | `1712029248` | 6.0 ms | 106.0 ms | 8.7 ms | 6.5 ms | 1.34× | 48 KB / 426 KB |
| `siphash.rs` | `3408277992` | 6.8 ms | 115.9 ms | 7.0 ms | 8.4 ms | 0.83× | 48 KB / 426 KB |
| `poly1305.rs` | `178284247` | 6.4 ms | 117.6 ms | 6.3 ms | 7.4 ms | 0.86× | 48 KB / 426 KB |
| `xoshiro256.rs` | `121605176` | 6.1 ms | 105.7 ms | 5.9 ms | 8.7 ms | 0.68× | 48 KB / 426 KB |

### Optimization Notes

- **`bswap32`/`bswap64` `rev` fix** (`src/arch/bitstream_arm64.c`): `arm64_match_bswap32_term` and `arm64_match_bswap64_term` previously compared `OP_CONST`'s pool index (`n->imm`) instead of `g_cf.consts[n->imm]` and missed `OP_AND_IMM`. Fixed via `arm64_const_eq()` / `arm64_and_mask_eq()` and added `arm64_skip_bswap_tree()` so dead intermediate shift/mask/or nodes are skipped (`le_codec.rs` `val.swap_bytes()` collapsed from 10 instructions to 1 `rev w9, w1`).

- **Self-contained executables for Rust** (`hosted_image_language()` in `src/main.c`): adding `CF_LANG_RUST` alongside `CF_LANG_C` bypasses external `clang` / `ld64` / `codesign` and uses CFabric's built-in Mach-O/ELF emitter + ad-hoc `mx_codesign`, cutting `-o` compile time from **`43–48 ms` → `5.4–6.5 ms`** (**~8× faster**, **18–21× faster than `rustc -O`**).
- **`crc32.rs` (`1.87×`, `8.7 ms`)**: `c5b12c8b` extended `pass_loop_unroll` in `src/ir/opt_unroll.inc` to handle `OP_BR_CMP_IMM`, `CC_LO`/`CC_HS`, `OP_UXTW` `u32` counters, and bottom-tested `OP_FFLOP_RD` latches (**−26%** from `11.6 ms`).

- **`siphash.rs` (`0.83×`), `poly1305.rs` (`1.03×`), `xoshiro256.rs` (`0.90×`)** were closed in `c08da8f5` by iterating `pass_sroa` up to 4 times in `src/ir/opt.c` and bumping the `cf_batches_object_ir()` `OP_MEM_BLOCK` threshold from `> 4` to `> 64` bytes in `src/frontend/c/c_synth_expr.inc` and `src/frontend/c/c_synth_init.inc` (un-blocking SROA in `-o` binaries on ARM64).
- **Local dead-`OP_FFLOP_WR` elimination** in `pass_dce` (`src/ir/opt.c`) removes unconditionally overwritten Flip-Flop slot writes within a basic block (no intervening `OP_FFLOP_RD`, branch, label, or call). This also shrunk generated FPGA Verilog by 27% on `rs_sum_sq`/`py_sum_sq`/`d_sum_sq`/`mojo_sum_sq` (`3987B` → `2904B`).
- **`chacha20.rs` (`1.81×`)**: do *not* promote `s[16]` ahead of `Quarter q` (spills `q` from `x2..x5` to the stack and regresses badly).
- **`crc32.rs` (`2.54×`)**: inner loop is already a 9-instruction branchless `csel` loop; `rustc -O` wins by unrolling the 8-iteration bit loop.
- **`le_codec.rs` (`1.94×`)**: contiguous 4-byte/8-byte LE/BE loads are fused into unaligned `ldr` (+ `rev`); remaining gap is shared C/IR/ARM64 backend overhead.
- **SROA register-pool budget**: `pass_sroa` uses a per-pass cap (`sroa_int_bud`/`sroa_fp_bud` in `src/ir/opt_sroa.inc`). Subtracting *all* live `OP_FFLOP_RD`/`OP_FFLOP_WR` slots regresses `siphash24` (`promoted=0`) because it already has ≥6 live locals before SROA runs; any future cumulative cap should track only *SROA-added live* slots.

## Limitations

No Cargo/crates, `std`, lifetimes/NLL, or `dyn Trait` (multi-arm `macro_rules!`, `panic!`, `todo!`, and `unimplemented!` are supported).
