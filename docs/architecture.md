# CFabric Architecture Specification

## 1. Pipeline Overview

CFabric models C99 compilation as a 6-stage FPGA High-Level Synthesis (HLS) toolchain running in linear passes over static `.bss` tables (**zero `malloc` in the compiler by default**; `--grow-buffers` opts into heap-grown text buffers for oversized input), with explicit unit (`CFUnitState` on `CFState`) and per-core (`CFCoreState` on `IPCore`) lifecycle states tracking each stage:

```mermaid
flowchart LR
    Src["C99 Source"] --> Lex["1. Preprocessor & Lexer (c_lexer.c)"]
    Lex --> Synth["2. C99 Type & HLS Synthesizer (c_decl.c, c_synth.c)"]
    Vala["Vala Source"] --> Typed["Vala parser and typed lowering (frontend/vala)"]
    Synth --> Opt["3. Logic Optimizer (opt.c)"]
    Typed --> Opt
    Opt --> PnR["4. Dual-Bank PnR (pnr.c)"]
    PnR --> Arm["5a. ARM64 Bitstream (bitstream_arm64.c)"]
    PnR --> X64["5b. x86-64 Bitstream (bitstream_x64.c)"]
    PnR --> Rv["5c. RV64 Bitstream (bitstream_rv64.c)"]
    PnR --> Vlg["5d. Verilog-2001 HLS (verilog.c)"]
    Typed --> Gpu
    Synth --> Gpu["5e. GPU kernel source: PTX / HIP / MSL (gpu_emitter.c)"]
    Arm --> Run["6. MAP_JIT / mprotect / Bare-Metal"]
    X64 --> Run
    Rv --> Run
```

## 2. Module Inventory

