# CFabric — Complete Feature Overview

**Version 1.6.0 · MIT licensed**

CFabric is a zero-dependency C99 compiler, embeddable micro-JIT, WebAssembly emitter, and Verilog-2001 FPGA HLS toolchain. It compiles C99 (plus the first-class Fab, HolyC, Rust, Vala, V and Typed Forth frontends, the direct-IR micro frontends TypeScript, Lisp and Swift, and a family of legacy experimental micro-languages) through a flat 16-byte circuit-netlist IR into native machine code, WebAssembly, bare-metal images, JVM bytecode, GPU kernels, or synthesizable Verilog RTL.

Its defining design choice is a **zero-`malloc` compiler**: the pipeline runs in linear passes over static tables, with optional heap-grown text buffers (`--grow-buffers`). Compilation is fast enough that CFabric deliberately has **no interpreter, no profiling tier, and no deoptimisation path** — it is "JIT-delivered AOT": one pass, one code quality, executed immediately.

---

## 1. Compiler Core

### Pipeline
A 6-stage HLS-style pipeline: preprocessor/lexer → C99 type & HLS synthesiser → logic optimiser → dual-bank place-and-route → target bitstream → execute/link. Frontends other than C (Fab through C; Rust, Vala, V, TypeScript, Lisp, Swift and the legacy micro-languages) lower into the netlist.

### IR
- Flat **16-byte `Node` netlist IR** with `uint16_t` wires.
- Static tables, `CFState`/`CFCoreState` lifecycle tracking.
- Hard capacity limits (e.g. 131,072 tokens, 65,534 nodes, 512 scalar locals per function, 1,024 functions/globals, 512 switch cases per translation unit).
- Explicit overflow diagnostics rather than silent truncation.

### Optimiser (multi-round)
Copy bypass, constant folding, unsigned power-of-two and odd-multiplier strength reduction, known-bits width-extension elimination, LVN and dominating load-CSE, store-to-load forwarding with alias analysis, static BSS grouping and `addr_taken` analysis, multi-pass SROA (up to 4 iterations with `>64B` `OP_MEM_BLOCK` threshold for batched `-o` IR), LICM, `OP_BR_CMP_IMM`/`CC_LO`/`CC_HS`/`OP_FFLOP_RD`-latch 4× inner-loop unrolling, DSP FMA/LEA fusion, selective multi-round inlining with register-pressure guards, dead static-core pruning, sibling tail-call optimisation, global-address hoisting, cold-exit outlining, CFG peepholes, local dead-`OP_FFLOP_WR` elimination, and backwards worklist DCE.

### Register allocation / PnR
- ISA-parameterised **dual-bank linear-scan allocator** with exact-CFG liveness.
- Caller-saved leaf flip-flop pools, zero-copy ABI coalescing, 3-address register pinning, cross-call callee-saved pinning, spill-slot recycling.
- Register allocation is implemented across ARM64, x86-64, RV64, ARM32, RV32, PPC32, MIPS32, OpenRISC and Thumb; `CF_NO_REGALLOC=1` restores spill-all for debugging.

### Front-end semantics
- Full C99 with libc FFI: typedefs, enums, aggregates, bitfields, unions, variadics, atomics (`__atomic_*`/`__sync_*`), computed `goto`, `alloca`, `setjmp`/`longjmp`, function pointers, `_Static_assert`, block scoping and shadowing diagnostics.
- Binary-search `switch` dispatch for disjoint case intervals; linear chain otherwise.
- Bulk struct copies and large aggregate zero-fill lowered to `OP_MEM_BLOCK` (register loops on native targets).
- Tentative definitions and file-scope statics linked through a replacement chain.

### Diagnostics & safety modes
- `--checked` verifies a restricted C subset before codegen.
- `--overflow-checks` instruments integer arithmetic and conversions.
- `--grow-buffers` / `CF_GROW_BUFFERS=1` lifts static text-buffer limits.
- Loud errors for unresolved externals, out-of-range branches, capacity overflows and unsupported operations.

