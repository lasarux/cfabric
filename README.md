# CFabric

**A zero-dependency C99 compiler, embeddable micro-JIT, WebAssembly emitter, and Verilog-2001 FPGA HLS toolchain.**

CFabric compiles C99 (plus Fab, Vala, V, and FPGA-focused micro-languages) through a **zero-`malloc` flat 16-byte circuit netlist IR** into native machine code (ARM64, x86-64, RISC-V 64, x86-32, Windows PE32+/COFF), WebAssembly (`wasm32`), bare-metal images, or synthesizable Verilog-2001 RTL.

![CFabric running the Game Boy emulator, the 1987 Juggler raytracer, and the TIGR rasteriser](docs/images/hero.png)

*Compiled and JIT-executed by CFabric: Libbet on the Game Boy core, Eric Graham's 1987 Juggler, and the TIGR rasteriser.*

### Why CFabric?
- **Tiny & fast**: ~5.46 ms wall-clock compile across 20 benchmarks (6.4× faster than `clang -O3`, 1.7× faster than TinyCC) while achieving **99.5% of `clang -O3` runtime** on Apple Silicon.
- **Real-world C99**: Compiles `doomgeneric` (82 TUs), a Game Boy emulator, and the unmodified 9.8 MB **SQLite 3.55 amalgamation + `shell.c`** ([`docs/sqlite.md`](docs/sqlite.md)).
- **Embeddable**: Ship the C99 JIT as `libcfabric` or a position-independent image library via [`meson.build`](meson.build) ([`include/cf_image.h`](include/cf_image.h)).
- **FPGA HLS (`--verilog`)**: Emits exact-width `[W-1:0]` 2-process FSMD Verilog-2001 with multi-cycle `ST_DIV` division, verified in Verilator, Lattice iCE40UP5K (`nextpnr-ice40`), and Spartan-6 (`XC6SLX9` Numato Mimas V2 VGA).

---

## Quick Start

Requires a C99 compiler and `make`. Differential and FPGA suites optionally use `clang`, Python 3, `verilator`, `yosys`, and `nextpnr-ice40`.

```sh
make                          # builds cfabric + libcfabric.so/.dylib
./cfabric examples/c/raytracer.c
./cfabric --verilog --tb -o gcd16.v examples/fpga/mimas_v2/gcd_mimas.zig
./cfabric --version

make CC=clang check           # -Wall -Wextra -Werror build
make test-portable            # portable C99 + differential suite
make test-par                 # full macOS matrix run concurrently
```

| Host | Builds | `make test` | `make test-portable` |
| :--- | :---: | :---: | :---: |
| macOS 14+ (Apple Silicon) | ✅ | ✅ full matrix | ✅ |
| macOS x86-64 (Rosetta slice) | ✅ | ✅ | ✅ |
| Linux x86-64 / ARM64 | ✅ | — (macOS suites) | ✅ (`gcc` + `clang`) |

---

## Targets at a Glance

| Tier | Targets | Status & Notes | Docs |
| :--- | :--- | :--- | :--- |
| **Native & Hosted** | ARM64, x86-64, RV64, x86-32, wasm32, Windows x64 (`PE32+`/`COFF`) | Full C99 + `libc` FFI, in-process JIT (host ISA), `-c` objects, `--link --jobs N`, `--parallel` | [`architecture.md`](docs/architecture.md), [`windows-target.md`](docs/windows-target.md) |
| **FPGA HLS** | Verilog-2001 (`--verilog`), Lattice iCE40UP5K, Spartan-6 (Mimas V2) | Exact-width `[W-1:0]` FSMD, multi-cycle `ST_DIV`, `#pragma cf hls`, `#[hw]`/`@hw`/`@hls` | [`fpga-hls.md`](docs/fpga-hls.md), [`M6_FPGA_SYNTHESIS.md`](docs/M6_FPGA_SYNTHESIS.md), [`mimas_v2`](examples/fpga/mimas_v2/README.md) |
| **Embedded & Retro** | Xtensa (ESP32/S2/S3), Z80 (CP/M, ZX, MSX1), Game Boy SM83, 6502 (C64, Apple II/I), 68000 (Atari ST, Amiga), 8086 (`.COM`/`.EXE`), PDP-11 | Experimental integer C subsets validated against vendor assemblers (`xtensa-esp-elf-as`, `sjasmplus`, `ca65`, `m68k-elf-as`) and emulators | [`xtensa-plan.md`](docs/xtensa-plan.md), [`z80-8bit-graphics.md`](docs/z80-8bit-graphics.md), [`6502-targets.md`](docs/6502-targets.md), [`68k-targets.md`](docs/68k-targets.md), [`dos-8086-target.md`](docs/dos-8086-target.md), [`pdp11-target.md`](docs/pdp11-target.md) |