| File | Responsibility |
| :--- | :--- |
| `src/ir/cfabric_ir.h` | Packed 16-byte `Node` IR, `Token`, `CType`, `IPCore` (`CFCoreState`), and static `CFState g_cf` (`CFUnitState`) capacities and lifecycle helpers. |
| `src/runtime.c` | W^X executable slab (`MAP_JIT` on macOS ARM64; `mprotect` on Linux ARM64, x86-64 & RV64), 16 MB data arena, monotonic timer, `longjmp` error trapping, `dlsym` + `cf_add_symbol()` resolver, and `--link` relocation finalizer (`cf_link_finalize()` with ARM64 `bl rel26` patching and shared out-of-range veneers). |
| `src/frontend/c/c_lexer.c` | C99 tokenizer and preprocessor with static text buffers by default and opt-in heap growth. |
| `src/frontend/c/c_virtual_headers.c` | Virtual standard and system headers with declarations derived from the host ABI. |
| `src/frontend/c/c_decl.c` | C declarations, typedefs, enums, and aggregate layout. |
| `src/frontend/c/c_synth.c` | Translation-unit orchestration, symbol resolution, escape analysis, and expression and statement lowering into IR. |
| `src/frontend/frontend.c` | Selects C, Fab, Vala, or a legacy micro-language by path or explicit option. |
| `src/frontend/vala/` | Tokenizes Vala and lowers typed statements, method receivers, and native calls to netlist IR. |
| `src/ir/builder.c` `src/ir/types.c`, and `src/ir/codegen.c` | Shared IR state, pools, ABI type layout, optimization, and target dispatch. |
| `src/ir/opt.c` | Multi-round optimizer: copy bypass, constant folding, unsigned pow2 & odd-multiplier (`*3/*5/*9`) SR, `num_locals`-bounded known-bits width-extension elimination, LVN & dominating Load-CSE, object/static non-aliasing Store-to-Load Forwarding, static BSS grouping & `addr_taken` analysis, SROA (`OP_STACK_ADDR` -> `FlopSlot`), LICM, DSP FMA/LEA fusion, selective multi-round inlining with integer + FP register-pressure guards + dead static core pruning, sibling TCO, sliding-window global-addr hoisting (JIT/static-BSS), cold-exit outlining, CFG peepholes, and backwards worklist DCE. |
| `src/pnr.c` | ISA-parameterized Dual-Bank Linear-Scan allocator: exact-CFG liveness, caller-saved leaf Flip-Flop pools (`x1..x5`/`d3..d7`), zero-copy ABI coalescing (`4b-abi`), 3-address `FLAG_PINNED` non-last `OP_FFLOP_RD` pinning on ARM64/RV64, cross-call callee-saved pinning (`x19..x28`, `d8..d15`), linear-scan spill-slot recycling (`spill_free_at`), and spill placement. |
| `src/bitstream_arm64.c` | Direct 32-bit AArch64 encoder with native `d8..d31`/`s8..s31` FP ops, exact-width loads/stores & adjacent `ldp`/`ldpsw`/`stp` pairing, `madd`/`fmadd`/`csel`/`fcsel`/`csinc`/`ccmp`, `tbz`/`tbnz`/`tst` fusion, entry shrink-wrapping, frameless direct `ret`, sibling tail jumps, `adrp+add` (`a_jit_addr`), `a_jit_fold_addr` (`adrp`+scaled `ldr`/`str`) and `bl rel26` (`arm64_emit_link_call`) for JIT/`--link` builds, cross-core shared epilogue stubs (`b <shared_epilogue>`), `RELOC_GLOBAL_LDST` & `lcf_static_bss` BSS grouping, per-core inline FP pools, and Darwin stack-varargs / Linux AAPCS64 FFI. |
| `src/bitstream_x64.c` | Direct SysV AMD64 encoder with `rbx, r12..r15` int Flip-Flops, `xmm4..xmm11` leaf FP Flip-Flops, `movapd` full-reg FP moves, `lea` shifted-adds, `cmovcc` MUX, direct frameless `ret`, sibling tail jumps with epilogue restore, conflict-free call staging, and `al = #xmm` varargs. A Win64 mode (`--target=x86_64-windows`) uses the Microsoft positional argument slots, 32-byte shadow space, varargs GPR duplicates, guard-page stack probes and 16-byte vector spill slots. |
| `src/pe_x64.c` | Windows x64 PE32+ writer: fixed-base sections, import directory/thunks for `ucrtbase.dll`/`kernel32.dll`, entry stub that runs global initializers, and layout-dependent absolute-address patching. |
| `src/coff_x64.c` | Windows x64 COFF relocatable-object writer: `.text`/`.rdata`/`.data`, symbols with section aux records, `IMAGE_REL_AMD64_ADDR64` code and data relocations, and a string table. |
| `src/bitstream_rv64.c` | Direct RV64IMAFD (LP64D) encoder: R/I/S/B/U/J/R4 formats plus the 16-bit RVC subset under `--density`, `s1`/`s2..s11` + `fs0`/`fs2..fs11` Flip-Flops, `auipc`-relative literal & FP pools, SWAR `popcnt`/`ctz` (or single `cpop`/`ctz` under `--zbb`), and a fixed 3-region bare-metal memory map. |
| `src/rv64_enc.c` | RV64C compressed encoders (`c.addi/addiw/li/mv/add/sub/and/or/xor`, shifts, `c.ld/sd/lw/sw` and their `sp` forms, stack adjustments, `c.j`, `c.beqz/bnez`, `c.jr/jalr`), diff-tested against `llvm-mc` (`make test-rv64-enc`, 49/49). |
| `src/xtensa_enc.c` | Xtensa LX6/LX7 (ESP32 / ESP32-S2 / ESP32-S3) instruction encoder: 24-bit RRR/RRI8/branch/jump/call forms plus the 16-bit Code Density `.n` forms, SAR-based shifts, and `l32r` literals. Every helper is diff-tested against `xtensa-esp-elf-as` (`make test-xtensa-enc`, 89/89). |
| `src/bitstream_xtensa.c` | Direct Xtensa (call0 ABI, ILP32) integer emitter: per-core `l32r` pools, frames, calls, ALU/shift/compare lowering, indexed 8/16/32-bit loads and stores. `--density` selects `.n` forms and a measured two-pass layout for forward short branches. FP, 64-bit integers, externs, varargs and atomics are rejected until their milestones. |
| `src/bm_xtensa.c` | Bare-metal Xtensa ELF32 (`EM_XTENSA`, call0) with a reset-vector stub at `0xFE000000` and a `simcall` entry stub; boots under `qemu-system-xtensa -M sim` (`make test-xtensa-qemu`). |
| `src/gpu_emitter.c` | Experimental GPU backend: PTX / HIP C kernel source for a documented netlist subset; structured-C lowering (switch dispatcher, frames, SIMD) shared by HIP and MSL; static 4 MiB text buffer. |
| `src/gpu_runtime.c` | Experimental in-process GPU launcher: lazily `dlopen`ed CUDA driver / HIP runtime compilation, cached modules and host-mapped buffers, batch/resident and persistent dispatch, kernel launch. |
| `src/gpu_metal.c` | Experimental Apple Metal launcher in pure C: `dlopen`s libobjc + Metal.framework, typed `objc_msgSend` calls, in-process MSL compilation and compute dispatch. |
| `src/bm_arm64.c` | Bare-metal ARM64 EL1 boot header (`"ARM\x64"`, EL1 FP/SIMD enable, PL011 UART0, PSCI shutdown). |
| `src/bm_x64.c` | Bare-metal x86-64 Multiboot1 ELF32 container with 32-bit → 64-bit Long Mode trampoline (1 GB 2 MB identity page tables, SSE enable, COM1 `0x3F8` serial, QEMU ACPI poweroff). |
| `src/bm_rv64.c` | Bare-metal RV64 ELF64 (`EM_RISCV`, `EF_RISCV_FLOAT_ABI_DOUBLE`) writer with a 128-byte M-mode stub: parks secondary harts, sets `mstatus.FS`, `sp = 0x81000000`, zero-fills the data arena, runs the global initializer + `kmain`, then writes the SiFive Test Finisher. |
| `src/verilog.c` | ISA-independent 2-process FSMD Verilog-2001 HLS RTL emitter (`always @(*)` + `always @(posedge clk)`) with comparison-propagated Flip-Flop widths and `II=1` back-to-back streaming handoff. |
| `src/api.c` & `include/cfabric.h` | Embeddable C-ABI library interface (`libcfabric.dylib` / `.so`). |
| `src/main.c` | CLI driver, netlist/disasm dumper, and nanosecond telemetry. |

