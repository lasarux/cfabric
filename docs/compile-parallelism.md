# Parallelising the Compiler Itself

`docs/parallelism.md` describes how CFabric **parallelises the programs it
compiles** (`--parallel`). This document is about the opposite: making the
compiler faster by using more than one core. The two are unrelated, and the
`--jobs` flag below has nothing to do with `--parallel`.

The [Metal compiler-pass experiment](metal-compiler-pass.md) measures a separate
path that runs integer constant folding on the GPU and feeds the results back
into CFabric's native compiler.

On Linux and macOS ARM64, hosted links also accept `--jobs N`. For example,
`./cfabric --jobs 8 -o app main.c parser.c codegen.c` compiles up to eight
translation units concurrently before invoking the system linker. The linker
receives objects in command-line order. Concurrent workers default to one
worker per object internally, and an explicit `CF_OBJECT_JOBS` setting can
override that. The [CPU and GPU build suite](gpu-build-benchmark.md) measures
both warm object throughput and hosted compile-and-link time.

Status: **parallel `--link` and parallel test/triage harnesses shipped**.
Per-core parallelism inside a single translation unit was evaluated and is
deliberately not implemented; §4 explains why.

---

## 1. Where single-file compile time goes

`CF_LINK_TRACE=1 ./cfabric --emit-only <file>` prints the pipeline stages;
`CF_OPT_TRACE=1` breaks the optimizer down per pass.

`examples/c/gameboy/gb_cli.c` (130 cores, 12.7k nodes, 61 KB of code), minimum of
15 runs on an M-class Mac:

| Stage | Time | Share |
| :--- | ---: | ---: |
| lex + preprocess | 0.71 ms | 13% |
| synth | 0.95 ms | 17% |
| **opt** | **2.26 ms** | **41%** |
| PnR | 0.63 ms | 12% |
| emit | 0.36 ms | 7% |

Inside `opt`:

| Pass | Time |
| :--- | ---: |
| `pass_const_and_sr` | 0.58 ms |
| `inline_into_core` | 0.52 ms |
| `pass_licm` | 0.23 ms |
| `pass_dce` | 0.20 ms |
| `pass_hoist_global_addrs` | 0.16 ms |
| `pass_dsp_fusion` | 0.14 ms |
| `pass_if_convert` | 0.21 ms |
| `pass_outline_cold_exits` + tail-accum | 0.12 ms |

Two things follow from this table. First, a few passes dominate, so algorithmic
work pays more than concurrency. Second, one `pthread_create`+`join` region costs
**~72 µs** on the same machine, while the published compile-latency benchmarks
are 210–460 µs: spawning threads to compile a small file is a regression, not a
speedup. Anything parallel must be gated on size.

## 2. What was made faster (single-threaded)

`pass_dce()` used to recompute the whole core once per fixed-point round: a
loop back-edge can carry a value from a later node to an earlier one, so one
backward sweep is not enough and the number of rounds was unbounded. It is now
an exact worklist over the same least fixed point:

* one forward pass clears flags and links every `FFLOP_WR` into a per-slot list;
* a stack starts from the side-effect roots;
* when a node becomes live its inputs are pushed, and when a `FFLOP_RD` makes a
  slot live every writer of that slot is pushed.

The liveness result — and therefore the netlist, machine code and Verilog — is
bit-identical (`make golden`), and opt time on `gb_cli.c` fell **2.56 ms →
2.26 ms** (~10% of total compile time on that file; `juggler_cli.c` improved
13%). Small benchmark files are unaffected.

## 3. Parallel `--link`

A multi-TU link is embarrassingly parallel, and Doom is the scale where it
matters: 82 TUs, ~123 ms of in-process compile.

### Design

* `cf_link_files()` compiles one TU at a time **into fixed slices** of the JIT
  slab and data arena (`CF_LINK_CODE_SLICE` = 512 KB, `CF_LINK_DATA_SLICE` =
  256 KB).