---

## 2. Language Frontends

| Frontend | Status | Notes |
|---|---|---|
| **C99 + libc FFI** | Mature / primary | Full compiler, JIT, HLS frontend |
| **Fab** (`.fab`) | Stable | Indentation-based systems/HLS language: slices, `\|` pipelines, `Result[T,E]`, pattern matching, enums, closures, modules, inline tests |
| **HolyC** (`.HC`, `.hc`) | Experimental | TempleOS-style core and `holyc-lang` extensions with direct IR generation, host-JIT `#exe` and native assembly (see [`holyc.md`](holyc.md)) |
| **Rust** (`.rs`) | Experimental | Direct IR lowering after type and borrow checking. Tiers 1–22 cover generics, `struct<T, const N>`, tagged enums, `match` guards/tuple patterns, `trait`/`Self`/`where`/assoc consts, `&[T]`/`&mut [T]` sub-slices, raw pointers, software `i128`/`u128`, endian/wrapping/saturating methods, move-aware `Drop`, multi-arm `macro_rules!`, `const fn`, `static`, `unsafe`, `#[hw]`/`--verilog`, self-contained `-o` executables (see [`rust.md`](rust.md)) |
| **Vala** (`.vala`) | Experimental | Direct netlist frontend: typed inference, structs/classes, native ABI, `--verilog` |
| **V** (`.v`) | Experimental | Direct netlist frontend: modules, cross-file C headers, joinable threads/`spawn`, collections/maps/moves/checked indexing, embedded-zero strings, sum-type reflection, narrowed generic inference, heap record array-field init, typedef pointers/pthreads, Darwin 64-bit inode ABI, JIT/objects, `--verilog` |
| **TypeScript** (`.ts`) | Experimental | Native functions plus `JSON.parse`/`JSON.stringify` |
| **Typed Forth** (`.tforth`) | Experimental | Stack-effect-checked, with unsafe/direct lowering options |
| **Lisp** (`.lisp`) | Experimental | Compile-time reader/compiler; lowers directly to IR, with the `LOWERED` `cfrt_lisp_vm` / `cfrt_lisp_vm_capture` as fallback and oracle |
| **Swift** (`.swift`) | Experimental | Int subset lowered directly to IR (`src/frontend/swift/`, S1/S2: switch, enums, optionals, structs, tuples, SCC RTL mutual recursion; see [`swift.md`](swift.md)) |
| **Micro-language family** | Experimental | Numeric/HLS subsets: Python, Go, JavaScript, Java, PHP, BASIC, Forth, Julia, Lua, R, Fortran, Pascal, C++, C#, Zig, Nim, MATLAB, Chapel, Odin, D, Ada, Mojo |
| **Assembly** (`.s`) | Supported | In-process encoder for ARM64, x86-64 and RV64; standalone files and C inline `asm` |

Micro-languages preserve explicit `i8`–`u64` widths, hardware attributes (`#[hw]`, `@hw`, `@hls`, `// @hls`), and opt-in fixed-point helpers (`cf_q8_8_mul`, `cf_q16_16_mul`, `cf_q15_sat_add`).

---

## 3. Target Backends

