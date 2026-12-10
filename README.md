# CFabric

**A ~302 KB (Linux ELF) / ~391 KB (macOS Mach-O) stripped `-Os` binary (see `make size`), quad-target (ARM64, x86-64, RV64 & wasm32), zero-dependency FPGA-HLS C99 compiler, embeddable micro-JIT, WebAssembly emitter, Verilog-2001 RTL emitter, bare-metal kernel compiler, and Windows x64 PE32+/COFF cross-compiler.**

Built as a sibling project to **PyFabric**, CFabric applies the exact same **zero-`malloc` flat 16-byte FPGA circuit netlist** architecture to **Synthesizable C99 + `libc` FFI** across **ARM64 (AArch64), x86-64 (SysV AMD64) and RISC-V 64 (RV64IMAFD / LP64D)** from a single zero-dependency C99 codebase. Source and preprocessor text use static buffers by default; `--grow-buffers` (or `CF_GROW_BUFFERS=1`, or `cf_set_buffer_growth(1)`) opts into heap growth for oversized sources and headers.

For the origin and design story behind the project, read [CFabric: Origin & Architecture](https://lasarux.com/posts/cfabric/).

![CFabric running the Game Boy emulator, the 1987 Juggler raytracer, and the TIGR rasteriser](docs/images/hero.png)

*Three of the demos, all compiled and JIT-executed by CFabric: Libbet on the Game Boy core, Eric Graham's 1987 Juggler, and the TIGR rasteriser.*

---

## Quick start

Requires a C99 compiler and `make`. The test oracle and the differential
suites additionally use `clang`; the harness scripts use Python 3.

```sh
make                          # builds cfabric + libcfabric.so/.dylib
./cfabric examples/c/raytracer.c
./cfabric --stats examples/c/sudoku.c
./cfabric --version
sudo make install             # optional: PREFIX=$HOME/.local, DESTDIR=...

make CC=clang check           # -Wall -Wextra -Werror (the Makefile defaults CC to cc)
make test-par                 # the `make test` suites, run concurrently
make test-portable            # Linux/CI subset; full `make test` is macOS-only
make golden-check             # generated code unchanged across the corpus
make test-oracles             # Xtensa/RV64 encoders + QEMU (skips missing tools)
```

| Host | Builds | `make test` | `make test-portable` |
| :--- | :---: | :---: | :---: |
| macOS 14+ (Apple silicon) | ✅ | ✅ full matrix | ✅ |
| macOS x86-64 (Rosetta slice) | ✅ | ✅ | ✅ |
| Linux x86-64 | ✅ | — (macOS suites) | ✅ + gcc smoke build |
| Linux ARM64 | ✅ | — (macOS suites) | ✅ |
| Linux RV64 | ✅ (expected) | — | not yet exercised |

**Targets vs hosts:** every build can emit ARM64, x86-64, RV64, wasm32, Verilog
and bare-metal images, but the in-process JIT only *executes* code for the host
ISA. `--parallel` likewise requires `target_arch == HOST_ARCH`, so it is
unavailable for wasm32, `--verilog`, `--bare-metal` and cross-target emission.

**Windows x64 (cross-target):** `--target=x86_64-windows` emits PE32+ console
executables (`--exe`), COFF relocatable objects (`-c`) and multi-TU in-process
linked images (`--link`). The compiler still runs on macOS/Linux; generated
programs use the Microsoft x64 ABI and LLP64 data model and import only from
`ucrtbase.dll`/`kernel32.dll`. See
[`docs/windows-target.md`](docs/windows-target.md) and `make test-windows`.

**Experimental:** ESP32 / ESP32-S2 / ESP32-S3 (Xtensa LX6/LX7) firmware.
`--arch=xtensa --bare-metal -o firmware.elf` compiles the 32-bit integer C
subset and boots under QEMU (`make test-xtensa-qemu`, 18 programs in both
default and `--density` modes); the encoder is validated byte-for-byte against
Espressif's `xtensa-esp-elf-as` (`make test-xtensa-enc`, 89/89). Not yet:
ESP-IDF / windowed ABI, floating point, 64-bit integers, global initializers
and libc. See [`docs/xtensa-plan.md`](docs/xtensa-plan.md).

**Experimental (Z80 / Game Boy SM83):** `--arch=z80` compiles the 16-bit/8-bit integer C subset
to Zilog Z80 machine code for CP/M (`.com`, `ORG 0x0100`), ZX Spectrum 48K
(`.sna`, `ORG 0x8000`), and MSX1 cartridges (`.rom`, `ORG 0x4011`); `--arch=gb`
(`--arch=sm83` or `-o *.gb`) targets the Game Boy Sharp SM83 CPU and 32 KB
`.gb` ROMs (`ORG 0x015D`). Validated against `sjasmplus` (`make test-z80-enc`),
`z80_bdos_run`, `openMSX`, and `cfabric`'s built-in Game Boy emulator (`gb_cli`).
See [`docs/z80-8bit-graphics.md`](docs/z80-8bit-graphics.md), `make z80-mandelbrot`,
and `make gb-mandelbrot`.

![Z80 Mandelbrot on CP/M, ZX Spectrum 48K, and MSX1](docs/img/mandel_z80.png)

![Game Boy SM83 Mandelbrot in gb_cli](docs/img/mandel_gb.png)

**Experimental (6502):** `--arch=6502` compiles the 16-bit/8-bit integer C subset
to MOS 6502 machine code using Zero Page (`$02..$0F`) virtual registers and a
software frame stack for Commodore 64 (`.prg`), Apple II (`.a2`), and Apple I
(`.a1` / Wozmon `.mon`). Validated against `ca65` (`make test-6502-enc`),
`m6502_run` (`make test-6502-emu`), and VICE (`x64sc`).
See [`docs/6502-targets.md`](docs/6502-targets.md) and `make 6502-mandelbrot`.

![6502 Mandelbrot on Commodore 64, Apple II, and Apple I](docs/img/mandel_6502.png)

**Experimental (68000):** `--arch=68000` (`--arch=m68k`) compiles the 32-bit
big-endian ILP32 integer C subset to Motorola 68000 machine code using
position-independent `PC`-relative addressing and `A6` stack frames for Atari ST
(`.prg` / `.tos`), Commodore Amiga (`.adf` bootable floppy), and raw binaries
(`.bin`). Validated against `m68k-elf-as` (`make test-68k-enc`), `m68k_run`
(`make test-68k-emu`), Hatari, and FS-UAE.
See [`docs/68k-targets.md`](docs/68k-targets.md) and `make 68k-mandelbrot`.

![68000 Mandelbrot on Atari ST and Commodore Amiga](docs/img/mandel_68k.png)

**Experimental (Intel 8086 / MS-DOS):** `--arch=8086` compiles the 16-bit
integer C subset to real-mode MS-DOS images: flat `.COM` (`CS = DS = ES = SS =
0100h`) and small-model MZ `.EXE` with separate code and data/stack segments. 16-bit pointers/offsets,
`INT 21h` console I/O. Runs in DOSBox, DOSBox-X and FreeDOS; validated by a
real-mode QEMU boot shim (`make test-8086-emu`) and DOSBox output tests
(`make test-8086-dosbox`).
See [`docs/dos-8086-target.md`](docs/dos-8086-target.md) and `make 8086-example`.

**Experimental (Digital PDP-11):** `--arch=pdp11` compiles the 16-bit integer
C subset to PDP-11 machine code as a flat image loaded at `01000`, with a
7-word startup stub and DL11 console I/O at `177560h`–`177566h`, so it runs on
hardware, under SIMH, and in the in-tree interpreter. The eight addressing
modes make most operations a single instruction with a memory operand; EIS
(`MUL`/`DIV`/`ASH`/`ASHC`) is used, and signed division goes through a small
emitted helper because hardware `DIV` is unsigned. Validated by golden encoder
vectors (`make test-pdp11-enc`, 60/60), 35 C programs at `-O2` and `-O0`
(`make test-pdp11-emu`), and the same programs on SIMH's independent PDP-11
(`make test-pdp11-simh`). `.lda` output is a DEC absolute-loader image that
SIMH's `load` reads directly; `.sav` output is an RT-11 memory image whose
runtime uses the monitor's EMT 340/341/350 console calls.
See [`docs/pdp11-target.md`](docs/pdp11-target.md), `make pdp11-example` and
`make pdp11-mandelbrot` (a 16-bit fixed-point ASCII renderer).

![PDP-11 Mandelbrot in the in-tree interpreter](docs/img/mandel_pdp11.png)

**Code size:** `--density` selects each target's compact encoding. Today that
means Xtensa 16-bit `.n` forms (including forward short branches), RV64 RVC
(the full integer subset plus compressed loads/stores and branches), x86-64
`rel8`/`imm8` forms, and 4-byte alignment on x86-64/ARM64 instead of 16.
`make density-report` prints the before/after for every target. The default
output is unchanged. See
[`docs/architecture.md` §12](docs/architecture.md#12-code-density).


`--parallel` is about the **program** being compiled. `--link --jobs N` is about
the **compiler**: it compiles a multi-TU program's translation units in forked
workers. See [`docs/compile-parallelism.md`](docs/compile-parallelism.md).

On ARM64, `./cfabric --jobs 8 -o app main.c parser.c codegen.c` also
compiles native objects concurrently before the system link.
`make bench-gpu-objects` compares CPU and hybrid object-build throughput.
See the [CPU and GPU build benchmarks](docs/gpu-build-benchmark.md).

---

## Supported Languages & Maturity

| Frontend | Status | Extensions / `--lang` | Scope & Limitations |
| :--- | :--- | :--- | :--- |
| **C99 + `libc` FFI** | **Mature (Primary)** | `.c`, `.h` / `--lang=c` | Full C99 compiler & micro-JIT; runs Doom, the Game Boy emulator, and all `make test` suites. First-class `--verilog` HLS frontend. |
| **Fab** | **Stable** | `.fab` / `--lang=fab` | Indentation-based systems and HLS language. Lowers via the C frontend (inherits `#pragma cf hls` & exact-width RTL). |
| **Vala** | **Experimental** | `.vala` / `--lang=vala` | Direct netlist frontend with typed inference, structs, classes, and native ABI calls. First-class `--verilog` frontend. [Vala frontend](docs/vala.md) |
| **V** | **Experimental** | `.v` / `--lang=v` | Direct netlist frontend with scalar functions, control flow, and single-file tests. First-class `--verilog` frontend. [V roadmap](src/frontend/v/ROADMAP.md) |
| **TypeScript** | **Experimental** | `.ts` / `--lang=ts` | Native functions, strings, JSON data, and typed native-module imports on ARM64 and x86-64. [TypeScript examples](examples/ts/) |
| **Typed Forth** | **Experimental** | `.tforth` / `--lang=tforth` | Declared stack effects, typed C interop, and checked ownership of integer slices. [Typed Forth guide](docs/tforth/README.md) |
| **Tier-1 FPGA Micro-Languages** | **Experimental (v1.2.0)** | **MicroRust** (`.rs`), **MicroZig** (`.zig`), **MicroMATLAB** (`.m`), **MicroPython** (`.py`) | FPGA-focused subsets (`src/micro/`) with explicit `i8`–`u64` widths, `#[hw]`/`@hw`/`@hls` kernel/pipeline/unroll directives, and opt-in fixed-point helpers (`cf_q8_8_mul`, `cf_q16_16_mul`, `cf_q15_sat_add`). Verified by `tests/test_fpga_hls.py` and `tests/test_micro_conformance.py`. See [`docs/fpga-hls.md`](docs/fpga-hls.md). |
| **19 Legacy Micro-Languages** | **Experimental (v1.2.0)** | **MicroGo** (`.go`), **MicroJS** (`.js`), **MicroJava** (`.java`), **MicroPHP** (`.php`), **MicroBASIC** (`.bas`), **MicroForth** (`.fs`/`.fth`), **MicroJulia** (`.jl`), **MicroLua** (`.lua`), **MicroR** (`.r`), **MicroFortran** (`.f90`/`.f`), **MicroPascal** (`.pas`), **MicroC++** (`.cpp`/`.cc`), **MicroC#** (`.cs`), **MicroNim** (`.nim`), **MicroChapel** (`.chpl`), **MicroOdin** (`.odin`), **MicroD** (`.d`), **MicroAda** (`.adb`/`.ads`), **MicroMojo** (`.mojo`) | Statically-typed / type-inferred numeric & HLS micro-subsets (`src/micro/`). **No** dynamic runtime, GC, exceptions, reflection, or full stdlib. Verified by `python3 tests/test_micro_samples.py` and `python3 tests/test_micro_conformance.py` (55/55 native + Verilator). See [`docs/M10_RELEASE_READINESS.md`](docs/M10_RELEASE_READINESS.md) for per-language limitations and target matrix. |

The upstream **SQLite 3.55 amalgamation** also builds, unmodified, as a hosted
object, and its `shell.c` CLI builds with CFabric too: `make test-sqlite`
compiles the 9.8 MB `sqlite3.c`, links the smoke test, and requires output
identical to a clang build; it then diffs a scripted shell session against
clang. See [`docs/sqlite.md`](docs/sqlite.md).

---

Build an individual frontend with `make FRONTENDS=vala`, `make FRONTENDS=v`, or `make FRONTENDS=ts`. The default build includes C, Fab, Vala, V, TypeScript, Typed Forth, and the legacy micro-language translators. [Frontend configuration and Vala usage](docs/vala.md)

The TypeScript frontend supports single-argument `JSON.parse(text)` and
`JSON.stringify(value)`. Use object and array literals to build data, and use
dot or bracket access to read fields, elements, and array lengths. These
collections use the frontend's `any` type. Invalid JSON and input nested beyond
256 levels produce a runtime error. Run the
[configuration example](examples/ts/json.ts) or the
[JSON-RPC example](examples/ts/json-rpc.ts) with `./cfabric`.

## Performance: CFabric vs. TinyCC (`tcc`) vs. Clang

Measured via [`bench/benchmark_vs_clang.py`](bench/benchmark_vs_clang.py) on **100% identical C99 source**. **Runtime** is in-process `clock_gettime(CLOCK_MONOTONIC)` (median of 5 batched runs, `volatile` anti-hoisting guards, verified identical checksums). **Compile latency is wall-to-wall**: one whole process per engine producing a `-c` object, so exec, dynamic loading, system-header parsing and codegen are counted for CFabric, TinyCC and Clang alike. See [`docs/performance.md`](docs/performance.md) for the full breakdown:

![Compile latency and runtime normalized to clang -O3](docs/images/benchmark.svg)

### ARM64 Native (Apple Silicon)

| Benchmark | **CFabric Compile** (wall) | **CFabric Run** | **TCC Compile** (wall) | **TCC Run** | **Clang `-O0` Compile** (wall) | **Clang `-O0` Run** | **Clang `-O3` Compile** (wall) | **Clang `-O3` Run** |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **Mandelbrot 240x160** | 4.46 ms | 1.11 ms | 8.7 ms | 1.64 ms | 30.6 ms | 1.69 ms | 38.9 ms | 1.16 ms |
| **Collatz 1..100k** | 4.32 ms | 10.83 ms | 8.8 ms | 23.18 ms | 31.1 ms | 24.15 ms | 37.1 ms | 10.77 ms |
| **Prime Sieve N=1M** | 4.20 ms | 0.88 ms | 8.5 ms | 5.30 ms | 30.7 ms | 6.75 ms | 45.2 ms | 1.01 ms |
| **Byte Sum N=1M** | 4.43 ms | 0.76 ms | 8.6 ms | 1.35 ms | 33.2 ms | 1.01 ms | 47.2 ms | 0.06 ms |
| **fib(35)** | 4.81 ms | 27.99 ms | 8.9 ms | 45.84 ms | 32.7 ms | 50.46 ms | 35.2 ms | 27.73 ms |
| **Raytracer 320x200 (f64)** | 5.49 ms | 2.16 ms | 9.3 ms | 7.30 ms | 34.8 ms | 7.25 ms | 47.1 ms | 2.53 ms |
| **Sudoku MRV (3 hard)** | 5.97 ms | 1.99 ms | 9.4 ms | 5.97 ms | 34.3 ms | 5.16 ms | 77.0 ms | 2.54 ms |
| **Sudoku DLX+FC (4 hard)** | 7.31 ms | 4.18 ms | 9.2 ms | 15.50 ms | 38.8 ms | 11.16 ms | 214.5 ms | 3.69 ms |
| **Merge Sort N=100k** | 4.60 ms | 4.03 ms | 9.2 ms | 11.89 ms | 33.2 ms | 11.14 ms | 53.0 ms | 3.94 ms |
| **Quick Sort N=100k** | 4.43 ms | 5.01 ms | 8.9 ms | 9.36 ms | 34.4 ms | 8.57 ms | 49.4 ms | 5.21 ms |
| **Floyd-Warshall N=160** | 6.55 ms | 0.46 ms | 9.8 ms | 9.82 ms | 32.4 ms | 7.28 ms | 51.0 ms | 1.89 ms |
| **Bytecode VM (switch)** | 4.62 ms | 2.60 ms | 8.7 ms | 11.51 ms | 33.0 ms | 11.41 ms | 43.5 ms | 4.35 ms |
| **Navier-Stokes 64x64** | 5.75 ms | 5.63 ms | 9.5 ms | 15.10 ms | 35.2 ms | 13.51 ms | 84.3 ms | 5.44 ms |
| **Navier-Stokes 3D 24^3** | 5.33 ms | 10.82 ms | 9.1 ms | 35.61 ms | 35.3 ms | 32.64 ms | 221.1 ms | 9.83 ms |
| **World3 Econ Sim (64x200y)** | 5.34 ms | 4.81 ms | 9.5 ms | 9.41 ms | 34.6 ms | 9.48 ms | 54.1 ms | 4.05 ms |
| **FFT DFT N=256** | 5.05 ms | 0.47 ms | 9.0 ms | 0.79 ms | 33.2 ms | 0.76 ms | 45.7 ms | 0.42 ms |
| **3-Body Orbit (200k steps)** | 5.68 ms | 6.48 ms | 8.6 ms | 16.33 ms | 33.5 ms | 14.67 ms | 49.4 ms | 4.85 ms |
| **Fortran Self-Host (BC1->BC2)** | 6.38 ms | 0.66 ms | 9.7 ms | 3.02 ms | 38.8 ms | 2.69 ms | 88.6 ms | 0.88 ms |
| **Punity 2D+DSP (31M px)** | 14.36 ms | 10.85 ms | 12.0 ms | 86.21 ms | 67.1 ms | 74.93 ms | 316.3 ms | 14.15 ms |
| **Core War (80k cycles)** | 5.00 ms | 1.01 ms | 9.3 ms | 3.89 ms | 34.0 ms | 2.80 ms | 45.9 ms | 1.11 ms |
| **Geometric mean (20)** | **5.46 ms** | **3.18× vs TCC · 99.5% of `-O3`** | **9.2 ms** | — | **35.0 ms** | — | **64.2 ms** | — |

### x86-64 (SysV AMD64 via Rosetta 2) — pending re-run

The earlier Rosetta 2 table mixed CFabric's in-process `--stats` compile counter
with TinyCC/Clang wall times and has been removed. A native x86-64 TinyCC is now
built and CFabric's x64 `-c` path is fixed, but the full suite has not been
re-run. See [`docs/performance.md`](docs/performance.md) §2a for the native
Linux x86-64 **wall-to-wall** matrix.

### RISC-V 64 (RV64IMAFD, bare-metal QEMU)

No RISC-V hardware is available here, so every engine is booted as a freestanding image on `qemu-system-riscv64` and compared by **instructions retired**, measured in-guest from the `mtime` register under `-icount shift=0` (deterministic; 1 tick = 100 instructions). TinyCC has no RISC-V backend, so the field is CFabric vs GCC 16.2 vs Clang 23.

| Benchmark (instructions retired) | **CFabric** | GCC `-O2` | GCC `-O3` | Clang `-O2` | Clang `-O3` |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **Mandelbrot 240×160** | 10.46M | **8.21M** | **8.21M** | 9.19M | 9.19M |
| **Collatz 1..100k** | 90.10M | **47.00M** | 48.88M | 61.60M | 61.60M |
| **Prime Sieve N=1M** | **14.15M** | 17.62M | 14.99M | 15.50M | 15.50M |
| **Sudoku MRV (3 hard)** | 28.99M | 16.79M | **16.11M** | 18.92M | 18.16M |
| **`fib(30)`** | 37.70M | **18.25M** | 18.98M | 30.45M | 30.45M |
| **Raytracer 320×200 (`f64`)** | 36.41M | 29.48M | **24.99M** | 28.42M | 28.42M |
| **Sudoku DLX+FC (4 hard)** | 64.47M | 46.84M | **37.10M** | 70.64M | 66.79M |
| **Merge Sort N=100k** | 38.93M | 32.53M | **31.56M** | 35.48M | 32.92M |
| **Quick Sort N=100k** | 20.55M | **16.60M** | 16.64M | 16.70M | 16.71M |
| **Geometric Mean** | 31.12M | **22.62M** | **21.28M** | 26.30M | 25.80M |

CFabric lands within **1.18× of Clang `-O2`** and **1.38× of GCC `-O2`** on instructions retired, **wins Prime Sieve outright**, compiles **20×–57× faster** (4.3 ms vs 89 ms / 251 ms), and all five engines produce **bit-identical checksums on 9/9 benchmarks**. Because RV64IMAFD has no `csel`, if-conversion is disabled for this target and `?:` lowers to a real branch (Collatz −30%, Merge Sort −22% versus eager MUX synthesis). The optional `--zbb` profile replaces the 24-instruction SWAR `popcount`/`ctz` with single `cpop`/`ctz` instructions (**−70%** on bit-manipulation code, beating the ARM64 build of the same source). Full methodology, image-size table and caveats: [`docs/performance.md`](docs/performance.md#4-risc-v-64-bit-rv64imafd--bare-metal-qemu-matrix); reproduce with `make bench-rv64`.

### Example Programs (compile + execution, ARM64)

The five flagship programs in `examples/c/` (real `main()`, `printf`, `malloc`) rather than isolated kernels. **Compile is wall-to-wall** (`-c`, one whole process per engine, including exec/dyld/system headers/codegen; no linking). Execution time is the minimum of 25 process runs with the ~2.4 ms macOS process-startup constant subtracted. Reproduce with `make bench-examples`; full ARM64/x86-64/RV64 tables are in [`docs/performance.md` §5](docs/performance.md#5-example-programs--end-to-end-compile--execution).

| Example | **CFabric compile** (`-c`, wall) | **CFabric run** | Clang `-O3` compile (`-c`, wall) | Clang `-O3` run | CFabric run vs `-O3` |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **raytracer** (320×200, `f64`) | **6.00 ms** | **2.19 ms** | 45.9 ms | 2.62 ms | **0.84×** |
| **sort_merge** (N=100k) | **5.05 ms** | 4.49 ms | 64.9 ms | **4.30 ms** | 1.04× |
| **sort_quick** (N=100k ×3) | **4.64 ms** | **7.84 ms** | 46.1 ms | 8.26 ms | **0.95×** |
| **sudoku** (3 puzzles) | **6.09 ms** | **1.97 ms** | 68.8 ms | 2.69 ms | **0.73×** |
| **sudoku_dlx** (4 hard) | **8.32 ms** | 4.19 ms | 204.4 ms | **3.71 ms** | 1.13× |

All five also produce byte-identical output when compiled for RV64 and booted under QEMU, and land at 1.22×–1.80× of the best GCC/Clang RV64 build on instructions retired (3.6–5.4 ms compile time).

### WebAssembly baseline

CFabric now has an **AOT wasm32 backend** (`./cfabric --wasm -o prog.wasm
prog.c`). It emits a freestanding module straight from the netlist, with no
LLVM/emscripten dependency, and exports every defined C function. The scalar
MVP covers integers, floats, memory, structs/address-taken locals, recursion,
direct calls, **function pointers** (a `funcref` table plus `call_indirect`,
with pointer values kept off zero so `NULL` stays `NULL`) and **host imports**:
each `extern` call becomes a wasm import resolved against `bench/wasm_host.js`
(printf/snprintf, malloc, mem*/str*, qsort with a C callback, getenv/atoi,
libm). Structural tail calls lower to `return_call`, so deep tail recursion
does not grow the stack. Frames are addressed strictly inside the 1 MiB
shadow stack — each frame occupies `[$sp − size, $sp)` with `$sp` captured
*after* the reservation — so large local aggregates neither collide with the
caller's frame nor overflow the top of linear memory (`29_bulk_memory.c`
pins this). SIMD is still disabled for `ARCH_WASM`, and
`--wasm-names` adds a `name` section for readable DevTools/stack traces.

That makes the compiler's whole 32-program differential suite runnable as
Wasm: `python3 tests/run_tests.py --wasm` (part of `make test`) compiles every
`tests/programs/*.c` to a module, validates it and diffs its output against
clang. `make fuzz` complements it with generated UB-free programs (structs,
bit-fields, pointers, switches, block scopes and tentative declarations)
compared on native, x86-64 and Wasm: `make fuzz FUZZ_CASES=200 FUZZ_SEED=7`.
A nightly workflow runs several fuzz seeds and the optional-tool oracles on
macOS.

The clang-wasm32 baseline and the CFabric-vs-clang comparison are in
[`docs/performance.md` §7](docs/performance.md#7-webassembly-baseline-clang-wasm32-vs-native-clang):
the same nine kernels run in Node/V8, all checksums matching. clang-Wasm is
**1.113× native** on the geometric mean; the CFabric-Wasm MVP is **1.10×
clang-Wasm** (parity, and faster on two kernels), but compiles in **~3–5 ms
instead of 62–202 ms** (19–37× faster)
and emits comparable modules (0.7–29.8 KB). Control flow is recovered with a
Stackifier-style structurer (dominators, natural loops, `loop`/`block`/`if`
scopes) and falls back to a `br_table` dispatcher only for irreducible CFGs.
Because indirect calls work, the **Game Boy emulator now runs as Wasm**: its
`void (*opf[256])(void)` opcode dispatch becomes `call_indirect`. All 13
blargg ROMs report "Passed" with byte-identical state hashes and cycle counts,
dmg-acid2's 23,040 framebuffer bytes match the native JIT, and 600 frames take
~0.34 s in V8 (~1.6× the CFabric-native JIT, ~29× realtime).

![dmg-acid2 rendered by the CFabric Game Boy core](docs/images/acid2.png)
`make demo-gameboy-wasm` builds and runs it in Node; `make
demo-gameboy-web-serve` builds the browser demo (canvas, WebAudio, keyboard,
drag-and-drop ROMs) and serves it at
`http://localhost:8000/examples/c/gameboy/web/`; see
[`examples/c/gameboy/README.md`](examples/c/gameboy/README.md#webassembly).

Reproduce with `make bench-wasm`, `make bench-wasm-cfabric` and
`make demo-gameboy-wasm`.

### Compiler Overview

| Dimension | **CFabric** | **TinyCC (`mob`)** | **Clang 21 (`-O3`)** |
| :--- | :--- | :--- | :--- |
| **Stripped Binary Size** | **391 KB macOS / 302 KB Linux (`-Os`); 488 KB macOS / 514 KB Linux (`-O2`)** *(every target in 1 bin; reproduce with `make size`)* | 398–407 KB *(1 arch per bin)* | 118.8 MB *(compiler binary alone)* |
| **Compile Latency (20 benchmarks, wall-to-wall `-c`)** | **5.46 ms** | 9.2 ms | 64.2 ms |
| **Execution Model** | One-shot whole-program JIT into a W^X slab — no interpreter, no tiers | Compile-and-go to a file | AOT, static binary |
| **Generated Code (`__text`) vs Clang** | 1,176 B (2.8×) | 1,284 B (3.1×) | **418 B** |
| **C Standard Coverage** | Synthesizable C99 + virtual headers + `dlsym` `libc` | Full C99 / partial C11 + real SDK headers | Full C89/C99/C11/C17/C23 |
| **Optimization Passes** | Const fold, magic-div `SMULH` SR, LVN & dominating Load-CSE + Store-to-Load Forwarding, LICM, DSP FMA/LEA fusion, hardware `fmin`/`fmax`/`popcnt`/`ctz` & FP literal pools, branchless MUX & netlist if-conversion, direct `&&`/`\|\|` short-circuit, binary-search `switch` dispatch (O(log n) compares; linear chain preserved for overlapping cases), bulk `memset`/`memcpy` block lowering, selective loop-aware inlining, associative TRE accumulator loopify, counted-loop unrolling, 128-bit NEON/SSE SIMD auto-vectorizer (fill/copy/arith/SAXPY/sum/FMA/min-max/masked-blit select), global-addr hoisting, cold-exit outlining, DCE, Exact-CFG Interval-Coloring PnR | Single-pass naive register/stack codegen | Full LLVM SSA, LICM, inlining, auto-vectorization |
| **Targets in Single Binary** | ARM64 + x86-64 + RV64 + Verilog-2001 + Bare-Metal (ARM64 EL1, x86-64 Long Mode & RV64 M-Mode) | Single configured CPU | Multi-ISA (with external linker) |
| **Embeddable In-Process JIT** | `libcfabric` (**~407 KB `-Os` / ~503 KB `-O2`**) | `libtcc` | LLVM OrcJIT (~tens of MB) |

---

## Four Ways to Use CFabric

### 1. Standalone Quad-Target C99 JIT Runner
```sh
make          # builds native cfabric + libcfabric.dylib/.so
make x64      # on Apple Silicon macOS, also builds cfabric-x64 + libcfabric-x64.dylib

./cfabric --stats examples/c/raytracer.c
./cfabric --stats examples/c/sudoku.c
./cfabric --stats examples/c/sudoku_dlx.c
./cfabric --stats examples/c/sort_merge.c
./cfabric --stats examples/c/sort_quick.c
arch -x86_64 ./cfabric-x64 --stats examples/c/sudoku_dlx.c

# Inspect synthesized FPGA circuit netlist or emitted machine-code bitstream for any ISA
./cfabric --netlist --stats tests/programs/03_dsp_fusion.c
./cfabric --heatmap --emit-only examples/c/sudoku_dlx.c
./cfabric --timing --emit-only examples/c/sudoku_dlx.c          # longest/shortest path per core
./cfabric --netlist --timing --emit-only tests/programs/03_dsp_fusion.c   # per-wire long=/short=
./cfabric --profile-gen=/tmp/p.cfprof examples/c/sudoku_dlx.c && ./cfabric --profile-use=/tmp/p.cfprof --heatmap --emit-only examples/c/sudoku_dlx.c
./cfabric --arch=x64 --disasm -e 'int add(int a, int b) { return a + b; }'
./cfabric --arch=rv64 --netlist --disasm -e 'int add(int a, int b) { return a + b; }'
./cfabric --arch=rv64 --zbb --stats tests/programs/14_core_bricks_opt.c   # RV64GC + Zbb
./cfabric --overflow-checks examples/c/sudoku_dlx.c   # trap on signed int overflow
```

`--overflow-checks` checks ordinary C on ARM64, x86-64, RV64, and wasm.
It traps signed arithmetic overflow, division or remainder by zero, and
negative or oversized shift counts. Signed left shifts also require a
nonnegative left operand and a result that fits its promoted signed type.
Integer conversions to signed destinations check the destination's range.
Unsigned arithmetic and integer conversions to unsigned types retain
modulo behavior. Invalid integer constant expressions are compile errors.
Floating-point conversions are outside this flag's coverage.
The trap uses a breakpoint or wasm `unreachable`. On hosted native targets
it first writes
`cfabric: <reason> in <function> at line <n>` to stderr.

`--timing` prints a per-IP-core static timing table: `Long` is the setup
critical path (longest combinational path between sequential boundaries) and
`Short` is the hold proxy (shortest Flip-Flop-to-Flip-Flop path; `0` means a
direct flop-to-flop copy). Both are in abstract latency units from
`cf_op_latency()` plus the spill penalty, and `--timing=<ns>` sets the delay per
unit for the `Fmax` estimate (default `1.0`). The `Attrib` column splits the
critical path's latency by op family (`fpdiv`/`div`/`call`/`mem`/`mul`/`alu`/
`spill`, summing to `Long`), so a deep path names its cause, `Work`/`ILP` show
whether a core is latency-bound (`ILP ≈ 1`) or throughput-bound, and `Hot`
(with `--heatmap`) is the deepest path through hot nodes so a long cold path is
not mistaken for a hot one. It is a relative model for comparing
cores and catching regressions, not timing signoff.

See [`docs/heatmap-profiling.md`](docs/heatmap-profiling.md) for the full guide to `--heatmap`, ARM64 PGO (`--profile-gen` / `--profile-use`), `CritCost`, `RegPressure`, and thermal circuit SVG generation, and to `--timing` and the `CRITPATH` gap tag. [`docs/timing-analysis.md`](docs/timing-analysis.md) covers how to read the timing table, the heat × depth workflow, and what a corpus audit found.

On macOS and Linux, put `-o` before the C file to save a native executable.
CFabric emits the native object and invokes `cc` to link it.
With `--exe`, `-o` can also follow the source, and the output defaults to `a.out`.

```sh
./cfabric -o a.out a.c
./a.out
```

`--gc-functions` removes functions unreachable from the entry point, exported
interfaces, or explicit roots. It works with single- and multi-file hosted builds,
in-process links, Windows executables, WebAssembly, and bare-metal images.
WebAssembly and Verilog keep public functions as exports or top-level modules.
Use `--keep-function=NAME` at the final link to retain a function and its
dependencies. For a system linker, use the function's external C name.

Pass `--gc-functions` with `-c` to prepare an object for a later dead-stripping link.
ELF (ARM64, x86-64, and RV64) uses `--gc-sections`, Mach-O (ARM64 and x86-64) uses
`-dead_strip`, and Windows x64 COFF uses `/OPT:REF`.

```sh
./cfabric --gc-functions -o app main.c library.c
./cfabric --gc-functions --keep-function=keep_me -o app main.c library.c
./cfabric --gc-functions -Wl,-u,_keep_me -o app main.c library.c  # macOS
./cfabric --target=x86_64-windows --gc-functions --exe -o app.exe main.c library.c
```

The native linker's `-u` option also retains an external symbol. Calls inside
reachable functions, including an external `memset` of a buffer the program
never reads back, still run.

Experimental GPU targets: `--gpu=cuda` emits PTX, `--gpu=hip` emits HIP C and
`--gpu=metal` emits MSL, all launched in-process through lazily `dlopen`ed
vendor libraries. Metal is validated end-to-end on Apple Silicon and HIP on AMD
(`gfx1036` Raphael, ROCm 5.7): both compile offline and run live kernels,
including calls/recursion, SIMD, FP64, device heap and persistent dispatch.
CUDA remains text-only without hardware here. See
[`docs/gpu-targets.md`](docs/gpu-targets.md).

Source and preprocessor text stay in static buffers (1 MiB source, 4 MiB
preprocessed text, 16 KiB scratch slices); oversized input is rejected with a
diagnostic instead of allocating. Pass `--grow-buffers` for large generated C or
big headers:

```sh
./cfabric -I huge-headers main.c --grow-buffers
```

In the library, the same opt-in is `cf_set_buffer_growth(1)` (persists across
`cf_compile()` calls), and in scripts `CF_GROW_BUFFERS=1`.

On ARM64 and x86-64 hosts, `--link` compiles multiple C files as separate
translation units and runs the linked program in the JIT.

```sh
./cfabric --link main.c helpers.c
```

On macOS, `-c` writes ARM64 and x86-64 Mach-O objects. On Linux, it writes ARM64,
x86-64, and RV64 ELF objects. The x86-64 and RV64 writers use the
system assembler. Set `CF_ASSEMBLER` to a target-capable Clang when cross-compiling
on a host whose Clang lacks the target. Executables and shared libraries use the
system linker. On macOS, CFabric can start linker setup while compiling a
single C source with the system compiler driver. For large inputs, it can also
combine library requests that resolve to the same system SDK stub. `-fPIC`
defines `__PIC__` and `__pic__`. For large native sources, up to eight workers
can parse independent function bodies and generate machine code in parallel.
Tokenization can start while preprocessing is still running.
Set `CF_OBJECT_JOBS=1` for serial compilation or choose a limit from 2 to 8.

CFabric can also link objects itself instead of invoking the system linker:
`--linker=cfabric` reads ELF32/ELF64 objects and `ar` archives and writes a
static executable (IA-32, AArch64 and RISC-V 64 today). This is what lets a
cross build produce a kernel without a target `ld`:

```sh
./cfabric --linker=cfabric --arch=i686 -o kernel.elf entry.o kernel.o libgcc.a
```

See [`docs/linker.md`](docs/linker.md) for the supported relocations and the
roadmap (shared objects, GOT/PLT and TLS still use the system linker).

CFabric assembles `asm`, `__asm`, and `__asm__` templates in-process. ARM64
supports 64-bit register templates with named or numbered operands and the
`r`, `=r`, and `=&r` constraints. The register instructions include
`mov`, `mvn`, `neg`, `add`, `sub`, `mul`, `smulh`, `umulh`, `and`,
`orr`, `eor`, `lsl`, `lsr`, `asr`, `udiv`, and `sdiv`. The built-in
assembler also supports empty compiler barriers, `nop`, breakpoints,
and common fence and hint instructions on the native instruction sets.
CFabric also accepts standalone `.s` files. See [Assembly](docs/assembly.md)
for the instruction list, file syntax, and supported output modes.

```sh
./cfabric -c -fPIC library.c -o library.o
ar rcs libexample.a library.o

# macOS
./cfabric -dynamiclib -o libexample.dylib library.o

# Linux
./cfabric -shared -o libexample.so library.o
```

`-shared` accepts C sources, objects, and archives and uses the system linker
to produce a shared library. On macOS, `-dynamiclib` is an alias for `-shared`.
Use `-dynamic` to request dynamic linking for either an executable or a shared
library.

For build systems, `-M` prints a make rule containing the C source and the
headers read from disk. Run it with the same `-D`, `-I`, and `-fPIC` flags as
the object build. Use `-MT` to set the rule's target.

```sh
./cfabric -M -MT library.o -fPIC library.c
```

### 1b. Real libraries: the TIGR rasteriser (`examples/c/tigr`)
```sh
make demo-tigr          # 1,067 lines of unmodified tigr -> tigr_demo.ppm
                        # (output is byte-identical to clang's: hash + full PPM)
make demo-tigr-cocoa    # native AppKit window, no SDL/GL/deps: the host JIT-compiles
                        # tigr_cart.c and blits Tigr::pix via CoreGraphics
make demo-tigr-pong     # auto-playing Pong (stateful cart, integer physics + AI)
make demo-tigr-window   # the same carts in an SDL2 window (brew install sdl2)
```
Compiling it required five real compiler fixes (struct parameters and returns by
value, `(*p) = v` lvalues, the AAPCS64 9th-argument ABI, and missing virtual
`<stdio.h>` declarations) — see [`examples/c/tigr/README.md`](examples/c/tigr/README.md).

![TIGR rasteriser output](docs/images/tigr.png)

### 1c. The Juggler: Eric Graham's 1987 raytracer, live (`examples/c/juggler`)
```sh
make demo-juggler       # Graham's own rt1.c + robot.dat (79 spheres), 8.2 ms/frame
make demo-juggler-ham   # the same, quantised like a HAM-6 display
```
The real 1987 renderer over the real 1987 scene — three chrome balls and a
humanoid built from interpolated sphere chains, swinging its arms and juggling.
CFabric is within **1.24×** of clang `-O2` (8.2 vs 6.6 ms/frame) and the frames
are **bit-identical**; a new BVH makes it 4.3× faster than testing all 79 spheres
per ray, with `--brute` asserted to produce the same image. The original took
reportedly 45 minutes per frame on a 7.14 MHz Amiga. See
[`examples/c/juggler/README.md`](examples/c/juggler/README.md).

![The Juggler, rendered by CFabric](docs/images/juggler.png)

### 2. Embeddable Micro-JIT (`libcfabric`)
```c
#include "cfabric.h"

cf_add_symbol("my_host_cb", (void *)my_host_cb);
if (cf_compile("double saxpy(double a, const double *x, double *y, int n) { ... }") == 0) {
    double (*fn)(double, const double *, double *, int) = cf_get_fn("saxpy");
    double res = fn(2.5, x, y, n);  /* zero wrapper overhead: native C ABI! */
}
```

### 3. Verilator-Clean C-to-Verilog-2001 FPGA HLS (`--verilog`)
```sh
./cfabric --verilog -o accel.v tests/programs/03_dsp_fusion.c
verilator --lint-only -Wno-WIDTH --top-module poly_mac accel.v

# Tier-1 FPGA micro-language kernel with testbench
./cfabric --verilog --tb -o gcd16.v kernel.zig
```
`--verilog` infers exact `[W-1:0]` port, register, and wire widths (`1`–`64` bits), lowers `/` and `%` to a shared multi-cycle restoring `ST_DIV` FSM (pass `--verilog-comb-div` for single-cycle combinational division), guards simulation-only `$display` calls with `` `ifndef SYNTHESIS ``, and honors `#pragma cf hls kernel|pipeline|unroll` (plus `#[hw]`, `@hw`, `// @hls`, `% @hls` in Tier-1 micro-languages). It predefines `__VERILOG__` so host-only I/O (such as `putchar` in `examples/c/rule110.c`) can be guarded with `#ifndef __VERILOG__`. See [`docs/fpga-hls.md`](docs/fpga-hls.md) and [`docs/M6_FPGA_SYNTHESIS.md`](docs/M6_FPGA_SYNTHESIS.md).

### 4. Bare-Metal Kernels for ARM64 EL1, x86-64 Long Mode & RISC-V 64 M-Mode (`--bare-metal`)
```sh
# ARM64 EL1 kernel (688 B image with "ARM\x64" header, PL011 UART0 & PSCI shutdown)
./cfabric --bare-metal --arch=arm64 -o examples/c/cos_arm64.bin examples/c/cos_kernel_arm64.c
qemu-system-aarch64 -M virt -cpu cortex-a72 -m 128M -nographic -kernel examples/c/cos_arm64.bin

# x86-64 Long Mode kernel (5.2 KB Multiboot1 ELF32 -> 1 GB 2 MB page tables -> 64-bit Long Mode + COM1)
./cfabric --bare-metal --arch=x64 -o examples/c/cos_x64.elf examples/c/cos_kernel_x64.c
qemu-system-x86_64 -nographic -no-reboot -kernel examples/c/cos_x64.elf

# RISC-V 64 kernel (4.9 KB ELF64 EM_RISCV @ 0x80000000, M-mode stub parks secondary harts,
# enables mstatus.FS, NS16550A UART0 @ 0x10000000, SiFive Test Finisher poweroff)
./cfabric --bare-metal --arch=rv64 -o examples/c/cos_kernel_riscv64.elf examples/c/cos_kernel_riscv64.c
qemu-system-riscv64 -M virt -bios none -nographic -kernel examples/c/cos_kernel_riscv64.elf
```

---

## Supported Language Subset ("Synthesizable C99 + `libc` FFI")

- **Types**: `void`, `bool`/`_Bool`, `char`, `short`, `int`, `long`, `long long`, `int8/16/32/64_t`, `uint8/16/32/64_t`, `size_t`, `float`, `double`, `long double` (x87 80-bit on x86-64 SysV, IEEE binary128 on ARM64 SysV, `double` elsewhere), pointers (`T*`, `void*`, multi-level), fixed and multi-dimensional arrays (`T a[N]`, full `m[i][j]` / `m[i][j][k]` subscripting, `int m[][N]`/`int (*m)[N]` parameters, pointer-to-array arithmetic with row stride, `typedef int Row[4]`, nested-brace initializers, local `typedef`) — all differentially tested against `cc -O2` (`tests/test_2d_arrays.py`, `tests/programs/30_declarations.c`); `struct` & `union` (natural alignment, nesting, bit-fields, by-value assignment **and by-value parameters/returns**), compound literals (`(struct P){...}`, `(int[]){...}`), designated initializers (`.field = v`, `[i] = v`), `enum`, `typedef`, function pointers (`int (*fp)(int, int)`, typedefs, tables, indirect calls & `libc` `qsort()` callbacks), `static` function-local variables, `goto` & labeled statements, `const`/`static`/`extern`/`inline`/`restrict`/`volatile`.
- **Declaration semantics**: tentative definitions (`int g; int g = 3;`, file-scope `static` objects and arrays completed later) resolve to a single object; duplicate definitions, conflicting types or linkage, function/object kind clashes, and duplicate locals, parameters, struct/union members, struct/union tags or enumerators are diagnosed instead of silently choosing one declaration. Struct/union tags, typedefs and enumerators are block-scoped: an inner declaration shadows the outer one and the outer binding is restored at block exit; tags in parameter lists stay inside the prototype/function. C11 `_Static_assert` / `static_assert` is evaluated at file, block and struct scope.
- **Automatic `addr_taken` Escape Analysis**: Scalar locals never having `&x` taken live purely in pinned Flip-Flop registers (`x19`–`x28` / `d8`–`d15` on ARM64; `rbx`/`r12`–`r15` / `r8`–`r10` / leaf `xmm4`–`xmm11` on x86-64; `s1`, `s2`–`s11` / `fs0`–`fs11` on RV64); `&local`, local arrays, and structs/unions live in aligned stack-frame memory.
- **Preprocessor & Virtual Std Headers**: Object-like & function-like `#define F(a, b)` macros (with `#` stringification, `##` token pasting and C99 `__VA_ARGS__` / `## __VA_ARGS__`), `#undef`, `#ifdef`/`#ifndef`/`#if` (full constant integer expressions & `defined(...)`)/`#elif`/`#else`/`#endif`, `#include "local.h"`, and instant virtualized `<stdint.h>`, `<stdbool.h>`, `<stddef.h>`, `<limits.h>`, `<inttypes.h>`, `<math.h>`, `<float.h>`, `<stdio.h>`, `<stdlib.h>` (incl. `qsort`), `<string.h>`, `<time.h>`, `<cfabric/mmio.h>` backed by `dlsym` host `libc` FFI (supporting both Darwin ARM64 stack-varargs and SysV AMD64 `al = #xmm` varargs for `printf`/`snprintf`).
- **Out of Scope (v1)**: Host `/usr/include` header parsing, variable-length arrays (VLAs), `_Complex`, and C inline assembly beyond the [supported subset](docs/assembly.md#c-inline-assembly). The virtual `<setjmp.h>` supports `setjmp`/`longjmp` across nested frames, as covered by `tests/test_hosted.py`.

---

## Automatic Thread Parallelization

`--parallel` splits data-parallel `for` loops across all CPUs — no pragma, no
`-fopenmp`, no thread library, no source change. Out-of-loop locals are captured
into a context block on the caller's stack, the loop body is outlined into its
own IP core, and `cf_run_parallel()` drives it fork-join over chunked iterations;
reductions fold back in chunk order so results are bit-identical and
deterministic. Every parallel region is *proven* free of shared stores, impure
externs and impure callees before optimization, and aborts with a diagnostic
rather than racing.

```
                        serial    --parallel   speedup
raytracer 320x200       3.765 ms   0.816 ms     4.61x   (8 logical CPUs)
Mandelbrot 240x160      1.953 ms   0.410 ms     4.76x
gcc -O3 -fopenmp        3.702 ms   0.768 ms     4.82x   (reference: same source)
```

Parity with OpenMP at every thread count, with zero flags and a 0.29 ms compile.
Loops are eligible in any function, not just `main`; unsafe ones (global stores,
impure calls, FP reducers) are skipped silently rather than miscompiled.
`make bench-par` reproduces the table with `gcc -fopenmp` in the next column.

For the RTL target the same flag is **spatial** parallelism: `--verilog
--parallel=N` emits N datapath lanes evaluated in one FSM state (HLS `UNROLL`),
for straight-line memory-free loops. The RV64 bare-metal image has an
SMP-capable boot stub and dispatcher, but the region path is not enabled yet —
see [`docs/parallelism.md`](docs/parallelism.md) §7.4, §8 and §9 for what blocks
it and what it cost to find out.
See [`docs/parallelism.md`](docs/parallelism.md) for the dependence rules, the
outlined-core lowering and the measured scaling.

### Real-code stress test: Doom

**80 of 80** of doomgeneric's engine translation units compile on ARM64, all
82 objects (engine + port) **link with 0 undefined symbols**, and the linked
engine **loads the shareware IWAD and plays** — title screen, attract demos,
E1M1, textured walls/flats/sprites and the melt wipe, all drawn by the real
renderer. Getting there closed real C99 gaps found by running the frontend over 57k
lines of 1993-era code
(block-scope enums, `register`, string literals in global initializers,
`sizeof(*tbl)` in constants, nested local aggregate initializers,
parenthesised lvalues, multi-line macro calls, `\`-spliced strings, extern
variables such as `stderr`, and C99 varargs), then added `--link`: per-TU code
and data placement, a symbol table, and relocations patched after every TU is
compiled (`static` symbols stay TU-local, which Doom's identically named
file-local helpers require). `--jobs N` compiles those 82 TUs in forked workers
that share the slab and data arena: 158 ms → 71 ms at 4 workers, 67 ms at 8.
The default picks a small pool automatically for a link this size, and
`--jobs 1` is the sequential path.

```sh
make doom-progress DOOM_SRC=/path/to/doomgeneric   # 80/80 compile
make doom-link     DOOM_SRC=/path/to/doomgeneric   # 82 TUs link, 0 undefined
make doom-graph    DOOM_SRC=/path/to/doomgeneric   # draw all 167,846 nodes
make doom-wad && make doom-run DOOM_SRC=...        # capture a frame (headless)
make doom-play DOOM_SRC=...                        # play it in a native Cocoa window
```

`make doom-graph` dumps every node as the linker compiles each TU and renders
the linked program as a graph: **167,846 live nodes, 116,856 operand wires,
1,016 IP cores**. Half of them are `__cf_init_globals` static tables, which is
itself the finding; the engine-only figure and the pan/zoom viewer are in
[`docs/doom.md`](docs/doom.md#the-netlist-drawn).

`make doom-play` is the same host pattern as the Game Boy demo: a clang-built
AppKit/CoreGraphics window links the engine with `cf_link_files()` and provides
the six `DG_*` hooks through `cf_add_symbol()` — no SDL, no third-party
libraries.  It also supplies a CoreAudio `DG_sound_module` (effects yes; Doom's
MUS/MIDI music stays silent).

With the shareware IWAD the linked engine initialises, loads the WAD, builds
the BSP and plays the game (the headless port writes the framebuffer to a PPM
at a chosen frame). Running it found and fixed four real miscompiles — unsized
local arrays reserving no stack, calls through `extern` function-pointer
variables jumping to the data symbol, block-scope `extern` objects becoming
uninitialised locals, and the address of an `extern` function resolving to the
defining TU's code base (which made every function-pointer constant in the
renderer point at the first function of `r_draw.c`, hence a black 3D view);
see [`docs/doom.md`](docs/doom.md).

See [`docs/doom.md`](docs/doom.md) for the measured table, the construct-by-construct
list, and the M1/M2/M3 path (varargs → linker → port).

---

## The generated code, drawn

CFabric is a compiler, so its output can be looked at. `make fpga-mosaic` and
`make netlist-graph` dump the synthesized netlist and render it — first what it
is made of, then how it is wired.

| composition | wiring |
| :---: | :---: |
| ![Game Boy netlist by node kind](docs/img/gb_netlist.svg) | ![Game Boy netlist graph](docs/img/gb_netlist_graph.svg) |
| **Game Boy core, 11,618 live nodes:** 49 node kinds, shaded by count. Address arithmetic and loads/stores are 28% of the fabric; 2,049 nodes are just 8/16-bit → 64-bit sign/zero extension. | **The same nodes, every operand wire:** 8,853 data edges, 649 flip-flop edges, 115 IP-core calls, 125 clusters. No floating point, no SIMD, no divider anywhere. |

The figures are generated from the compiler's own `--netlist` output — never
hand-drawn — and the tool scales to a real program: Doom's linked **82 TUs,
167,846 nodes, 1,016 IP cores** are in
[`docs/doom.md`](docs/doom.md#the-netlist-drawn). Two self-contained viewers
(no server, no dependencies) let you pan, zoom, search and click a node to see
its fan-in and fan-out:

```sh
make netlist-graph && open docs/netlist/gb_netlist.html
make doom-graph DOOM_SRC=/path/to/doomgeneric && open docs/netlist/doom.html
```

## Testing & Verification

```sh
make && make x64   # macOS: native ARM64 plus the x86-64/Rosetta slice
make check         # rebuild warning-clean under -Wall -Wextra -Werror
make test   # ARM64 + x86-64 + Wasm differential suites vs clang -O2 (32 programs
            # each), libcfabric, Verilator RTL lint, QEMU boot tests, the RV64
            # bare-metal suite, Game Boy (blargg/acid2) + headless browser demo,
            # include-limit and tooling smoke tests, and a short fuzz run.
make fuzz   # Random UB-free C vs clang on native, x86-64 and Wasm
            # make fuzz FUZZ_CASES=200 FUZZ_SEED=7 FUZZ_TARGETS=native,wasm,x64
make test-par        # every `make test` suite concurrently (3-4x faster wall clock)
make golden          # freeze netlist/stats/Verilog/wasm for the corpus
make golden-check    # after a compiler change: must report "identical"
make test-oracles    # Xtensa/RV64 encoders + both QEMU suites (77 = tool absent)
make test-portable   # native differential + the Linux/CI subset (no macOS tools)
make bench  # Runs CFabric vs TinyCC vs Clang (-O0/-O3) across both host ISAs
make bench-compile   # compile time + code size: CFabric vs gcc, tcc and clang
make bench-doom      # the same matrix on doomgeneric (82 TUs); needs DOOM_SRC=
make bench-rv64  # CFabric vs GCC vs Clang on RV64, bare-metal under QEMU
make bench-examples  # examples/c/ end-to-end: compile + execution on all three ISAs
make bench-par       # CFabric --parallel vs gcc -O3 -fopenmp, kernel by kernel
```

CI (`.github/workflows/ci.yml`) runs two gates: the full macOS matrix above, and
a Linux portability gate on `ubuntu-latest`. The Linux job builds with clang
under `-Werror`, runs the native and Wasm differential suites, then rebuilds
with the default Linux toolchain (`gcc`) and runs `make test-portable` — the
native differential suite plus `test_boundaries`, `test_correctness_fixes`,
`test_2d_arrays`, `test_ffi_surface`, `test_include_limits`, `test_pp_lines`,
`test_many_locals`, `test_parallel`, `test_gameboy`, `test_juggler` and
`test_tooling`.
Suites that are macOS-only by design (TIGR/Juggler Cocoa hosts, `--link`,
`va_list`, the Rosetta x86-64 slice) and those needing optional tools (QEMU,
Verilator, Chromium, SDL2) are deliberately excluded, so a missing tool is never
mistaken for a pass.

On a Linux box the same sequence is:

```sh
make CC=clang check            # the Makefile defaults CC to cc; override it
python3 tests/run_tests.py
python3 tests/run_tests.py --wasm
make clean && make CC=gcc && make test-portable   # default Linux toolchain
```

See [`docs/architecture.md`](docs/architecture.md) for the IR, native tri-ISA register partition, and lowering specification, [`docs/performance.md`](docs/performance.md) for full CFabric vs. GCC, TinyCC and Clang benchmarks, [`docs/parallelism.md`](docs/parallelism.md) for automatic loop parallelization, [`docs/compile-parallelism.md`](docs/compile-parallelism.md) for parallel linking and compiler-internals timing, and [`docs/copy-and-patch.md`](docs/copy-and-patch.md) for how CFabric relates to copy-and-patch compilation.

## License

[MIT](LICENSE)