The front end has three lowering rules worth calling out:

- **`switch` dispatch** (`c_synth.c`): the case pre-scan collects coerced
  comparison keys; pairwise-disjoint intervals lower to a binary-search
  compare tree (O(log n) compares executed), everything else keeps the linear
  chain with first-match semantics. No new IR — the tree is ordinary
  `OP_CMP`/`OP_BR*` nodes, so every backend and the optimiser see the same
  shape.
- **Bulk memory**: struct copies and local aggregate zero-fill above 64 bytes
  become a single `OP_MEM_BLOCK` node, lowered by the native backends to a
  register loop (`ldp/stp` on ARM64, `rep movsq`/`stosq` on x86-64, `ld/sd` on
  RV64). This keeps big local aggregates inside the 64K-node ceiling; small
  copies stay unrolled so load-CSE and store-to-load forwarding still work.
- **Declaration semantics** (`c_synth.c`, `c_decl.c`): file-scope tentative
  definitions (`int g; int g = 3;`, file-scope `static`, incomplete arrays
  completed later) are linked through a replacement chain in every output
  mode, so exactly one object is referenced. Redefinitions that C requires a
  diagnostic for are rejected: multiple initialized definitions, incompatible
  types or linkage, function/object kind clashes, and duplicate locals,
  parameters, struct/union members, tags and enumerators. C11 `_Static_assert`
  is evaluated at file, block and struct scope. Block-scope locals, tags,
  typedefs and enumerators carry a scope chain, so nested blocks may shadow
  while a same-scope redeclaration is diagnosed; parameters share the function
  body's scope, and tags defined in a parameter list are visible in the body
  but not outside it.

## 3. Tri-ISA Register Partitions

| Role | ARM64 (AAPCS64) | x86-64 (SysV AMD64) | RV64 (LP64D) |
| :--- | :--- | :--- | :--- |
| Pinned Int Flip-Flops | `x19`–`x28` (10, callee-saved) | `rbx`, `r12`–`r15` (5, callee-saved) | `s1`, `s2`–`s11` (11, callee-saved) |
| Combinational Int Wires | `x9`–`x15` (7) | `rsi`, `rdi`, `r8`–`r11` (6) | `t3`–`t6`, `a4`–`a7` (8) |
| Emitter Int Scratch | `x8`, `x16`, `x17` (`x18` untouched) | `rax`, `rcx`, `rdx` (hazard-free `idiv`/`shl cl`) | `t0`–`t2` |
| Pinned FP Flip-Flops | `d8`–`d15` (8, callee-saved) | `xmm4`–`xmm11` (8 in leaf cores; 0 in non-leaf) | `fs0`, `fs1`, `fs2`–`fs11` (12, callee-saved) |
| Combinational FP Wires | `d16`–`d31` (16) | `xmm4`–`xmm15` (12; unused pins + `xmm12`–`xmm15` in leaf cores) | `ft3`–`ft7`, `ft8`–`ft11` (9) |
| Emitter FP Scratch | `d0`–`d2` | `xmm0`–`xmm2` | `ft0`–`ft2` |

All RV64 Flip-Flops are callee-saved, so single-use destinations may be coalesced across calls exactly as on ARM64. `a4`–`a7` double as argument registers, so `flush_pending_args()` stages call operands with a `t1` cycle-breaker.

## 4. RV64 (RV64IMAFD / LP64D) Lowering Notes