### Retro Mandelbrot Gallery

| Z80 (CP/M, ZX Spectrum, MSX1) | Game Boy SM83 (`gb_cli`) | 6502 (C64, Apple II, Apple I) |
| :---: | :---: | :---: |
| ![Z80 Mandelbrot](docs/img/mandel_z80.png) | ![Game Boy Mandelbrot](docs/img/mandel_gb.png) | ![6502 Mandelbrot](docs/img/mandel_6502.png) |

| Motorola 68000 (Atari ST, Amiga) | Digital PDP-11 (in-tree interpreter) |
| :---: | :---: |
| ![68000 Mandelbrot](docs/img/mandel_68k.png) | ![PDP-11 Mandelbrot](docs/img/mandel_pdp11.png) |

---

## Supported Languages

| Frontend | Status | Extensions / `--lang` | Scope & Role |
| :--- | :--- | :--- | :--- |
| **C99 + `libc` FFI** | **Mature (Primary)** | `.c`, `.h` / `--lang=c` | Full C99 compiler, micro-JIT, and primary `--verilog` HLS frontend. |
| **Fab** | **Stable** | `.fab` / `--lang=fab` | Indentation-based systems & HLS language lowering through the C frontend. |
| **Vala** | **Experimental** | `.vala` / `--lang=vala` | Direct netlist frontend (typed inference, structs/classes, native ABI, `--verilog`). [Guide](docs/vala.md) |
| **V** | **Experimental** | `.v` / `--lang=v` | Direct netlist frontend (scalar functions, control flow, JIT/objects, `--verilog`). [Roadmap](src/frontend/v/ROADMAP.md) |
| **Tier-1 FPGA Micro-Languages** | **Experimental** | **MicroRust** (`.rs`), **MicroZig** (`.zig`), **MicroMATLAB** (`.m`), **MicroPython** (`.py`) | FPGA-focused subsets (`src/micro/`) with explicit `i8`–`u64` widths, `#[hw]`/`@hw`/`@hls` directives, and opt-in fixed-point helpers (`cf_q8_8_mul`, `cf_q16_16_mul`, `cf_q15_sat_add`). [HLS Guide](docs/fpga-hls.md) |
| **TypeScript & Typed Forth** | **Experimental** | `.ts` / `--lang=ts`, `.tforth` / `--lang=tforth` | Native functions + `JSON.parse`/`JSON.stringify` ([TS examples](examples/ts/)); stack-effect checked Forth ([Guide](docs/tforth/README.md)). |
| **19 Legacy Micro-Languages** | **Experimental** | `.go`, `.js`, `.java`, `.php`, `.bas`, `.fs`/`.fth`, `.jl`, `.lua`, `.r`, `.f90`, `.pas`, `.cpp`, `.cs`, `.nim`, `.chpl`, `.odin`, `.d`, `.adb`, `.mojo` | Best-effort numeric/HLS translators (`src/micro/`), verified by `tests/test_micro_samples.py` and `tests/test_micro_conformance.py` (55/55). [Matrix](docs/M10_RELEASE_READINESS.md) |

Build a single frontend with e.g. `make FRONTENDS=vala` or `make FRONTENDS=v`.

---

## Performance Snapshot

![Compile latency and runtime normalized to clang -O3](docs/images/benchmark.svg)

