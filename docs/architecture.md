# CFabric Architecture Specification

## 1. Pipeline Overview

CFabric models C99 compilation as a 6-stage FPGA High-Level Synthesis (HLS) toolchain running in linear passes over static `.bss` tables (**zero `malloc`** in the compiler):

```mermaid
flowchart LR
    Src["C99 Source (1 MB)"] --> Lex["1. Preprocessor & Lexer (c_lexer.c)"]
    Lex --> Synth["2. C99 Type & HLS Synthesizer (c_synth.c)"]
    Synth --> Opt["3. Logic Optimizer (opt.c)"]
    Opt --> PnR["4. Dual-Bank PnR (pnr.c)"]
    PnR --> Arm["5a. ARM64 Bitstream (bitstream_arm64.c)"]
    PnR --> X64["5b. x86-64 Bitstream (bitstream_x64.c)"]
    PnR --> Rv["5c. RV64 Bitstream (bitstream_rv64.c)"]
    PnR --> Vlg["5d. Verilog-2001 HLS (verilog.c)"]
    Arm --> Run["6. MAP_JIT / mprotect / Bare-Metal"]
    X64 --> Run
    Rv --> Run
```

## 2. Module Inventory

| File | Responsibility |
| :--- | :--- |
| `src/cfabric_ir.h` | Packed 16-byte `Node` IR, `Token`, `CType`, `IPCore`, and static `CFState g_cf` capacities. |
| `src/runtime.c` | W^X executable slab (`MAP_JIT` on macOS ARM64; `mprotect` on Linux ARM64, x86-64 & RV64), 16 MB data arena, monotonic timer, `longjmp` error trapping, and `dlsym` + `cf_add_symbol()` resolver. |
| `src/c_lexer.c` | Zero-`malloc` preprocessor (`#define`, `#ifdef`, `#include "local.h"`, virtualized std headers) and C99 tokenizer (`tokens[131072]`). |
| `src/c_synth.c` | Two-pass C99 frontend: `struct` layout/alignment, `typedef`/`enum` tables, mini `addr_taken` escape analysis, SSA Flip-Flop tracking, branchless `OP_MUX` synthesis, pointer scaling, and O(1) tail-call optimization. |
| `src/opt.c` | 3-pass optimizer: copy bypass, constant folding, unsigned pow2 & odd-multiplier (`*3/*5/*9`) strength reduction, immediate ALU, fused compare-branch/MUX, memory base+offset folding, int+FP DSP slice fusion, and backwards DCE. |
| `src/pnr.c` | ISA-parameterized Dual-Bank Linear-Scan allocator: pins integer & FP Flip-Flops with swap safety, coalesces single-use ALU destinations into Flip-Flops, and spills cross-call wires. |
| `src/bitstream_arm64.c` | Direct 32-bit AArch64 encoder with native `d8..d31`/`s8..s31` FP ops, exact-width loads/stores, `madd`/`fmadd`/`csel`/`fcsel`, and Darwin stack-varargs / Linux AAPCS64 FFI. |
| `src/bitstream_x64.c` | Direct SysV AMD64 encoder with `rbx, r12..r15` int Flip-Flops, leaf-core `xmm4..xmm11` FP Flip-Flops, `movapd` full-reg FP moves, `lea` shifted-adds, `cmovcc` MUX, conflict-free call staging, and `al = #xmm` varargs. |
| `src/bitstream_rv64.c` | Direct RV64IMAFD (LP64D) encoder: R/I/S/B/U/J/R4 formats, `s1`/`s2..s11` + `fs0`/`fs2..fs11` Flip-Flops, `auipc`-relative literal & FP pools, SWAR `popcnt`/`ctz` (or single `cpop`/`ctz` under `--zbb`), and a fixed 3-region bare-metal memory map. |
| `src/bm_arm64.c` | Bare-metal ARM64 EL1 boot header (`"ARM\x64"`, EL1 FP/SIMD enable, PL011 UART0, PSCI shutdown). |
| `src/bm_x64.c` | Bare-metal x86-64 Multiboot1 ELF32 container with 32-bit → 64-bit Long Mode trampoline (1 GB 2 MB identity page tables, SSE enable, COM1 `0x3F8` serial, QEMU ACPI poweroff). |
| `src/bm_rv64.c` | Bare-metal RV64 ELF64 (`EM_RISCV`, `EF_RISCV_FLOAT_ABI_DOUBLE`) writer with a 128-byte M-mode stub: parks secondary harts, sets `mstatus.FS`, `sp = 0x81000000`, zero-fills the data arena, runs the global initializer + `kmain`, then writes the SiFive Test Finisher. |
| `src/verilog.c` | ISA-independent 2-process FSMD Verilog-2001 HLS RTL emitter (`always @(*)` + `always @(posedge clk)`). |
| `src/api.c` & `include/cfabric.h` | Embeddable C-ABI library interface (`libcfabric.dylib` / `.so`). |
| `src/main.c` | CLI driver, netlist/disasm dumper, and nanosecond telemetry. |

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