* Before the fabric is initialised, the CLI calls `cf_link_plan_set(tus, jobs)`.
  That makes `cf_fabric_init()` map the slab and the data arena `MAP_SHARED`
  and plan a slab large enough for one slice per TU. (`MAP_JIT` cannot be
  combined with `MAP_SHARED`; the shared slab therefore uses the existing
  `mprotect` W^X path and is switched to RX once, after the workers exit.)
* The parent forks `min(jobs, TUs, ceil(TUs/2))` workers. Worker *w* compiles TUs
  `w, w+W, w+2W, …`, emitting code at `w-index * CF_LINK_CODE_SLICE` and data at
  `index * CF_LINK_DATA_SLICE`. Because the mappings are shared and the base
  addresses are inherited, every absolute address baked into the code (slab
  base + core offset, arena base + data offset) is already valid in the parent.
* Each TU's published symbols, relocations, `main`/init offsets and string-copy
  extent are written to a per-TU slot in a `MAP_SHARED` result block.
* The parent waits for every worker, then **imports the slots in command-line
  order** and runs the ordinary `cf_link_finalize()`. Order-preserving import
  keeps duplicate-symbol precedence and init-core ordering identical to the
  sequential linker; cross-TU references that a worker could not resolve simply
  arrive as relocations, exactly as in a sequential link.
* Nothing is ever moved after emission, so there is no reloc-base rewriting.

### Fallbacks

The sequential path is not a special case bolted on for safety; it is the
reference implementation, and the parallel attempt is discarded on any surprise:

* a TU crosses its code or data slice (512 KB / 256 KB);
* a TU publishes more than 512 symbols or records more than 512 relocations;
* `fork`/`waitpid` fails or a worker exits non-zero;
* `--netlist` or `CF_LINK_NETLIST` is in use (their dump is sequential state);
* the slab would exceed 256 MB.

Workers redirect stdout/stderr to `/dev/null`; the parent recompiles the whole
link sequentially, which prints the real diagnostic (or succeeds, because the
failure was only a slice limit). `tests/test_link_parallel.py` pins an oversized
data slice, a 600-relocation TU, a genuinely broken TU, and serial/parallel
output equality.

### When it is enabled

* `--jobs N` (or `CF_LINK_JOBS=N`) forces a worker count; `--jobs 1` is the old
  path.
* Without a flag, parallel linking is chosen only for `link_count >= 8` and
  ≥ 512 KB of source. Forking a process whose compiler working set is ~10 MB
  costs ~0.5–1.5 ms per worker plus first-touch faults, so a small link is slower
  in parallel. `--jobs` on a tiny link is allowed (useful for testing) and may
  lose to the sequential path.

### Measured: real Doom

Upstream doomgeneric at today's HEAD, 82 TUs, `make doom-link` equivalent
(`tools/doom_link.py`, which applies the same two throwaway source fixes as
`doom_graph`), minimum of three runs, `compile=` from `--stats`:

| Workers | Link time | Speedup |
| :---: | ---: | ---: |
| 1 (sequential) | 157.7 ms | — |
| 2 | 104.2 ms | 1.51× |
| 4 (default) | 71.0 ms | **2.22×** |
| 8 | 66.8 ms | 2.36× |

Correctness was checked the only way that really counts: with the shareware
IWAD (`wads/doom1.wad`), `--frame 90 --port examples/c/doom/port_headless.c`
renders **the same PPM byte for byte** at `--jobs 1`, 4 and 8
(`sha256 3dae4b3928688fca2c2555c212d80097c66a6fb8`, port FNV `40bc03a5`), and the
no-IWAD startup log is identical after normalising its one ASLR-dependent
`zone memory: 0x...` line, with the same exit status. Generated code is
1,036,292 B sequential versus 1,044,912 B at 8 workers (+0.8%, from
address-materialisation instructions); the program is the same.

A synthetic 80-TU / 1.3 MB load gives the same shape (60.5 → 26.8 ms at 4
workers, 24.8 ms at 8). Absolute numbers move with machine load; the ratio is
what reproduces.