### Native & hosted
- **ARM64 (AArch64)**: direct encoder, native FP, `ldp`/`stp` pairing, `madd`/`fmadd`/`csel`/`ccmp`, `rev w`/`rev x` (`OP_CONST`/`OP_AND_IMM` + dead-tree skipping), 64-bit `ror x`, contiguous 4B/8B unaligned LE/BE load fusion, `OP_SHL_IMM`+`OP_UXTW` fusion, `CMP_IMM` flag reuse, folded-mask emit ordering, shrink-wrapping, frameless returns, `adrp+add` addressing, inline pools, Darwin and Linux AAPCS64 FFI.
- **x86-64 (SysV AMD64)**: direct encoder, `cmovcc` MUX, `lea` shifted-adds, frameless returns, tail jumps, Win64 mode, Mach-O leading-underscore C symbol preservation, section-address local reference resolution, and growable fixup table for large native programs.
- **RV64IMAFD (LP64D)**: R/I/S/B/U/J/R4 formats, RVC compression under `--density`, `auipc` pools, native FP, `--zbb` (`cpop`/`ctz`).
- **x86-32 (i686/i386)**: 32-bit IA-32, with optional `--cpu` instruction level.
- **WebAssembly (`wasm32`)**: differential-fuzzer-verified emitter, optional `name` section.
- **Windows x64**: PE32+/COFF objects, `ucrtbase.dll`/`kernel32.dll` imports, Win64 ABI, shadow space, stack probes, and PE TLS for executables and DLLs.

### Bare metal
- ARM64 EL1, x86-64 Multiboot1/Long Mode, RV64 M-mode, ARM32, RV32, PPC32, MIPS32, OpenRISC 1000, Xtensa (ESP32/S2/S3).
- Bootable kernels for `--bare-metal`, QEMU-verified.

### Embedded & retro
- **Xtensa LX6/LX7** (ESP32 family), integer C only.
- **Z80**: CP/M `.COM`, ZX Spectrum `.SNA`, MSX1 `.ROM`.
- **6502**: C64 `.prg`, Apple II, Apple I.
- **68000**: Atari ST, Amiga.
- **8086**: MS-DOS real-mode `.COM`/`.EXE` with an embedded DOS C runtime.
- **IA-32 MS-DOS (`--target=i386-dos`)** emits MZ executables. Constant
  console output uses real-mode DOS directly. Other programs switch to
  protected mode with a load-relative GDT. VGA and file preloading are
  opt-in services used by the Mandelbrot and Game Boy examples. See
  [DOS targets and image sizes](dos32-target.md).
- **PDP-11**: raw image with DL11 console.

### JVM
`--jvm` emits one verifiable `CFProgram.class` (classfile v52): typed stack IR, `StackMapTable`, >64 KiB method splitting, libc shim (`printf`, `snprintf`, `malloc`, strings, `strto*`, math), function pointers, atomics, variadic definitions, computed `goto`, `alloca`, `qsort`, `vsnprintf`, typed memory, address-taken locals, and self tail calls. The differential corpus is at 49/49 against `clang -O2`.

### GPU
`--gpu=cuda|hip|metal` emits PTX, HIP C, or Metal Shading Language from the netlist and can launch kernels in-process via lazily `dlopen`ed vendor runtimes:
- Device calls, recursion, indirect calls, SIMD lanes, FP64, atomics, string literals.
- `--gpu-run`, `--gpu-arg`, `--gpu-threads`, `--gpu-kernel`, `--gpu-auto-loop`, persistent-kernel mode.
- Metal and HIP validated end-to-end on real hardware.

### FPGA HLS
`--verilog` emits Verilator-clean, synthesizable Verilog-2001 2-process FSMD:
- Exact-width `[W-1:0]` ports, registers and wires (1–64 bits).
- Shared multi-cycle restoring `ST_DIV` divider (`--verilog-comb-div` for single-cycle).
- `II=1` streaming handoff (`--verilog-stream`).
- `#pragma cf hls kernel|pipeline|unroll|stream` and frontend attributes.
- Testbench generation (`--tb`), `#ifndef SYNTHESIS` guards.
- Analytical HLS timing (`--timing`), auto-selecting fast division when a narrow core clears 100 MHz.
- Verified in Verilator, Lattice iCE40UP5K (`nextpnr-ice40`) and Spartan-6 (`yosys synth_xilinx`).

---

## 4. Synthesized Runtime Capabilities

A program calls a `cfrt_*` name and the compiler provides the implementation.
Most capabilities are netlist nodes, so there is no header, no runtime library
and no link step — and the same body reaches native targets and the generated
RTL. A capability that cannot be a circuit is `CORE`: C source the compiler
compiles itself and binds into the image, on the native targets only.