| Area | Choice |
| :--- | :--- |
| ABI | LP64D. Integer args `a0`–`a7`, FP args `fa0`–`fa7`, results in `a0` / `fa0`. |
| Variadics | FP varargs travel in integer registers (`fmv.x.d` / `fmv.x.w`), then on the stack (untested without native RISC-V Linux). |
| Frame | `[sp+0]=ra`, `[sp+8]=s0`, then saved `s*`, saved `fs*`, extra Flip-Flops, spills, locals. Frameless leaf cores emit only `ret`. |
| Constants | ±2 KB `addi`; ±2 GB `lui`+`addiw`; otherwise a deduplicated 8-byte literal pool loaded with `auipc`+`ld`. FP literals use `auipc`+`fld`/`flw`; `+0.0` is `fmv.d.x zero`. |
| Branches | One `B`-type instruction (±4 KB) in cores with ≤260 live nodes; larger cores invert the condition and use `jal` (±1 MB). Out-of-range fixups abort loudly. |
| MUX | A real conditional branch for every type (RV64IMAFD has no `csel`), and netlist if-conversion is disabled for this target so only the taken arm is computed. |
| FP | `fadd`/`fsub`/`fmul`/`fdiv`/`fsqrt`/`fmin`/`fmax`, `fmadd`/`fnmsub` for the DSP nodes, `fsgnj*` for neg/abs, `feq`/`flt`/`fle`, `fcvt.*` (RTZ for FP→int), inline `OP_FFLOOR`. |
| popcnt / ctz | Portable SWAR sequences by default (no Zbb in the RV64GC baseline); `ctz(x) = popcnt((x & -x) - 1)`, which yields 64 for `x == 0`. With `--zbb` both collapse to one instruction (`cpop` / `ctz`, OP-IMM encoding, `ctz(0) = 64`). |
| SIMD | Disabled for RV64: no vector unit in the RV64IMAFD baseline, so `try_synth_simd_for()` returns false and loops stay scalar/unrolled. |
| Extensions | `--zbb` (alias `--arch=rv64_zbb`) enables the Zbb `cpop`/`ctz` lowering and defines `__riscv_zbb` for the source; the default stays universal RV64IMAFD. |
| Bare-metal memory map | `0x80000000` 128-byte M-mode stub, `0x80000080` code + pool, `0x80180000` string pool, `0x80200000` zero-initialized data arena, `sp = 0x81000000`. SiFive Test Finisher at `0x100000`, NS16550A UART at `0x10000000`. Region overruns abort at link time. |

Backend status, verification coverage and known deviations per ISA are tracked in [`riscv64-plan.md`](riscv64-plan.md).

---

## 5. Execution Model: Why There Is No Tiering

CFabric is a JIT by delivery mechanism, not by policy. `cf_compile_pipeline()`
(`src/runtime.c`) runs the entire translation unit through
lex → synth → opt → PnR → emit, `mprotect`s the slab `PROT_EXEC`, flushes the
icache and jumps straight into `main`. There is no interpreter, no bytecode, no
profiler and no second compilation: `src/` contains no evaluator and no
`deopt`/`OSR`/profiling path, and no call site carries a counter (the only two
occurrences of the word *baseline* in the tree mean the RV64IMAFD **ISA**
baseline, not a JIT tier).

That places it outside the textbook tiered-JIT model, which assumes compilation
is expensive and therefore worth spending only where profiling says it pays. The
argument for tiering is amortisation: interpret (or baseline-compile) until a hot
loop has run often enough to repay an expensive optimising compilation, and never
compile code that is dead.