Across 20 C99 benchmarks on Apple Silicon ARM64 ([`bench/benchmark_vs_clang.py`](bench/benchmark_vs_clang.py)):
- **Geometric mean compile latency (wall-to-wall `-c`)**: **5.46 ms** (vs. **9.2 ms** TinyCC, **35.0 ms** Clang `-O0`, **64.2 ms** Clang `-O3`).
- **Geometric mean runtime**: **3.18× faster than TinyCC**, **99.5% of `clang -O3`**.

See [`docs/performance.md`](docs/performance.md) for the complete ARM64, x86-64, RISC-V 64, and WebAssembly tables.

---

## Four Ways to Use CFabric

### 1. Standalone C99 JIT & Native Compiler
```sh
./cfabric examples/c/sudoku.c                   # compile & JIT in ~6 ms
./cfabric --stats examples/c/raytracer.c        # print IR/pass/timing stats
./cfabric -o app main.c util.c --jobs 8         # parallel native build
```
Includes real-world demos: **Doom** ([`docs/doom.md`](docs/doom.md)), **TIGR** (`examples/c/tigr`), **1987 Juggler** (`examples/c/juggler`), and **SQLite 3.55** (`make test-sqlite`, [`docs/sqlite.md`](docs/sqlite.md)).

### 2. Embeddable Micro-JIT (`libcfabric`) & Meson Image Library
```c
#include "cfabric.h"
// Compile C99 in-process and call native function pointers with zero wrapper overhead
```
For position-independent mapped images without CLI/experimental frontends, build with [`meson.build`](meson.build) (`include/cf_image.h`).

### 3. Verilator-Clean FPGA HLS (`--verilog`)
```sh
./cfabric --verilog -o accel.v tests/programs/03_dsp_fusion.c
./cfabric --verilog --tb -o vga_bars.v examples/fpga/mimas_v2/vga_bars.rs
```
- Infers exact `[W-1:0]` port, register, and wire widths (`1`–`64` bits) and shares a multi-cycle restoring `ST_DIV` divider (`--verilog-comb-div` for single-cycle).
- Guards simulation `$display` calls with `` `ifndef SYNTHESIS `` and honors `#pragma cf hls kernel|pipeline|unroll`.
- Verified with `tests/test_fpga_hls.py` (Verilator + Mimas V2 VGA 640×480 color bars + `yosys synth_xilinx -family xc6s`) and `tests/test_fpga_synth.py` (4/4 passing `nextpnr-ice40 --up5k`).

### 4. Bare-Metal Kernels (`--bare-metal`)
```sh
./cfabric --bare-metal --arch=arm64 -o cos_arm64.bin examples/c/cos_kernel_arm64.c
./cfabric --bare-metal --arch=x64   -o cos_x64.elf   examples/c/cos_kernel_x64.c
./cfabric --bare-metal --arch=rv64  -o cos_rv64.elf  examples/c/cos_kernel_riscv64.c
```

---

## The Generated Code, Drawn

| Composition (`gb_netlist.svg`) | Wiring (`gb_netlist_graph.svg`) |
| :---: | :---: |
| ![Game Boy netlist by node kind](docs/img/gb_netlist.svg) | ![Game Boy netlist graph](docs/img/gb_netlist_graph.svg) |

Interactive, dependency-free netlist viewers can be generated from `--netlist` output:
```sh
make netlist-graph && open docs/netlist/gb_netlist.html
make doom-graph DOOM_SRC=/path/to/doomgeneric && open docs/netlist/doom.html
```

---

## Testing & Verification

```sh
make CC=clang check            # -Wall -Wextra -Werror build
make test-portable             # portable differential & regression suites
make test-par                  # full macOS matrix (concurrent)
make golden-check              # verify IR/Verilog/Wasm corpus unchanged
python3 tests/test_fpga_hls.py # C + Tier-1 Micro + Mimas V2 VGA HLS suite
python3 tests/test_fpga_synth.py # Yosys synth_ice40 + nextpnr-ice40 --up5k
```

See [`docs/architecture.md`](docs/architecture.md), [`docs/parallelism.md`](docs/parallelism.md), [`docs/compile-parallelism.md`](docs/compile-parallelism.md), and [`docs/copy-and-patch.md`](docs/copy-and-patch.md) for compiler internals.

## License

[MIT](LICENSE)