| Capability | What it is | Native | RTL |
| :--- | :--- | :---: | :---: |
| `cfrt_crc32` | Incremental CRC-32 over one byte, zlib-compatible | ✅ | ✅ |
| `cfrt_sat_add_i16` | Branch-free saturating 16-bit add | ✅ | ✅ |
| `cfrt_ring_*` | Caller-owned ring buffer: init/push/pop/count | ✅ | ✅ |
| `cfrt_pool_*` | Caller-owned bump allocator: init/alloc/used/reset | ✅ | ✅ |
| `cfrt_fifo_*` | Channel between FSMDs (1 consumer, ≤4 producers): init/push/pop/count | ✅ ≤4 producers | ✅ module |
| `cfrt_sched_next` | Which ready actor runs next: round-robin over a mask | ✅ | ✅ |
| `cfrt_mix32` | 32-bit hash combine | ✅ | — |
| `cfrt_ts_*` | The TypeScript runtime (26 helpers) | ✅ | — |
| `cfrt_lisp_*` | A Lisp reader/evaluator over a caller-owned heap | ✅ | — |
| `cfrt_lisp_compile` | Source in, bytecode out: the reader and compiler, on the host | ✅ | — |
| `cfrt_lisp_vm` | The evaluator as a bytecode VM (variables, calls, recursion), from a C body (`LOWERED`) | ✅ | ✅ |

- `cfrt_` is a reserved namespace; an unknown name is a compile error that names `--rt-list`.
- `CORE` capabilities are C source the catalog carries: the compiler compiles it
  with its own frontend and binds it into the image — by address in the JIT, as
  a second object under `--exe`, as one more translation unit under `--link`.
  `cfrt_mix32` and the whole TypeScript runtime are `CORE`; that path is
  native-only, so `--verilog` refuses it by name, and `-c` refuses it too (one
  object is one unit). A capability a hardware kernel can call must stay a node.
- The caller owns the storage for the ring, arena and channel, so the frontend
  can state a bound the hardware can size.
- A channel is the one capability that is not a circuit: it becomes handshake
  ports on each kernel plus a `cf_fifo_<name>` module, and `--verilog` emits a
  `cf_top` that instantiates every kernel and wires the sides together.
- The TypeScript runtime is those 26 helpers, and it is **only** catalog text:
  there is no `libcf_ts_runtime.a` and no resolver. `--rt=synth` names that path
  and `--rt=embedded` reports that this build has no embedded TypeScript
  runtime. The micro-language frontends are unaffected — their capabilities are
  netlist nodes emitted as C.
- `--rt-list` prints the catalog. See [`rt-runtime.md`](rt-runtime.md), and
  [`rt-roadmap.md`](rt-roadmap.md) for what comes next and the gate a port must
  pass.

---

## 5. Execution, Linking & Build Integration

