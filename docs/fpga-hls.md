# CFabric FPGA High-Level Synthesis (`--verilog`)

CFabric lowers its flat 16-byte Circuit Netlist IR directly into Verilator- and synthesis-clean Verilog-2001 2-process FSMD modules via [`src/fpga/verilog.c`](../src/fpga/verilog.c).

## First-Class & Tier-1 Frontends

- **First-class Verilog frontends**: **C99**, **Fab**, **Vala**, **V**, and **Lisp**. C, Fab and Lisp share the C frontend (`c_lexer.c` / `c_synth.c`) — Lisp compiles its source to `cfrt_lisp_vm` words at compile time and emits C — while Vala and V lower directly to `cf_ir_append()` and populate parameter/return types and narrow integer ops.
- **Rust** (`.rs`, including `--lang=microrust`) lowers checked types and hardware attributes directly into the netlist. The Rust frontend records port widths, signedness, and pipeline settings on each core and expands fixed-point helpers into IR operations.
- **Tier-1 FPGA Micro-Languages** (`src/micro/`): **MicroZig** (`.zig`), **MicroMATLAB** (`.m`), and **MicroPython** (`.py`) preserve explicit `i8`–`u64` widths and translate hardware attributes into `#pragma cf hls` directives.

## HLS Pragmas & Frontend Attributes

| Intent | C / Fab | Rust | MicroPython | MicroZig / MicroMATLAB |
| :--- | :--- | :--- | :--- | :--- |
| Mark top-level HW kernel | `#pragma cf hls kernel` | `#[hw]` / `#[kernel]` | `@hw` / `@kernel` | `// @hls kernel` / `% @hls kernel` |
| Pipeline initiation interval | `#pragma cf hls pipeline 1` | `#[pipeline(1)]` | `@pipeline(1)` | `// @hls pipeline 1` / `% @hls pipeline 1` |
| Spatial loop unroll (`--verilog`) | `#pragma cf hls unroll 4` | `#[unroll(4)]` | `@unroll(4)` | `// @hls unroll 4` / `% @hls unroll 4` |

## Bitwidths, Fixed-Point & Division

- **Exact-width RTL inference**: Module ports (`argN`, `result`), flip-flops (`ff_N`), and SSA wires (`wN`) are sized to `1`–`64` bits from `IPCore` parameter/return types, `node_bits[]`, narrowing ops (`OP_SXTB`..`OP_UXTW`), and `OP_CMP` / `OP_BR_CMP_IMM` loop-bound propagation (preventing 8-bit counter wraparound on C `int` loops while preserving explicit `int8_t`/`int16_t` widths).
- **`II=1` streaming handoff**: Combining `--verilog-stream` (`#pragma cf hls stream` / `#[stream]`) with `#pragma cf hls pipeline II=1` / `#[pipeline(1)]` asserts `in_ready` in `ST_DONE && out_ready` and transitions directly from `ST_DONE` to `ST_BB1` on `out_ready && in_valid`, eliminating the idle bubble between back-to-back packets.
- **Opt-in fixed-point helpers** (available in Tier-1 micro-languages when referenced):
  - `cf_q8_8_mul(int16_t a, int16_t b)` -> `int16_t` (`(int32_t)a * b >> 8`)
  - `cf_q16_16_mul(int32_t a, int32_t b)` -> `int32_t` (`(int64_t)a * b >> 16`)
  - `cf_q15_sat_add(int16_t a, int16_t b)` -> `int16_t` (saturating clamp to `[-32768, 32767]`)
- **Multi-cycle restoring divider (`ST_DIV`)**: `OP_SDIV`, `OP_UDIV`, `OP_SMOD`, and `OP_UMOD` share a sequential shift-subtract FSM state by default (shrinking `control_gcd` from 5808 to 672 LUTs on iCE40UP5K). Pass `--verilog-comb-div` to keep single-cycle combinational `/` and `%`.
- **Analytical HLS schedule evaluation (`--timing`)**: `cf_timing_core_crit()` evaluates critical-path latency, estimated `Fmax` (MHz), and total work; when `--timing` is active and a narrow (`<= 16`-bit) core clears 100 MHz, combinational division is selected automatically, and `// CFabric HLS schedule: states=... crit=... fmax=...MHz work=... div=...` is emitted in the module header.
- **Synthesis guards**: Simulation-only `$display("PRINTF=...")` statements are wrapped in `` `ifndef SYNTHESIS `` / `// synthesis translate_off` / `translate_on`.

## Verification

```sh
python3 tests/backends/fpga/test_fpga_hls.py           # 12/12 C + 5/5 Micro + 1/1 Mimas V2 in Verilator/Yosys
python3 tests/frontends/micro/test_micro_conformance.py --sim  # 55/55 native + Verilator conformance
python3 tests/backends/fpga/test_fpga_synth.py         # Yosys synth_ice40 + nextpnr-ice40 --up5k
python3 tests/backends/fpga/test_fifo.py               # channel: ports, generated top, synthesis, edges
```

## Module interface

A module with external memory publishes five ports: `mem_addr`, `mem_wdata`,
`mem_we`, `mem_size` and `mem_rdata`. `mem_size` (0 = 8, 1 = 16, 2 = 32, 3 = 64
bits) is what lets a byte-addressed memory model write exactly the addressed
bytes; without it a u32 store and a u64 store are indistinguishable, which is why
the generated testbench used to alias sub-word data. A hand-written top that
instantiates a module with memory must connect it.

The generated testbench drives an eight-byte little-endian window at `mem_addr`
for reads and preloads the data arena byte by byte. It also prints one
`PRINTF=` line per `printf` argument (it used to print the first only), which is
what makes a multi-value kernel checkable in simulation.

## Store-to-load forwarding in a basic block

`slot = v; ...; slot` inside one basic block must yield `v`. The native emitters
execute the two in order and get this for free, but the Verilog emitter lowers
`OP_FFLOP_WR` to `next_ff_N` (applied at the clock edge) and `OP_FFLOP_RD` to the
current `ff_N`, so a read in the same state used to observe the *previous*
value. An inlined call produces exactly this shape: the caller writes an argument
into the callee's parameter slot and the body reads it immediately.

`verilog.c` now emits such a read as the value being written earlier in the same
state; a slot only lives in a Flip-Flop when its address is not taken, so no
aliasing store can intervene. The rule is deliberately local to this backend:
forwarding in `opt.c` fixed the same programs but grew a >64 KiB computed-goto
method past the JVM splitter's budget. The three shapes this used to break are
`slot_forward_helper_loops`, `slot_forward_ring` and `slot_forward_chained_crc`
in [`test_fpga_hls.py`](../tests/backends/fpga/test_fpga_hls.py).