Each table is a static array in `g_cf` / `IPCore` — this is the "zero malloc" design — so
each one is also a hard ceiling on the C a translation unit may contain. The
per-function limits are consumed **cumulatively over the whole function**, not by peak
nesting: every scalar local gets its own Flip-Flop slot for the function's lifetime,
because PnR assigns physical registers per slot after all functions are synthesised.

| Limit | Value | Notes |
| :--- | ---: | :--- |
| Preprocessed source | 1 MB | per translation unit |
| Tokens | 131,072 | per translation unit |
| Netlist nodes | 65,534 | per translation unit; wire indices are `uint16_t`, so this is not a tunable constant (see below) |
| **Scalar variables per function** | **512** | cumulative across all blocks of the function, including one per `case` body that declares locals |
| Cases per `switch` | 512 | exceeding it is diagnosed, never truncated |
| Functions | 1,024 | per translation unit |
| Globals / externs / typedefs | 1,024 each | per translation unit |
| Structs | 256 | per translation unit |
| Fields per struct | 64 | |
| Enum constants | 2,048 | per translation unit |
| Function-pointer signatures | 128 | per translation unit; `fn_sig` is a `uint8_t`, so 254 is the ceiling |
| **Arguments per call** | **64** | arm64/x86-64: args past the 8th (integer) live in the caller's outgoing stack area, sized per function. The old limit was 16, and the x86-64 emitter silently dropped arguments past 16 and crashed past 10 (fixed). wasm: capped by the host import arity (diagnosed cleanly). |
| Parameters per function | 16 | a declared parameter list beyond 16 is rejected with a diagnostic (C99's minimum is 127) |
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
`c_lexer.c`. Unknown names are ignored. Quoted includes look beside the including
file first, then in the translation unit directory, the working directory, and
the `-I` directories.

Declared today:

* **ISO C**: `stdint.h`, `stddef.h`, `stdbool.h`, `limits.h`, `inttypes.h` (the
  `INT*_`/`UINT*_` limits, including `INT64_MIN`), `math.h`, `stdio.h` (including
  `fputs`, `vprintf` and the `vsnprintf` family), `stdlib.h` (including the
  `strto*` family), `string.h` (including `memchr`, `strcspn`, `strspn`,
  `strpbrk`), `ctype.h`, `time.h`, `errno.h`.
* **Hosted/POSIX**: `unistd.h`, `fcntl.h`, `sys/stat.h`, `sys/mman.h`, `dlfcn.h`,
  `pthread.h`, `setjmp.h`, and on Darwin `mach/mach_time.h` and
  `libkern/OSCacheControl.h`. `setjmp`/`longjmp` lower to the host's, which works
  because emitted frames are ordinary ABI frames and every live value is spilled
  to the frame (`tests/test_hosted.py` throws through nested frames).

Two rules keep this honest, both learned the hard way:

1. **Platform values are taken from the compiler's own build-time platform**, not
   from the target ISA, and they are *measured* rather than remembered -- the
   ABI-sensitive ones are `sizeof(jmp_buf)` = 192, `sizeof(pthread_mutex_t)` =
   64 with `PTHREAD_MUTEX_INITIALIZER` starting `0x32AAABA7`, and
   `sizeof(struct stat)` = 144 with `st_size` at byte 96. A wrong struct layout
   or mutex signature does not fail to compile; it reads the wrong bytes.
   `tests/test_hosted.py` runs `stat`, `mmap`, a pthread mutex and
   `setjmp`/`longjmp` against clang to keep them honest, and
   `tests/test_ffi_surface.py` resolves the address of every declared function.
2. **`pp_emit_str()` writes raw text into the preprocessed stream**, so a
   directive belongs in `define_macro()`, never in the emitted string -- a `#`
   there reaches the tokenizer. (Relatedly, a `#ifdef` inside a parenthesised
   multi-line call is swallowed by the line-joining rule.)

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
programs in the suite at the time (it now has 27), checked twice, plus ten
repeated runs of one program.  With the
struct-ternary fix in section 11 the last five stopped crashing; an earlier
reading of 20/25 was taken on an intermediate build whose instability is
described there.

`CF_JIT_TRACE=1` reports the slab strategy and each pipeline phase the run
reaches, which is how the earlier failures were localised (to `preprocess_text`,
and then to the frame bug in section 10).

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