Two more things Doom taught the implementation:

* the code slice must be at least 512 KB (historical peak when `tables.c` emitted 378 KB of init code; scalar `INIT_VALUE` pre-initialization in `data_arena` now eliminates that init code) and the
  data slice 256 KB (`r_plane.c` declares 134 KB of globals). Smaller values
  turned the real Doom link into a fallback, so those are the constants now;
* the shimmed tree is what makes today's HEAD compile at all (bitfields in
  `i_video.h`, one quoted system include). `doom_link.py` and `doom_graph.py`
  now share that logic instead of only the graph tool applying it.

The generated code is *not* byte-identical to a sequential link: slice bases
change the immediates used to materialise data addresses, which can add or
remove an instruction. Behaviour, output and the differential suites are
identical, and `--jobs 1` is bit-identical to the pre-change linker.

## 4. Why per-core parallelism inside one TU is not implemented

The obvious next step — run `cf_opt_netlist()`'s three per-core rounds in
parallel, then PnR — does not fit the current data structure:

* Every optimizer pass that rewrites a core **appends the new netlist to the end
  of the global flat node array** and moves the core's `start_node`/`end_node`
  range (`inline_into_core`, `pass_if_convert`, `pass_recognize_bit_idioms`,
  `pass_expand_const_div`, `pass_outline_cold_exits`, …). Two threads doing that
  race on `g_cf.node_count` and on wire ids, which are absolute node indices.
* `pass_dce`, `pass_const_and_sr` and `pass_dsp_fusion` *could* run per core
  today (their scratch is indexed by node/label id and the ranges are disjoint),
  but they are interleaved with the allocating passes, and they are only ~40% of
  `opt` on the largest file. Parallelising just those, behind a node-count gate,
  buys roughly 10% of a multi-millisecond compile and zero on the 0.2–0.5 ms
  files that dominate the benchmark table.
* Making the per-core arenas private and relocating wire ids afterwards would
  change node numbering on every compile and still leave emit (per-core but
  writing one shared buffer with final addresses) sequential.

The honest cost/benefit is negative at current sizes. If the optimizer ever
needs it, the prerequisite is a per-core netlist arena with an id-relocation
step, not a thread pool.

## 5. Harness parallelism

These do not change compiler output at all:

* `make test-par` / `python3 tools/run_suites.py --jobs N` runs the independent
  suites concurrently. Every suite already used its own temp directory. The
  differential suite itself (`tests/run_tests.py --jobs N`, default
  `min(8, CPUs)`) parallelises the per-program clang oracle + two runs, which
  took the ARM64+x86-64 matrix from **12.4 s to 2.4 s** on a 10-core host.
* `tools/doom_triage.py --jobs N` compiles Doom's TUs concurrently (it used to
  share one `tu.c`, so each TU now gets its own file).
* **Benchmark timing stays serial by default.** `bench/benchmark_vs_clang.py`,
  `compile_matrix.py` and `examples_matrix.py` measure wall-clock or in-process
  compile latency; running benchmarks concurrently contaminates the numbers.
  Parallelising their wall clock would make the published tables meaningless.

## 6. Reproducing

```sh
make
CF_LINK_TRACE=1 ./cfabric --emit-only examples/c/gameboy/gb_cli.c
CF_OPT_TRACE=1  ./cfabric --emit-only examples/c/gameboy/gb_cli.c
python3 bench/compile_stages.py examples/c/gameboy/gb_cli.c --reps 20
make golden            # freeze netlist/stats/Verilog/wasm for the corpus
make golden-check      # after a change: must print "identical"
python3 tests/test_link_parallel.py
make test-par
```

The baseline is `.golden.txt` at the repository root, outside `build/` because
`make check` wipes that directory. `--disasm` is deliberately not part of the golden set: emitted bytes embed the
randomised JIT slab address, so the hex differs between two runs of the same
binary. Netlist, `--stats` (with the timing field normalised), Verilog and wasm
are position-independent.
