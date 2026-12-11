# CFabric — Milestone 2: Intermediate Representation and Semantic Consistency

## 1. Architectural Decision: Separate Typed Semantic IR vs. Formalized Netlist IR
- **Decision**: **Do not introduce a separate heavyweight typed semantic IR layer** before hardware/native lowering.
- **Rationale**: CFabric's 16-byte `Node` Circuit Netlist IR (`src/ir/cfabric_ir.h`) already encodes type width/kind (`FLAG_FLOAT`, `FLAG_F32`, `FLAG_BOOL`, `FLAG_NONNEG`), signedness (`OP_SDIV`/`OP_UDIV`, `OP_SMOD`/`OP_UMOD`, `OP_ASR`/`OP_LSR`, `OP_SXTB`/`OP_UXTB`/etc., `CC_LT`/`CC_LO`), and memory access width/signedness (`MEM_AUX`). Adding a second IR layer would duplicate `Node` tables and break the compact C99 zero-dependency architecture. Instead, we formalized `Node` invariants with `cf_ir_validate("pre-opt")` (`src/ir/netlist_dump.c`, called in `src/ir/opt.c`).

## 2. Semantic Rules Across the Netlist IR
1. **Integer Types & Signedness**: Signedness is carried by operations (`OP_SDIV`/`OP_SMOD`/`OP_ASR` vs `OP_UDIV`/`OP_UMOD`/`OP_LSR`, `OP_SXT*` vs `OP_UXT*`, signed `CC_LT..CC_GE` vs unsigned `CC_LO..CC_HS`).
2. **Floating-Point Types**: `FLAG_FLOAT` marks FP wires (`FLAG_F32` for 32-bit `float`, otherwise 64-bit `double`). `long double` is not an FP wire: `TY_F128` is a 16-byte memory object whose value is its address. It is IEEE binary128 on ARM64 SysV and x87 80-bit on x86-64 SysV, where `OP_X87` (`aux` = `X87Op`) carries extended-precision arithmetic, comparisons and conversions.
3. **Constants & Arithmetic**: `OP_CONST` indexes `g_cf.consts[imm]` (`0 <= imm < g_cf.const_count`).
4. **Comparisons & Booleans**: `OP_CMP` produces `0`/`1` (`FLAG_BOOL` when boolean).
5. **Variables & Control Flow**: `Core` (`src/ir/cfabric_ir.h`) owns locals/params; `OP_LABEL`, `OP_JMP`, `OP_BRZ`, `OP_BRNZ`, `OP_BR_CMP*` encode CFG edges.
6. **Arrays & Memory Accesses**: `OP_MEM_LD` / `OP_MEM_ST` encode base (`in0`), optional index (`in1`), offset (`imm`), and width/signedness (`aux & 0x0F`).
7. **Functions & Parameters**: `OP_CORE_CALL` / `OP_CORE_TAIL` index `g_cf.cores[imm]`; `OP_EXTERN_CALL` indexes `g_cf.externs[imm]`.
8. **Integer checks.** Ordinary C's `--overflow-checks` introduces guards
   before division and shifting and checks signed arithmetic and signed
   destination ranges before those values are used. A signed left shift
   checks its full count and compares the left operand against
   `MAX >> count` as unsigned. This also catches negative left operands.
   The frontend checks integer-to-signed conversions separately from the
   wire coercions used to normalize loads. Unsigned arithmetic and
   integer-to-unsigned conversions keep their modulo behavior. In integer
   constant expressions, the frontend diagnoses invalid evaluated
   operations. Runtime checks lower to `OP_BREAKPOINT`
   (`int3`, `brk`, `ebreak`, or wasm `unreachable`). Hosted native traps
   report the reason, function, and source line. The C synthesizer emits
   checks while it knows operand types because the netlist arithmetic
   opcodes carry no signedness.

## 3. IR Validation & Diagnostics
- `cf_ir_validate(const char *stage)` (`src/ir/netlist_dump.c`, declared in `src/ir/cfabric_ir.h`) runs at the entry of `cf_opt_netlist()` (`src/ir/opt.c`) and emits `[cfabric IR error]` diagnostics if `node_count`, `core_count`, `OP_CONST`, `OP_CORE_CALL`/`OP_CORE_TAIL`, or `OP_EXTERN_CALL` indices are out of bounds.

## 4. Tests
- Added `tests/test_ir_invariants.py` covering signed vs unsigned div/mod, signed vs unsigned right shift, floating-point arithmetic/comparison, and unsigned wraparound.

## 5. Compiler-Internal Lifecycle State Machines
- **Translation-unit lifecycle (`CFUnitState` on `CFState.unit_state`)**: `CF_UNIT_RESET` -> `CF_UNIT_LEXED` -> `CF_UNIT_SYNTHESIZED` -> `CF_UNIT_GC_PREPARED` -> `CF_UNIT_OPTIMIZED` -> `CF_UNIT_ALLOCATED` -> `CF_UNIT_EMITTED`, updated via `cf_unit_transition()` across `builder.c`, `c_lexer.c`, `c_synth.c`, `function_gc.c`, `opt.c`, `pnr.c`, `codegen.c`, and `verilog.c`.
- **Per-core lifecycle (`CFCoreState` on `IPCore.state`)**: `CF_CORE_DECLARED` -> `CF_CORE_SYNTHESIZED` -> `CF_CORE_LOCAL_CLEAN` (converged under `pass_const_and_sr`, re-dirtied via `cf_core_mark_dirty()`) -> `CF_CORE_OPTIMIZED` -> `CF_CORE_ALLOCATED` -> `CF_CORE_EMITTED`, with dead/unreachable cores marked `CF_CORE_PRUNED` and skipped in `opt.c`, `pnr.c`, and `verilog.c`.
