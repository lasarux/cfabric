# Changelog

All notable changes to CFabric are recorded here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project uses
[Semantic Versioning](https://semver.org/).

## [1.2.0] - 2026-12-06

### Added
- **24 Micro-Language Frontends (`src/micro/`)**: Added **Odin** (`.odin` / `--lang odin`), **D** (`.d` / `--lang d`), **Ada** (`.adb`, `.ads` / `--lang ada`), and **Mojo** (`.mojo` / `--lang mojo`), bringing the experimental micro-language family to 24 frontends.
- **Verilog-2001 FPGA HLS & Synthesis Verification**:
  - `src/fpga/verilog.c`: Split basic blocks on `OP_MEM_LD`/`OP_MEM_ST` for multi-cycle memory ordering, handled `OP_STR_ADDR` and `OP_EXTERN_CALL`, and connected testbench memory + `data_arena` preloading.
  - Verified **55/55** micro-conformance kernels (`tests/test_micro_conformance.py`) across native execution and Verilator simulation, **6/6** FPGA HLS kernels (`tests/test_fpga_hls.py`), and **4/4** Yosys synthesis checks (`tests/test_fpga_synth.py`).
- **IR & Optimization Correctness Suites**: Added `tests/test_ir_invariants.py` and `tests/test_opt_correctness.py` (A/B `-O0` vs `-O2` verification across 11 optimization categories).
- **Reproducible Benchmark Harness (`benchmarks/run_benchmarks.py`)**: Added per-phase compiler timing (`parse`, `ir_gen`, `opt`, `codegen`) and `benchmarks/results.json`.
- **Release Readiness Report (`docs/M10_RELEASE_READINESS.md`)**: Published final architecture overview, supported language matrix, compiler target matrix, conformance results, FPGA validation results, and known limitations.

### Fixed
- **`src/frontend/c_synth.c` (`OP_MUX` ARM64 miscompilation)**: Disabled `can_mux_branch` on ARM64 (matching `ARCH_RV64` and `ARCH_XTENSA`), fixing `while` + `else if` + `break` (`binary_search`) miscompilation at both `-O0` and `-O2`.

## [Unreleased]

### Fixed

- **`long` is still 16-bit at run time on the PDP-11** (and on the Z80, 6502
  and 8086): the type system says four bytes and storage/layout follow that,
  but the IR carries values in 16-bit wires, so arithmetic above 65535 is not
  computed correctly. Fixing it needs the wide-integer lowering to work with
  16-bit limbs; the PDP-11 backend itself has all the pieces (`ADC`/`SBC`
  chains, `MUL`'s 32-bit product, `ASHC`).

- **Signed division by a constant on 16-bit targets**: the Granlund-Montgomery
  strength reduction picked the 64-bit magic unless the target was ILP32, so
  `x / 100` on the 8086 and PDP-11 divided by a 64-bit magic through a 16-bit
  high-multiply and returned the wrong quotient (e.g. 2121 / 100 == 20). The
  magic width now follows the target word size (16/32/64), and the divisor is
  bounded to the target's signed range. Covered by a `div_const` case in
  `tests/test_8086_emu.py` and `tests/test_pdp11_emu.py`.

### Changed

- **V frontend build time**: builtin declaration lookup now caches the
  `vlib/builtin` file list and source text and memoizes searches, the
  independent C header-bridge units compile concurrently, and vlib C link
  sources are compiled in the background during code generation and
  substituted as objects at link time. Building VTK Calc on macOS ARM64 fell
  from 6.73 s to 1.13 s (median of 10), 2.42× faster than reference V 0.5.3 in
  the same session. See [`docs/performance.md` §6.7](docs/performance.md#67-v-frontend-vtk-calc).

### Added

- **Digital PDP-11 target (`--arch=pdp11`)**
  (`src/arch/bitstream_pdp11.c`, `src/arch/pdp11_enc.c`, `src/arch/bm_pdp11.c`,
  `tests/pdp11_run.c`, `tests/test_pdp11_emu.py`, `docs/pdp11-target.md`).
  Compiles the 16-bit integer C subset to PDP-11 machine code as a flat image
  loaded at `01000`, with a 7-word startup stub and DL11 console I/O at
  `177560h`-`177566h`, so images run on hardware, under SIMH, and in the
  in-tree interpreter. The operand model is the eight PDP-11 addressing modes,
  so most IR operations become one instruction with a memory source; EIS
  (`MUL`/`DIV`/`ASH`/`ASHC`/`XOR`/`SOB`) is used, signed division/remainder
  call a small emitted helper because hardware `DIV` is unsigned, and booleans
  materialize after the branch because PDP-11 `MOV` sets `N`/`Z`, and `RTS`
  restores its link register from the stack. `-o *.lda` writes a DEC
  absolute-loader image that SIMH's `load` reads directly, and the startup
  stub waits for the console transmitter to drain before `HALT`. New opt-in
  The emitter takes the ISA's cheap encodings unconditionally: `MOV @slot,R0`
  for a plain pointer dereference, `TST slot` before a branch, `CLR` for a
  zero constant, `INC`/`DEC` for +/-1, which cuts 3.5-3.7% off representative
  images. `.sav` output is an RT-11 memory image whose stub returns through `EMT 350`
  and whose console I/O uses `EMT 340`/`341`, the monitor's `.TTYIN`/
  `.TTYOUT`. New opt-in `make test-pdp11` (60/60 encoder vectors, 35 programs
  at `-O2` and `-O0`, the same 35 as RT-11 images with EMT calls, and the same
  35 on SIMH's independent `pdp11`, which caught the `MOV`, `CMP` and `RTS`
  semantics during development). `make pdp11-mandelbrot` renders the set on a
  VT52-class terminal in 6.6 fixed point.

- **SQLite 3.55 amalgamation builds unmodified**
  (`tests/test_sqlite.py`, `tests/sqlite/smoke.c`, `docs/sqlite.md`). The
  9.8 MB single-file `sqlite3.c` (276,609 lines, 3,390 macros) now compiles to
  a hosted Mach-O object on macOS ARM64 with `--grow-buffers` and two VFS
  defines, links against the system libc, and passes a differential smoke test
  (in-memory + file-backed database, prepared statements, transactions, blobs,
  `integrity_check`) with output identical to a clang build. The upstream
  `shell.c` CLI also compiles with CFabric and matches a clang-built shell in a
  scripted session (`.schema`, `.dump`, `.backup`, `.open`, integrity check).
  New opt-in `make test-sqlite`. The amalgamation also exposed missing
  virtual-header declarations that are now provided: `fchown`, `symlink`,
  `gethostname`, host-width `dev_t`/`ino_t`/`nlink_t`,
  `EBUSY`/`ENOLCK`/`ENOTSUP`/`EOPNOTSUPP`/`ENXIO`/`EOVERFLOW`,
  `struct flock` + `F_GETLK`/`F_SETLK`/`F_SETLKW`/`F_RDLCK`/`F_WRLCK`/`F_UNLCK`,
  `utimes`/`futimes`, `struct rusage`/`getrusage`/`RUSAGE_*`,
  `FILENAME_MAX`, `nanosleep`, Darwin's `__uint32_t`, and a Darwin
  `<sys/mount.h>` (`struct statfs`, `statfs`, `fstatfs`, `MNT_*`).

- **Intel 8086 / MS-DOS real-mode target (`--arch=8086`)** (`src/arch/i8086_enc.c`,
  `src/arch/bitstream_8086.c`, `src/arch/bm_8086.c`). Emits flat `.COM` images
  loaded at `0100h` with `CS = DS = ES = SS`, and small-model MZ `.EXE` images with
  separate code and data/stack segments, a startup stub, 16-bit frames and pointers,
  and `INT 21h` console calls (`putchar`, `getchar`, `exit`). Runs in
  DOSBox/DOSBox-X/FreeDOS; tested by a real-mode QEMU boot shim
  (`tests/test_8086_emu.py`, `make test-8086-emu`) and under DOSBox
  (`tests/test_8086_dosbox.py`, `make test-8086-dosbox`). See
  [`docs/dos-8086-target.md`](docs/dos-8086-target.md).

- **Universal static linker (`--linker=cfabric`)** (`src/link/`). CFabric can
  now link ELF32/ELF64 objects and `ar` archives itself instead of invoking the
  system linker, with one target-independent core and per-target relocation
  appliers (IA-32, AArch64, RISC-V 64). It writes static ELF executables, so it
  replaces `ld` for Multiboot kernels and bare-metal images and works when
  cross-linking. `--linker=system` (the default) keeps the old behaviour.
  Archive members are pulled lazily like `ld`, and `--defsym=NAME=VALUE` plus
  `--keep-section=NAME` cover the common linker-script needs. BeOS Lite's
  kernel links and boots entirely through CFabric this way.
  Covered by `tests/test_linker.py`; see [`docs/linker.md`](docs/linker.md).

- **IA-32 struct-by-value ABI** (`src/frontend/c/c_synth.c`,
  `src/arch/bitstream_x86.c`). Struct arguments now follow cdecl: the caller
  pushes the struct's bytes on the stack and the callee receives the address of
  those bytes, so CFabric and GCC/libgcc agree in both directions (previously
  CFabric passed the address as a single word, which only worked between two
  CFabric-compiled functions). Covered by `tests/test_struct_abi.py` for all
  four CFabric/GCC caller/callee combinations.

- **x86-64 `long double` (x87 80-bit)**
  (`src/ir/cfabric_ir.h`, `src/frontend/c/c_synth.c`,
  `src/arch/bitstream_x64.c`). On x86-64 SysV, `long double` is now the
  native x87 extended type in a 16-byte object (`LDBL_MANT_DIG == 64`)
  instead of an alias for `double`. Arithmetic, comparisons, truth tests and
  conversions to/from `float`, `double`, `int64_t` and `uint64_t` are lowered
  to x87 instructions via the new `OP_X87`; `isnan`/`isinf`/`isfinite`/
  `signbit` read the 80-bit layout. The SysV memory-class ABI passes
  arguments in the stack argument area (16-byte aligned) and returns in
  `st(0)`, and variadic definitions read it from `overflow_arg_area`.
  `<float.h>` now reports the x87 `LDBL_*` limits and
  `__SIZEOF_LONG_DOUBLE__` is 16. Covered by
  `tests/programs/45_long_double.c` and the native interop test in
  `tests/test_tooling.py`.
- **x86-64 ELF object TLS** (`src/arch/object.c`, `src/arch/bitstream_x64.c`).
  `_Thread_local` definitions now emit `.tdata`/`.tbss` sections with
  `STT_TLS` symbols, and accesses use initial-exec relocations
  (`@gottpoff` plus `%fs:0`) for both defined and imported TLS. This makes
  thread-local storage work in `-c` objects, `--exe` executables and
  `-shared`/`-fPIC` libraries, isolated per thread. Covered by
  `test_x64_object_tls` in `tests/test_tooling.py`.
- **x86-64 JIT per-thread TLS** (`src/runtime.c`,
  `src/arch/bitstream_x64.c`). Defined `_Thread_local` globals now live in a
  private per-thread block in JIT mode (one block per compilation unit,
  allocated lazily on first access and registered with a pthread key) instead
  of the shared data arena, so threads and units no longer share thread-local
  state. Covered by the pthread isolation check in `test_x64_tls` and the
  multi-unit check in `tests/test_libcfabric.py`.
- **x86-64 object-IR batching** (`src/arch/bitstream_x64.c`,
  `src/ir/codegen.c`). Setting `CF_OBJECT_JOBS` now batches hosted x86-64
  object compiles: each function batch is optimized, allocated and emitted
  before the next is loaded, so a translation unit can exceed the 16-bit
  `MAX_NODES` wire space. The emitter is split into start/batch/finish, and
  text sections are written in final code order because batches follow body
  order rather than core-id order. `test_pipelined_object` now covers
  x86-64.
- **`--overflow-checks`: runtime signed-integer overflow traps
  (`src/frontend/c/c_synth.c`, `src/arch/bitstream_wasm.c`)**. Signed `int` and
  `long long` `+`, `-`, `*`, `/`, `%`, unary `-`, `++`/`--` and compound
  assignment now check their result and trap via `OP_BREAKPOINT`
  (`int3`/`brk`/`ebreak`, `unreachable` on wasm) instead of silently wrapping.
  The 32-bit check is `SXTW(r) != r`; 64-bit add/sub use the sign-bit test,
  64-bit multiply compares `SMULH` with the sign extension of the low half, and
  `-INT_MIN` compares against the minimum. `INT_MIN / -1` and `INT_MIN % -1`
  are guarded *before* the division (x86-64 `idiv` faults on them), and the
  same flag also traps division/remainder by zero and shift counts that are
  negative or at least the operand width (undefined for signed and unsigned
  alike; ARM64's `sdiv`/`udiv` return 0 instead of faulting). On hosted targets
  the trap first writes `cfabric: <reason> in <func> at line <n>` to fd 2 via
  an `OP_EXTERN_CALL` to `write`, so bare-metal and Verilog output stay
  runtime-free. Unsigned arithmetic is never checked (wrapping is defined),
  the SIMD reduction templates are skipped under the flag (they emit their own
  arithmetic), and the default semantics are unchanged when the flag is off.
  Verified by a 1704-case boundary sweep (`INT_MIN/INT_MAX` and
  `LLONG_MIN/LLONG_MAX` pairs for add/sub/mul/div/mod/neg) and by
  `tests/test_correctness_fixes.py`.

- **`--timing`: static timing analysis (`src/ir/timing.c`)**. Two relaxations
  over the flat netlist between sequential boundaries report, per IP core, the
  setup critical path (`Long`, max arrival) and a hold proxy (`Short`, min
  arrival seeded only at Flip-Flop reads; `0` is a direct flop-to-flop copy),
  plus an `Fmax` estimate from `--timing=<ns>` (default `1.0` ns per latency
  unit) and the op chain on the critical path. Latencies reuse
  `cf_op_latency()` with Flip-Flop pins, constants, address materialization and
  control pins at zero and `+8` for spills. `--netlist --timing` annotates each
  wire with `long=` / `short=`. An `Attrib` column attributes every unit on the
  critical path to an op family (`fpdiv`/`div`/`call`/`mem`/`mul`/`alu`/`spill`,
  summing to `Long`), so a deep path names its cause instead of just its depth;
  `Work` (total latency) and `ILP` (`Work / Long`, ~1 = latency-bound, high =
  throughput-bound) complete the structural picture, and `Hot` (with
  `--heatmap`) reports the deepest hot path (heat within two orders of the
  core's peak) so a long cold path is not mistaken for a hot one.
  `tools/gap_diff.py` parses the table and adds a
  `CRITPATH(hot=…,top=<family>)` root-cause tag (and a `timing` JSON field) to
  hotspots whose hot path is at least `CRITPATH_MIN` units deep, so a long
  cold path is not prioritized. Covered by
  `tests/test_timing.py` and a `timing-arm64` golden mode. The model is
  relative (no clock skew or gate delays), not timing signoff.

- **Integer constant rematerialization (`src/ir/pnr.c`,
  `src/arch/bitstream_arm64.c`)**. A spilled integer `CONST` is no longer
  stored to and reloaded from a frame slot: the value is re-materialized at
  each use as a `mov` immediate. This is always safe because a constant has no
  liveness, and it removes 12 constant spills across the corpus (`sudoku_dlx`
  shrinks by 64 B). `CF_NO_REMAT=1` still disables rematerialization.

- **Combined byte-scan vectorisation (`V9` in `src/frontend/c/c_synth.c`)**.
  `s += a[i]; hits += (a[i] == K);` over a `u8` array now shares one loaded
  vector: the sum widens with `OP_VPADAL`, and the hit count masks the bytes
  (xor with the splatted key, compare-to-zero) and widens that with `OP_VPADAL`
  too, recovering the count with an exact `/255`.  On a 2 GB scan: **2.17 s ->
  0.25 s**, against Clang `-O3`'s 0.45 s (best of 3); the 0..200-length
  remainder path is verified element-for-element against Clang.

- **Byte-sum SIMD widening (`OP_VPADAL`, `src/frontend/c/c_synth.c`,
  `src/arch/bitstream_arm64.c`)**. `u8` reductions were excluded from the SIMD
  matcher because byte-lane `VADD` wraps, so they fell to the 32-byte SWAR
  template. A fused widening accumulate adds four consecutive source bytes into
  each 32-bit accumulator lane (`uaddlp` + `uadalp` on ARM64), so a byte lane
  cannot overflow, and a `u8` sum with an `int`/`unsigned`/`long` accumulator now
  vectorises on ARM64. On a 2 GB byte-sum kernel: **2.16 s -> 0.10 s** (21x),
  from ~43x Clang `-O3` down to ~2x, identical checksum. x86-64 keeps the SWAR
  path (no register outside its allocator pools for scratch). "Byte Sum N=1M" is
  now a `bench/benchmark_vs_clang.py` kernel.

- **Multiple-include fast path (`src/frontend/c/c_lexer.c`)**. A header whose
  first directive is a classic `#ifndef X` / `#define X` guard (or
  `#pragma once`) is recorded in the include cache, and a repeat include is
  skipped without reading or preprocessing it once the guard is defined. The
  guard is accepted only when it wraps the whole file (balanced, no
  `#else`/`#elif` at its level, only comments after `#endif`) and the record is
  revalidated against `(mtime, size)`. Skipping keeps diagnostics exact because
  the line map is a delta between source and pp lines, both of which advance by
  one for the directive.

- **Bulk string-literal capture, literal dedup and `strlen` folding**
  (`src/frontend/c/c_lexer.c`, `src/frontend/c/c_synth.c`). Ordinary literal
  runs are copied with one `cf_store_literal` per `strcspn` run instead of one
  per byte; identical literals share one `str_pool` slot (and one runtime
  address); `strlen("literal")` folds to its length when the name resolves to a
  declared extern and no user core shadows it.

- **Small `OP_MEM_BLOCK` unrolling
  (`src/arch/bitstream_{arm64,x64,rv64}.c`)**. Blocks of at most 64 bytes are
  unrolled with immediate offsets (ARM64 `ldp`/`stp`, x86-64 8-byte moves, RV64
  `ld`/`sd`) instead of paying for loop setup.

### Fixed

- **`&local` hidden behind a macro (`src/frontend/c/c_synth.c`)**. The
  address-taken prescan only accepted `&ident`, so SQLite's
  `getVarint32(&aKey[idx], serial_type)` -> `(u32 *)&(serial_type)` expansion
  was invisible to it; the local stayed a Flip-Flop and synthesis rejected the
  address-of with "cannot take address of non-memory expression". The prescan
  now also accepts `&(x)` and `&((x))` (exactly the parenthesized identifier,
  not `&(a+b)`), so the local is stack-allocated from the start. Covered by
  `tests/programs/48_macro_address_of_local.c`.

- **Parenthesized array declarators (`src/frontend/c/c_decl.c`,
  `src/frontend/c/c_synth.c`)**. A declaration such as
  `static const char *(azHelp[])` (used by the SQLite shell) failed with
  "expected ')' after declarator name": the declarator parser stopped at the
  `[` inside the grouping parentheses.  The array suffix is now applied to the
  type before the closing `)`.  Covered by
  `tests/programs/49_parenthesized_array_declarator.c`.

- **RV64 `OP_MEM_BLOCK` copied 8 of every 16 bytes
  (`src/arch/bitstream_rv64.c`)**. The 16-byte loop emitted one 8-byte
  load/store pair per iteration while advancing the cursor by 16 and counting
  `size >> 4` iterations, so a block larger than 64 bytes copied only half its
  bytes. It now emits both halves; `tests/rv64/rv64_bodies.h` gains a 128-byte
  aggregate-copy kernel (RV64 differential suite 25/25).

- **`VEC_I8x16` `VADD`/`VSUB` encodings (`src/arch/bitstream_{arm64,x64}.c`)**.
  ARM64 fell through to `fadd.2d`/`fsub.2d` and x86-64 to `addpd`/`subpd` for
  byte lanes; both now emit `add/sub.16b` and `paddb/psubb`.

- **`CF_INLINE_DEBUG=1` inliner trace (`src/ir/opt.c`)**. Prints, for every
  inlining query, the caller and callee, the callee's live node count, loop
  count, callsite count, callsite heat and whether it has calls, followed by
  the decision. This is what answered "why is `dlx_uncover` not inlined into
  `dlx_search`": it is, at every hot site (`heat=100`); the remaining calls are
  cold-site copies, so inlining is not the DLX gap.

### Experiments

- **Induction-variable strength reduction (`src/ir/opt.c` Pass 4b2, gated by
  `CF_IV_SR`).** A `MUL(iv, invariant)` inside a loop with a unit-step
  induction variable is rewritten to an additive induction variable
  (`t = k*iv` maintained as `t += k`), which is what Clang does to FFT's
  `k*n`. FFT improves from 1.10x to **1.06x** vs Clang (0.71 ms vs 0.67 ms,
  identical checksum) and native tests stay 40/40. However the full 19-kernel
  matrix measured **0.891x** geomean against **0.881x** without it - within
  per-kernel noise but not a proven corpus win - so it is left behind the
  `CF_IV_SR` gate rather than enabled by default. A companion
  `CF_CONST_HOIST` hoists loop-invariant `OP_CONST` values into a Flip-Flop
  slot (materialised once in the preheader instead of reloaded per use); on FFT
  it adds ~0.5% on top of IV strength reduction (0.714 vs 0.718 ms median) and
  is likewise gated.

- **Runtime-trip 2x loop unrolling (`src/frontend/c/c_synth.c`, gated by
  `CF_UNROLL_RT`), measured and reverted.** A "Case D" in the `for` lowering
  duplicated any call-free body whose condition is a pure loop-invariant
  comparison (`i < n`, `i != n`), with an exact remainder exit between the two
  copies, per-copy `break`/`continue` labels and a one-level depth cap. It was
  aimed at the Sudoku DLX gap: on `propagate_grid` it took the netlist from
  **379 to 554 nodes, exactly matching `clang -O3`'s 554**. But DLX only moved
  ~1.5% (median 6.99 -> 6.88 ms, inside the ±5% run noise), 3-Body was neutral,
  and code size doubled - so the loop overhead it removes is not what
  separates CFabric from Clang there. Correctness held (40/40 native tests with
  the gate on), but with no corpus win the code was reverted.

### Changed

- **Boolean branch sinking and compare-and-branch fusion (`src/ir/opt.c`)**.
  An inlined predicate leaves `if (pred())` testing a MUX tree of comparisons,
  so the value is materialised as 0/1 and then compared against zero. When one
  MUX arm is the constant that decides the branch, the branch is split into two
  branches on the selector and the other arm; each leaf comparison then fuses
  into `BR_CMP` / `BR_CMP_IMM` / `BR_FCMP`, exactly as the same expression
  written directly in an `if` would be. Slot values written earlier in the same
  basic block are forwarded into the branch, and `(x != 0)` / `(x == 0)`
  normalisation is stripped (inverting the branch for the latter).

- **Read-only by-value aggregate parameter demotion
  (`src/frontend/c/c_synth.c`)**. The prologue copies every struct parameter
  into the callee's frame. When the body never writes that copy, never lets its
  address escape, and makes no call or store that could observe the caller's
  object, reads are redirected to the caller's object and the copy stores are
  dropped. `pixel_draw()`'s clip test is the Punity hot path.

- **Sub-width store-to-load forwarding and stack-base canonicalisation
  (`src/ir/opt.c`)**. Load-CSE matches re-materialised `OP_STACK_ADDR` nodes by
  frame offset instead of wire id, and forwards a narrower integer load from a
  wider store at the same address by re-extending it to the load's own
  signedness.

- **16-byte masked-blit SIMD template (`src/frontend/c/c_synth.c`,
  `OP_VCMPEQZ`)**. The byte-wise conditional blit
  `*dst = *src ? *src : *dst; src += ss; dst += sd;` (and the constant-colour
  `? mask :` form) now runs 16 bytes per iteration when both pointer steps are
  exactly +1 and the destination does not overlap the source from above;
  otherwise a runtime guard falls back to the scalar loop. The ternary becomes
  a lane mask from the new `OP_VCMPEQZ` (NEON `cmeq.16b`, SSE2 `pcmpeqb`) fed
  to the existing bitwise vector selects. The counted-loop matcher also accepts
  `!=` loop conditions now, and hflip's -1 source step stays scalar.

- Punity 2D+DSP benchmark: **1.39x -> 0.77x vs Clang -O3** (10.81 vs 14.00 ms,
  faster than Clang); corpus geometric mean 0.881x (0.908x before).
  Verified with
  `tests/run_tests.py` (native and wasm), the IR invariant and
  optimisation A/B suites, and `tools/run_suites.py`.

### Added

- **Six more adapted algorithms from AllAlgorithms/c
  (`examples/allalgorithms/`)**, each with a deterministic workload and a
  `<checksum> <ms>` line that matches Clang `-O3` bit for bit:
  `huffman_encoding.c` (recursive min-heap, bit packing, a pointer walk on
  decode), `bitonic_sort.c` (compare-exchange network whose swap condition is
  a coin flip), `radix_sort.c` (per-decimal-digit counting sort, renamed
  `radixSort()` because BSD libc already declares a `radixsort()`),
  `n_queens.c` (backtracking with three early-exit board scans per placement),
  `matmul.c` (dense `double` i-j-k product, a small leaf that is inlined into
  `main`) and `trie.c` (26-way pointer arrays, recursive delete).  They join
  the existing five under `tools/gap_diff.py --examples`.

- **Branch-entropy view and example scan in `tools/gap_diff.py`**.  The
  `[PGO] Branch Entropy Report` was printed by `--profile-use --heatmap` but
  never read back, so the corpus-wide picture had no entropy dimension.  The
  scan now parses it, summarises each hotspot's branches by class, flags the
  hard-to-predict branches that execute inside the hot loop with a
  `BRENTROPY(exec=…,H=…)` tag ranked by exposure
  (`(taken + not_taken) × H(p)`), prints them under `--entropy`, and writes
  them to the `--json` report.  `--examples` runs every file in
  `examples/allalgorithms/` as its own table and geomean.  `main` is now kept
  as a hotspot when it holds at least half of the `CritCost`, which is the
  case where the kernel was inlined into it; before, such a benchmark reported
  its setup code as the top hotspot.

- **`pass_loop_entry_peel` (`src/opt.c`)**: hot counted loops that open with an
  `if (iv == 0)` first-iteration test -- the `if (i == 0 || j == 0) tab[i][j] = 0`
  shape in table-filling code -- used to evaluate that test on every iteration,
  on a *taken* branch, and paid a second taken jump from each arm to a shared
  latch.  The pass peels the first iteration into the preheader, drops the now
  dead test from the loop body, and gives each arm that jumps to the latch its
  own copy of the latch so the hot arm falls through.  It is a pure CFG rewrite
  (copied nodes may only reference earlier nodes), needing no alias or range
  reasoning, and is gated on the existing heat model plus the canonical
  `FFLOP_RD iv -> ADD_IMM 1 -> FFLOP_WR iv` back edge.  `CF_PEEL_TRACE=1`
  reports why each candidate loop was or was not rewritten.  Measured with
  `tools/cmp_examples.py` on A/B binaries: exactly one of 29 programs changed
  code, `examples/allalgorithms/knapsack_01.c`, where the hot loop goes from
  19 instructions and 3 taken branches per iteration to 16 and 1, and runtime
  drops **10.5 -> 7.6 ms (1.50x -> 1.09x vs clang -O3)**; the other 28 are
  byte-identical.  The example corpus geomean improves from 1.266x to 1.209x.
  No golden-corpus program is affected.

- **V6b SIMD template for shifted-index max/min relaxation
  (`src/c_synth.c`)**.  DP updates of the form
  `dst[w] = max_int(c + src[w - k], cmp[w])`, with `c` and `k` loop-invariant
  scalars, were rejected by every template: the existing min/max matcher
  takes a scalar local and an unshifted index, and the general gates exclude
  the `max_int()` call.  The new template matches that exact token shape
  (plus the commutative addend and a `min` variant) and emits a 32-byte NEON/
  SSE loop that adds a splatted scalar to the shifted stream, min/maxes it
  against the compared stream and stores eight lanes at a time, followed by
  the exact scalar remainder.  The induction variable is advanced inside the
  vector loop so the tail starts at the first unprocessed element; pointer-
  based recovery was unreliable after LICM/CSE rewrote the pointer slots.
  `tests/programs/39_simd_shifted_max.c` pins identical checksums on ARM64,
  x86-64, wasm and RV64 (which takes the scalar path).  On a 4000-element
  kernel CFabric goes from 0.68 ms scalar to 0.11 ms vectorised, matching
  clang `-O3`; only the new test program matches V6b in the whole corpus.

- **Rematerialised stack-field spill reloads (`src/pnr.c`, `src/bitstream_arm64.c`)**.
  PnR spilled short-lived struct-field loads in register-saturated setup code
  (`bitmap_draw_single_` in the Punity benchmark spills 14 such loads per call
  at 245,760 calls/run): each one cost a frame store plus a reload per use.
  Nodes that are `MEM_LD(const_offset)` from a `STACK_ADDR` base are now marked
  `g_cf_remat`; the ARM64 emitter skips their definition and re-executes the
  load at each consumer with the correct sub-word scale, folding the base and
  field offsets into one displacement.  The address is recomputed at the use
  site (the base register's live range ends at the original definition), and
  the variadic call window's `sp` adjustment is compensated.  `CF_NO_REMAT=1`
  disables it for A/B measurement and `CF_PNR_CHECK=1` reports the count.
  Measured with `tools/cmp_examples.py`: Punity's object shrinks by 12
  instructions and the benchmark is consistently ~1.2-1.6% faster; all other
  28 corpus programs compile byte-identically.  Two correctness bugs found by
  the suites while validating it (wrong immediate scale for 32-bit loads; sp
  moved during variadic argument setup) are covered by the existing hosted
  ABI test, which exercises `struct tm` field loads through `localtime_r`.

- **`CF_NO_FP_POOL=1` forces FP constants through the register path
  (`src/bitstream_arm64.c`)**. FP constants normally become a one-instruction
  PC-relative literal-pool load; with this set they materialise via
  `movz/movk` + `fmov` instead - 2-3 instructions, but touching no memory. It
  exists because that machine code was otherwise unreachable, so no test or fuzz
  case ever executed it. Measured on World3: 58 pool loads -> 0 and +112
  instructions for **neutral** time (4.224 -> 4.202 ms, overlapping ranges), so
  clang's preference for zero pool loads is not where its 6% on that benchmark
  comes from.

- **Two-term FMA vectorisation and short-loop vector steps (`src/c_synth.c`)**.
  Two gaps kept the auto-vectoriser away from integrator-style loops:
  - Every template hardcoded a 32-byte or 64-byte step, so a short counted loop
    could never satisfy `iv < bound - (step-1)` and fell straight through to the
    scalar remainder. `simd_step_elems()` shrinks the step to a single 16-byte
    vector when the trip count is a small known constant; long and runtime
    bounds are unchanged.
  - No template matched a two-term update. New **V7** handles
    `dst[i] += x[i]*s1 (+|-) y[i]*s2` and `dst[i] += (x[i] (+|-) y[i]) * s`,
    broadcasting the loop-invariant scalars once, so the body is two fused
    multiply-adds. Applied to `float` and `double` arrays on ARM64 and x86-64.
  - `tests/programs/15_simd_autovec.c` grew vector+remainder coverage for both
    spellings at trip counts 3, 5, 17, 63, 65 and 67 (f32 and f64, stack and
    pointer receivers). cfabric emits 101 SIMD ops there, up from 46, and the
    differential suite matches `clang -O2` on ARM64 and x86-64.
- The vectoriser is now attempted *before* the small-loop unroller. Previously a
  3-trip loop was always unrolled, so it could never reach a vector template.
- **Lane extract/insert ops, `OP_VEXTR` and `OP_VINS` (`src/cfabric_ir.h`,
  `src/bitstream_arm64.c`, `src/bitstream_x64.c`)**. These are the missing half of
  the SIMD op set: until now a value could be broadcast (`OP_VSPLAT`) and reduced
  (`OP_VHSUM`), but no op could move a single lane in or out, so an array held in
  paired vector slots could not serve the non-isomorphic uses that dominate the
  3-Body inner loop (`px[j] - px[i]`, scalar uses, `printf`).
  `OP_VEXTR` lowers to `dup vD.2d, vN.d[lane]` and `OP_VINS` to
  `ins vD.d[lane], vS.d[0]` (plus one `mov vD.16b, vN.16b` when the base cannot be
  coalesced into the destination); x86-64 uses `movhlps`/`movapd`/`pshufd` to
  extract and `movsd`/`unpcklpd`/`insertps` to insert. Both encodings were taken
  from the assembler rather than recalled, and `pnr`/the GPU emitter classify
  `OP_VINS` as vector-producing (`OP_VEXTR` yields a scalar).
  No pass emits them yet, so codegen is unchanged: 15/15 benchmarks compile to
  byte-identical objects before and after.

### Fixed

- **A spilled vector slot silently produced garbage (`src/bitstream_arm64.c`,
  `src/pnr.c`)**. `FFLOP_RD`/`FFLOP_WR` for a 128-bit slot emitted a copy only
  when the slot had a register; on the spill path they emitted **nothing at all**,
  so the reader consumed whatever happened to be in the copy register. There was
  no 128-bit spill form to call: `A_LDR_Q`/`A_STR_Q` did not exist, only the
  64-bit `A_LDR_D`/`A_STR_D`, whose `imm12` scale is 8 rather than 16.
  - Added `A_LDR_Q`/`A_STR_Q` (`0x3DC00000`/`0x3D800000`) with their own address
    helper `a_stack_mem_q`/`a_frame_mem_q`, since the shared `a_stack_mem` scales
    the immediate by 8.
  - `load_fp_op`/`store_fp_dst` now pick the Q form for any wire produced by a
    vector op (`arm_op_is_vec`), and the slot spill path uses it too.
  - `pnr` reserves **two** 8-byte spill units for a 128-bit slot or wire so
    neighbouring slots cannot overlap (`pnr_op_is_vec`); vector slots and wires no
    longer share a unit with the next value.
  - New `CF_NO_VEC_PIN=1` forces every vector slot to spill, which is the only way
    to reach this path from a test. With it set, the previous build and
    `clang -O2` **disagree** on `tests/programs/15_simd_autovec.c` (the bug), and
    this build matches clang exactly. The whole differential suite passes with
    vector spilling forced on every program: 64/64 (32 ARM64 + 32 x86-64).
  - Neutral where nothing spills: 15/15 benchmarks byte-identical.
- **`dst[i] = <float literal>` never vectorised (`src/c_synth.c`)**. V1's fill
  template tested `in_len == 6` for the float-literal and identifier value
  cases, but `arr[i] = 0.0;` is 7 tokens (the semicolon is included in `in_len`),
  so both branches were dead and only `dst[i] = <int literal>` ever matched.
  Bytecode VM's 8-element fill now vectorises (+20 instructions, timing
  unchanged).

### Changed

- **Register file, phase 1 of the "double helix": vector slots may now take the
  combinational strand's tail, and they pin what they take (`src/pnr.c`).**
  Two changes, one kept and one measured and withdrawn on the same day:
  - **Kept:** vector slots now set `pinned_fp_mask`. They previously never did,
    which was safe *only* because `q4..q7` sit outside `ARM_FP_COMB`; a widening
    without the pin would let a combinational wire be handed a register a live
    vector slot already owned. This is a correctness invariant, not tuning.
  - **Reverted:** the pool itself, widened to `q4..q7` + `d24..d30` (11 slots).
    It stayed byte-identical on all 15 benchmarks, which said nothing either way,
    so the question was measured directly with the new `vec=`/`vec_hi=` columns
    of `CF_PNR_CHECK`: `15_simd_autovec.c` creates **seven** vector slots in one
    core and every one of them still colours inside `q4..q7`, because their live
    ranges do not overlap. No program in the 15 benchmarks or the 32-program test
    corpus ever spills a vector slot past `q7` (`vec_hi=0` everywhere), so the
    wider pool was capacity with no consumer. It is not carried; widening again
    is a two-line change once something actually creates overlapping pairs.
  - **Withdrawn:** letting *scalar* slots reach `d24..d30` as a last resort
    before spilling. The reasoning was that a spilled slot costs a store and a
    reload on every access, so stealing a combinational register must win. It
    does not. Measured on Raytracer `shade`, which is FP-saturated:

    | | slot regs | spilled FP slots | comb spills | insns | time |
    |---|---|---|---|---|---|
    | before | `d8..d23` (16) | 7 | 0 | 858 | 2.05 ms |
    | scalar strand crosses | `d8..d30` (23) | **0** | **5** | 1174 | **5.32 ms (+159.7%)** |

    Colouring every slot costs comb five registers in the hot loop, and the
    slots it rescued were the cold ones - so the trade is a large loss even
    though it strictly reduces the spill *count* (7 -> 0 slots, 0 -> 5 comb).
    This is the third measurement in this codebase where a count-based argument
    predicted the wrong direction; a slot must only take a combinational
    register if it is genuinely hotter than the wire that loses it, which needs
    the heat model rather than a tier list.

### Fixed

- **A core could allocate a stack frame 16 bytes too small, corrupting its
  caller's frame (`src/bitstream_arm64.c`)**. `body_frame` was an independent sum
  of the pieces rounded once, while `s_spill_base` and `s_local_mem_base` each
  round *up to 16* on the way, so that padding was never counted. A core could
  therefore place its last local at exactly `frame_size`; the reference case had
  a 368-byte frame and eleven accesses at `[sp, #0x170]` (`strb`, `strh`, `str w`
  on one slot). Writing one slot past the frame lands in the caller's frame.
  Under the JIT that clobbers CFabric's own stack canary: the program printed the
  **correct** answer and the driver then aborted, while `-c` produced a perfectly
  correct object file - which is why nothing in the object path or the benchmark
  suite ever noticed. Found by `tests/fuzz_diff.py` after it gained an `fp`
  family and a knob matrix (int family, seed 13, case 56). The frame is now
  derived from the actual layout (`s_local_mem_base + local_mem_bytes`, rounded,
  plus the variadic area) instead of a parallel sum, with a `CF_PNR_CHECK`
  assertion that locals end inside the frame. **0/15 benchmarks change code** -
  no core in the suite had the padding overflow - so this is a correctness fix
  with no codegen churn.

- **Tooling counted inline data as instructions (`tools/cmp_examples.py`,
  `tools/simd_survey.py`)**. `OP_SWITCH_TBL` jump tables live inside `__text`, so
  otool decodes their entries as `udf` (`#0x30`, `#0x54`, …), and float literal
  pools decode as `.long`. Both were being counted as executed instructions,
  inflating cfabric's totals while clang's jump tables - which sit in a data
  section - were not. Nothing in `src/` emits a genuine `udf`, so both are now
  skipped; padding `nop`s are still counted because they occupy issue slots.
  Effect on cfabric objects: Bytecode VM 278 -> 262, Raytracer 858 -> 788,
  World3 1070 -> 989, 3-Body 866 -> 841, and clang's counts unchanged.
  The qualitative findings survive (Bytecode still emits *fewer* instructions
  than clang, 262 vs 365, while running 1.15x slower), but the absolute ratios
  quoted earlier in this file are inflated by 1-8% depending on how much
  constant data a program carries. Instruction counts remain a weak proxy for
  time regardless: Mandelbrot emits 2.92x clang's instructions and is 8% faster.

- **A misaligned 128-bit spill segfaulted the generated program
  (`src/bitstream_arm64.c`, `src/pnr.c`)**. Found by auditing the claim that the
  previous commit's vec-slot work had "landed as capability" - it had not.
  `s_spill_base` was `s_extra_int_base + num_extra_flops * 8`, i.e. only
  8-byte granular, and a vector slot or wire is 16 bytes accessed with
  `ldr q`/`str q`, which fault on a 16-byte-misaligned address.  Sudoku DLX was
  the one benchmark shaped so that it crashed (segfault, exit 139) under
  `CF_NO_VEC_PIN=1`:
  - round `s_spill_base` up to 16 bytes;
  - **and** give a 16-byte spill an even 8-byte index, which is the part that
    actually mattered: a preceding scalar spill could leave `num_extra_flops`
    or `num_spills` odd, so the value started 8 bytes past a 16-byte boundary;
  - every vector spill address is now verified at frame setup and a misalignment
    is a `cf_die` rather than a runtime segfault.  Reverting the fix reproduces
    the old crash as the diagnostic `spill base 0x78 is not 16-byte aligned`.
  Verified: all 16 benchmarks produce identical checksums with and without
  `CF_NO_VEC_PIN=1`, codegen is unchanged for the other 15 (`0/15 changed`), and
  the x86-64 backend is rebuilt and clean.
- **`cf_op_name` was missing three op names (`src/netlist_dump.c`)**. The table is
  positional, so the absent `VMIN`, `VMAX` and `SWITCH_TBL` entries shifted every
  name from index 93 onward - `OP_VHSUM` printed as `PEEK8`, `OP_SWITCH_TBL` as
  `ATOMIC_LD`, and the tail ops as `?`.  Names are now complete and the table is
  sized from its initialiser with a compile-time check
  (`1 / (array length == OP_COUNT)`), so a future op added without a name fails
  the build instead of silently misattributing names.

### Removed

- **`OP_VEXTR` / `OP_VINS` (`src/cfabric_ir.h`, `src/bitstream_arm64.c`,
  `src/bitstream_x64.c`, `src/pnr.c`, `src/gpu_emitter.c`)**. Added one commit
  earlier as groundwork for paired vector slots, but they have **zero producers**
  (`emit_node(OP_VEXTR/OP_VINS)` appears 0 times in the tree), so the emitter
  cases had never executed and their encodings were only ever checked against the
  assembler textually. With the pairing work closed, nothing will emit them.
  Unreachable and untested code does not stay on `main` - the same rule that
  removed pass 4e and the reciprocal-CSE pass.

### Added

- **`test_vector_spill_path` (`tests/test_tooling.py`)**. Nothing in `tests/`,
  `tools/` or the `Makefile` referenced `CF_NO_VEC_PIN`, so the entire 128-bit
  spill path had no automated coverage - which is how the segfault survived a
  commit that claimed the path was tested. The test compiles a vector-bearing
  program normally and with forced spilling, **fails if the two objects are
  identical** (i.e. if the program stopped exercising the path, rather than
  passing vacuously), and then requires both to print the same result.

### Notes

- **The three remaining slow benchmarks are memory/dependency bound, not
  codegen bound.** Sampling native binaries built from cfabric's own objects
  (`sample(1)`, per-address) locates the hot instruction in each:

  | benchmark | hot instruction | why codegen cannot help |
  |---|---|---|
  | N-S 3D 24^3 | `str d10,[x19,x9,lsl#3]` / `ldr d18,[x19,x10,lsl#3]` | stencil loads and stores of the data array itself |
  | Sudoku DLX | `ldr x9,[x19,x26,lsl#3]` after `ldr x26,[x20,#8]` | two dependent loads: a pointer chase |
  | World3 | `ldr d27,[x5,#0x40]` feeding `fdiv` | data loads feeding divides |

  The only *measurable* divergence from clang in that code was FP constants
  coming from the literal pool (World3: 58 against clang's 0). Forcing the
  register path removes all 58 and measures neutral, so that is not the gap
  either. Consistent with this session's general finding that instruction-level
  differences do not predict this core's time (Mandelbrot emits 2.92x clang's
  instructions and runs 8% faster).


- **The "fourth dimension" (pad 3-element state to 4) was measured and does not
  pay, because the loops it enables are not where the time goes.** The idea was
  sound on paper: a `double[3]` splits as one vector pair plus one scalar
  remainder, so vectorising it saves only 1/3 of the accesses while a padded
  `double[4]` would split as two whole pairs. The 3-Body is literally a 3D
  vector, so promoting it to 4D looked like the fix for three earlier failed
  attempts.

  A padded variant was built by hand (twelve arrays to `[4]`, the padding lane
  zeroed, the two element-wise update loops widened to 4 trips, and the pair,
  energy and checksum loops left at 3 so the pad can never reach the result):

  | | instructions | time | checksum |
  |---|---|---|---|
  | cfabric, 3-element | 674 | 6.394 ms | 18446744073700711904 |
  | cfabric, 4-element padded | 714 | **6.390 ms** | 18446744073700711904 |
  | clang -O3, 3-element | - | 4.787 ms | 18446744073700711904 |
  | clang -O3, 4-element padded | - | 4.761 ms | 18446744073700711904 |

  Padding costs 6% more instructions, changes the checksum by nothing, and moves
  the clock by nothing - for clang too, which already vectorises the 3-element
  form (61 SIMD ops in `bench_kernel`).

  Attribution says why. Deleting the body of `tb_accel` (the `i<j` pair loop with
  its `sqrt` and `1.0/(r2*sqrt(r2))`) takes 6.398 ms down to **1.743 ms**, so the
  pair loop is **~73%** of the runtime and the two element-wise update loops that
  padding and vectorising would actually touch are at most 27%. `tb_accel` is a
  three-element `sqrt`/divide dependency chain, and it is not pad-able: three
  bodies is the algorithmic size, not a layout choice. clang agrees - it emits 61
  SIMD ops in `bench_kernel` and **zero** in `tb_accel`.

  So the 3-Body's 1.34x is dominated by a chain that neither layout padding nor
  2-wide vectorisation addresses. What is left there is an approximation
  (`rsqrt`), which the checksum gate forbids, or an instruction scheduler for the
  dependency chain, which is a different project.

- **Algorithm substitution has no viable first instance in this suite, and P5 is
  closed on evidence.** It was proposed as the only route past ~0.87 geomean,
  on the strength of Floyd-Warshall running 4x faster than clang (0.24x). Reading
  the kernels shows that 0.24x is clang being bad at that loop, not a technique
  that generalises. Every candidate, checked against the actual source:

  | kernel | substitution candidate | verdict |
  |---|---|---|
  | Floyd-Warshall | cache-blocked Floyd | already 0.24x - nothing left to win |
  | N-S 3D `lin_solve` | block the Gauss-Seidel sweep | **unsafe**: the sweep is in place and reads `x[idx+-1]`, `x[idx+-S]`, `x[idx+-S2]` that this same sweep already wrote, so any reordering changes the result and fails the checksum gate |
  | N-S 3D `advect`/`project` | block the order-independent passes | **no gain**: already a forward stream in k-j-i order over a 110 KB working set (fits L2), with reuse distances of one plane (4.6 KB). Blocking a stream does not help |
  | Bytecode VM | direct threading (computed goto) | real but out of reach: needs recognising an interpreter dispatch loop in arbitrary user C and duplicating each case body at each dispatch site. ~19% on one benchmark |
  | Sudoku DLX | none | pointer chasing over a DLX matrix; the cost is the dependency chain |
  | 3-Body | none | it is an O(n^2) pair loop; the fix is width, not algorithm |
  | World3 | none | straight-line table interpolation |

  The measurement that decides it: on N-S 3D, `clang -O3` emits **2880
  instructions of which 378 are vector ops**, while cfabric emits **1150 with
  zero vector ops**. Three of the five benchmarks we lose (3-Body 1.36x, N-S 3D
  1.12x, World3 1.06x) are codegen-shaped - width and register residency - and
  the other two (Bytecode 1.17x, Sudoku DLX 1.12x) are dispatch and memory
  shaped. None is algorithm-shaped.

- **The `-ffast-math` lever on World3 is not reciprocal CSE, and P1 was measured
  and withdrawn.** World3 runs 32% faster under `clang -O3 -ffast-math`
  (3.97 -> 2.68 ms), so it looked like the cheapest available win. Isolating it
  one flag at a time says otherwise:

  | clang flags added to `-O3` | World3 median |
  |---|---|
  | (none) | 3.97 ms |
  | `-freciprocal-math` | 3.49 ms (-12%) |
  | `-ffinite-math-only` | 3.87 ms |
  | `-fassociative-math`, `-fno-math-errno`, `-ffp-contract=fast`, `-fno-trapping-math`, `-fno-signed-zeros`, `-fno-rounding-math`, `-fcx-limited-range` | 3.96-3.99 ms (nothing) |
  | all of the above combined | 3.35 ms |
  | `-funsafe-math-optimizations` alone | **2.82 ms (-29%)** |
  | `-ffast-math` | 2.68 ms (-32%) |

  `-funsafe-math-optimizations` is the real lever, and **no combination of the
  individual flags it decomposes into reproduces it**, so the win depends on an
  interaction (most likely enabling FP reduction vectorisation or branch
  elimination in the interpolation hot path) rather than on any single rewrite.

  A reciprocal-CSE pass was implemented and measured: it rewrote every division
  whose divisor is a float constant (`x / 3.0` -> `x * 0.333...`, folded at
  compile time) plus every divisor with two or more uses, taking World3 from
  **35 divisions to 21** (clang reaches 11) with the checksum unchanged at
  74507. Wall clock moved **+0.4%** - i.e. nothing. Division throughput is not
  this machine's bottleneck; deleting 14 of 35 divisions is invisible.

  The pass was reverted rather than shipped, because an environment-gated
  transform that measures zero is dead code. Two findings are worth keeping: a
  divisor that appears in several divisions is *not* recognisable by wire
  identity, since each use re-reads the variable through its own `FFLOP_RD`
  (grouping needs slot-read CSE first); and `fdiv` on Apple silicon is cheap
  enough that count-based reasoning about it is unreliable - measure, do not
  count.

- **Why paired vector slots are not switched on yet, despite the groundwork.**
  A `double A[3]` could be held as one `vec2` plus one scalar (2 registers
  instead of 3), which is the only way to fit the 3-Body's 36 loop-carried
  doubles into the register file (12 pairs + 12 singles = 24). The lane ops now
  exist and 128-bit spilling is correct, but two structural pieces are still
  missing and neither is a small edit:
  - **Pool width.** Vector slots were capped at `ARM_VEC_PIN[4]` (`q4..q7`, i.e. 8
    doubles). They now also reach `d24..d30`, giving 11 candidates (22 doubles),
    and they pin what they take - but pairing needs ~12 pairs *plus* scalar slots,
    and the remaining candidates are `d8..d15`, the callee-saved FP slot tier.
    Taking those is the trade that was measured twice and reverted both times:
    widening the scalar pool by `d24..d30` turned Raytracer from 2.10 ms into
    5.25 ms, and repeating it in this branch produced 2.05 ms -> 5.32 ms. A vector
    pool has to come out of an allocator that knows which value is hotter, not
    from another tier list.
  - **A value-level vectoriser.** `try_synth_simd_for` matches *memory* access
    patterns (`dst[i] op= src[i]`) with an induction variable. Slots are
    register values, so the update loops would need a pass that rewrites
    slot-to-slot arithmetic, which is a new pass rather than a new template.
    Pairing without it measures worse: `px[k]` becomes `dup` (same cost as the
    `ldr` it replaces) while `px[k] = v` becomes `mov` + `ins` (one more
    instruction than the `str` it replaces), and the win only appears once the
    2-wide arithmetic absorbs the pair.

- **Why the 3-Body kernel is still 1.33x off `clang -O3`, measured rather than
  assumed.** The kernel's `for (i = 0; i < 3; i++)` bodies hold three statements
  (one per component), so no single-statement template applies. A
  multi-statement split was implemented (distribute the loop, one vector loop
  per statement, guarded by a write/read independence check) and then **removed**
  because it measured neutral-to-worse: Navier-Stokes 3D 24^3 grew 1150 -> 1318
  instructions and 5.8 -> 6.5 KB, N-S 64x64 1294 -> 1390 instructions, with no
  wall-clock gain anywhere in the 15-benchmark suite.
  The reason is structural: a 3-trip loop yields only 1.5 vector iterations, and
  because stack addressing is already folded into each scalar load/store
  (`ldr d0, [sp, #off]` is one instruction), halving the access count does not
  pay for the added pointer materialisation, induction-variable recovery and
  scalar-remainder loop. The 99 memory operations per step are not an addressing
  artefact - they are 36 loop-carried doubles living in a 288-byte stack frame.
  Closing the gap requires the arrays register-resident as paired 2-wide vector
  slots (36 doubles -> 12 pairs + 12 singles = 24 registers, which fits the 32
  the file provides), i.e. a vector-slot pool wider than today's
  `ARM_VEC_PIN[4]` and a pairing pass - not a wider scalar step.
- **Straight-line chunk emission was also tried and also loses.** Instead of a
  vector loop plus remainder loop, the chunks for a constant trip count can be
  emitted with no loop control at all (vector chunk, then the exact scalar tail,
  every access folded to `base + immediate`). Implemented, measured, reverted:
  the 3-Body step loop went 209 -> 232 instructions and 6.55 -> 7.35 ms even
  after teaching the ARM64 frame folding to accept `OP_VLOAD`/`OP_VSTORE` bases
  (232 -> 221), because a 3-element array splits as one pair plus one scalar, so
  the saving is only 1/3 of the accesses while the element-2 remainder, the
  `dup` broadcasts (re-done every outer step, since the splat is inside the step
  loop) and their register pressure are all added. Two of the three components
  also re-associated into an extra `fadd`.
  The consistent result across all three attempts is that for 3-element arrays
  the scalar code is already tight: addressing is folded into the load/store, so
  each element update is 3 loads + 2 FP ops + 1 store. Halving that needs the
  values in registers, and pairing them needs lane extract/insert (`OP_VEXTR` /
  `OP_VINS` do not exist) for the non-isomorphic uses such as `px[j] - px[i]`.
  That is the remaining work, and it is a feature branch of its own.
- **Wire fanout is already unrestricted, so there is no win in "letting a node
  drive several nodes".** A wire is its producer's node index; the IR has no
  destination field, so any number of consumers can read one node. Measured on
  the 3-Body kernel: 135 of 493 consumed wires (27%) have fanout >= 2, maximum
  **9**, and `OP_COPY` measures **0**, so nothing is duplicated to satisfy a
  single-sink rule. Inside the 312-node hot loop 65 wires (21%) fan out, 31 of
  them `STACK_ADDR` - one frame base feeding many `[sp, #off]` accesses, which
  is exactly what the ARM64 addressing fold converts into folded immediates.
  `CritCost` deliberately charges each node once (`heat * latency`), since a
  node executes once however many consumers read it. Fusion that requires
  `uses == 1` is not a limitation either: a value read twice cannot be deleted.
  Separately, spilling is not the loop's constraint - the hot loop body holds
  only **1** `REG_SPILLED` node of 312 (15 in the whole core, 9 of them
  single-use in the prologue, executed once per call), so spill-forwarding was
  measured and not worth building.

### Fixed

- **PGO heat maps reported hot kernels as cold (`src/opt.c`)**. Two independent
  defects hid loops in `--profile-use` output:
  - Counters were keyed by the ordinal among *all* labels, so any layout change
    between the training build and the optimized build (heat-driven inlining is
    exactly such a change) remapped every count onto the wrong label — usually
    onto labels that are not loops, which silently disabled propagation.
    `cf_pgo_save()` and `cf_compute_core_heat()` now both key on the ordinal
    among loop headers.
  - Propagation copied only the header's own heat across `[header, back-edge]`
    and never credited unmeasured loops, so a body could stay at the core-entry
    count. Heat is now propagated outermost-first (body = max(measured count,
    inherited heat)) with unmeasured loops inheriting their enclosing trip
    count. On `bench/benchmark_vs_clang.py`'s 3-Body Orbit (200k steps)
    `CritCost` moves from `138,840` to `1.05e10`, 5/5 loop headers bind, and 169
    body nodes land in the `10M+` band instead of 3. The report prints
    `[PGO] N/M loop headers bound to measured counts`.
- **`CritCost` ignored spill traffic** (`src/opt.c`): spilled nodes are charged
  a store+reload (`+8` latency). Previously a 65-spill kernel executing in
  10.5 ms was reported as cheaper than a 1-spill kernel in 6.5 ms. The heat map
  also gained a `Spills` column and now reports the register pool the allocator
  can actually colour (ARM64 `12i 16f` instead of `10i 8f`).

### Changed

- **`pass_sroa()` can now promote arrays and structs at all** (`src/opt.c`).
  The synthesizer materialises a stack base once and `COPY`s it per access, and
  the taint analysis treated any non-memory use of the base as an escape — so
  every array base looked address-taken and `SROA` never fired (a 9-element
  array stayed in the frame no matter how hot). A `COPY` that feeds nothing but
  a direct memory base is now transparent. Promotion is budgeted at half of each
  architecture's register pool, because promoted slices compete with the
  function's own temporaries: promoting 16 slices of a 36-double kernel is a
  1.9x *regression* (12.4 ms vs 6.5 ms) and taking registers away from an
  already-saturated core (`shade` sits at 8/16 fp) turns 2.10 ms into 5.25 ms,
  so 8 is the sweet spot.
- **Triangular counted loops unroll** (`src/c_synth.c`): `for (j = i + 1; j < 3;
  j++)` inside an unrolled outer loop has an affine init; folding it against the
  now-constant `i` gives a constant trip count, so the 3-body force loop becomes
  straight-line code with constant array indices (the precondition for `SROA`).
  Counted loops whose folded init already reaches the bound are eliminated
  outright instead of being emitted as a residual empty loop.
- **Stack-relative addressing modes** (`src/bitstream_arm64.c`): a `STACK_ADDR`
  whose every use is a direct frame access now folds into the memory operand
  (`ldr d0, [sp, #0xNN+8]`) instead of materialising `add xN, sp, #0xNN` and
  then indexing off xN, and the freed base registers relieve integer pressure.
  A base is folded only when all uses are foldable (unsigned, naturally aligned,
  12-bit scaled offset), so escaping addresses and large frames are untouched.
  Verified against the parent commit `d709c9c`: on the 3-Body kernel the hot loop
  drops **398 → 209 instructions** and **`add` 107 → 1**, and the whole
  `bench_kernel` core 846 → 670 instructions (−20.4%). (An earlier draft of this
  entry quoted 552 → 502 and `add` 70 → 17 from an intermediate build; those
  absolute numbers are not reproducible and are superseded by the above.)
- **ARM64 FP register ownership documented and made measurable**
  (`src/pnr.c`). The 32 FP registers serve four consumers (emitter scratch
  `d0..d2`, ABI/leaf `d3..d7`, callee-saved slots `d8..d15`, caller-saved slot
  overflow `d16..d23`, combinational wires `d16..d31`) and the lists overlap by
  design, which is why widening one pool silently starves another — handing
  slots `d24..d30` cost the raytracer 2.10 → 5.25 ms. The tiers are now named
  and documented in one place, and `CF_PNR_CHECK=1` prints a per-core profile:

  ```text
  [pnr] bench_kernel  fp_slots=21 slots=0x00ff3ff8 comb=0xffff07f8 free=0x0000c007
                      spills=3 (fp_spilled=0 int_spilled=0)
  ```

  That profile reframes the 3-body problem: the file is already fully
  subscribed (21 slot + 24 comb registers, only `d14`/`d15` idle), so a wider
  slot pool has nothing to take that something else is not already using. The
  suite as a whole spills 20 Flip-Flop slots (Raytracer 7 FP; Mandelbrot 5,
  Navier-Stokes 3D 5, Navier-Stokes 64² 2, Sudoku DLX 1 int) plus a dozen
  short-lived values — small enough that rescuing them is worth about a
  percent, which is what pass 4e recovers. `CF_PNR_CHECK` is the instrument
  for that work.
- **Spilled-value rescue (pass 4e) was tried and then removed** (`src/pnr.c`).
  After the allocation scan every assignment is final, so a register that no
  value and no slot uses anywhere in the core can be handed to a spilled value
  with no interference at all — a safe inverse of widening a pool. It worked as
  designed and cost 101 lines to remove 4 instructions (3-Body 674 → 670) with
  **no measurable wall-clock change**, because the two loads it saved per step
  were already hidden by out-of-order execution. Removed on review: an allocator
  pass that no measurement can distinguish from noise is not worth maintaining.
  `CF_PNR_CHECK=1` (kept) is what made that call possible.
- **Why the 3-body still trails clang by 1.33x, measured rather than assumed.**
  The existing front-end vectoriser (`try_synth_simd_for`) is not the answer
  here: it consumes `lanes*2` elements per vector iteration (4 doubles for
  `VEC_F64x2`), so a 3-trip loop never enters the vector body at all, and its
  vectors are transient per statement, so they do not reduce the 36
  loop-carried doubles that the register file cannot hold. Closing the gap needs
  loop-carried vector phis (18 register pairs instead of 36 scalars) — a real
  loop vectoriser, not another statement pattern. The kernel is also issue-bound
  already (~4.8 IPC over 469 dynamic instructions per step), so only removing
  instructions helps, not re-scheduling them.
- **Measured effect, verified per commit against `d709c9c`.** All 15 benchmarks
  change code (none is byte-identical to the parent):
  - 3-Body Orbit: `bench_kernel` 846 → 670 instructions, hot loop 398 → 209,
    wall clock **6.86–7.67 ms → 6.52–6.63 ms (−4.4%)**, sample ranges disjoint
    over 30 interleaved runs. This is the fold + SROA + unroll + loop-elimination
    set working together; against `clang -O3` it is 1.41x → 1.33x.
  - Prime_Sieve 1M: **−14.1%** (1.06 → 0.91 ms, ranges disjoint), from the SIMD
    short-loop step.
  - The other 13 examples are within this machine's noise: their instruction
    counts move (Raytracer 882 → 858, World3 1082 → 1070, Mandelbrot 428 → 424,
    fib 113 → 109, QuickSort 278 → 274) but no wall-clock change can be
    resolved below ~2%.
  An earlier draft of this entry claimed "Sudoku DLX −11.9%, World3 −8.9%,
  Raytracer −5.0%, Navier-Stokes 3D −5.0%, mean −3.6%, no benchmark slower".
  Those per-benchmark figures are below the resolvable noise floor of an
  out-of-process run (identical code spreads up to 4.7% run to run, and up to
  14% between runs), so they are withdrawn; the two figures above are the ones
  that survive a disjoint-range test. `tools/cmp_examples.py` now enforces that
  rule — it reports timing only for examples whose object code changed, and
  calls a delta real only when the two sample ranges do not overlap.

### Added

- **`tools/cmp_examples.py`: a per-example A/B gate that refuses to report noise
  as a speedup.** It compiles every benchmark with two compiler binaries,
  compares the object files byte for byte, and prints wall clock *only* for the
  examples whose machine code actually differs — and even then a delta is called
  real only when the two sample ranges do not overlap. Both rules exist because
  they were violated: a review of the 2026-12-04 commits found per-benchmark
  percentages quoted from deltas that identical code produced, and a
  same-binary repeat spreads 4.7% run to run while cross-run spreads reach 14%.
  Usage: `python3 tools/cmp_examples.py A B [--reps N] [--tol PCT]`; exit status
  1 if an example whose code changed is slower than `--tol`.
- **Windows x64 cross-target (`--target=x86_64-windows`)**: PE32+ executable
  writer with `--exe` (`ucrtbase.dll`/`kernel32.dll` imports and an entry stub
  that runs global initializers), COFF relocatable objects for `-c`, and
  multi-TU `--link` images. Adds the Microsoft x64 ABI (positional argument
  slots, shadow space, varargs GPR duplicates, guard-page stack probes), the
  LLP64 data model (`long` 32-bit, pointers/`size_t` 64-bit, `wchar_t` 16-bit),
  a UCRT virtual-header surface, and `make test-windows` (Wine execution when
  available). See [`docs/windows-target.md`](docs/windows-target.md).

- **Native executable & JIT codegen optimizations (register allocation, IR, and ARM64/x86-64 lowering)**:
  - **Register allocation (`src/pnr.c`)**: caller-saved Flip-Flop pools with topological parallel-move parameter unpacking (`bitstream_arm64.c`, `bitstream_x64.c`) keeping leaves frameless (`x1..x5`/`d3..d7` and overflow `x15..x14`/`d16..d23` on ARM64; `t3..t6`/`ft3..ft7` on RV64; `xmm4..xmm11` capped on x86-64), zero-copy ABI coalescing (`4b-abi` for `OP_RET`/`OP_ARG`/call results), `4c` cross-call callee-saved combinational allocation, and linear-scan spill-slot recycling (`spill_free_at[256]`) reducing x86-64 `raytracer` `shade()` spills from `44` to `2`.
  - **IR passes (`src/opt.c`, `src/cfabric_ir.h`, `src/c_synth.c`)**: known-bits / demanded-bits width-extension elimination (`s_val_width` + 2-pass `slot_width`), static BSS packing (`lcf_static_bss` / `.Lcf_static_bss` via `cf_layout_static_bss()` when parallel object workers are inactive), whole-TU `addr_taken` analysis (`cf_compute_global_addr_taken()`) & object/static-aware `mem_bases_disjoint()`, 4 KB (`ARCH_ARM64`) / 2 KB (`ARCH_RV64`) sliding-window global anchor hoisting in both object and JIT modes, Scalar Replacement of Aggregates (`pass_sroa()`, up to 8 int + 8 fp `FlopSlot`s), multi-round & single-callsite inlining with dead static core pruning, sibling tail-call optimization (`pass_sibling_tail_calls()`), and `pass_cfg_peephole()`.
  - **ARM64 & x86-64 lowering (`src/bitstream_arm64*.c/inc`, `src/bitstream_x64.c`)**: per-core inline FP literal pools and direct `bl` for non-weak externs in objects, `RELOC_GLOBAL_LDST` `adrp+ldr/str` folding, general logical immediates (`cf_arm64_encode_logical_imm()`), `fcmp #0.0`, `tbz`/`tbnz`/`tst` branch fusion, direct frameless `ret`, fast-path entry shrink-wrapping (`try_emit_arm64_shrink_wrap()`), sibling tail calls (`AFIX_CORE_B26` / `XFIX_CORE_REL32`), and ARM64 `cinc`, `ccmp`, and adjacent aligned `ldp`/`ldpsw`/`stp` pairing (`gb_cli.o` total instructions `-25.4%` from `12,391` to `9,240`; `adrp` `1,327` to `497`, under Clang `-O3`'s `498`).
  - **Standalone `--parallel` executables (`src/main.c`)**: self-contained pthread `cf_run_parallel()` helper wired into `link_native()`, Linux `--exe`, and `-c` (`-lpthread`), verified in `tests/test_parallel.py`.
- **Oracle and fuzz coverage**: `make test-oracles` aggregates the Xtensa and
  RV64 encoder oracles and both bare-metal QEMU suites, treating a missing
  optional tool as a skip. A new Linux CI `oracles` job installs
  `qemu-system-misc` and LLVM, and a nightly workflow runs four 200-case fuzz
  seeds on macOS (native, x86-64 and Wasm) plus the macOS oracle and Metal
  suites. `tests/fuzz_diff.py` now also generates structs (including by-value
  parameters/returns), bit-fields, fixed-array pointers, switch dispatch,
  block-scoped tags/typedefs/enumerators, and tentative/repeated declarations.
- **`<float.h>` virtual header**: the C99 floating limits (`FLT_*`, `DBL_*`,
  `LDBL_*`, `DECIMAL_DIG`, `FLT_ROUNDS`, `FLT_EVAL_METHOD`, plus the C11
  `*_TRUE_MIN`/`*_HAS_SUBNORM`/`*_DECIMAL_DIG` forms). `long double` is
  represented as binary64, so the `LDBL_*` values mirror `DBL_*`. Covered by
  `tests/programs/31_float_limits.c` on ARM64, x86-64 and Wasm.
- **C11 `_Static_assert` / `static_assert`**: parsed at file scope, block
  scope and inside struct/union bodies, with the failing message and source
  line in the diagnostic. `<assert.h>` now defines the lower-case
  `static_assert` macro. Covered by `tests/test_tooling.py`.
- **Clearer language diagnostics**: a non-constant array bound now reports
  that variable-length arrays are unsupported instead of a generic
  non-constant-expression error, and Xtensa memory operations on 64-bit
  integers or floating-point values name the missing feature instead of an
  internal memory-kind number.
- **`--density` compact encodings**: an opt-in, per-target code-size mode.
  Xtensa gains the 16-bit Code Density forms (`addi.n`, `movi.n`, `l32i.n`,
  `s32i.n`, `add.n`, `mov.n`, `ret.n`, `nop.n`) plus forward `beqz.n`/`bnez.n`
  selected by a measured two-pass layout (`XFIX_BR6`). RV64 gains the RVC
  subset (`src/rv64_enc.c`: ALU/immediate/move/shift forms, compressed
  loads/stores including the `sp` forms, `c.addi16sp`/`c.addi4spn`,
  `c.j`/`c.beqz`/`c.bnez`, `c.jr`/`c.jalr`; `EF_RISCV_RVC` is set). x86-64
  shortens backward branches to `rel8`, uses sign-extended `imm8` ALU forms,
  `sub/add rsp, imm8`, and 4-byte loop/function alignment. ARM64 has no
  16-bit ISA, so it drops the 16-byte loop/function alignment padding.
  The default output is byte-identical; `make density-report` prints the
  before/after for every target. The assembler oracles cover the narrow forms
  (`make test-xtensa-enc`, 89/89; `make test-rv64-enc`, 49/49) and both QEMU
  suites run every program in both modes (`make test-xtensa-qemu`, 18 × 2;
  RV64 24 kernels).
- **ESP32 / Xtensa backend (integer subset)**: `ARCH_XTENSA`, an ILP32 data
  model (4-byte pointers, `long` and `size_t`; unsigned `char`), the ESP32
  target macros, a call0 PnR partition (`a12..a15` pinned, `a8..a11`
  combinational), a direct encoder (`src/xtensa_enc.c`), an integer emitter
  (`src/bitstream_xtensa.c`) and an ELF32 bare-metal writer
  (`src/bm_xtensa.c`). `--arch=xtensa --bare-metal -o firmware.elf` compiles
  and boots under `qemu-system-xtensa -M sim`. Not yet: ESP-IDF / windowed ABI,
  floating point, 64-bit integers, global initializers and libc. See
  [`docs/xtensa-plan.md`](docs/xtensa-plan.md).

### Fixed

- **Block-scoped tags, typedefs and enumerators**: an inner `struct`/`union`
  definition reused and overwrote the outer record, so later uses of the outer
  tag failed (`struct/union 'S' has no field 'a'`); inner typedefs and enum
  constants similarly leaked their new meaning into the enclosing scope. Tags,
  typedefs and enumerators now carry a block-scope chain: an inner declaration
  shadows the outer one, and the outer binding is restored at block exit.
  Parameter-list tag definitions are scoped to the prototype (and remain
  visible in the body of a definition) instead of leaking to file scope.
  Duplicate same-scope struct/union definitions and same-block enumerator
  redeclarations are diagnosed. New `tests/programs/32_scoped_symbols.c`; the
  redeclaration suite covers the tag/enumerator diagnostics.
- **Tentative definitions and redefinition diagnostics**: repeated file-scope
  declarations were resolved only by the native-object writer, so in JIT mode
  `int g; int g = 3;` read the zero-initialized tentative definition (`0`
  instead of `3`). The replacement chain now applies in every output mode and
  handles both orders, incomplete-array completion (`int a[]; int a[3];`) and
  file-scope `static` objects. Redefinitions that C requires a diagnostic for
  now fail instead of silently letting one declaration win: initialized
  globals, incompatible global types, duplicate functions, conflicting
  prototype/definition signatures, function/object kind clashes,
  `static`/non-static linkage changes, duplicate locals and parameters,
  duplicate struct/union members, and duplicate enumerators in one list.
  Legal shadowing in nested blocks and in a loop body is unchanged. New
  `tests/test_redeclarations.py` and `tests/programs/30_declarations.c`.
- **`<stdlib.h>` no longer declares `mkdir`**: it belongs to `<sys/stat.h>`,
  and the two declarations disagreed (`unsigned int` vs `mode_t`), so a
  translation unit including both headers failed. `<sys/stat.h>` keeps the
  correct `mode_t` prototype.
- **Metal threadgroup sizing**: the single- and batched-launch paths chose one
  thread per threadgroup whenever the grid was not a multiple of 256;
  `dispatchThreads:` handles a partial last group, so the group size is now
  `min(total, 256)`.
- **GPU persistent-wait polling**: the 5-second deadline check ran
  `clock_gettime` on every spin of the wait loop (HIP and Metal); it now runs
  every 2^16 spins, leaving the hot loop to the device-side writers.
- **Metal/HIP pipeline caches** now hold four entries (LRU) instead of one,
  so alternating two kernels no longer recompiles both on every launch.
- **Per-core tail-call flag** (`IPCore.has_tail_call`): a self tail call
  requires a real frame only in the core that contains `OP_CORE_TAIL` — the
  flag used to be the global tail-call counter, which forced a frame onto
  every leaf function in the program the moment one function anywhere
  became tail-recursive.
- **`pass_licm` single-entry check** now scans each candidate loop's own body
  (via an earliest-branch-position index) instead of the whole core per loop;
  measured 1.94× faster on a 480-loop function, identical generated code.
- **Wasm shadow stack**: the frame base local captured the stack pointer
  *before* the frame was reserved, so every frame's local memory was
  addressed upward from its entry `$sp` — colliding with the caller's frame
  whenever a callee's frame was larger, and pushing the topmost frame's
  locals past the top of the 1 MiB shadow stack. Trapped as "memory access
  out of bounds" once a frame exceeded the ~61 KB page-rounding slack above
  `stack_top` (e.g. a 16,000-int local). The prologue now captures the
  decremented pointer (`local.tee`) and the epilogue restores base + size,
  so every frame nests strictly inside [stack_top − 1 MiB, stack_top);
  400 KB frames now run. Game Boy wasm parity unchanged (same state hashes,
  cycle counts and framebuffer FNV).
- x86-64 emitter: spilled operands are now folded directly into memory
  operands (`add/sub/and/or/xor/mul/cmp/br_cmp` with `OP r64, r/m64`;
  `addsd/subsd/...` and `ucomisd` with `[rbp − disp]`) instead of being
  loaded into a scratch register first. Performance-neutral on the
  spill-light benchmark kernels (interleaved A/B geomean 0.998×), ~64–128 B
  smaller code on spill-heavy functions; kept for the code-size win.
- x86-64 register allocation: a two-operand op whose input wire dies at the
  node now ties its destination to the input's register, removing the
  leading `mov` on the destructive SSE/ALU forms (raytracer x64 −144 B,
  sudoku_dlx −64 B). Also performance-neutral on the kernel suite
  (interleaved A/B geomean 0.999×).
- x86-64 FP codegen deep-dive (raytracer vs clang −O3 under Rosetta,
  1.89× → 1.68×): disassembling both compilers showed the earlier
  "clang vectorizes the FP loops" hypothesis was wrong — clang −O2/−O3
  emit only 13 packed-double ops for the whole raytracer. The gap was
  instruction count in the FP body, and three fixes closed part of it:
  (1) `DSP_FMADD` expanded through fixed scratch xmm0 plus a copy (4 ins,
  FMSUB 5); it now computes in the result's home register, including the
  commutative reverse-mul form when a dying `in1` owns the destination
  (2–3 ins, bit-identical output). (2) Call argument bundles that fell
  back to stack staging on any source/destination conflict are now a
  Kahn-ordered direct parallel move (pixel-loop `shade` call: 20 → 9 ins).
  (3) FP argument-move cycles park the contested value in a stage slot
  instead of falling back to full staging. Combined: raytracer x64
  7.67 → 6.86 ms at parity-verified bit-identical output, all other
  kernels neutral. The remaining ~1.5× is spill traffic (22 spill slots,
  142 reloads in the inlined `shade`) and clang's branchless
  `cmpltsd`+`andnpd` select forms — register allocation and if-conversion
  depth, not vectorization.

### Added

- **Switch dispatch decision tree**: `switch` statements with pairwise-disjoint
  case intervals now lower to a binary-search compare tree instead of a linear
  compare chain — O(log n) compares executed instead of O(n). Case constants
  are stored as coerced comparison keys (sign-bit biased for signed types, so
  sorting, dedup and overlap checks are plain unsigned 64-bit compares).
  Measured on a 200-case dense switch, 40M dispatches: **827 ms → 174 ms
  (4.8x)**. Overlapping intervals (and >4096 cases, which rewind to the token
  scan) keep the linear chain, preserving first-match-in-source-order
  semantics; identical duplicate constants drop to the earliest label. New
  suites: `tests/programs/28_switch_tree.c` (differential) and
  `tests/test_switch_dispatch.py` (fallback semantics clang cannot compile).
- **Universal bulk block memory** (`OP_MEM_BLOCK`): `emit_struct_copy` and
  `emit_zero_stack_bytes` now emit one block node above a 64-byte threshold on
  ARM64, x86-64 and RV64 (the op previously existed only on the ARM64 object
  pipeline). Backends lower it to a register loop — ARM64 `ldp/stp` x0..x4,
  RV64 `ld/sd` over a0..a2, x64 `rep movsq`/`stosq` with the clobbered
  pointer/count registers saved around the block — so bulk zero/copy costs
  one IR node and ~100 B of code instead of one node pair per 8 bytes.
  `int a[140000] = {0}` went from a hard "netlist node overflow" to 132 B of
  code; a 400 KB zeroed local went from 733,944 B / 50,025 nodes to 188 B / 25
  nodes. Copies of ≤ 64 bytes stay unrolled so load-CSE and store-to-load
  forwarding keep working. wasm, Verilog and GPU targets keep the per-element
  form. New suites: `tests/programs/29_bulk_memory.c` (differential) and
  `tests/test_bulk_mem.py` (node-budget + code-size bounds).
- **Experimental** `--gpu=cuda|hip|metal` targets: emit PTX, HIP C or MSL from
  the netlist and launch it in-process via lazily `dlopen`ed vendor libraries
  (`cf_gpu_launch()`, `cf_hip_launch()`, `cf_metal_launch()`). Pure-C
  Objective-C bridge for Metal; MSL and HIP branches lower to a `switch (pc)`
  state machine. The HIP backend now supports device calls/recursion, indirect
  calls, SIMD, native FP64, device `malloc`, per-thread stack frames, batch and
  resident buffers, and persistent kernels; `hiprtc` compilation and live
  launches are validated on an AMD Raphael `gfx1036` iGPU. CUDA remains
  unverified without hardware. See `docs/gpu-targets.md`.
- HIP launcher: `dlopen` fallback across versioned `libamdhip64`/`libhiprtc`
  sonames, compile-log reporting, heap-sized code objects (no 4 KiB cap),
  source-hash module caching, correct `grid/block` launch geometry, and
  `CF_ROCM_LIB_DIR` / `CF_HIP_ARCH` overrides.
- `make bench-cpu-gpu-parallel-hip` and a four-way CPU / CPU-parallel / GPU /
  GPU-parallel matrix in `docs/gpu-targets.md`.
- `--grow-buffers` / `CF_GROW_BUFFERS=1` / `cf_set_buffer_growth(1)`: opt-in
  heap growth for source and preprocessor text. The compiler remains
  zero-`malloc` by default; oversized sources and headers are rejected with a
  diagnostic naming the opt-in flag instead of allocating.
- `--jobs N` / `CF_LINK_JOBS` for `--link`: translation units are compiled in
  forked workers writing into fixed slices of a MAP_SHARED JIT slab and data
  arena; the parent imports symbols and relocations in command-line order, so
  linked programs behave exactly like the sequential linker. Any slice, table or
  worker failure falls back to the sequential path. Chosen automatically for
  links of 8+ TUs and 512 KB+ of source; `--jobs 1` is the old path.
  Doom's 82 TUs link in 71 ms at 4 workers vs 158 ms sequentially on this host.
  Design and measurements: `docs/compile-parallelism.md`.
- `make test-par` / `tools/run_suites.py`: run the independent test suites
  concurrently (3-4x faster wall clock; `tests/run_tests.py --jobs N` alone took
  the ARM64+x86-64 differential matrix from 12.4 s to 2.4 s).
- `tools/golden.py` (`make golden`, `make golden-check`): freeze and diff
  netlist, `--stats`, Verilog and wasm output for the whole corpus, so compiler
  changes can prove they did not alter generated code.
- `bench/compile_stages.py`, `CF_OPT_TRACE` per-pass timing (alongside the
  existing `CF_LINK_TRACE`) and `tools/doom_triage.py --jobs` for compile-time
  work.
- `tests/test_link_parallel.py`: serial/parallel output equality, repeatability,
  and the data-slice, relocation-table and broken-TU fallbacks.
- `tools/doom_link.py` now applies the two throwaway source fixes that current
  doomgeneric HEAD needs (bitfields in `i_video.h`, a quoted system include), so
  `make doom-link` works on a fresh clone; `--no-shim` keeps the raw tree. The
  shim logic is shared with `tools/doom_graph.py`.

### Changed

- Source and preprocessor text live in static buffers again (1 MiB source,
  4 MiB preprocessed, 16 KiB scratch slices); the heap-growth path from the
  buffer-borrowing work is now behind `--grow-buffers`. Generated code is
  unchanged in either mode, and the default restores the zero-`malloc`
  architecture promised in 1.0.0.
- `pass_dce()` is an exact worklist over the same least fixed point instead of
  rescanning each core once per fixed-point round. Netlist, code and Verilog are
  unchanged; opt time on the largest single TU fell ~10-13%.
- `inline_into_core()` counts the caller's live integer Flip-Flops once per
  caller instead of once per candidate call site.
- Virtual `<unistd.h>`/`<sys/wait.h>` now declare `fork`, `dup2`, `_exit`,
  `waitpid` and `pid_t` for a self-hosted compiler.

## [1.0.0] - 2026-11-30

First public release.

### Added

- Quad-target C99 compiler and in-process JIT for ARM64, x86-64, RV64
  (RV64IMAFD with optional `--zbb`) and wasm32, in one zero-dependency binary.
- FPGA-HLS style pipeline with a flat 16-byte netlist, zero `malloc` in the
  compiler, static capacity limits and clear diagnostics.
- Optimizer, exact-CFG interval-coloring PnR, and target backends with
  branchless MUX, DSP fusion, SIMD auto-vectorization, LICM and DCE.
- Verilog-2001 RTL emitter (`--verilog`), bare-metal kernels for ARM64 EL1,
  x86-64 Long Mode and RV64 M-Mode (`--bare-metal`).
- Automatic loop parallelization (`--parallel`) on hosted ARM64 and x86-64, and
  spatial unroll for RTL.
- Embeddable `libcfabric` C ABI, virtual libc headers backed by `dlsym`, and
  `--link` multi-translation-unit mode.
- Differential test suite: 27 programs against `clang -O2` on the host and
  Wasm, a 24-kernel RV64 bare-metal suite under QEMU, 13 blargg Game Boy ROMs,
  dmg-acid2, and a random fuzzer.
- TIGR rasteriser, Graham's 1987 Juggler raytracer, Game Boy (native, Wasm and
  browser) and Doom (82 translation units) demos.
- `make test-portable` for Linux/CI and a Linux portability gate in CI
  (clang `-Werror` build, native + Wasm differential, gcc smoke build).
- `make install` with `PREFIX`/`DESTDIR` and a `cfabric.pc` pkg-config file.
- `--version`.

### Fixed

- x86-64 `OP_MUX_CMP_IMM` lost the true value when it and the destination were
  both assigned RAX (a spilled constant), so `n < 252 ? 3 : 0` could always
  produce 0. This skipped every Game Boy scanline render on x86-64; the state
  hash still matched because the framebuffer is not hashed. Regression:
  `tests/programs/27_mux_cmp_imm_alias.c`.
- x86-64 prologue parameter marshalling copied incoming arguments in order into
  PnR-assigned registers, so a destination could clobber a later parameter still
  in its SysV argument register (`path` in rdi overwrote `ny` in r8, giving the
  Juggler camera a garbage vertical resolution). Integer parameters are now
  staged before they are moved; the Game Boy and Juggler suites run in
  `make test-portable`.

### Known limitations

- The full `make test` matrix is macOS-only; Linux runs `make test-portable`.
- Windows is not a supported build host.
- RV64 bare-metal multi-hart parallelism is scaffolding only (region path
  livelocks); `--parallel` is gated off there.
- The supported C subset is documented in the README; bitfields, VLAs,
  compound literals, `__VA_ARGS__` and inline assembly are out of scope.