- **In-process JIT** with W^X executable slabs (`MAP_JIT` on Apple silicon, `mprotect` elsewhere), including a correct nested-JIT strategy.
- **AOT/object output**: `-c` emits ELF, Mach-O, COFF or wasm objects; `--exe`, `-shared`, `-dynamiclib` produce executables and shared libraries. Self-contained executable emission (`hosted_image_language()`) covers both `CF_LANG_C` and `CF_LANG_RUST`.
- **MS-DOS MZ output**: `--target=i386-dos` (or `--os=dos` with IA-32) emits a compact `.EXE` with no hosted runtime layer. See [`dos32-target.md`](dos32-target.md).
- **Self-contained Linux/BSD ELF64 images**: direct executables, multi-TU/object links and shared libraries for x86-64, AArch64 and RV64, including thread-local storage (`PT_TLS`, `.tdata`/`.tbss`, `STT_TLS`). Executables and non-PIC objects use initial-exec TPOFF/TPREL relocations; PIC objects and shared libraries use general-dynamic TLS (16-byte GOT `tls_index` pairs with DTPMOD/DTPOFF relocations and `__tls_get_addr` calls) so libraries can be `dlopen`ed without startup preload. Repeated references share one GOT `tls_index`/TLSDESC pair per symbol. Compiler-generated TLSDESC objects (x86-64 `-mtls-dialect=gnu2`, AArch64 Clang default, RV64 `-mtls-dialect=desc`) are accepted and linked through 16-byte GOT descriptor pairs with `R_*_TLSDESC` dynamic relocations (OpenBSD TLSDESC objects are rejected). RV64 BSD executables use native FreeBSD/NetBSD/OpenBSD startup helpers; QEMU coverage includes FreeBSD/OpenBSD RV64. OpenBSD executables use link-time static TP offsets because its `ld.so` lacks dynamic TLS relocations; OpenBSD shared TLS objects are structurally emitted but not runtime-preloaded. CFabric codegen supports `-mtls-dialect=desc` on x86-64, AArch64 and RV64 ELF targets (general-dynamic remains the default).
- **Additional TLS surfaces**: self-contained arm64 Mach-O executables/dylibs and x86-64 Mach-O executables use `__thread_vars`/`__thread_data` TLV descriptors with `MH_HAS_TLV_DESCRIPTORS` and per-thread exports (x86-64 Mach-O dylib TLS remains unsupported); Windows x64 and IA-32 PE executables and DLLs emit `.tls` templates/TLS directories and use the loader-written `_tls_index` (x64 accesses via `GS:[0x58]`, IA-32 via `FS:[0x2C]`), while ARM64 PE32+ executables emit `.tls` templates/TLS directories using the TEB `x18` pointer but remain module-0 executable-only; hosted ELF32 ARMv7/RV32/i386 images emit `PT_TLS` and `STT_TLS` symbols. Executables use initial-exec TLS. Shared libraries use general-dynamic TLS with 8-byte GOT pairs, allowing `dlopen` without startup preload.
- **Separate compilation and linking**: `--link`, `--jobs[=N]`, parallel translation-unit compilation, symbol relocation finalisation, ARM64 `bl rel26` veneers, GC of unreachable functions (`--gc-functions`, `--keep-function`).
- **Universal linker** (`--linker=cfabric`): in-process ELF32/ELF64/`ar` linking with lazy archive extraction, weak/strong/common ranking, `--defsym`, `--keep-section`, `--gc-sections`, and relocation appliers for IA-32, AArch64 and RV64.
- **Build integration**: pkg-config (`--pkg`), dependency generation (`-M`), `-I`, `-D`, `-fPIC`, `-o`, pass-through linker flags.
- **Meson support** for position-independent mapped image libraries (`include/cf_image.h`).
- **Embeddable C ABI** (`libcfabric` / `cfabric.h`): `cf_compile`, `cf_compile_fab`, `cf_fn`, FFI symbol registration, buffer-growth control, parallel-run API and GPU launch API.
  - Documented constraint: single compiler instance per process, not thread-safe; serialize calls or use separate processes.

---

## 6. Automatic Parallelism

