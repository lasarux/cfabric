# CFabric

**A ~302 KB (Linux ELF) / ~391 KB (macOS Mach-O) stripped `-Os` binary (see `make size`), quad-target (ARM64, x86-64, RV64 & wasm32), zero-dependency FPGA-HLS C99 compiler, embeddable micro-JIT, WebAssembly emitter, Verilog-2001 RTL emitter, and bare-metal kernel compiler.**

Built as a sibling project to **PyFabric**, CFabric applies the exact same **zero-`malloc` flat 16-byte FPGA circuit netlist** architecture to **Synthesizable C99 + `libc` FFI** across **ARM64 (AArch64), x86-64 (SysV AMD64) and RISC-V 64 (RV64IMAFD / LP64D)** from a single zero-dependency C99 codebase.

![CFabric running the Game Boy emulator, the 1987 Juggler raytracer, and the TIGR rasteriser](docs/images/hero.png)

*Three of the demos, all compiled and JIT-executed by CFabric: Libbet on the Game Boy core, Eric Graham's 1987 Juggler, and the TIGR rasteriser.*

---

## Quick start

Requires a C99 compiler and `make`. The test oracle and the differential
suites additionally use `clang`; the harness scripts use Python 3.

```sh
make                          # builds cfabric + libcfabric.so/.dylib
./cfabric examples/raytracer.c
./cfabric --stats examples/sudoku.c
./cfabric --version
sudo make install             # optional: PREFIX=$HOME/.local, DESTDIR=...

make CC=clang check           # -Wall -Wextra -Werror (the Makefile defaults CC to cc)
make test-portable            # Linux/CI subset; full `make test` is macOS-only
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

---

## Performance: CFabric vs. TinyCC (`tcc`) vs. Clang

Measured via [`bench/benchmark_vs_clang.py`](bench/benchmark_vs_clang.py) using **100% identical C99 source** and in-process `clock_gettime(CLOCK_MONOTONIC)` across all 4 engines: each process runs an in-process warmup (~25–50 ms for hot P-core promotion) followed by a ~130–200 ms timed batch (median of 5 batched runs, `volatile` anti-hoisting guards, verified identical checksums, separate compile-latency timing; see [`docs/performance.md`](docs/performance.md) for full breakdown):

![Compile latency and runtime normalized to clang -O3](docs/images/benchmark.svg)

### ARM64 Native (Apple Silicon)

| Benchmark | **CFabric Compile** | **CFabric Run** | **TCC Compile** | **TCC Run** | **Clang `-O0` Compile** | **Clang `-O0` Run** | **Clang `-O3` Compile** | **Clang `-O3` Run** |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **Mandelbrot 240×160** | **0.25 ms** | **1.16 ms** | 10.6 ms | 1.68 ms | 93.5 ms | 1.69 ms | 101.9 ms | 1.16 ms |
| **Collatz 1..100k** *(MUX)* | **0.21 ms** | 10.86 ms | 9.8 ms | 23.22 ms | 96.2 ms | 24.25 ms | 96.7 ms | **10.82 ms** |
| **Prime Sieve N=1M** *(SIMD)* | **0.29 ms** | 1.05 ms | 9.9 ms | 5.25 ms | 92.2 ms | 6.72 ms | 105.2 ms | **1.00 ms** |
| **`fib(35)`** *(TRE loop)* | **0.21 ms** | 32.73 ms | 9.9 ms | 44.98 ms | 95.0 ms | 49.90 ms | 96.0 ms | **27.13 ms** |
| **Raytracer 320×200 (`f64`)** | **0.76 ms** | **2.25 ms** | 9.9 ms | 7.21 ms | 98.9 ms | 7.17 ms | 109.6 ms | 2.56 ms |
| **Sudoku MRV (3 hard)** | **1.11 ms** | **2.06 ms** | 10.0 ms | 5.82 ms | 93.3 ms | 5.06 ms | 138.1 ms | 2.47 ms |
| **Sudoku DLX+FC (4 hard)** | **1.82 ms** | 5.43 ms | 10.0 ms | 15.14 ms | 99.1 ms | 10.95 ms | 266.8 ms | **3.60 ms** |
| **Merge Sort N=100k** *(SIMD)* | **0.39 ms** | 4.46 ms | 14.8 ms | 11.72 ms | 93.6 ms | 10.95 ms | 111.6 ms | **3.84 ms** |
| **Quick Sort N=100k** | **0.37 ms** | **4.92 ms** | 10.0 ms | 9.17 ms | 94.8 ms | 8.40 ms | 108.1 ms | 5.03 ms |
| **Geometric Mean** | **0.46 ms** | **2.40× vs TCC · 95.0% of `-O3`** | 10.5 ms | — | 95.2 ms | — | 119.3 ms | — |

### x86-64 (SysV AMD64 via Rosetta 2)

| Benchmark | **CFabric Compile** | **CFabric Run** | **TCC Compile** | **TCC Run** | **Clang `-O0` Compile** | **Clang `-O0` Run** | **Clang `-O3` Compile** | **Clang `-O3` Run** |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **Mandelbrot 240×160** | **2.59 ms** | 1.21 ms | 23.0 ms | 1.50 ms | 87.0 ms | 1.62 ms | 98.0 ms | **1.13 ms** |
| **Collatz 1..100k** *(MUX)* | **1.91 ms** | 14.50 ms | 22.8 ms | 18.15 ms | 89.6 ms | 17.54 ms | 94.0 ms | **13.99 ms** |
| **Prime Sieve N=1M** *(SIMD)* | **2.11 ms** | **1.07 ms** | 22.8 ms | 4.22 ms | 86.6 ms | 3.36 ms | 101.2 ms | 1.13 ms |
| **`fib(35)`** *(TRE loop)* | **2.39 ms** | 33.65 ms | 22.7 ms | 69.34 ms | 86.4 ms | 60.76 ms | 90.9 ms | **30.78 ms** |
| **Raytracer 320×200 (`f64`)** | **3.77 ms** | 4.78 ms | 22.9 ms | 8.43 ms | 89.7 ms | 8.21 ms | 102.5 ms | **2.52 ms** |
| **Sudoku MRV (3 hard)** | **3.64 ms** | **2.45 ms** | 22.5 ms | 5.38 ms | 90.1 ms | 4.96 ms | 121.0 ms | 2.76 ms |
| **Sudoku DLX+FC (4 hard)** | **4.76 ms** | 5.39 ms | 23.3 ms | 13.64 ms | 91.6 ms | 10.36 ms | 215.9 ms | **4.11 ms** |
| **Merge Sort N=100k** *(SIMD)* | **3.38 ms** | **5.53 ms** | 22.8 ms | 10.46 ms | 88.6 ms | 10.70 ms | 108.8 ms | 6.16 ms |
| **Quick Sort N=100k** | **2.86 ms** | **5.07 ms** | 22.0 ms | 8.45 ms | 92.4 ms | 8.62 ms | 111.1 ms | 5.25 ms |
| **Geometric Mean** | **2.94 ms** | **1.94× vs TCC · 91.7% of `-O3`** | 22.8 ms | — | 89.1 ms | — | 112.1 ms | — |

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

### Example Programs (end-to-end, ARM64)

The five flagship programs in `examples/` (real `main()`, `printf`, `malloc`) rather than isolated kernels. Execution time is the minimum of 25 process runs with the ~2.4 ms macOS process-startup constant subtracted. Reproduce with `make bench-examples`; full ARM64/x86-64/RV64 tables are in [`docs/performance.md` §5](docs/performance.md#5-example-programs--end-to-end-compile--execution).

| Example | **CFabric compile** | **CFabric run** | Clang `-O3` compile | Clang `-O3` run | CFabric run vs `-O3` |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **raytracer** (320×200, `f64`) | **0.77 ms** | **2.40 ms** | 94 ms | 2.88 ms | **0.83×** |
| **sort_merge** (N=100k) | **0.47 ms** | 4.90 ms | 97 ms | **4.51 ms** | 1.08× |
| **sort_quick** (N=100k ×3) | **0.40 ms** | **8.30 ms** | 90 ms | 9.48 ms | **0.88×** |
| **sudoku** (3 puzzles) | **1.27 ms** | **2.18 ms** | 153 ms | 3.51 ms | **0.62×** |
| **sudoku_dlx** (4 hard) | **1.90 ms** | 5.68 ms | 245 ms | **4.29 ms** | 1.32× |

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
does not grow the stack. SIMD is still disabled for `ARCH_WASM`, and
`--wasm-names` adds a `name` section for readable DevTools/stack traces.

That makes the compiler's whole 27-program differential suite runnable as
Wasm: `python3 tests/run_tests.py --wasm` (part of `make test`) compiles every
`tests/programs/*.c` to a module, validates it and diffs its output against
clang. `make fuzz` complements it with generated UB-free programs compared on
native, x86-64 and Wasm: `make fuzz FUZZ_CASES=200 FUZZ_SEED=7`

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
`http://localhost:8000/examples/gameboy/web/`; see
[`examples/gameboy/README.md`](examples/gameboy/README.md#webassembly).

Reproduce with `make bench-wasm`, `make bench-wasm-cfabric` and
`make demo-gameboy-wasm`.

### Compiler Overview

| Dimension | **CFabric** | **TinyCC (`mob`)** | **Clang 21 (`-O3`)** |
| :--- | :--- | :--- | :--- |
| **Stripped Binary Size** | **391 KB macOS / 302 KB Linux (`-Os`); 488 KB macOS / 514 KB Linux (`-O2`)** *(every target in 1 bin; reproduce with `make size`)* | 398–407 KB *(1 arch per bin)* | 118.8 MB *(compiler binary alone)* |
| **Compile Latency (31 sources)** | **0.29 ms pipeline / 3.6 ms wall** | 28.3 ms | 70.4 ms |
| **Execution Model** | One-shot whole-program JIT into a W^X slab — no interpreter, no tiers | Compile-and-go to a file | AOT, static binary |
| **Generated Code (`__text`) vs Clang** | 1,176 B (2.8×) | 1,284 B (3.1×) | **418 B** |
| **C Standard Coverage** | Synthesizable C99 + virtual headers + `dlsym` `libc` | Full C99 / partial C11 + real SDK headers | Full C89/C99/C11/C17/C23 |
| **Optimization Passes** | Const fold, magic-div `SMULH` SR, LVN & dominating Load-CSE + Store-to-Load Forwarding, LICM, DSP FMA/LEA fusion, hardware `fmin`/`fmax`/`popcnt`/`ctz` & FP literal pools, branchless MUX & netlist if-conversion, direct `&&`/`\|\|` short-circuit, selective loop-aware inlining, associative TRE accumulator loopify, counted-loop unrolling, 128-bit NEON/SSE SIMD auto-vectorizer, global-addr hoisting, cold-exit outlining, DCE, Exact-CFG Interval-Coloring PnR | Single-pass naive register/stack codegen | Full LLVM SSA, LICM, inlining, auto-vectorization |
| **Targets in Single Binary** | ARM64 + x86-64 + RV64 + Verilog-2001 + Bare-Metal (ARM64 EL1, x86-64 Long Mode & RV64 M-Mode) | Single configured CPU | Multi-ISA (with external linker) |
| **Embeddable In-Process JIT** | `libcfabric` (**~407 KB `-Os` / ~503 KB `-O2`**) | `libtcc` | LLVM OrcJIT (~tens of MB) |

---

## Four Ways to Use CFabric

### 1. Standalone Quad-Target C99 JIT Runner
```sh
make          # builds native cfabric + libcfabric.dylib/.so
make x64      # on Apple Silicon macOS, also builds cfabric-x64 + libcfabric-x64.dylib

./cfabric --stats examples/raytracer.c
./cfabric --stats examples/sudoku.c
./cfabric --stats examples/sudoku_dlx.c
./cfabric --stats examples/sort_merge.c
./cfabric --stats examples/sort_quick.c
arch -x86_64 ./cfabric-x64 --stats examples/sudoku_dlx.c

# Inspect synthesized FPGA circuit netlist or emitted machine-code bitstream for any ISA
./cfabric --netlist --stats tests/programs/03_dsp_fusion.c
./cfabric --arch=x64 --disasm -e 'int add(int a, int b) { return a + b; }'
./cfabric --arch=rv64 --netlist --disasm -e 'int add(int a, int b) { return a + b; }'
./cfabric --arch=rv64 --zbb --stats tests/programs/14_core_bricks_opt.c   # RV64GC + Zbb
```

On Linux ARM64, put `-o` before the C file to save a native executable.
CFabric generates the machine code and invokes `cc` to assemble and link it.
With `--exe`, `-o` can also follow the source, and the output defaults to `a.out`.

```sh
./cfabric -o a.out a.c
./a.out
```

On Linux ARM64, `-c` before the source writes a position-independent ELF
object. `-fPIC` defines `__PIC__` and `__pic__`. Use the system linker or
archiver with the resulting objects.

```sh
./cfabric -c -fPIC library.c -o library.o
cc -shared -o libexample.so library.o
ar rcs libexample.a library.o
```

### 1b. Real libraries: the TIGR rasteriser (`examples/tigr`)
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
`<stdio.h>` declarations) — see [`examples/tigr/README.md`](examples/tigr/README.md).

![TIGR rasteriser output](docs/images/tigr.png)

### 1c. The Juggler: Eric Graham's 1987 raytracer, live (`examples/juggler`)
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
[`examples/juggler/README.md`](examples/juggler/README.md).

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
```

### 4. Bare-Metal Kernels for ARM64 EL1, x86-64 Long Mode & RISC-V 64 M-Mode (`--bare-metal`)
```sh
# ARM64 EL1 kernel (688 B image with "ARM\x64" header, PL011 UART0 & PSCI shutdown)
./cfabric --bare-metal --arch=arm64 -o examples/cos_arm64.bin examples/cos_kernel_arm64.c
qemu-system-aarch64 -M virt -cpu cortex-a72 -m 128M -nographic -kernel examples/cos_arm64.bin

# x86-64 Long Mode kernel (5.2 KB Multiboot1 ELF32 -> 1 GB 2 MB page tables -> 64-bit Long Mode + COM1)
./cfabric --bare-metal --arch=x64 -o examples/cos_x64.elf examples/cos_kernel_x64.c
qemu-system-x86_64 -nographic -no-reboot -kernel examples/cos_x64.elf

# RISC-V 64 kernel (4.9 KB ELF64 EM_RISCV @ 0x80000000, M-mode stub parks secondary harts,
# enables mstatus.FS, NS16550A UART0 @ 0x10000000, SiFive Test Finisher poweroff)
./cfabric --bare-metal --arch=rv64 -o examples/cos_kernel_riscv64.elf examples/cos_kernel_riscv64.c
qemu-system-riscv64 -M virt -bios none -nographic -kernel examples/cos_kernel_riscv64.elf
```

---

## Supported Language Subset ("Synthesizable C99 + `libc` FFI")

- **Types**: `void`, `bool`/`_Bool`, `char`, `short`, `int`, `long`, `long long`, `int8/16/32/64_t`, `uint8/16/32/64_t`, `size_t`, `float`, `double`, pointers (`T*`, `void*`, multi-level), fixed arrays (`T a[N]`, 2-D arrays with full `m[i][j]` subscripting, `int m[][N]`/`int (*m)[N]` parameters, pointer-to-array arithmetic with row stride, `typedef int Row[4]`, nested-brace initializers, local `typedef`) — all differentially tested against `cc -O2` (`tests/test_2d_arrays.py`); `struct` & `union` (natural alignment, nesting, by-value assignment **and by-value parameters/returns**), designated initializers (`.field = v`, `[i] = v`), `enum`, `typedef`, function pointers (`int (*fp)(int, int)`, typedefs, tables, indirect calls & `libc` `qsort()` callbacks), `static` function-local variables, `goto` & labeled statements, `const`/`static`/`extern`/`inline`/`restrict`/`volatile`.
- **Automatic `addr_taken` Escape Analysis**: Scalar locals never having `&x` taken live purely in pinned Flip-Flop registers (`x19`–`x28` / `d8`–`d15` on ARM64; `rbx`/`r12`–`r15` / `r8`–`r10` / leaf `xmm4`–`xmm11` on x86-64; `s1`, `s2`–`s11` / `fs0`–`fs11` on RV64); `&local`, local arrays, and structs/unions live in aligned stack-frame memory.
- **Preprocessor & Virtual Std Headers**: Object-like & function-like `#define F(a, b)` macros (with `#` stringification and `##` token pasting), `#undef`, `#ifdef`/`#ifndef`/`#if` (full constant integer expressions & `defined(...)`)/`#elif`/`#else`/`#endif`, `#include "local.h"`, and instant virtualized `<stdint.h>`, `<stdbool.h>`, `<stddef.h>`, `<limits.h>`, `<inttypes.h>`, `<math.h>`, `<stdio.h>`, `<stdlib.h>` (incl. `qsort`), `<string.h>`, `<time.h>`, `<cfabric/mmio.h>` backed by `dlsym` host `libc` FFI (supporting both Darwin ARM64 stack-varargs and SysV AMD64 `al = #xmm` varargs for `printf`/`snprintf`).
- **Out of Scope (v1)**: Host `/usr/include` header parsing, variadic `#define` (`__VA_ARGS__`), bitfields, VLAs, compound literals, and inline `asm` (struct parameters and returns **by value** are supported). `setjmp`/`longjmp` is *not* out of scope: `<setjmp.h>` is virtualised and round-tripping through nested frames is covered by `tests/test_hosted.py`.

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
file-local helpers require).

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
make test   # ARM64 + x86-64 + Wasm differential suites vs clang -O2 (27 programs
            # each), libcfabric, Verilator RTL lint, QEMU boot tests, the RV64
            # bare-metal suite, Game Boy (blargg/acid2) + headless browser demo,
            # include-limit and tooling smoke tests, and a short fuzz run.
make fuzz   # Random UB-free C vs clang on native, x86-64 and Wasm
            # make fuzz FUZZ_CASES=200 FUZZ_SEED=7 FUZZ_TARGETS=native,wasm,x64
make test-portable   # native differential + the Linux/CI subset (no macOS tools)
make bench  # Runs CFabric vs TinyCC vs Clang (-O0/-O3) across both host ISAs
make bench-compile   # compile time + code size: CFabric vs gcc, tcc and clang
make bench-doom      # the same matrix on doomgeneric (82 TUs); needs DOOM_SRC=
make bench-rv64  # CFabric vs GCC vs Clang on RV64, bare-metal under QEMU
make bench-examples  # examples/ end-to-end: compile + execution on all three ISAs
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

See [`docs/architecture.md`](docs/architecture.md) for the IR, native tri-ISA register partition, and lowering specification, [`docs/performance.md`](docs/performance.md) for full CFabric vs. GCC, TinyCC and Clang benchmarks, [`docs/parallelism.md`](docs/parallelism.md) for automatic loop parallelization, and [`docs/copy-and-patch.md`](docs/copy-and-patch.md) for how CFabric relates to copy-and-patch compilation.

## License

[MIT](LICENSE)