CFabric removes the premise instead of solving the problem. Compiling the same 20
sources costs **0.288 ms** pipelined and **3.55 ms** wall (`make bench-compile`;
see §6 of [`performance.md`](performance.md#6-compile-time--code-size-cfabric-vs-tinycc-vs-clang)),
against 28.3 ms for TinyCC and 70.4 ms for Clang. At that price the bookkeeping
needed to *discover* that a function is never called costs more than compiling
it: CFabric compiles uncalled functions too — an unused `dead()` grows the image
from 9 B to 89 B on the x86-64 cross target — and the waste is under a
millisecond. Tiering exists to amortise an expensive compile; with nothing to
amortise, there is nothing to tier.

| Textbook concept | CFabric |
| :--- | :--- |
| Interpret, then tier up | One pass, one codegen quality, executed immediately |
| Profile code heat | No counters, no call counting, no deopt points |
| Skip dead code | Compiles it; the cost is negligible |
| Warm → baseline tier | Absent; the only quality is the optimising one |
| Hot → opt-compile | LICM, LVN/CSE, unrolling, inlining, if-conversion, SIMD — all decided statically, sound for every input |
| Retain source context | Yes: `--netlist` and `--disasm` map emitted frames back to the netlist and source |

The tradeoff is explicit: because every optimisation must be valid for all
inputs, CFabric cannot speculate. There is no devirtualisation, no
profile-driven hot/cold splitting and no guarded specialisation — which is why it
lands at 95.0% of Clang `-O3` on ARM64 and within 1.18× of Clang `-O2` on RV64
rather than ahead of them. It also has a far smaller dynamic surface than a
managed JIT: the only runtime symbol resolution is `dlsym(RTLD_DEFAULT, …)` for
libc FFI (`src/runtime.c`), so there is no inline-cache invalidation and no class
hierarchy to track.

In short: **JIT-delivered AOT.** The runtime jump-into-fresh-code mechanics of a
JIT, with the profiling policy of an ahead-of-time compiler.

CFabric covers the same speed/quality niche as copy-and-patch compilation, but
reaches it by synthesising instructions from hand-written encoders rather than
copying build-time stencils — and, because it is not a baseline tier, it is free
to run a real register allocator. The property-by-property comparison is in
[`copy-and-patch.md`](copy-and-patch.md).

## 6. References

- Vaidehi Joshi, *"A Most Perfect Union: Just-In-Time Compilers"*, basecs
  (Medium), 30 Dec 2017.
  <https://medium.com/basecs/a-most-perfect-union-just-in-time-compilers-2938712a9f6a>
  — the interpreter + profiling + baseline/opt-compile tiering model that §5
  positions CFabric against. Note that the article's O(n)-vs-O(1) framing is
  pedagogical: baseline and opt-compiled code are both constant-time per call,
  and differ only in that constant.
- Xu, H.; Kjolstad, F., *"Copy-and-patch compilation: a fast compilation
  algorithm for high-level languages and bytecode"*, PACMPL 5 (OOPSLA), 2021,
  <https://arxiv.org/abs/2011.13127>
  — the technique whose niche CFabric occupies with a different mechanism; see
  [`copy-and-patch.md`](copy-and-patch.md).

## 7. Capacity limits

Source text uses a 1 MiB static buffer and preprocessed text a 4 MiB static
slice, with 16 KiB slices for macro/include scratch work. Oversized input is
diagnosed, never silently truncated or allocated. `--grow-buffers` (or
`CF_GROW_BUFFERS=1`, or `cf_set_buffer_growth(1)` in the library) switches these
text buffers to on-demand `realloc` growth; generated code is identical either
way. Under either policy the preprocessed buffer keeps a stable address once
tokenization begins. The tables below are static arrays and set hard ceilings
on what a translation unit may contain. The per-function limits are
consumed **cumulatively over the whole function**, not by peak
nesting: every scalar local gets its own Flip-Flop slot for the function's lifetime,
because PnR assigns physical registers per slot after all functions are synthesised.

| Limit | Value | Notes |
| :--- | ---: | :--- |
| Source text | 1 MiB | static buffer; `--grow-buffers` lifts this |
| Preprocessed text | 4 MiB | static buffer; stable once tokenization starts |
| Preprocessor scratch | 16 KiB | per macro/include nesting slice |
| Tokens | 131,072 | per translation unit |
| Netlist nodes | 65,534 | per translation unit; wire indices are `uint16_t`, so this is not a tunable constant (see below) |
| **Scalar variables per function** | **512** | cumulative across all blocks of the function, including one per `case` body that declares locals |
| Cases per `switch` | 512 | exceeding it is diagnosed, never truncated |
| Case intervals in the decision tree | 4,096 | beyond that the dispatch falls back to the linear compare chain |
| Functions | 1,024 | per translation unit |
| Globals / externs / typedefs | 1,024 each | per translation unit |
| Structs | 256 | per translation unit |
| Fields per struct | 64 | |
| Enum constants | 2,048 | per translation unit |
| Function-pointer signatures | 128 | per translation unit; `fn_sig` is a `uint8_t`, so 254 is the ceiling |
| Arguments per call and parameters per function | 127 | Native emitters pass overflow arguments on the caller's stack. |
| Link symbols / relocations | 8,192 / 16,384 | whole program, `--link` mode |

Two of these interact in a way worth knowing: a large `switch` where every `case`
declares a couple of locals consumes two or three slots **per case**, so a 150-case
dispatcher needs ~450 slots even though a handful are live at any moment. That is the
shape of an interpreter's opcode loop, and it is why the per-function budget is 512 and
not 128.

The node ceiling is structural: `Node.in0/in1/in2` are `uint16_t` wires and `WIRE_NONE`
is `0xFFFF`. Raising it means widening the wire type through the whole pipeline (~800
references across `c_synth.c`, `opt.c`, `pnr.c` and all four backends), and moving
`nodes[]` to a lazily-mapped arena the way `data_arena` already is. Nothing in the
current benchmark set comes near it — a 175 KB translation unit reaches ~65 K nodes, and
Doom's largest TU is a fraction of that.

## 8. Virtual headers

Angle-bracket includes search `-I` directories before the virtual header table in
`c_virtual_headers.c`. Unknown names are ignored. Quoted includes look beside the including
file first, then in the translation unit directory, the working directory, and
the `-I` directories.

Declared today:

* **ISO C**: `stdint.h`, `stddef.h`, `stdbool.h`, `limits.h`, `inttypes.h` (the
  `INT*_`/`UINT*_` limits and `PRI*64` format macros), `math.h`, `stdio.h` (including
  `fputs`, `vprintf` and the `vsnprintf` family), `stdlib.h` (including the
  `strto*` family), `string.h` (including `memchr`, `strcspn`, `strspn`,
  `strpbrk`), `ctype.h`, `time.h`, `errno.h`, and `stdalign.h` (`alignof`).
* **Hosted/POSIX**: `unistd.h`, `fcntl.h`, `sys/stat.h`, `sys/time.h`, `sys/mman.h`, `dlfcn.h`,
  `pthread.h`, `setjmp.h`, and on Darwin `mach/mach_time.h` and
  `libkern/OSCacheControl.h`. `setjmp`/`longjmp` lower to the host's, which works
  because emitted frames are ordinary ABI frames and every live value is spilled
  to the frame (`tests/test_hosted.py` throws through nested frames).

Two rules keep this honest, both learned the hard way:

1. **Hosted declarations follow the build host ABI.** The compiler derives
   `struct stat`, `timespec` and `timeval` from the libc headers used to build it,
   including field offsets, widths, padding and alignment. The generated code
   expects the same libc ABI. `tests/test_hosted.py` checks the structure layouts
   and calls against a native compiler. `tests/test_ffi_surface.py` resolves the
   address of every declared function.
2. **`pp_emit_str()` writes raw text into the preprocessed stream**, so a
   directive belongs in `define_macro()`, never in the emitted string -- a `#`
   there reaches the tokenizer. (Relatedly, a `#ifdef` inside a parenthesised
   multi-line call is swallowed by the line-joining rule.)

Returning a *composite* from a foreign function is a separate gap: CFabric's
aggregate-return convention is its own, so it matches CFabric-compiled callees
but not the platform ABI. See §13.

On a target with no host libc -- wasm, `--bare-metal`, Verilog -- these functions
resolve to nothing, and the emit stage reports
`unresolved external symbol 'X' (not available for this target)` rather than
emitting a call to address 0.

## 9. Linking, the nested JIT, and self-hosting

CFabric can compile its own sources: **16 of 16 translation units** compile with
no shim against the virtual headers alone, and they *link* in a single process
(611 KB of code, ~2.5 K relocations, 0 undefined symbols). Running that result
still fails — see the last paragraph.

Two rules came out of it, both fixing defects that were invisible while the
only multi-TU program was Doom.

### Emit-time resolution defers; the finalizer binds

While a link is in progress, an extern reference is **never** bound to the host
at emission time. It becomes a relocation, and `cf_link_finalize()` resolves it
from the link table first and from the host second. The old behaviour — bind from
the host during emit — is wrong for a multi-TU program: a reference to a symbol a
*later* translation unit defines binds to the host's copy of that name, silently
mixing two programs. Self-hosting exposed it starkly: every `cf_*` internal of
the JIT'd compiler bound to the compiler that was running it, so the inner
instance shared the host's `g_cf` and emitted over the host's own code (SIGBUS on
the first real link).

The visible cost on Doom is +1,920 B of code (1,034,892 → 1,036,812) and 2,574 →
3,034 relocations, because library calls now go through the patch sequence; all
six frame hashes are unchanged. `cf_link_resolving()` lets the finalizer bypass
the deferral so libc can still bind.

### A nested JIT must not use the platform write-protect toggle

On Apple silicon the W^X toggle (`pthread_jit_write_protect_np`) is per-thread but
applies to *every* `MAP_JIT` region in the process, so it cannot nest: when a
JIT-compiled compiler enables writing, the region containing the code that is
executing loses execute permission. `cf_fabric_init()` therefore asks `dladdr()`
whether its own code belongs to a loaded image — it does not, for emitted code —
and a nested instance takes a private anonymous mapping switched by `mprotect`
instead. `mprotect` cannot make a `MAP_JIT` region executable afterwards, hence
the two strategies rather than one. `CF_JIT_TRACE=1` prints which was chosen.

### The host libraries must actually be loaded

Most of the libc/libm surface is reached through `dlsym(RTLD_DEFAULT, …)`, not
through direct linker references. GNU ld's default `--as-needed` therefore
dropped `libm` from the Linux binary: the compiler never names a libm symbol, so
the dependency looked unused, and a gcc-built `cfabric` failed at JIT time with
`cf_resolve: MISS 'sin'`. The Linux `LDFLAGS`/`LIB_LDFLAGS` in the `Makefile`
pass `-Wl,--no-as-needed` so `libm` (and `libdl`) stay `NEEDED`; macOS does not
use `--as-needed` and is unaffected.

### It runs

A self-hosted CFabric compiles, links and runs: one command builds the compiler
out of its own sources and then uses it.

    ./cfabric --link -Isrc -Iinclude src/*.c -- tests/programs/01_arith_and_unsigned.c

It reproduces the clang-built compiler's output on **all 25** differential
programs in the suite at the time (it now has 29), checked twice, plus ten
repeated runs of one program.  With the
struct-ternary fix in section 11 the last five stopped crashing; an earlier
reading of 20/25 was taken on an intermediate build whose instability is
described there.

`CF_JIT_TRACE=1` reports the slab strategy and each pipeline phase the run
reaches, which is how the earlier failures were localised (to `preprocess_text`,
and then to the frame bug in section 10).

### The library is single-instance, not reentrant

`libcfabric` is embeddable, but the whole compiler is one process-wide state:
`CFState g_cf` (`src/runtime.c`) plus static tables for link state, parallel
workers, the JIT slab, the preprocessor arena and, on the GPU targets, the
lazily loaded CUDA/HIP API and kernel text (`src/gpu_runtime.c`,
`src/gpu_emitter.c`). `cf_reset_globals()` only zeroes the data arena; it does
not create a fresh compiler instance, and `cf_compile()`/`cf_link_files()` take
no instance handle and hold no lock.

Consequences for embedders:

- **One compiler instance per process.** Two independent instances cannot
  coexist: they would share `g_cf` and overwrite each other's programs.
- **Not thread-safe.** Concurrent `cf_compile()` calls from different threads
  race on the static tables. Serialize calls with your own mutex, or give each
  compiler its own process.
- **Reloading a program requires care.** Compiled function pointers stay live
  only while the JIT slab cursor advances; `cf_reset_globals()` is not a
  substitute for a fresh instance.

The GPU launcher follows the same model: driver libraries are loaded lazily
into statics and the generated kernel text lives in one static buffer, so
`cf_gpu_launch()` is likewise single-instance and should be serialized with
the rest of the compiler API. This is a documented limitation of the current
architecture, not a bug in the GPU backend.

## 10. Stack frames above 4095 bytes

ADD/SUB (immediate) encodes register 31 as **SP**; ADD/SUB (shifted register)
encodes it as **XZR**. The emitter's fallback for an immediate that does not fit
a 12-bit field used the shifted form, so a frame larger than 4095 bytes compiled
to `neg xzr, x16` in the prologue and `add xzr, xzr, x16` in the epilogue: SP was
never moved. The failure is symmetric, so such a function still *returned* -- it
ran with no frame at all and wrote its locals over its caller's stack. Doom had
functions like that (its code shrank by 728 B when this was fixed) and they
happened to survive.

Frames are now decomposed into at most two immediate-form instructions
(`sub sp, sp, #hi, lsl #12` then `sub sp, sp, #lo`), which covers every frame up
to 16 MB. When the destination is not SP the second half accumulates into the
destination -- reusing the original source would drop the high part, which is the
flaw the first version of this fix had (`add x11, sp, #0x1000` followed by
`add x11, sp, #0x178`, losing the 0x1000).

`tests/programs/25_large_stack_frame.c` covers three shapes (a 5000-byte frame, a
large frame between two live arrays, and a 3000-byte array in a nested block) and
prints checksums, because a misallocated frame *compiles* fine -- only the values
show it.

## 11. Struct-valued ternary (was a compiler crash, now fixed)

    typedef struct { int a, b; } S;
    S r = c ? x : y;          /* used to segfault: arm64 and x86-64 */

`synth_cond()` chose the branchless path purely from whether the arms' tokens are
side-effect free, and an identifier is.  That path emits OP_MUX -- one wire -- but
a struct value is an *address*, so the struct `CType` then reached `coerce_wire()`,
which looked up a struct id that does not exist.  8-byte structs were enough to
reproduce it, and it crashed the compiler itself, on both backends.

Fixed by giving struct arms the branching path: both arms are synthesised (they
are pure, so evaluating both is harmless), and the taken arm is copied into one
temp object in the frame with `emit_struct_copy()`; the result is that address.
`tests/programs/26_struct_ternary.c` covers 8-byte and 20-byte structs, a field
past byte 16, use as a call argument and chained ternaries, with clang as the
oracle.

Two notes from getting there, both worth keeping:

* Member access through the result (`r.f`) needed the result to carry the real
  struct type; an early probe of this fix was written against field names that
  did not exist (`f6`/`f7` for fields named `f`/`g`) and produced
  "struct '__anon_struct_0' has no field 'f6'" -- which is the compiler's correct
  diagnostic, not a bug.  The lesson stands: when a field lookup fails, check the
  probe before the compiler.
* While iterating on this fix, an intermediate build made the *self-hosted*
  compiler crash on 12 of the 25 differential programs -- including programs that
  never executed the new code, and the same run *succeeded under lldb*.  A crash
  that moves with memory layout is an uninitialised or out-of-bounds access, not
  deterministic bad codegen; the shipped form of the fix is stable (25/25 twice,
  10/10 repeated runs), but a stage-2 result that looks wrong should be re-run
  before it is believed.

---

## 12. Code density

`--density` asks each backend for its native compact encoding. It is opt-in and
off by default, so the default output, the golden corpus and every ABI stay
byte-identical.

| Target | Mechanism | Notes |
| :--- | :--- | :--- |
| Xtensa ESP32 | 16-bit `.n` forms | `addi.n`, `movi.n`, `l32i.n`/`s32i.n`, `add.n`, `mov.n`, `ret.n`, `beqz.n`/`bnez.n`. The branches are **forward-only** (`target = pc + 4 + imm6`, `imm6 <= 63`), so the emitter lays each core out twice: the first pass measures label positions with 24-bit branches, the second shrinks the branches that fit and patches them through `XFIX_BR6`. |
| x86-64 | shortest encodings | backward `rel8` (`EB`, `7x`), sign-extended `imm8` ALU forms (`83 /r ib`), `sub/add rsp, imm8`, and 4-byte (instead of 16-byte) loop/function alignment. Forward branches stay `rel32`; there is no relaxation pass. |
| RV64 | RVC (`C`) | `c.addi/addiw/li/mv/add/sub/and/or/xor`, shifts, `c.ld/sd/lw/sw` and their `sp` forms, `c.addi16sp`/`c.addi4spn`, `c.j`, `c.beqz`/`c.bnez`, `c.jr`/`c.jalr`. Only backward branches/jumps are compressed (their targets are known); forward ones stay 4-byte. `EF_RISCV_RVC` is set in the ELF. |
| wasm | LEB128 compaction | not implemented yet; the encoder already emits minimal LEB128 for constants and indices. |
| ARM64 | none | AArch64 has no 16-bit ISA (Thumb-2 is AArch32/M-profile). `--density` drops the 16-byte loop-header and function-entry alignment padding; that is the only size knob. |
| GPU / Verilog | not applicable | rejected with a diagnostic. |

Measure the effect with `make density-report` (`tools/density_report.py`), which
compiles a corpus with and without the flag and prints absolute and percentage
changes per target. On the current tree: Xtensa instruction bytes shrink by
about 22% on the QEMU kernel set, RV64 by about 12% across `tests/programs`
(small kernels up to 28%), x86-64 by about 3% (short branches plus alignment),
and ARM64 by about 2% (alignment padding only; it has no 16-bit ISA).

The Xtensa encoder's `.n` forms are checked byte-for-byte against
`xtensa-esp-elf-as` (`make test-xtensa-enc`, 89/89), and both the default and
`--density` images run under QEMU in `make test-xtensa-qemu` (18 programs × 2
modes). The RVC encoders are checked against `llvm-mc`
(`make test-rv64-enc`, 49/49), and the 24-kernel RV64 differential suite runs
in both modes.

## 13. Aggregate returns from foreign functions (known limitation)

CFabric returns a struct by value as a pointer to the callee's frame object in
`x0`. Both sides are CFabric-compiled then, so the convention is internally
consistent and works across translation units (including `--link`). Code built
by another compiler does not follow it: the platform C ABI returns small
composites in registers (`x0`/`x1`, or `v0`-`v3` for homogeneous float
aggregates on AAPCS64) and large ones through a caller-provided buffer whose
address is passed in `x8` (AAPCS64), as a hidden first argument (SysV x86-64)
or in `rcx` (Windows x64).

When a CFabric program declares such a function `extern` and calls it, the
caller neither passes that buffer nor interprets the register result correctly:

    /* lib.c, built with clang */
    typedef struct { int v[16]; } T;
    T make_t(void) { ... }

    /* main.c, built with cfabric */
    typedef struct { int v[16]; } T;
    T make_t(void);
    T t = make_t();      /* the caller treats x0 as a pointer to a struct */

The result is a crash or silently wrong fields, never a diagnostic. It was
found by preloading a clang-built library (`DYLD_INSERT_LIBRARIES`) and
declaring its function `extern`: the 64-byte case segfaulted in the callee,
which stored through a garbage indirect-result pointer because the caller never
set `x8`.

This affects only composites returned from code CFabric did not compile.
Scalar and pointer returns are fine, and calls between CFabric translation
units are fine. Struct *arguments* to foreign functions raise the same
question but are not covered by this note; only returns were reproduced.

Workaround: keep the aggregate-returning function on the CFabric side, or have
the foreign function return through an out-parameter (`void make_t(T *out);`),
which is an ordinary pointer argument and follows the platform ABI.

Fixing it properly means adopting the platform ABI for aggregate returns on
both sides of every call: frontend return lowering, SROA (which currently
promotes the result buffer to a flop slot), PnR, and each backend. It is
tracked as a design change, not a local patch.