- `--parallel[=N]` automatically splits eligible `for` loops across threads: capture analysis, reduction classification, pure-callee validation, outlined cores, runtime thread pool.
- Verified byte-identical output, deterministic runs, and measured speedups (Mandelbrot ~4.65×, raytracer ~4.66× on 8 threads; raytracer parallelises unmodified at 4.61×).
- Ineligible loops (shared stores, impure calls, floating-point reductions, aliasing risks) are left serial rather than miscompiled.
- `--par-unroll[=N]` forces spatial unrolling for testing; `--verilog --parallel=N` produces N datapath lanes.
- **Compiler parallelism**: parallel `--link` forks workers over shared mappings for large multi-TU builds (Doom's 82 TUs: 157.7 ms → 71.0 ms at 4 workers), with a sequential fallback on any surprise.

---

## 7. Tooling, Profiling & Introspection

- `--netlist` dumps the synthesised circuit netlist (DOT/SVG viewers via `make netlist-graph`, `make doom-graph`).
- `--disasm` dumps emitted machine-code bytes/words.
- `--stats` prints synthesis, optimisation, compile and execution telemetry.
- `--timing[=ns]` reports per-core static timing (longest/shortest path, estimated Fmax).
- **Heat maps and PGO**: `--heatmap`, `--profile-gen=<file>`, `--profile-use=<file>` for execution-frequency-guided inlining and register pinning; per-wire fanout and thermal-circuit SVG visualisations.
- `--density` selects compact encodings: Xtensa `.n` forms (~22% smaller), RV64 RVC (~12%), x86-64 rel8/imm8 (~3%), ARM64 alignment-only (~2%).
- `--wasm-names`, `-M` dependency output, `--pkg`, `--version`.

---

## 8. Real-World Validation

CFabric compiles and runs production-scale C:
- **Doom** (`doomgeneric`, 82 translation units), playable via the shareware IWAD.
- **Unmodified SQLite 3.55** 9.8 MB amalgamation plus `shell.c`.
- A **Game Boy emulator**, **TIGR** rasteriser, and Eric Graham's 1987 **Juggler** raytracer.
- Retro Mandelbrot demos on Z80, Game Boy, 6502, 68000, PDP-11 and native IA-32 VGA/MS-DOS.
- The Game Boy core also runs in DOSBox classic through the 32-bit protected-mode `gb_dos.c` front end (no DPMI host required).
- **Self-hosting**: all 16 compiler translation units compile, link and run through CFabric itself.

---

## 9. Performance Snapshot

Across 20 C99 benchmarks on Apple Silicon ARM64:
- **5.46 ms** geometric-mean wall-clock compile (vs 9.2 ms TinyCC, 35.0 ms Clang `-O0`, 64.2 ms Clang `-O3`).
- **99.5% of `clang -O3`** runtime; **3.18× faster than TinyCC** at runtime.
- **~6.4× faster compile** than `clang -O3` and **1.7× faster than TinyCC**.
- Pipelined compile of the 20 sources: **0.288 ms**; wall time **3.55 ms**.

Historical results for the former C99 emitter across 15 unmodified `no_std` Rust benchmarks vs. `rustc 1.100.1 -O` (5-run median, 15/15 byte-for-byte match, [`rust.md`](rust.md)):
- **5.3–6.9 ms** `-o` compile time (**15–20× faster** than `rustc -O` `102–118 ms`), **48 KB** binaries vs. **426 KB**.
- **10/15 beat `rustc -O`**, **12/15 ≤ 1.11×** (`le_codec` 1.34×, `crc32` 1.49×, `chacha20` 1.82×).
- Local dead-`OP_FFLOP_WR` elimination also cuts generated FPGA Verilog by **27%** on `sum_sq` (`3987B` → `2904B`).

---

## 10. Testing & Verification

- Clean `-Wall -Wextra -Werror` builds (`make CC=clang check`).
- C99 differential suite against `clang` as oracle, plus an IR-invariant suite and `-O0` vs `-O2` optimiser A/B correctness suite.
- Golden corpus checks (`make golden-check`) for IR, Verilog and Wasm.
- Differential fuzzing across native and wasm targets.
- ASan/UBSan CI, QEMU oracles for RV64, RV32, Xtensa, OpenRISC, ARM32, PPC32 and MIPS32, Wine/`llvm-readobj` for Windows, Verilator/Yosys/nextpnr for FPGA.
- Micro-language sample and conformance suites (reported 55/55 native + Verilator), Rust Tiers 1–22 (`test_microrust.py`) and `bench/bench_rust_vs_rustc.py` (15/15 byte-for-byte vs. `rustc -O`), Fab suite, JVM differential suite (49/49), GPU launch probes.
- DOSBox suites for real-mode 8086 `.COM`/`.EXE` and 32-bit protected-mode MZ images (`make test-8086-dosbox`, `make test-dos32-dosbox`), covering runtime I/O, 64-bit smoke code, the native VGA Mandelbrot demo and Game Boy/DOS front-end hash parity.
- Runtime capabilities (`make test-rt`) and channel designs (`make test-fifo`): native and Verilator agreement, determinism of the synthesized netlist, a reserved-namespace error path, and Yosys synthesis of the generated top.

---

## 11. Known Limitations

- **Not thread-safe / single instance** as an embedded library.
- **No tiered JIT, no speculative optimisation**: every optimisation must be sound for all inputs, so some profile-guided wins are out of reach.
- **Computed `goto`** requires hosted ARM64 or x86-64.
- **Xtensa** backend is 32-bit integer only (no FP, i64, ESP-IDF ABI).
- **GPU** target supports a documented netlist subset; PTX rejects some FP/narrow loads and internal calls.
- **Universal static linker** (`--linker=cfabric`) lacks shared-object/dynamic linking, GOT/PLT, TLS relocations, Mach-O/COFF/wasm object inputs, and full linker-script parsing. The self-contained ELF writers used by `--exe`, `--link` and `-shared` are separate and do support dynamic import GOT slots, initial-exec TLS, general-dynamic TLS, and TLSDESC relocations from compiler objects; CFabric codegen defaults to general-dynamic TLS and supports `-mtls-dialect=desc` on x86-64, AArch64 and RV64 ELF. Remaining TLS limits: x86-64 Mach-O dylib TLS, ARM64 PE DLL TLS, and cross-module/extern TLS imports are not implemented; hosted ELF32 RV32 TLS is structurally tested only, and OpenBSD rejects TLSDESC objects and has no dynamic TLS loader support. Hosted ELF32 TLS is implemented for ARMv7/RV32/i386, x86-64/arm64 Mach-O executable TLS is supported (arm64 also dylibs), and PE TLS covers x64/IA-32 executables and DLLs plus ARM64 executables.
- **Foreign aggregate returns** do not follow the platform ABI; use an out-parameter or keep the callee CFabric-compiled.
- **Capacity ceilings** are static (65,534 nodes, 512 locals/function, etc.).
- Micro-languages and several retro/embedded backends are explicitly experimental.
- **32-bit MS-DOS target** uses flat ring-0 segments for protected-mode code and x87 for floating point. The optional file preload is limited to 65,520 bytes. See [DOS limitations](dos32-target.md#limitations).
- A channel has one consumer and up to four producers (`VFIFO_MAX_PRODUCERS = 4`,
  supported both natively with threads and in RTL). In RTL, the arbiter is
  **rotating round-robin** (`src/fpga/verilog.c`: scans one-hot masks from the
  last winner and presents `full` to losing writers so their retry loop backs
  off). Topology is static (no late-joining subscribers), and each accepted
  write is delivered once to its channel. Each producer's writes arrive in FIFO
  order within a channel, with no ordering guarantee across different producers
  in fan-in or across separate channels in fan-out. Backpressure has no
  timeout: a stopped consumer loses no accepted data, but blocks producers
  indefinitely once the channel fills. There is no shared-queue fan-out:
  subscribers each own a separate channel and the producer writes to each; if
  the producer writes sequentially with blocking retries, a full slow
  subscriber causes head-of-line blocking for the remaining writes until it
  drains. Both **fan-in** (up to 4 producers, native threads + RTL + Yosys) and
  **fan-out** (separate channels, native threads + RTL + Yosys) are covered by
  `make test-fifo` (`tests/backends/fpga/test_fifo.py`). By design, pipeline
  kernels take no parameters and use no external memory (no shared memory bus
  is emitted between concurrent machines).

---

## 12. License

MIT.
