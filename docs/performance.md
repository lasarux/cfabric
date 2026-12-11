# Performance Analysis: CFabric vs. TinyCC (`tcc`) vs. Clang

The native matrices in sections 1 and 2 were collected on **Apple Silicon (`arm64-apple-darwin`)** and **x86-64 (SysV AMD64 via Rosetta 2)** using [`bench/benchmark_vs_clang.py`](../bench/benchmark_vs_clang.py):
- **Methodology (Hot-P-Core Batched Benchmarking)**:
  - **100% identical C99 source** across all 4 engines (`CFabric`, `TinyCC`, `Clang -O0`, `Clang -O3`), using the exact same in-process `clock_gettime(CLOCK_MONOTONIC)` timer (via CFabric's virtual `<time.h>` + `libc` FFI).
  - Each process executes an **in-process warmup loop (~25–50 ms)** so macOS XNU promotes every process onto a full-clock Apple Silicon Performance Core (P-core) with warm caches and branch predictors, eliminating short-process E-core / cold-start bias.
  - Followed by a **multi-iteration timed batch (~130–200 ms)** reporting per-iteration time (`batch_ms / TIMED_ITERS`), taking the **median of 5 independent batched runs** with `volatile` anti-hoisting/anti-DCE guards and verified bit-for-bit identical checksums across all engines.
- **Compile latency**: measured **wall-to-wall and like-for-like** — one whole process per engine producing a relocatable object (`-c -o`), so exec, dynamic loading, system-header parsing and codegen are all counted for CFabric, TinyCC and Clang. CFabric's in-process `--stats` counter is not used in the tables below (it starts after the compiler is resident); where it appears elsewhere it is labelled *core pipeline* and is not comparable to wall. [`bench/compile_matrix.py`](../bench/compile_matrix.py) adds a one-time empty-program baseline for the marginal per-line rate.
- **Toolchains**: CFabric (`cfabric` / `cfabric-x64`), TinyCC `mob` (`0.9.28rc`, built natively for ARM64 and x86-64), and Apple Clang 21 (`-O0` and `-O3`).

> **RV64 note:** the RV64IMAFD backend is verified functionally (bare-metal QEMU kernel boot plus a 24-kernel differential suite against `clang -O2` in [`test_rv64_qemu.py`](../tests/test_rv64_qemu.py)), but it is **not** in the benchmark matrix below: no RISC-V hardware and no `qemu-riscv64` user-mode emulator are available here, so any RV64 timing would measure QEMU's TCG interpreter rather than the generated code. Representative RV64 code sizes from `--arch=rv64 --stats` are 392 B (`01_arith_and_unsigned`), 1040 B (`05_functions_recursion_tco`) and 4824 B (`15_simd_autovec`), between the ARM64 and x86-64 figures.

---

## 1. ARM64 Native Matrix (Apple Silicon)

| Benchmark | **CFabric Compile** (wall) | **CFabric Run** | **TCC Compile** (wall) | **TCC Run** | **Clang `-O0` Compile** (wall) | **Clang `-O0` Run** | **Clang `-O3` Compile** (wall) | **Clang `-O3` Run** | **Run vs. TCC** | **Run vs. `-O3`** |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **Mandelbrot 240x160** | 4.46 ms | 1.11 ms | 8.7 ms | 1.64 ms | 30.6 ms | 1.69 ms | 38.9 ms | 1.16 ms | **1.47×** | **0.96×** |
| **Collatz 1..100k** | 4.32 ms | 10.83 ms | 8.8 ms | 23.18 ms | 31.1 ms | 24.15 ms | 37.1 ms | 10.77 ms | **2.14×** | **1.00×** |
| **Prime Sieve N=1M** | 4.20 ms | 0.88 ms | 8.5 ms | 5.30 ms | 30.7 ms | 6.75 ms | 45.2 ms | 1.01 ms | **6.04×** | **0.86×** |
| **Byte Sum N=1M** | 4.43 ms | 0.76 ms | 8.6 ms | 1.35 ms | 33.2 ms | 1.01 ms | 47.2 ms | 0.06 ms | **1.78×** | **11.96×** |
| **fib(35)** | 4.81 ms | 27.99 ms | 8.9 ms | 45.84 ms | 32.7 ms | 50.46 ms | 35.2 ms | 27.73 ms | **1.64×** | **1.01×** |
| **Raytracer 320x200 (f64)** | 5.49 ms | 2.16 ms | 9.3 ms | 7.30 ms | 34.8 ms | 7.25 ms | 47.1 ms | 2.53 ms | **3.39×** | **0.85×** |
| **Sudoku MRV (3 hard)** | 5.97 ms | 1.99 ms | 9.4 ms | 5.97 ms | 34.3 ms | 5.16 ms | 77.0 ms | 2.54 ms | **3.00×** | **0.78×** |
| **Sudoku DLX+FC (4 hard)** | 7.31 ms | 4.18 ms | 9.2 ms | 15.50 ms | 38.8 ms | 11.16 ms | 214.5 ms | 3.69 ms | **3.71×** | **1.13×** |
| **Merge Sort N=100k** | 4.60 ms | 4.03 ms | 9.2 ms | 11.89 ms | 33.2 ms | 11.14 ms | 53.0 ms | 3.94 ms | **2.95×** | **1.02×** |
| **Quick Sort N=100k** | 4.43 ms | 5.01 ms | 8.9 ms | 9.36 ms | 34.4 ms | 8.57 ms | 49.4 ms | 5.21 ms | **1.87×** | **0.96×** |
| **Floyd-Warshall N=160** | 6.55 ms | 0.46 ms | 9.8 ms | 9.82 ms | 32.4 ms | 7.28 ms | 51.0 ms | 1.89 ms | **21.59×** | **0.24×** |
| **Bytecode VM (switch)** | 4.62 ms | 2.60 ms | 8.7 ms | 11.51 ms | 33.0 ms | 11.41 ms | 43.5 ms | 4.35 ms | **4.42×** | **0.60×** |
| **Navier-Stokes 64x64** | 5.75 ms | 5.63 ms | 9.5 ms | 15.10 ms | 35.2 ms | 13.51 ms | 84.3 ms | 5.44 ms | **2.68×** | **1.03×** |
| **Navier-Stokes 3D 24^3** | 5.33 ms | 10.82 ms | 9.1 ms | 35.61 ms | 35.3 ms | 32.64 ms | 221.1 ms | 9.83 ms | **3.29×** | **1.10×** |
| **World3 Econ Sim (64x200y)** | 5.34 ms | 4.81 ms | 9.5 ms | 9.41 ms | 34.6 ms | 9.48 ms | 54.1 ms | 4.05 ms | **1.96×** | **1.19×** |
| **FFT DFT N=256** | 5.05 ms | 0.47 ms | 9.0 ms | 0.79 ms | 33.2 ms | 0.76 ms | 45.7 ms | 0.42 ms | **1.69×** | **1.10×** |
| **3-Body Orbit (200k steps)** | 5.68 ms | 6.48 ms | 8.6 ms | 16.33 ms | 33.5 ms | 14.67 ms | 49.4 ms | 4.85 ms | **2.52×** | **1.33×** |
| **Fortran Self-Host (BC1->BC2)** | 6.38 ms | 0.66 ms | 9.7 ms | 3.02 ms | 38.8 ms | 2.69 ms | 88.6 ms | 0.88 ms | **4.59×** | **0.75×** |
| **Punity 2D+DSP (31M px)** | 14.36 ms | 10.85 ms | 12.0 ms | 86.21 ms | 67.1 ms | 74.93 ms | 316.3 ms | 14.15 ms | **7.94×** | **0.77×** |
| **Core War (80k cycles)** | 5.00 ms | 1.01 ms | 9.3 ms | 3.89 ms | 34.0 ms | 2.80 ms | 45.9 ms | 1.11 ms | **3.86×** | **0.90×** |
| **Geometric mean (20 benches)** | **5.46 ms** | — | **9.2 ms** | — | **35.0 ms** | — | **64.2 ms** | — | **3.18× faster** | **1.005× (99.5% of `-O3`)** |

> **Re-validated (`2026-12-09`), wall-to-wall.** Compile (`-c`) geomean on
> ARM64 is **5.46 ms** vs TinyCC **9.2 ms** and Clang `-O3` **64.2 ms** — i.e.
> **1.7× faster than TCC** and **~12× faster than Clang** end to end, with
> process start, dynamic loading and system-header parsing counted for every
> engine. Runtime is **3.18× faster than TinyCC** and **1.005× vs Clang `-O3`
> (99.5% of `-O3` speed)** across the 20 benchmarks. See §2a for the native
> Linux x86-64 wall-to-wall matrix.
---

## 2. x86-64 via Rosetta 2 — pending apples-to-apples re-run

The previous Rosetta 2 table mixed CFabric's in-process `--stats` compile
counter with TinyCC/Clang wall times, so it was not comparable and has been
removed. A native x86-64 TinyCC is now built (`/tmp/tcc-bench/x64/bin/tcc`,
verified `-c`/`-run` under Rosetta) and CFabric's x64 `-c` path is fixed
(symbol quoting and `-arch x86_64`), but the full Rosetta suite has not been
re-run yet. Use §2a (native Linux x86-64, wall-to-wall) for current x86-64
compile numbers; §2b keeps the native Linux runtime matrix, whose in-process
timings are already like-for-like.

### 2a. Native Linux x86-64 compile-time matrix

Collected on **AMD Ryzen 9 7950X3D (16 cores / 32 threads), Linux x86-64**
with GCC 14.2.0, Clang 19.1.7 and TinyCC 0.9.27, via
[`bench/compile_matrix.py`](../bench/compile_matrix.py) over all 46
`tests/programs/*.c` plus the five C examples. Timings are the fastest of 5
runs (first discarded); the host was shared (load ≈ 12–15), so absolute
numbers are conservative and ratios are the meaningful result.

| Engine | Compile geomean | vs. CFabric (wall) |
| :--- | ---: | ---: |
| CFabric in-process core pipeline (`--stats`; informational) | 0.554 ms | — (not comparable) |
| **CFabric wall-to-wall (`--emit-only`, incl. process start)** | **1.076 ms** | **basis** |
| TinyCC 0.9.27 | 2.5 ms | **CFabric 2.3× faster** |
| GCC 14.2 `-O2` | 33.1 ms | **CFabric 31× faster** |
| Clang 19.1 `-O2` | 65.1 ms | **CFabric 60× faster** |

The ratios in the right-hand column are computed against **CFabric
wall-to-wall**; the in-process row is shown only to isolate the compiler's own
passes.

Generated-code size (geomean over the same 46 programs): **CFabric 1423 B**
vs TinyCC 2021 B, GCC 2100 B, Clang 2310 B — CFabric emits **0.70×** the bytes
of the smallest of the three. Linked executable size: TinyCC 4801 B,
GCC 16416 B, Clang 16716 B.

CFabric is faster than TinyCC on 43 of 46 programs. The three exceptions are
`38_fortran_selfhost.c` (8.1 ms vs 2.6), `28_switch_tree.c` (4.1 vs 2.3) and
`examples/c/sudoku_dlx.c` (3.8 vs 2.4); profiling with
`CF_LINK_TRACE`/`CF_OPT_TRACE` attributes the latter two to the optimizer
(`opt` 3.4–3.9 ms).

The first run of this matrix had a fourth, much larger outlier:
`38_fortran_selfhost.c` at 126 ms, 123 of them in the x86-64 emitter. Its
`vm_exec` core is a long run of `CONST` + `MEM_ST` pairs, and the
per-constant forward use scan in `src/arch/bitstream_x64.c` was quadratic in
the core size for that shape. Replacing it with a single per-core use-summary
pass brought that program to **8.1 ms** (emit 0.43 ms) with byte-identical
output, and improved the compile geomean from 0.704 ms to 0.554 ms.

### 2b. Native Linux x86-64 runtime matrix

Same host and harness as 2a (`make bench`), median of 5 batched runs. `vs TCC`
is TCC time / CFabric time (higher = CFabric faster); `vs -O3` is CFabric time /
Clang time (lower = CFabric faster). Punity runs here: variadic function
definitions are supported on x86-64.

| Benchmark | CF compile | CF run | TCC run | Clang -O0 | Clang -O3 | Run vs TCC (↑ = CF faster) | Run vs -O3 (↓ = CF faster) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Mandelbrot 240x160 | 570 µs | **0.78 ms** | 1.03 ms | 1.60 ms | 0.77 ms | 1.32× | 1.01× |
| Collatz 1..100k | 470 µs | **6.54 ms** | 13.90 ms | 15.16 ms | 6.59 ms | 2.13× | 0.99× |
| Prime Sieve N=1M | 628 µs | **0.61 ms** | 3.24 ms | 6.09 ms | 0.70 ms | 5.27× | 0.88× |
| Byte Sum N=1M | 507 µs | **0.21 ms** | 1.01 ms | 1.48 ms | 0.10 ms | 4.71× | 2.10× |
| fib(35) | 621 µs | **17.93 ms** | 35.89 ms | 36.04 ms | 18.88 ms | 2.00× | 0.95× |
| Raytracer 320x200 (f64) | 1118 µs | **2.96 ms** | 6.21 ms | 5.80 ms | 2.36 ms | 2.10× | 1.25× |
| Sudoku MRV (3 hard) | 1563 µs | **1.24 ms** | 3.36 ms | 3.77 ms | 1.66 ms | 2.71× | 0.75× |
| Sudoku DLX+FC (4 hard) | 2651 µs | **2.98 ms** | 7.47 ms | 6.64 ms | 2.65 ms | 2.51× | 1.12× |
| Merge Sort N=100k | 776 µs | **3.90 ms** | 7.47 ms | 9.73 ms | 3.45 ms | 1.91× | 1.13× |
| Quick Sort N=100k | 737 µs | **3.98 ms** | 5.55 ms | 6.93 ms | 3.72 ms | 1.39× | 1.07× |
| Floyd-Warshall N=160 | 608 µs | **0.42 ms** | 5.41 ms | 5.61 ms | 1.73 ms | 12.88× | 0.24× |
| Bytecode VM (switch) | 799 µs | **3.16 ms** | 5.11 ms | 5.38 ms | 1.94 ms | 1.62× | 1.63× |
| Navier-Stokes 64x64 | 1274 µs | **5.60 ms** | 9.60 ms | 9.63 ms | 5.35 ms | 1.71× | 1.05× |
| Navier-Stokes 3D 24^3 | 1381 µs | **12.02 ms** | 21.19 ms | 21.51 ms | 10.57 ms | 1.76× | 1.14× |
| World3 Econ Sim (64x200y) | 1180 µs | **5.91 ms** | 6.97 ms | 7.43 ms | 3.16 ms | 1.18× | 1.87× |
| FFT DFT N=256 | 794 µs | **0.95 ms** | 1.09 ms | 1.13 ms | 0.94 ms | 1.15× | 1.00× |
| 3-Body Orbit (200k steps) | 1260 µs | **4.92 ms** | 11.31 ms | 10.89 ms | 3.67 ms | 2.30× | 1.34× |
| Fortran Self-Host (BC1->BC2) | 7333 µs | **0.72 ms** | 1.27 ms | 1.35 ms | 1.01 ms | 1.77× | 0.71× |
| Punity 2D+DSP (31M px) | 9254 µs | **12.88 ms** | 59.51 ms | 53.14 ms | 10.98 ms | 4.62× | 1.17× |
| Core War (80k cycles) | 993 µs | **1.35 ms** | 2.36 ms | 2.55 ms | 0.94 ms | 1.75× | 1.44× |

**Geometric mean: 2.28× faster than TinyCC, 1.060× vs Clang `-O3` (94.4% of
`-O3` speed).** The largest remaining runtime gaps on x86-64 are World3 (1.87×
slower than `-O3`), Bytecode VM (1.63×), Core War (1.44×) and 3-Body Orbit
(1.34×); CFabric is far ahead of `-O3` on Floyd-Warshall (0.24×) and ahead on
Fortran Self-Host (0.71×), Sudoku MRV (0.75×), Prime Sieve (0.88×) and
`fib` (0.95×).

---

## 3. Compiler Overview Matrix

| Dimension | **CFabric** | **TinyCC (`mob`)** | **Clang 21 (`-O3`)** |
| :--- | :--- | :--- | :--- |
| **Stripped Binary Size** | **391 KB macOS / 302 KB Linux (`-Os`); 488 KB macOS / 514 KB Linux (`-O2`)** *(every target in 1 bin; reproduce with `make size`)* | 398–407 KB *(1 arch per bin)* | 118.8 MB *(compiler binary alone)* |
| **C Standard Coverage** | Synthesizable C99 + virtual headers + `dlsym` `libc` | Full C99 / partial C11 + real SDK headers | Full C89/C99/C11/C17/C23 |
| **Optimization Passes** | Const fold, magic-div `SMULH` SR, known-bits width elimination, LVN & dominating Load-CSE + object/static non-aliasing Store-to-Load Forwarding, static BSS grouping & `addr_taken` analysis, LICM, SROA (`OP_STACK_ADDR` -> `FlopSlot`), DSP FMA/LEA fusion, hardware `fmin`/`fmax`/`popcnt`/`ctz` & inline FP literal pools, branchless MUX & netlist if-conversion, `tbz`/`tst`/`cinc`/`ccmp`/`ldp`/`stp`, selective multi-round inlining + dead static pruning, associative TRE accumulator loopify, sibling TCO, entry shrink-wrapping, counted-loop unrolling, hot first-iteration loop peeling & latch fallthrough, 128-bit NEON/SSE SIMD auto-vectorizer (fill/copy/arith/SAXPY/sum/FMA/min-max/shifted DP relaxation/masked-blit select), sliding-window global-addr hoisting, cold-exit outlining, CFG peepholes, DCE, Exact-CFG Interval-Coloring & ABI-Coalescing PnR | Single-pass naive register/stack codegen | Full LLVM SSA, LICM, inlining, auto-vectorization |
| **Targets in Single Binary** | ARM64 + x86-64 + RV64 + Verilog-2001 + Bare-Metal (ARM64 EL1, x86-64 Long Mode & RV64 M-Mode) | Single configured CPU | Multi-ISA (with external linker) |
| **Embeddable In-Process JIT** | `libcfabric` (**~407 KB `-Os` / ~503 KB `-O2`**) | `libtcc` | LLVM OrcJIT (~tens of MB) |

---

## 4. RISC-V 64-bit (RV64IMAFD) — Bare-Metal QEMU Matrix

There is no RISC-V hardware and no `qemu-riscv64` user-mode emulator on this host, so every candidate is compiled to a **freestanding RV64 image** and booted on `qemu-system-riscv64 -M virt -bios none`. TinyCC is omitted: it has no RISC-V backend. Run it with `make bench-rv64` ([`bench/rv64/benchmark_rv64.py`](../bench/rv64/benchmark_rv64.py)).

**Methodology**
- **Identical C99 source** for all engines: the kernels are reused verbatim from `benchmark_vs_clang.py`; only the harness differs (`malloc`/`free` → a static bump arena, `sqrt` → `fsqrt.d`, `floor` → one shared plain-C helper because GCC's RISCV backend lowers `__builtin_floor` to a libm call and this toolchain ships no newlib).
- **Deterministic work metric, measured in-guest**: each kernel reads the QEMU virt `mtime` MMIO register (`0x200BFF8`) around one invocation, with QEMU running under `-icount shift=0`. In that mode virtual time advances 1 ns per executed instruction and the `mtime` timebase is 10 MHz, so **one tick is exactly 100 retired instructions**, independent of the host — repeated runs return identical values. The ratio was validated against hand-counted loops (CFabric's 12-instruction Collatz inner loop × 10,753,840 Collatz steps matches the measured total to <0.1%).
- **Toolchains**: CFabric `--bare-metal --arch=rv64` (its own M-mode stub), `riscv64-elf-gcc` 16.2.0, and Clang 23, both with `-march=rv64gc -mabi=lp64d -mcmodel=medany -ffreestanding -fno-math-errno -nostdlib`. FMA contraction is left at each compiler's default (CFabric always fuses).
- **Correctness**: all five engines produced **bit-identical checksums on 9/9 benchmarks**, so this matrix also cross-validates the new RV64 backend against two independent compilers.

### 4.1 Instructions retired per kernel invocation (lower is better)

| Benchmark | **CFabric** | GCC `-O2` | GCC `-O3` | Clang `-O2` | Clang `-O3` | CFabric vs best |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **Mandelbrot 240×160** | 10,462,100 | **8,205,500** | **8,205,500** | 9,194,200 | 9,194,200 | 1.275× |
| **Collatz 1..100k** | 90,095,600 | **47,001,200** | 48,882,300 | 61,599,000 | 61,599,000 | 1.917× |
| **Prime Sieve N=1M** | **14,151,500** | 17,618,400 | 14,993,400 | 15,496,900 | 15,496,900 | **1.000×** |
| **`fib(30)`** | 34,488,700 | **18,251,300** | 18,981,100 | 30,449,900 | 30,449,900 | 1.890× |
| **Raytracer 320×200 (`f64`)** | 34,028,300 | 29,480,400 | **24,991,000** | 28,417,600 | 28,417,600 | 1.362× |
| **Sudoku MRV (3 hard)** | 27,031,500 | 16,790,100 | **16,110,800** | 18,916,200 | 18,161,800 | 1.678× |
| **Sudoku DLX+FC (4 hard)** | 52,996,600 | 46,841,100 | **37,101,000** | 70,644,500 | 66,786,400 | 1.428× |
| **Merge Sort N=100k** | 38,768,700 | 32,526,500 | **31,562,500** | 35,483,100 | 32,918,300 | 1.228× |
| **Quick Sort N=100k** | 20,429,200 | **16,600,500** | 16,636,000 | 16,704,900 | 16,708,200 | 1.231× |
| **Geometric Mean** | 29,659,619 | **22,623,548** | **21,281,308** | 26,297,858 | 25,800,940 | **1.128× vs Clang `-O2`** |

> Re-measured after the SWAR mask-cache + FP const-fold work on
> `feat/fp-const-fold`: Sudoku MRV −6.8%, Sudoku DLX+FC −17.8%, raytracer and
> fib each −6 to −9% (mass of the delta is the mask cache on the Sudoku
> family and FP const-folding on the FP-heavy kernels). Merge/Quick within
> noise. Collatz is unchanged at 90.10M (the documented 1.92x cell needs the
> outstanding `3x+1` fusion + 2x unroll, see `riscv64-plan.md` Phase D).

### 4.2 Loadable image size, bytes (lower is better)

| Benchmark | **CFabric** | GCC `-O2` | GCC `-O3` | Clang `-O2` | Clang `-O3` |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **Mandelbrot 240×160** | 2,024 | 361 | 825 | 729 | 991 |
| **Collatz 1..100k** | 1,768 | 337 | 865 | 593 | 849 |
| **Prime Sieve N=1M** | 2,272 | 433 | 1,096 | 821 | 1,099 |
| **`fib(30)`** | 1,848 | 985 | 1,537 | 525 | 789 |
| **Raytracer 320×200 (`f64`)** | 6,064 | 2,432 | 4,048 | 2,644 | 2,936 |
| **Sudoku MRV (3 hard)** | 10,920 | 1,721 | 5,961 | 3,899 | 5,725 |
| **Sudoku DLX+FC (4 hard)** | 14,888 | 5,753 | **16,441** | 8,569 | 12,727 |
| **Merge Sort N=100k** | 2,952 | 881 | 2,513 | 1,233 | 1,507 |
| **Quick Sort N=100k** | 2,800 | 753 | 1,257 | 1,113 | 1,407 |
| **Geometric Mean** | 3,676 | **979** | 2,255 | 1,414 | 1,905 |

### 4.3 Compile + link latency, ms (lower is better)

| Benchmark | **CFabric** | GCC `-O2` | GCC `-O3` | Clang `-O2` | Clang `-O3` |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **Mandelbrot 240×160** | **3.4** | 72.6 | 115.3 | 316.7 | 380.8 |
| **Collatz 1..100k** | **3.7** | 59.6 | 73.7 | 221.6 | 228.0 |
| **Prime Sieve N=1M** | **3.9** | 63.3 | 76.3 | 250.2 | 263.7 |
| **`fib(30)`** | **3.6** | 90.3 | 105.5 | 222.1 | 221.2 |
| **Raytracer 320×200 (`f64`)** | **5.3** | 95.7 | 119.0 | 232.3 | 345.1 |
| **Sudoku MRV (3 hard)** | **5.2** | 96.5 | 194.5 | 246.3 | 254.7 |
| **Sudoku DLX+FC (4 hard)** | **6.1** | 241.3 | 543.2 | 295.5 | 334.8 |
| **Merge Sort N=100k** | **5.0** | 83.3 | 140.4 | 235.0 | 232.9 |
| **Quick Sort N=100k** | **4.1** | 74.8 | 81.0 | 254.4 | 233.7 |
| **Geometric Mean** | **4.38** | 88.8 | 128.9 | 250.9 | 271.9 |

### 4.4 What the RV64 numbers say

1. **Code quality is within 1.18× of Clang `-O2` and 1.38× of GCC `-O2` on instructions retired**, with a win on **Prime Sieve** (14.15M instructions, fewer than every reference including both `-O3` builds) and near-parity on **Quick Sort** (1.24×) and **Merge Sort** (1.23×). Against the *same* compiler's `-O3`, CFabric is 1.21× (Clang) and 1.46× (GCC).
2. **RV64IMAFD has no conditional-select instruction, and CFabric now stops pretending it does.** Netlist if-conversion (`if/else` diamond → branchless `OP_MUX`) is disabled for RV64 and the remaining `?:` nodes lower to a 2–3 instruction branch instead of a 5-instruction XOR mask, matching GCC/Clang. Measured effect: **Collatz 129.5M → 90.1M instructions (−30%)** and **Merge Sort 49.9M → 38.9M (−22%)**, taking the geomean from 33.3M to 31.1M. The two benchmarks that did *not* move (Sudoku, DLX) were already branchy: profiling them with `-d nochain,exec` shows the hottest block is the SWAR `popcount` that `pass_recognize_bit_idioms` synthesises from `while (m) m &= m-1`, and **8 of its 24 instructions are `auipc`+`ld` reloads of the four 64-bit masks** (`0x5555…`, `0x3333…`, `0x0f0f…`, `0x0101…`) — about 4.2M instructions, ~14% of that benchmark. LICM deliberately does not hoist `OP_CONST` leaves and the 11-pin RV64 file has no spare register to keep them in, so this is a register-budget limit rather than a missing pass. The rest of the gap is the `mulh`-based div/mod sequences around `box_of()` / `idx`, structurally the same as GCC's. The one regression is the example-level raytracer (36.65M → 38.14M, +4%): its 3-variable FP `if/else` stays in Flip-Flops when if-converted, while the branching form flushes them. Collatz is still 1.92× because GCC additionally rewrites the Collatz recurrence (`3x+1` is always even, so it fuses "odd step + halving") and unrolls the loop by two.
3. **`fib` at 2.07×** is an algorithmic difference, not a codegen one: GCC rewrites the naive double recursion into a linear loop that needs one call per two levels, while CFabric's TRE only fires on true self tail calls.
4. **Images are larger (3.7× GCC `-O2`, 2.6× Clang `-O2` on the geomean)** because every CFabric image carries the fixed 128-byte M-mode stub, a per-module deduplicated 8-byte literal/FP pool, and no cross-function specialization; the gap narrows against `-O3` (1.63×) and CFabric is **smaller than GCC `-O3` on Sudoku DLX+FC**.
5. **Compile+link is 20× faster than GCC `-O2` and 57× faster than Clang `-O2`** end-to-end, with all five engines producing bit-identical results.

### 4.5 Optional RV64GC+Zbb profile (`--zbb`)

The baseline above is RV64IMAFD (RV64GC), which has no bit-manipulation extension, so `__builtin_popcountll` becomes a 24-instruction SWAR sequence and `ctz` derives from it. With `--zbb` (CFabric) / `-march=rv64gc_zbb` (references) / `-cpu rv64,zbb=true` (QEMU) those become single `cpop` / `ctz` instructions.

| Measurement | RV64GC | RV64GC + Zbb | Change |
| :--- | ---: | ---: | ---: |
| `popcount`+`ctz` probe (200k iterations) | 12.00M insn | **3.59M insn** | **−70%** |
| Sudoku MRV (3 hard) — CFabric | 27.03M | **20.51M** | −24% |
| Sudoku MRV — GCC `-O3` | 16.11M | 13.15M | −18% |
| All 9 kernels (CFabric geomean) | 29.66M | **26.56M** | −10% |
| CFabric vs GCC `-O2` (geomean) | 1.311× | 1.200× | — |
| CFabric vs Clang `-O2` (geomean) | 1.128× | **1.020×** | |

Two things are worth noting. First, the probe now runs **faster than the same source on ARM64** (3.59M vs 4.60M instructions) — the 2.6× bit-manipulation penalty measured in §4.4 is gone. Second, the *relative* position barely moves (Sudoku stays at 1.81×) because GCC and Clang use `cpop` in this profile as well, and because they were paying the same SWAR cost in the baseline — a useful reminder that a symmetric ISA cost never explains a cross-compiler gap. The 24-kernel differential suite is run in both profiles and produces **bit-identical checksums**, including the `ctz(0) = 64` edge case.

The example-program table in §5.3 was collected in the baseline RV64GC profile; re-run `bench/examples_matrix.py` with the Zbb flags to compare that profile. Full Zbb run: [`bench/rv64/results_zbb.txt`](../bench/rv64/results_zbb.txt) (`python3 bench/rv64/benchmark_rv64.py --zbb`).

> **Caveat:** these are **instructions retired**, not cycles. RV64 cores vary widely in width/IPC, and branch mispredictions are not modelled — which *understates* the branchless Collatz result and *overstates* the branchy references. Treat the table as a deterministic code-quality metric, not as wall-clock time. No RV64 column appears in sections 1–3 for the same reason: there is no hardware to time on.

---

## 5. Example Programs — Compile + Execution

Sections 1–4 measure isolated kernels. This section runs the **five flagship programs in `examples/c/`** (each a complete `main()` with `printf`/`malloc`) through CFabric, Clang and GCC on all three ISAs. Reproduce with `make bench-examples` ([`bench/examples_matrix.py`](../bench/examples_matrix.py)); raw output in [`bench/examples_results.txt`](../bench/examples_results.txt).

**Methodology**
- **Native (ARM64, x86-64)**: real compile + real execution time. **Compile is wall-to-wall `-c`**: one whole process per engine producing an object (exec, dyld, system headers, codegen and object write counted for CFabric and Clang alike; no linking). CFabric's in-process `--stats` compile figure is not used. Execution is the **minimum of 25 process runs** with the **process-startup constant subtracted** (a do-nothing binary built and launched the same way: ≈2.4 ms on ARM64, ≈12 ms for `arch -x86_64`/Rosetta). Without that correction macOS dyld startup alone would dominate these 2–10 ms programs. CFabric's execution time comes from its in-process `--stats` measurement, which excludes startup by construction.
- **RV64**: compile time plus **instructions retired**, measured in-guest from `mtime` under `-icount shift=0` (1 tick = 100 instructions, see §4). The examples' libc surface is shimmed (`printf` → a fixed-arity formatter, `malloc` → a static bump arena, `sqrt` → `fsqrt.d`, `floor` → one shared helper).
- **Correctness gate**: the shimmed RV64 output is hashed (FNV-1a 64) and compared with the native program's stdout — **all five match byte-for-byte** (36 to 999 characters).

### 5.1 ARM64 native (Apple M1)

| Example | **CFabric compile** (`-c`, wall) | **CFabric exec** | Clang `-O0` compile (`-c`, wall) | Clang `-O0` exec* | Clang `-O3` compile (`-c`, wall) | Clang `-O3` exec* | CFabric exec vs `-O3` |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **raytracer** (320×200, `f64`) | **6.00 ms** | **2.19 ms** | 33.3 ms | 7.40 ms | 45.9 ms | 2.62 ms | **0.84×** |
| **sort_merge** (N=100k) | **5.05 ms** | 4.49 ms | 33.5 ms | 12.11 ms | 64.9 ms | **4.30 ms** | 1.04× |
| **sort_quick** (N=100k ×3) | **4.64 ms** | **7.84 ms** | 31.3 ms | 14.48 ms | 46.1 ms | 8.26 ms | **0.95×** |
| **sudoku** (3 puzzles) | **6.09 ms** | **1.97 ms** | 29.5 ms | 5.42 ms | 68.8 ms | 2.69 ms | **0.73×** |
| **sudoku_dlx** (4 hard) | **8.32 ms** | 4.19 ms | 32.3 ms | 11.26 ms | 204.4 ms | **3.71 ms** | 1.13× |

### 5.2 x86-64 native (SysV AMD64 via Rosetta 2)

> The `CFabric compile` column in this historical table is the in-process
> `--stats` figure and is **not comparable** to the Clang wall column. CFabric's
> x64 `-c` path is now fixed; this table is pending a wall-to-wall re-run.
> Runtime is valid (it was already in-process).

| Example | **CFabric compile** (in-process; see note) | **CFabric exec** | Clang `-O3` compile | Clang `-O3` exec* | CFabric exec vs `-O3` |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **raytracer** | **4.09 ms** | 5.31 ms | 78 ms | **3.10 ms** | 1.71× |
| **sort_merge** | **3.94 ms** | **6.24 ms** | 94 ms | 6.34 ms | **0.98×** |
| **sort_quick** | **3.74 ms** | **8.54 ms** | 91 ms | 8.79 ms | **0.97×** |
| **sudoku** | **5.50 ms** | **3.00 ms** | 101 ms | 3.02 ms | **0.99×** |
| **sudoku_dlx** | **5.41 ms** | 6.45 ms | 209 ms | **4.93 ms** | 1.31× |

<sub>\* net of the startup constant; Rosetta subtracts ~12 ms, so this column carries roughly ±20% run-to-run noise. It is indicative, not a precise split.</sub>

A codegen deep-dive on the raytracer (the widest x86-64 cell) found the
gap was *not* missing vectorization — clang `-O3` emits only 13 packed-double
ops for the whole program — but instruction count in the FP body: every
fused-multiply-add expanded through a fixed scratch register plus a copy,
and call arguments staged through the stack whenever a direct move had any
source/destination overlap. The x64 backend now computes `DSP_FMADD`/`FMSUB`
in the result's home register (2–4 instructions, bit-identical output),
orders call argument moves topologically (Kahn) and breaks FP move cycles
with a stage slot: raytracer 1.71× → ~1.5×, everything else unchanged.
The remaining gap is spill traffic in the inlined `shade` body and clang's
branchless `cmpltsd`+`andnpd` selects — allocation and if-conversion depth.

### 5.3 RV64 bare metal (QEMU virt)

| Example | **CFabric compile** | GCC `-O2` | GCC `-O3` | Clang `-O2` | Clang `-O3` | **CFabric instr** | GCC `-O2` | GCC `-O3` | Clang `-O2` | Clang `-O3` | vs best |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **raytracer** | **4.3 ms** | 104 ms | 143 ms | 224 ms | 227 ms | 38.14M | 29.77M | **25.01M** | 28.42M | 28.42M | 1.525× |
| **sort_merge** | **3.8 ms** | 113 ms | 166 ms | 228 ms | 233 ms | 41.34M | 34.08M | **33.23M** | 37.36M | 34.79M | 1.244× |
| **sort_quick** | **3.6 ms** | 94 ms | 112 ms | 221 ms | 233 ms | 51.51M | **42.27M** | 42.35M | 42.67M | 42.69M | 1.219× |
| **sudoku** | **4.8 ms** | 115 ms | 221 ms | 240 ms | 241 ms | 29.04M | 16.82M | **16.13M** | 18.94M | 18.19M | 1.800× |
| **sudoku_dlx** | **5.4 ms** | 229 ms | 578 ms | 279 ms | 310 ms | 64.53M | 46.86M | **37.12M** | 70.66M | 66.80M | 1.739× |

### 5.4 What the examples say

1. **Compile speed is the headline**: 4.6–8.3 ms per example on ARM64 versus 46–204 ms for Clang `-O3` (`-c`, wall-to-wall, ≈7–25×), and 102–631 ms for GCC on RV64 (≈20–100×). Both native compile figures use the same `-c` artifact, so neither side pays linker cost.
2. **ARM64 execution lands at 0.62×–1.32× of Clang `-O3`** — CFabric is *faster* on the raytracer, Quick Sort and both Sudoku programs, and 8–32% slower on Merge Sort and DLX. This matches the kernel matrix (§1): CFabric is at `-O3` parity on real programs too, not just microbenchmarks.
3. **x86-64 is at parity on three of five** (0.97×–0.99×) and 1.3–1.7× slower on DLX and the FP-heavy raytracer — the same shape as the kernel matrix, where the raytracer kernel is 1.90× slower than `-O3` on x86-64.
4. **RV64 sits at 1.22×–1.80× of the best reference** on instructions retired, with Quick Sort closest (1.22×) and Sudoku MRV furthest (1.80×); compile time is 3.6–5.4 ms versus 94–578 ms. All five programs produce **byte-identical output** to the native runs.

### 5.5 The Juggler — Eric Graham's 1987 raytracer, realtime

`make demo-juggler` runs Graham's own renderer (`examples/c/juggler/graham_rt1.c`,
notice retained) over his own scene (`robot.dat`: 79 spheres, three chrome balls,
a humanoid assembled from interpolated sphere chains) in a Cocoa window at 60 fps.
The published 1987 source had no `.dat` reader, so `scene.c` is new; `bvh.c` is
new and is the only reason the scene is realtime.

320×200, 24 frames, Apple M1:

| Engine | 24 frames | ms/frame | equivalent fps |
| :--- | ---: | ---: | ---: |
| **CFabric, BVH** | 196 ms | **8.2** | 122 |
| CFabric, brute force (79 spheres) | 835 ms | 34.8 | 29 |
| clang `-O2`, BVH | 158 ms | 6.6 | 152 |

CFabric is within **1.24×** of clang on a recursive f64 renderer, and the BVH is
**4.3×** faster than testing all 79 spheres per ray. The acceleration is
observation-only: `--brute` and BVH produce bit-identical framebuffers, asserted
in `tests/test_juggler.py`.

The 1987 comparison is the point of the exercise. The Amiga 1000 ran a 7.14 MHz
68000; the original 24-frame loop is commonly reported at **45 minutes to an hour
per frame**, i.e. roughly a day of rendering for one second of animation. The
same scene, same shading model, now renders in 8.2 ms.

Post-2-D-support audit (best-of-N interleaved, on a loaded host; treat as upper
bounds): the frame table above reproduces as-is (8.17 vs 6.56 ms/frame). Compiling
the juggler cart with and without the 2-D array machinery is a wash — **7.22 s vs
7.32 s** best-of-3 against the pre-2-D compiler — so the extra type machinery is
free. And a 64×64 f32 matmul through the JIT runs the same through subscripted
`a[i][k]` tables as through hand-flattened `a[i*N+k]` ones (**68 vs 66 ms**,
within noise), at 1.10–1.13× of clang `-O2`. The flattening workaround the demo
had to use was never a performance trick, and the demo no longer uses one:
its xyz tables are 2-D now, with frames bit-identical to the flattened version
(0x69197e81d91a3f6b through both CFabric and clang).

Full provenance, deviations and the animation design: [`examples/c/juggler/README.md`](../examples/c/juggler/README.md).

---

## 6. Compile Time & Code Size (CFabric vs GCC vs TinyCC vs Clang)

`bench/compile_matrix.py` (`make bench-compile`) compiles the differential-suite
programs plus the 5 examples (34 sources at the time of writing) — for the host
ISA (arm64 here)
with all four engines. Native compilers get `-std=c99 -O2`; CFabric implements C99
and has no optimisation levels. Per-program raw output:
[`bench/compile_results.txt`](../bench/compile_results.txt). §6.4 adds a real
workload (doomgeneric, 82 translation units) via `make bench-doom`.

`tests/programs/22_symbol_table_index.c` was added with the
synthesizer symbol-table fix described in §6.4. It is deliberately wide (96
typedefs, 96 enum constants, 64 globals, 24 structs), so it is one of the larger
inputs and it moves the geometric means on its own. On the other programs the
generated code is **byte-identical** to the previous run —
1,039 / 372 / 1,016 / 341 B — which is the useful cross-check: the change below is
speed, not codegen.

### 6.1 Compile time, milliseconds (lower is better)

| Engine | Geometric mean | What it includes |
| :--- | ---: | :--- |
| **CFabric (pipeline)** | **0.257 ms** | lex → synth → opt → PnR → emit, in-process, excludes process start |
| **CFabric (wall, compile only)** | **3.20 ms** | whole process, cross-target build (`--arch=x64`) so the program is not executed |
| GCC 16.2 `-O2` | 125.2 ms | parse + codegen + external `as` + `ld64` + write Mach-O |
| TinyCC 0.9.28 | 26.6 ms | parse + codegen + link a Mach-O executable |
| Clang 21 `-O2` | 64.4 ms | parse + codegen + link (dominated by SDK header parsing) |

So the in-process pipeline is **~104× faster than TinyCC** and **~487× faster than
GCC**, and the full CFabric process is still ~8× faster than TinyCC, ~20× faster
than Clang and ~39× faster than GCC. GCC is the slowest of the four on these small
inputs because on macOS it drives an external assembler and `ld64` for every file;
most of TinyCC's 27 ms is process start, not compilation.

Compiler-internals timing (`CF_LINK_TRACE=1` for pipeline stages,
`CF_OPT_TRACE=1` for per-pass optimizer time) is documented in
[`compile-parallelism.md`](compile-parallelism.md). The two recent changes there
are an exact worklist for fixed-point DCE (netlist-identical, ~10% off opt on
the largest single TU) and fork-based parallel `--link`, which is opt-in by
size and falls back to this sequential pipeline on any surprise.

The scaling is the interesting part: on the largest input, `examples/c/sudoku_dlx.c`,
CFabric takes 1.77 ms pipeline / 5.46 ms wall against 28.5 ms (tcc), 180.9 ms
(clang) and 281.1 ms (gcc) — CFabric's cost tracks the netlist, while the native
compilers' tracks inlining and header parsing.

The CFabric "wall" column measures a compile-only cross build and excludes
executable linking. Roughly 2.9 ms of that 3.20 ms comes from starting and
dynamically linking the CFabric process itself. The pipeline figure measures
code generation.

### 6.2 Generated machine code, bytes (lower is better)

| Engine | Geometric mean | Metric |
| :--- | ---: | :--- |
| **CFabric** | 1,076 | `code=` from `--stats`: emitted instructions **plus its literal pool** |
| GCC `-O2` | 383 | sum of `__text*` sections of the produced executable |
| TinyCC | 1,071 | `__text` section of the produced executable |
| Clang `-O2` | **353** | `__text` section of the produced executable |

CFabric is level with TinyCC on the geometric mean (1.00×), 3.05× Clang and 2.81×
GCC, and it wins where the source is branch-heavy rather than constant-foldable:
`05_functions_recursion_tco.c` is **844 B vs GCC's 1,388 B** and
`14_core_bricks_opt.c` is **2,048 B vs TinyCC's 4,208 B**. It loses badly on the
tiny fixed-checksum tests, where `-O2` folds whole computations to 64–348 bytes of
`__text` (`08_floats_f32_f64_fma`: 1,000 B vs 64 B). On the examples, which do real
work on runtime values, the gap to Clang is much smaller: `sort_merge` 2,300 B vs
2,264 B (**1.02×**), `sort_quick` 1.34×, `raytracer` 1.88×, `sudoku_dlx` 1.48×.

Note the metric is not perfectly symmetric: CFabric's figure includes the literal
pool it emits with the code, while the native compilers put constants in
`__const`/`__cstring`, outside `__text`.

### 6.3 Executable file size (native compilers only)

| | GCC `-O2` | TinyCC | Clang `-O2` |
| :--- | ---: | ---: | ---: |
| Geometric mean | 35,654 B | 38,629 B | 35,659 B |
| Smallest / largest | 33,432 / 51,960 B | 34,656 / 68,832 B | 33,432 / 51,960 B |

All three are dominated by the CRT and dyld stubs, which is why the totals track
each other within ~8% even when the generated code differs by 2–3×. CFabric has no
counterpart here: its output is a JIT'd code buffer, and the only image it writes
is the bare-metal kernel (4–17 KB ELF depending on the program).

### 6.4 A real workload: doomgeneric (82 translation units)

The programs above are 20–100 lines. `bench/doom_matrix.py` (`make bench-doom
DOOM_SRC=…`) runs the same four-engine comparison on doomgeneric's 80 engine
translation units plus the headless port and driver — exactly the TU set that
`make doom-link` builds. CFabric is measured with `--link --emit-only`, so it
compiles and links all 82 TUs but never runs them; the native compilers build a
normal executable, so their wall time includes assembling, object I/O and linking.

| Metric | CFabric | GCC `-O2` | TinyCC | Clang `-O2` |
| :--- | ---: | ---: | ---: | ---: |
| Wall clock (ms) | **126.9** | 10,886.4 | 446.5 | 3,775.5 |
| In-process pipeline (ms) | **122.8** | n/a | n/a | n/a |
| Generated code (B) | 1,036,084 | **223,396** | 441,556 | 270,836 |
| Executable (B) | n/a (JIT) | 583,400 | 790,336 | **567,048** |

At this size the parallel linker applies automatically. On the same host, the
same 82-TU link measured 157.7 ms at `--jobs 1`, 104.2 ms at 2, 71.0 ms at 4 and
66.8 ms at 8 workers (2.2-2.4×), with identical linked-engine startup output.
The absolute 122.8 ms below is the sequential pipeline on the original,
quieter host; the ratio is the portable number. See
[`compile-parallelism.md`](compile-parallelism.md) §3.

Two things change at this scale. First, CFabric's process overhead disappears into
the work: pipeline and wall clock converge at ~123 ms, because the ~2.9 ms startup
is noise against 82 compilations. It is **3.52× faster than TinyCC** end to end
(TinyCC has no optimiser to amortise either) and **29.8× faster than Clang** and
**85.8× faster than GCC** — the same ordering, but the margin over TinyCC shrinks
from ~8× on 2 KB test programs to 3.5× once per-file overhead stops dominating.

Second, the code-size ratio gets worse, not better: 1.03 MB of JIT image against
271 KB of Clang `__text` (**3.8×**), 442 KB of TinyCC (2.3×) and 223 KB of GCC
(4.6×). Nothing here is a regression — it is what a non-optimising compiler that
emits every function it is given looks like on a 30-year-old codebase, and
CFabric performs no link-time dead stripping of unused engine code. The
executable columns show the same effect from the other side: the
native binaries are 0.57–0.79 MB, mostly CRT, regardless of the 2× spread in
generated code. The *runtime* side of Doom's large switch statements is since
addressed: dense case intervals lower to a binary-search compare tree
(O(log n) compares instead of one per case), while the per-case compare chain
remains the main code-size cost of a big switch.

This row also found a real compiler bug, in the performance sense. The first
measurement was 398 ms, and profiling put about half of it in the preprocessor: macros
were stored in a flat array and `find_macro()` scanned it linearly — with a
`strlen()` per candidate — for **every identifier in the source**, so a TU with
Doom's ~1,000 header macros was quadratic. A 40,000-lookup synthetic file took
216 ms with 2,000 macros and 11 ms with 10. Replacing the scan with an FNV-1a
hash index (and storing each name's length) cut the 82-TU build from 398 ms to
256 ms with the same emitted code size and all four Doom frame hashes unchanged (`3945b019`, `40bc03a5`, `8db2d52d`, `3b05b325`). `#undef`
removes entries by swap-remove, so the index re-links the moved entry;
`tests/programs/21_macro_undef_redefine.c` pins that path.

The same trace then exposed the second one. After the macro fix, `synth` was the
largest phase (101 ms of 256) and the synthesizer had exactly the same shape: six
name tables — typedefs, struct tags, enum constants, globals, cores, externs —
searched by linear `strcmp`, with Doom's headers accumulating ~1,800 enum constants
in one table, so an identifier late in a TU walked most of it. All six now share
one FNV-1a index whose chain order preserves the old "first declaration wins"
result, rebuilt lazily on the first lookup after an append and cleared explicitly
when each translation unit starts. `synth` fell from **101.4 ms to 17.6 ms** and
the 82-TU build from **256.2 ms to 172.6 ms**, again with byte-identical code
(1,034,892 B) and all six frame hashes unchanged. The index lives in `c_synth.c`
and costs 144 KB of static BSS; its per-TU reset has a regression test
(`tests/test_link.py`, "symbol tables are reset between translation units"), because
an earlier version inferred the reset from a shrunken count and miscompiled
real Doom when a table grew back before its next lookup.

A third scan of the same shape was in the linker. `cf_link_lookup()` walked the
1,524-symbol table once per relocation, so the finalize pass alone cost 5.4 ms of
the build; it now uses the same FNV-1a index, and the index lives *inside* the link
state so `cf_link_begin()`'s existing `memset` is its reset — there is no second
lifetime to keep in step. Finalize dropped from **5.40 ms to 0.10 ms**, and because
emit-time extern resolution uses the same lookup, the 82-TU build went from
**172.6 ms to 164.2 ms**; an interleaved A/B of the two binaries in one session
gives 168.8 → 158.9 ms (5.8%).

Recording where the lex phase actually went showed that premise was wrong. It splits
90/10 between *preprocessing* (83.4 ms) and tokenizing (9.1 ms), so fusing the two
passes would have targeted the small half. Inside preprocessing the single largest
item was reading files: **3,608 `open()`/`read()`/`close()` cycles for ~40 distinct
headers** — the same small files read 82 times each — at 36.7 ms. Included text is
now cached and revalidated against `(mtime, size)` from `stat()`, so a header edited
between compiles is still re-read (there is a test for exactly that). The second
item was the comment/string state machine being run over lines that cannot produce a
token because they sit in a dead `#if` branch: 38% of all lines are inactive, and a
dead line that cannot start a directive, open a comment, splice the next line or
leave a parenthesis open is now skipped whole. Together, lexing fell from **86.7 ms
to 51.2 ms** and the 82-TU build from 164.2 ms to **122.8 ms**.

That last part has a subtlety worth recording: a skipped dead line still has to
account for lines exactly as the live path would, because diagnostics report line
numbers into the preprocessed text. A declaration left with an open parenthesis
spans two source lines and emits one, so the fast path tracks parentheses too;
`tests/test_pp_lines.py` pins it by including one guarded header twice and requiring
the dead pass to emit as many lines as the live one.

Lexing is still the largest phase at 51.2 ms (42%), and ~70% of what it processes is
the same header text re-parsed 82 times. That is what a lexed-text or PCH-style
cache would address; everything else is now proportional to the input.

The multiple-include fast path (`include_file()` in `src/frontend/c/c_lexer.c`)
now takes the common half of that: a header whose first directive is a classic
`#ifndef X` / `#define X` guard (or `#pragma once`) is recorded in the include
cache, and once `X` is defined a repeat include is skipped without reading or
preprocessing the file. The guard is only accepted when it wraps the whole file
- balanced `#endif`, no `#else`/`#elif` at its own level, only comments after it -
and the record is revalidated against `(mtime, size)`, so an edited header is
still re-read. Skipping the text keeps diagnostics exact: the line map is a
delta between source and pp lines, and both advance by one for the directive
line, so the delta is unchanged. A general lexed-text cache for unguarded or
macro-dependent headers is still future work.

All timings are the **fastest of five runs** after a warm-up (the machine is
shared; the minimum is the run least disturbed by other load, and reproduces an
idle machine's median to within a few percent). Each results file records the load
average it was measured under.

Reproduce both with:

```sh
make bench-compile
make bench-doom DOOM_SRC=/tmp/doomsrc2
```

Two adjustments were needed to make the native columns comparable:

* GCC's `ld64` wrapper emits program code into `__text_startup`, not `__text`, so
  the size probe sums every `__text*` section.
* GCC 16 defaults to C23, where `false`/`true` are keywords and the suite's
  `19_legacy_c_patterns.c` defines them as enum constants, so every compiler is
  invoked with `-std=c99` — which is also the dialect CFabric implements.

### 6.5 Why there is no tiering

These compile times are the design argument. A tiered JIT — interpret until hot,
then baseline-compile, then opt-compile, with deopt points — exists to amortise an
expensive compilation. At 0.257 ms for the whole pipeline (0.123 s for 82 TUs of
Doom, i.e. ~1.5 ms per TU), amortising it is unnecessary, so CFabric has no
interpreter, no profiler and no tiers: it compiles everything once and jumps in.
The taxonomy this sits in, and the cost it buys (no speculation, so 95% of `-O3`
rather than above it), is in
[`architecture.md` §5](architecture.md#5-execution-model-why-there-is-no-tiering).

### 6.6 Parser string views

On a Jetson AGX Thor running Linux ARM64, string views reduced frontend time
by 8–14% compared with `main` at `a255a29`. Both versions used Clang 18.1.3
at `-O2`. Each number is the median of seven alternating batches on the
same core. Each batch warmed up once and processed the same input in memory.
Lex time includes preprocessing. Synth time ends when netlist construction
finishes, before optimization and emission.

| Input | Iterations per batch | Lex (µs), main → nonull | Synth (µs), main → nonull | Total time saved |
|---|---:|---:|---:|---:|
| Game Boy core | 500 | 590.9 → 571.0 | 935.9 → 833.1 | 7.9% |
| TIGR demo | 1,000 | 223.1 → 209.6 | 315.4 → 267.3 | 11.6% |
| Raytracer | 2,000 | 62.3 → 55.9 | 106.6 → 90.6 | 13.1% |
| Sudoku DLX | 1,000 | 147.6 → 130.2 | 296.1 → 252.7 | 13.9% |
| C99 macros and function pointers | 3,000 | 36.3 → 32.9 | 59.4 → 53.5 | 9.5% |
| Macro undefinition and redefinition | 8,000 | 14.6 → 13.8 | 9.7 → 8.3 | 8.7% |

Build the benchmark driver against each checkout from the `nonull` workspace.
It prints lexer, synth and total time per iteration, along with token and node
counts. [Benchmark source](../bench/benchmark_parser.c)

```sh
bench_dir=$(mktemp -d)
git worktree add --detach "$bench_dir/main" a255a29
for variant in main nonull; do
    tree=$PWD
    if [ "$variant" = main ]; then tree=$bench_dir/main; fi
    make -C "$tree" CC=clang lib
    clang -std=c99 -O2 -I"$tree/src" bench/benchmark_parser.c \
        -L"$tree" -lcfabric -Wl,-rpath,"$tree" -o "$bench_dir/bench-$variant"
    "$bench_dir/bench-$variant" 500 examples/c/gameboy/gb_core.c
done
git worktree remove "$bench_dir/main"
```

### 6.7 V frontend: VTK Calc

VTK Calc (`app/calc.v` in [`trufae/vtk`](https://github.com/trufae/vtk)) is a
five-line `main` that imports the VTK toolkit, so one build lowers VTK plus the
V standard library it uses. It is a useful stress test for the native V
frontend because almost all of the work is in the frontend, not in the ARM64
bitstream.

Measured on macOS ARM64 with V 0.5.3 (`3845720`, the reference version the V
frontend targets) and vtk `main` (`218811a`). Each command built an executable
with default flags; runs were interleaved and the first two of each were
discarded.

| | median of 10 | vs reference V in the same session |
|---|---:|---:|
| cfabric, before | 6.73 s | 1.48× slower |
| cfabric, after | 0.87 s | 3.13× faster |

Reference V's own absolute time drifted between 2.7 s and 4.5 s across sessions
on this host, so only the same-session ratios are comparable. The in-process
phase split after the work is `lex 0.12 s · synth 0.28 s · opt 0.20 s ·
pnr 0.03 s · emit 0.04 s`; the rest is the external C compiler and linker.

Three changes, found by sampling the compile and measuring the child processes:

1. **Builtin declaration cache.** Every unqualified name re-listed
   `vlib/builtin` and re-read its files from disk, freeing the ones that did not
   match so the next lookup read them again. The sorted file list and each
   file's text now live for the whole program, and searches are memoized by
   `(kind, name, receiver, local)`. Synth fell from 4.6 s to 0.45 s.
2. **Concurrent header-bridge compiles.** The independent C bridge units were
   compiled one clang invocation at a time; up to eight now run concurrently
   before they are merged.
3. **Overlapped link-source compiles.** The vlib C sources handed to the final
   link were compiled after everything else. `stbi.c` alone takes 633 ms, so
   they are now started in the background once the declaration pass has read
   every `#flag` (before lowering), overlapping the whole lowering and code
   generation phase, and the resulting objects are substituted at link time.
   The flag set is hashed; if it changes later, the build falls back to
   compiling the sources at link time.

`tests/test_v.py` passes, and the `--app-info` output of the cfabric- and
V-built binaries is identical.

---

## 7. WebAssembly Baseline (clang wasm32 vs native clang)

This is the **LLVM ceiling** for a future CFabric Wasm backend: the identical
benchmark kernels from §1, compiled to WebAssembly and run in Node/V8, versus
the same source compiled natively with the same compiler.

Methodology:

- Same `bench/benchmark_vs_clang.py` kernels, same `volatile` anti-hoisting
  guards, same checksums.
- Native: `clang -O3` standalone binary, warmup + timed batch with an internal
  `CLOCK_MONOTONIC` timer (same driver shape as §1).
- Wasm: `clang --target=wasm32 -O2/-O3` (and `-O3 -msimd128`), freestanding
  module (no WASI: bump allocator + `mem*` + `sqrt`/`floor` shims), executed in
  **Node 26 / V8**; warmup and timed loop run *inside* Wasm.
- 5 measured batches, median; checksums verified against native.
- The native numbers below are from the same machine state as the Wasm runs.
  They are ~1.5–1.9× slower than the historical §1 table (thermal/frequency
  state), so compare rows **within this table**, not against §1.

| Benchmark | native `-O3` | wasm `-O3` | ratio | wasm `-O2` | wasm `-O3+SIMD` | module | compile |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Mandelbrot 240×160 | 1.90 ms | 1.81 ms | **0.95×** | 1.81 ms | 1.81 ms | 1.0 KB | 138 ms |
| Collatz 1..100k | 17.64 ms | 22.43 ms | 1.27× | 22.43 ms | 22.42 ms | 0.9 KB | 155 ms |
| Prime Sieve N=1M | 1.65 ms | 2.20 ms | 1.33× | 2.20 ms | **1.91 ms** | 1.3 KB | 130 ms |
| fib(35) | 44.36 ms | 34.61 ms | **0.78×** | 34.59 ms | 34.60 ms | 0.5 KB | 91 ms |
| Raytracer 320×200 (f64) | 4.04 ms | 4.47 ms | 1.11× | 4.47 ms | 4.47 ms | 3.3 KB | 148 ms |
| Sudoku MRV (3 hard) | 4.07 ms | 4.39 ms | 1.08× | 4.60 ms | 4.38 ms | 8.3 KB | 199 ms |
| Sudoku DLX+FC (4 hard) | 5.99 ms | 6.87 ms | 1.15× | 7.17 ms | 6.82 ms | 20.1 KB | 336 ms |
| Merge Sort N=100k | 6.27 ms | 9.27 ms | 1.48× | 9.33 ms | 9.00 ms | 2.0 KB | 114 ms |
| Quick Sort N=100k | 8.25 ms | 8.51 ms | 1.03× | 8.51 ms | 8.49 ms | 1.4 KB | 147 ms |

**Geometric mean: wasm `-O3` is 1.113× native `-O3` (111.3% of native time).**
All checksums match.

### 7.1 CFabric-Wasm MVP (scalar backend)

`./cfabric --wasm -o prog.wasm prog.c` emits a freestanding wasm32 module
directly from the netlist (hand-written sections, no LLVM/Binaryen). The MVP
lowers integers as i64, pointers as i64 wrapped at memory accesses, floats as
f32/f64, and recovers structured control flow from the flat CFG with a
Stackifier-style emitter: dominators, natural loops, a loop body kept
contiguous, `loop`/`block`/`if` scopes, and `br` to the right scope depth.
Functions that are irreducible, too large, or otherwise unplaceable fall back
to the original basic-block dispatcher (`loop` + `br_table`), so correctness
never depends on the structurer succeeding. Native and clang columns come from
the same run as the CF-wasm numbers; absolute times are lower than §7's table
(different thermal state) — compare ratios within a table.

| Benchmark | native `-O3` | clang-wasm | **CF-wasm** | CF/clang | CF compile | CF module | clang compile | clang module |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Mandelbrot 240×160 | 1.17 ms | 1.12 ms | 1.17 ms | 1.04× | 3.3 ms | 1.2 KB | 75 ms | 1.0 KB |
| Collatz 1..100k | 10.85 ms | 13.96 ms | 13.99 ms | 1.00× | 3.4 ms | 0.9 KB | 71 ms | 0.9 KB |
| Prime Sieve N=1M | 1.03 ms | 1.42 ms | 1.32 ms | **0.92×** | 3.6 ms | 1.8 KB | 78 ms | 1.3 KB |
| fib(35) | 27.90 ms | 22.36 ms | 26.74 ms | 1.20× | 3.5 ms | 0.7 KB | 62 ms | 0.5 KB |
| Raytracer 320×200 (f64) | 2.53 ms | 2.80 ms | 2.37 ms | **0.85×** | 3.9 ms | 8.4 KB | 67 ms | 3.3 KB |
| Sudoku MRV (3 hard) | 2.55 ms | 2.75 ms | 3.43 ms | 1.25× | 4.3 ms | 29.8 KB | 98 ms | 8.3 KB |
| Sudoku DLX+FC (4 hard) | 3.81 ms | 4.47 ms | 5.85 ms | 1.31× | 5.6 ms | 27.4 KB | 202 ms | 20.1 KB |
| Merge Sort N=100k | 3.93 ms | 5.86 ms | 6.94 ms | 1.19× | 3.6 ms | 2.9 KB | 77 ms | 2.0 KB |
| Quick Sort N=100k | 5.17 ms | 5.40 ms | 6.20 ms | 1.15× | 3.6 ms | 2.3 KB | 81 ms | 1.4 KB |

**Geometric mean CF-wasm / clang-wasm: 1.090×** — effectively parity, and
faster than clang-Wasm on Prime Sieve and Raytracer. All checksums match native
and clang-Wasm.

The dispatcher was the entire gap: replacing it with the structurer took the
geomean from **2.185× to ~1.09×** (fib 42.0 → 26.7 ms, Quick Sort 26.1 → 6.2 ms,
Mandelbrot 3.58 → 1.17 ms), while module sizes stayed in the same range.
The trade-off is explicit: CFabric emits a correct module in **~3–6 ms**, ~19–37×
faster than clang-wasm32.

Function pointers are supported through a `funcref` table (`table[i] =
function i`, pointer values hold `i + 1` so `0` stays `NULL`) and
`call_indirect` with a type interned from the call site's `OP_ARG` types and
the declared return kind. That is what lets the Game Boy core run: its
`opf[256]` opcode dispatch is an indirect call.

Game Boy core as Wasm (Node 26/V8, same run):

| | native CFabric JIT | **CFabric-Wasm** | ratio |
| :--- | ---: | ---: | ---: |
| 600 frames, dmg-acid2 | 0.22 s | **0.34 s** | 1.55× |
| per frame | 0.37 ms | 0.57 ms | — |

Parity is exact: all 13 blargg ROMs report "Passed" with identical state
hashes and cycle counts, dmg-acid2's 23,040 framebuffer bytes match, and
Libbet's 600-frame hash matches the golden native hash.

Extern calls are supported through wasm imports: each referenced libc symbol
becomes an `env` import whose type is recovered from the call site's `OP_ARG`
types and the declared return type, with one import per distinct signature
(printf's arities each get a type; the host provides one JS function per name).
`bench/wasm_host.js` implements printf/snprintf, malloc/calloc/realloc/free
(growing linear memory above the stack), mem*/str*, qsort with a C comparator
via the exported table, getenv/atoi/atoll and libm. Structural tail calls use
`return_call`, so `sum_tail(100000, 0)` runs in constant stack. The whole
32-program differential suite runs under Wasm (`tests/run_tests.py --wasm`)
with identical stdout to clang. Frames are addressed downward inside the
1 MiB shadow stack (each frame is `[$sp - size, $sp)`), so large locals do
not overflow the top of linear memory; the 32-program suite includes
`29_bulk_memory.c` to pin that.

Remaining limitations: SIMD is disabled for `ARCH_WASM` (Brick #5 is scalar
only there), FMA is lowered to mul+add (these kernels happen to checksum-match),
and the host ABI uses i64 for all C integers (BigInt from JS). Function
pointers to externs are still rejected; `--wasm-names` emits the optional
`name` section for debugging.

Reproduce: `make bench-wasm-cfabric` (writes `bench/wasm_cfabric_results.txt`).

Observations:

- V8's Wasm tier-up is competitive with native clang here: it is *faster* on
  Mandelbrot and fib, and within 1.5× on all but Merge Sort. Wasm's fixed-width
  SIMD only helps Prime Sieve with this compiler (`1.33× → 1.16×`), because
  clang does not auto-vectorise the other kernels at `-O3`.
- This was the ceiling for a CFabric Wasm backend. With the structurer, CFabric
  lands at **1.099× clang-Wasm** — parity — while compiling in ~3–5 ms instead
  of 60–230 ms. CFabric's differentiators remain compile time and a single
  zero-dependency binary; runtime is now in the same band as clang. Module
  sizes are still larger where clang benefits from `wasm-opt`-style layout and
  from sharing one memory layout across functions.
- Caveats: core Wasm has no scalar FMA, so any benchmark whose native result
  depends on fused multiply-add may differ; these kernels happened to agree.
  The module sizes exclude `wasm-opt`; native numbers are frequency-sensitive.
- Context: on the same machine state, CFabric-native is **1.055× clang `-O3`**
  (94.8% of `-O3` speed, §1/`bench/benchmark_vs_clang.py`). CFabric-Wasm at
  ~1.10× clang-Wasm is therefore within ~1.16× of CFabric-native on these
  kernels — while compiling in a few milliseconds and emitting a
  self-contained module.
- Reproduce: `make bench-wasm` (writes `bench/wasm_results.txt`).

## 8. Executable & Codegen Optimization Gains

Two coordinated optimization rounds improved standalone native executables and in-process JIT execution across Apple Silicon ARM64, x86-64, and RV64 while keeping compile latency under ~1 ms per program (`0.458 ms` pipeline geomean across 37 programs):

### 8.1 Why Each Pass Speeds Up Generated Code

1. **Zero-copy ABI coalescing, cross-call allocation & caller-saved leaves (`src/pnr.c`)**:
   - **Caller-saved Flip-Flop pools & topological parameter unpacking**: leaf functions allocate into `x1..x5`/`d3..d7` (ARM64), `t3..t6`/`ft3..ft7` (RV64), and `xmm4..xmm11` (x86-64) with zero stack frame (`arm_frameless`). Overflow call-free slots use `x15..x12`/`d16..d23` instead of pushing callee-saved registers.
   - **ABI coalescing (`4b-abi`) & spill-slot recycling**: `OP_ARG` sources, call results, and `OP_RET` expressions are coalesced directly into ABI registers (`x0..x7`/`d0..d7` on ARM64; `rdi/rsi/rdx/rcx/r8/r9/xmm*` on x86-64) whenever `pnr_abi_interval_safe()` proves interference-free liveness, and stack spill slots are recycled (`spill_free_at[256]`) instead of growing frames monotonically. Combined with capping `X64_CALLER_FP` pinning (`< 5` when calling, `< 7` otherwise), x86-64 `raytracer` `shade()` spills dropped from **44 -> 2**.

2. **Known-bits width elimination (`src/opt.c`)**:
   - Forward bit-width propagation (`s_val_width` with 2-pass `slot_width` fixed-point inference on local Flip-Flops) eliminates redundant `uxtb`/`uxtw`/`and` chains after narrow loads, masks, and comparisons (`gb_cli.o` width extensions dropped **-95.8%**, from `2,113` to `88`).

3. **Static BSS grouping, whole-TU aliasing & 4 KB anchor hoisting (`src/opt.c`, `src/bitstream_arm64*.c/inc`)**:
   - File-scope `static` zero-initialized globals `<= 256` B (`!cf_arm64_object_pipeline_active()`) are packed into a single Mach-O/ELF local BSS region (`lcf_static_bss` / `.Lcf_static_bss`), allowing `pass_hoist_global_addrs()` to slide a **4 KB (`ARCH_ARM64`) / 2 KB (`ARCH_RV64`) window** and share one base register across clustered globals (`adrp` instructions in `gb_cli.o` dropped from **1,327 -> 1,235 -> 497**, beating Clang `-O3`'s `498`).
   - Whole-TU `addr_taken` analysis (`cf_compute_global_addr_taken()`) lets `mem_bases_disjoint()` disambiguate distinct globals (even with dynamic array indices) and non-address-taken `static` globals against unknown pointers in Load-CSE and Store-to-Load Forwarding.
   - In object emission (`bitstream_arm64.c`), non-weak extern calls lower to direct `bl`, single-use `OP_GLOB_ADDR` + `OP_MEM_LD/ST` fold into `adrp x16 + ldr/str` (`RELOC_GLOBAL_LDST`), and FP constants use per-core inline literal pools after `ret`.

4. **Scalar Replacement of Aggregates (`pass_sroa` in `src/opt.c`)**:
   - Runs in Rounds 1 & 2 (after `pass_const_and_sr()` and `inline_into_core()`) to promote non-escaping, non-overlapping, type-consistent `OP_STACK_ADDR` slots (`MEM_I32`/`U32`/`I64`/`F32`/`F64`, up to 8 int + 8 fp `FlopSlot`s) into registers. Cores whose remaining `OP_STACK_ADDR` nodes are pruned by `pass_dce()` have `local_mem_bytes` cleared to `0`, unlocking leaf inlining and frameless execution.

5. **Multi-round inlining, entry shrink-wrapping & sibling tail calls (`src/opt.c`, `src/bitstream_arm64.c`, `src/bitstream_x64.c`)**:
   - Two-round bottom-up inlining expands tiny wrappers (`live <= 24`) and single-callsite helpers (`live <= INLINE_MAX_SINGLE_LEAF`), followed by dead static core pruning in non-batched builds.
   - **Trade-off validated by benchmarking**: relaxing `core_is_inlinable()` to inline nested-loop `cal_loops == 2` helpers (`dlx_cover`/`dlx_uncover`) improved ARM64 `sudoku_dlx` EXEs marginally (`1.47× -> 1.41×`) but caused severe register spilling on x86-64 (5 callee-saved GPRs), regressing batched x86-64 `Sudoku DLX+FC` to `5.50×` `-O3`; keeping `cal_loops >= 2` excluded restored x86-64 `Sudoku DLX+FC` to **`1.30×` (`8.61 ms` vs `6.62 ms`)**.
   - **Sibling tail calls (`pass_sibling_tail_calls()`)** convert eligible tail `OP_CORE_CALL` + `OP_RET` into `AFIX_CORE_B26` (ARM64) / `XFIX_CORE_REL32` (x86-64) jumps after restoring any saved registers, and **`try_emit_arm64_shrink_wrap()`** hoists pure/tail-accum base-case guards (such as `fib`: `cmp x0, #1; b.gt ...; ret`) ahead of prologue frame setup.

6. **ARM64 ISel fusion (`src/bitstream_arm64.c`)**:
   - Combines single-use `OP_AND`/`OP_AND_IMM` + `OP_BRZ`/`OP_BRNZ` into `tbz`/`tbnz`/`tst`, single-use `OP_CMP`/`OP_CMP_IMM` + `OP_ADD` into `cmp + csinc`, consecutive same-target `OP_BR_CMP`/`OP_BR_CMP_IMM` into `cmp + ccmp + b.cond`, `OP_FCMP #0.0` into `fcmp dn, #0.0`, general logical immediates (`cf_arm64_encode_logical_imm()`), and adjacent aligned `OP_MEM_LD`/`OP_MEM_ST` pairs (`I64`/`F64`/`I32`/`U32`/`F32`) into `ldp`/`ldpsw`/`stp`.

### 8.2 Measured Code Density & Executable Speedups

| Target / Metric | Before Rounds 1–2 | After Round 1 (`59c0d8f`) | Final (Rounds 1–2) | Delta / vs Clang `-O3` |
| :--- | :---: | :---: | :---: | :---: |
| **`gb_cli.o` total insns** | 12,391 | 10,619 | **9,240** | **-25.4%** (`-13.0%` vs `59c0d8f`) |
| **`gb_cli.o` `adrp` loads** | 1,327 | 1,235 | **497** | **-62.5%** (`-59.8%` vs `59c0d8f`; `-O3`: 498) |
| **`gb_cli.o` `mov` insns** | 2,225 | 1,629 | **1,327** | **-40.4%** |
| **`gb_cli.o` `uxtw`+`uxtb`** | 2,113 | 88 | — | **-95.8%** |
| **`gb_cli.o` `stp` / `ldp`** | 244 / 244 | 175 / 175 | **191 / 244** | paired `ldp`/`stp` + `4` `ccmp` |
| **x86-64 `raytracer` `shade()` spills** | 44 | — | **2** | **-95.5% spills** |
| **RV64 `raytracer` retired insns** | 37,659,700 | — | **36,991,500** | **-668,200 insns** (`-1.8%`) |
| **`gb_cli` 600f EXE** *(Ratio vs `-O3`)* | 650.6 ms (`~2.0×`) | 315.57 ms (`1.57×`) | `1.51×` *(same-run `486.7` vs `321.7 ms`)* | **>2.0× speedup from baseline** |
| **`juggler` 24f EXE** *(Ratio vs `-O3`)* | 209.2 ms (`~1.26×`) | 126.46 ms (`1.24×`) | `1.22×` *(same-run `199.4` vs `163.4 ms`)* | **~1.7× speedup from baseline** |
| **`make bench` ARM64 geomean** | 1.052× | 1.032× | **1.042× (`96.0%` of `-O3`)** | **2.42× faster than TCC** |
| **`make bench` x86-64 geomean** | — | 1.131× | **1.139× (`87.8%` of `-O3`)** | **1.86× faster than TCC** (`Merge Sort 0.93×`) |

### 8.3 Masked-blit SIMD template (Punity 2D+DSP)

The 2D blit in `examples/c/punity/punity.h` is the hottest loop of the Punity
benchmark:

```c
for (y = 0; y != dst_h; ++y) {
    for (x = 0; x != dst_w; ++x) {
        *dst = *src ? *src : *dst;   /* or, with a constant colour: ? mask : */
        src += src_step_x;
        dst += dst_step_x;
    }
    dst += dst_step_y;
    src += src_step_y;
}
```

Every earlier vectorizer template missed it for four independent reasons: the
loop condition is `!=` rather than `<`; the body is a long, branchy ternary
rather than a single assignment; the accesses are a pointer walk rather than
`arr[iv]`; and the IR had no vector compare at all (only
`VLOAD/VSTORE/VSPLAT/VADD/VSUB/VMUL/VFMA/VBIT/VMIN/VMAX/VHSUM`).

The new `V8` template (`try_synth_simd_blit()` in `src/frontend/c/c_synth.c`)
matches exactly that body shape and runs 16 bytes per iteration:

- `OP_VCMPEQZ` (new: NEON `cmeq vd.16b, vn.16b, #0`, SSE2 `pcmpeqb`) turns the
  `*src` test into an all-ones lane mask;
- the existing bitwise vector ops turn the ternary into a select: with the
  source colour `out = src | (m & dst)`, with a constant colour
  `out = maskvec ^ (m & (maskvec ^ dst))`, where `m` is set where `*src == 0`;
- a runtime guard falls back to the original scalar loop when either pointer
  step is not exactly `+1` (hflip's source step is `-1`) or when `dst`
  overlaps `src` from above (an in-place blit whose destination is within one
  vector of the source); the induction variable, both pointers and the row
  remainder are carried exactly, so partial rows and odd widths stay correct;
- counted-loop matching now also accepts `!=` conditions; unrolling,
  parallelisation and the other SIMD templates remain restricted to `<`.

Measured on the in-process ARM64 benchmark (`bench/benchmark_vs_clang.py`, the
current 19-kernel corpus; the tables above predate several kernels):

| Metric | Before | After | Clang `-O3` |
| :--- | :---: | :---: | :---: |
| Punity 2D+DSP runtime | 18.65 ms (`1.32×`) | **10.81 ms (`0.77×`)** | 14.00 ms |
| Corpus geometric mean | `0.908×` | **`0.881×`** | `1.000×` |

Punity's checksum is unchanged (bit-identical output to Clang), and the new
`tests/programs/41_simd_masked_blit.c` pins both select forms, vector
multiple/remainder/short widths, the hflip fallback and overlapping in-place
blits.

### 8.4 Induction-variable strength reduction and constant hoisting (`CF_IV_SR`, `CF_CONST_HOIST`)

Two hoist kinds added to Pass 4b2 (`src/ir/opt.c`), both **off by default**:

- `CF_IV_SR=1` rewrites `MUL(iv, invariant)` inside a loop with a unit-step
  induction variable into an additive induction variable: `t = k*iv` is
  initialised in the preheader and advanced as `t += k` right after the IV
  write, so every in-loop use still sees the right value. This is the
  transform Clang applies to FFT's `k*n`.
- `CF_CONST_HOIST=1` materialises a loop-invariant `OP_CONST` once in the
  preheader into a Flip-Flop slot and replaces its in-loop uses with slot
  reads. It is subject to the existing per-loop register-pressure budget
  (`licm_budget_ok`), and allocates an FP slot (`is_fp`/`is_f32`) for FP
  constants.

FFT DFT N=256 medians over 3 runs (checksum identical to Clang):

| Variant | FFT runtime | vs Clang `-O3` |
| :--- | :---: | :---: |
| default | 0.748 ms | `1.10×` |
| `CF_IV_SR=1` | 0.718 ms | `1.07×` |
| `CF_IV_SR=1 CF_CONST_HOIST=1` | **0.714 ms** | **`1.05×`** |
| Clang `-O3` | 0.673 ms | `1.00×` |

The 19-kernel corpus geomean is `0.881×` by default, `0.891×` with
`CF_IV_SR` and `0.886×` with both - within per-kernel run noise, which is why
neither transform is enabled by default. Native tests pass 40/40 with both
gates on.

### 8.5 Byte-sum SIMD widening (`OP_VPADAL`)

The SIMD reduction matcher (`V5` in `src/frontend/c/c_synth.c`) only accepted
`F64`/`F32`/`I32`/`I64` element types. `u8` was excluded for a good reason: the
only available byte-lane arithmetic was `VADD`, which wraps at 8 bits, so summing
a byte array in `VEC_I8x16` lanes would silently overflow. Byte sums therefore
fell through to the 32-byte SWAR template in the C2 case - four 64-bit loads per
iteration, each masked, shifted and added, around 15 instructions per 16 bytes.

The new `OP_VPADAL` is a fused widening accumulate: `acc.4s += pairwise-widen(src)`
twice, i.e. every four consecutive source bytes are added into one 32-bit lane of
the accumulator. Because the accumulator is 32-bit, a byte lane can never
overflow (a lane would need ~4 million iterations). ARM64 lowers it to two
instructions - `uaddlp vtmp.8h, vsrc.16b` then `uadalp vacc.4s, vtmp.8h` - and the
matcher now accepts a `u8` sum whose accumulator is `int`, `unsigned`, `long` or
`unsigned long`.

Measured on a standalone 2 GB byte-sum kernel (checksum identical to Clang):

| Engine | Time | vs Clang `-O3` |
| :--- | ---: | ---: |
| Clang `-O3` | 0.05 s | `1.00×` |
| CFabric, SWAR path | 2.16 s | `~43×` |
| CFabric, `OP_VPADAL` | **0.10 s** | **`~2×`** |

That is a **21× speedup** over the SWAR path.

The same widening also made the combined scan - `s += a[i]; hits += (a[i] == K);` -
vectorise (template `V9`). Both reductions share the loaded vector: the sum uses
`OP_VPADAL`, and the hit count turns the bytes into an all-ones mask
(`VBIT` xor with the splatted key, then `VCMPEQZ`) which `OP_VPADAL` also widens.
A mask byte is `0xFF`, so the accumulator totals `255 × matches` and one exact
`/255` at the end recovers the count. On the same 2 GB scan the kernel went from
**2.17 s** (scalar) to **0.25 s**, against Clang `-O3`'s **0.45 s** (best of 3) -
it now beats Clang, where before it was ~4.7× behind. The 0..200-length
remainder path is verified element-for-element against Clang.

x86-64 keeps SWAR: unlike ARM64,
which has v0-v2 as emitter scratch, the x64 allocator has no XMM register outside
every pool (xmm14/15 are in `X64_FP_COMB`), so a widening sequence there would
have to clobber a live value. The kernel is now part of
`bench/benchmark_vs_clang.py` ("Byte Sum N=1M"), so future matrix runs track it.

The same audit also fixed the `VEC_I8x16` encodings of `VADD`/`VSUB`: ARM64 fell
through to `fadd.2d`/`fsub.2d` and x86-64 to `addpd`/`subpd` for byte lanes; they
now emit `add.16b`/`sub.16b` and `paddb`/`psubb`. (No current matcher emits byte
`VADD`, which is why the bug was latent - `OP_VPADAL` is the intended byte path.)

### 8.6 Small memory-block unrolling and an RV64 copy fix

`OP_MEM_BLOCK` is how a struct assignment or a bulk copy reaches the backends, and
every backend used to lower it as a 16-byte register loop even when the block was a
single 16- or 32-byte struct copy - six instructions of loop setup for one or two
useful moves. Blocks of at most 64 bytes are now unrolled with immediate offsets:
ARM64 uses `ldp`/`stp` pairs (`stp xzr, xzr` for zero fill), x86-64 uses 8-byte
moves through `r11`, and RV64 uses `ld`/`sd`. The 16-byte loop remains for larger
blocks.

While doing this, the RV64 loop turned out to be copying only half its bytes: it
emitted one 8-byte `ld`/`sd` pair per iteration but advanced the cursor by 16 and
counted `size >> 4` iterations, so a 128-byte block copied 64. It now emits both
halves. `tests/rv64/rv64_bodies.h` gained a 128-byte aggregate-copy kernel so the
differential suite would catch a regression; it passes 25/25 checksums against
`clang -O2`.

### 8.7 Frontend string/char fast paths

- **Multiple-include fast path** (`src/frontend/c/c_lexer.c`, see §6.4): a repeat
  include of a guarded header no longer reads or preprocesses it.
- **Bulk literal capture**: the string-literal loop stored one byte per
  `cf_store_literal`; it now copies a `strcspn` run at a time.
- **Literal dedup**: identical string literals share one `str_pool` slot, and thus
  one runtime address (which C permits).
- **`strlen("literal")` folding**: folded to a constant when the name resolves to a
  declared extern and no user core shadows it. `strcmp`/`memcmp` are deliberately
  *not* folded: only the sign of their result is defined, and this compiler already
  documents that Darwin and ASan return different exact values.

Identifier interning (hashing each identifier once) was investigated and dropped:
macro lookup runs during preprocessing before tokens exist, so there is no token
hash to reuse, and the parallel-prefix lexer forks, so intern ids could not cross
the process boundary.

## 9. Key Takeaways

1. **95.0% of Clang `-O3` speed on ARM64 (91.7% on x86-64) at 145×–465× faster compile time**: Under hot-P-core batched benchmarking with identical C99 source and identical `CLOCK_MONOTONIC` timing, CFabric achieves a **1.052× geometric mean vs. Clang `-O3` on ARM64** (beating `-O3` on **Sudoku MRV `0.83×`**, **Raytracer `0.88×`**, **Quick Sort `0.98×`**, and **Mandelbrot `0.99×`**, and tying **Collatz `1.00×`**) and **1.090× vs. Clang `-O3` on x86-64** (beating `-O3` on **Sudoku MRV `0.89×`**, **Merge Sort `0.90×`**, **Prime Sieve `0.94×`**, and **Quick Sort `0.96×`**).
2. **Beats TinyCC 18/18 across both ISAs**: CFabric executes **1.37×–5.01× faster than TinyCC on ARM64** (**2.40× geomean**) and **1.24×–3.95× faster on x86-64** (**1.94× geomean**), while compiling **6×–48× faster than `tcc -run`** and shipping in a smaller single multi-target binary (`302–391 KB` `-Os` vs. `~400 KB` single-arch `tcc`).
3. **Why CFabric compiles 6×–48× faster than `tcc -run` and 145×–465× faster than `clang -O3`**: Even in-memory, `tcc -run` parses ~22,000 lines (~1.28 MB) of host Xcode SDK headers per invocation; CFabric injects lightweight virtual standard headers and runs zero-`malloc` linear passes over a static 16-byte netlist.
4. **Why CFabric approaches and beats `clang -O3`**: Exact-CFG backwards dataflow liveness with interval-coloring Dual-Bank Flip-Flop pinning (`x19..x28` + `d8..d15` + call-free `q4..q7` on ARM64; `rbx, r12..r15`, `r8..r10` + `xmm6..11` on x86-64; `s1, s2..s11` + `fs0, fs2..fs11` on RV64), frameless leaf prologues, PC/RIP-relative FP literal pools, hardware `fmin`/`fmax`/`popcnt`/`ctz`, LVN + dominating Load-CSE & non-aliasing Store-to-Load Forwarding, LICM, selective loop-aware inlining, associative TRE accumulator loopify, netlist branchless if-conversion, Granlund-Montgomery `SMULH` strength reduction, `madd`/`fmadd`/`lea` DSP fusion, and a 128-bit NEON/SSE2+SSE4.1 counted-loop auto-vectorizer.
