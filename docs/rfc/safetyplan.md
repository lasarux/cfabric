# RFC · Optional safety verification for CFabric

**RFC ID** CF-RFC-SAFETY · **Status** Draft

Add a shared, Rust-style verifier between participating frontends and the
CFabric netlist. It checks which values are initialized, who owns them, which
references can access them, and how ownership and access rights survive
thread transfer and coroutine suspension. Lowering uses the verified facts
to emit cleanup and required runtime checks. A proven access can become an
ordinary load or store. The existing atomics remain explicit operations
through optimization and emission.

```mermaid
flowchart LR
    F[Checked frontend] --> IR[Typed control-flow IR]
    IR --> V[Verify]
    V --> L[Lower checks, drops, and atomics]
    L --> N[Netlist]
    U[Existing frontend path] --> N
    N --> O[Optimize and emit]
```

Each `SAF-nnn` identifies one work item. Use that ID in issues, reviews, and
tests. Keep it stable if the title or delivery order changes.

## Delivery status

| Area | Delivered in the current subset | Remaining work |
| --- | --- | --- |
| Checked C and typed IR | Opt-in CLI, a typed control-flow graph, definite initialization, whole-local moves, and conditional heap cleanup on normal returns. Checked C exposes slice allocation, resize, move, release, and bounds-checked entry borrows on hosted ARM64. | Qualify more exits and backends. Verify the shared bounded-memory RTL fixture and its request protocol. [SAF-001](#saf-001), [SAF-004–006](#saf-004), [SAF-008](#saf-008), [SAF-012](#saf-012), [SAF-018](#saf-018), [SAF-022](#saf-022). |
| Borrows and calls | Checked C and Vala array views use last-use analysis across branches and loops. Typed IR tracks ownership of disjoint struct fields and strong handles to immutable heap cells. Vala tracks borrowed lookups and invalidation through local `GLib.HashTable` aliases. | Add nested projections, reborrows, destructors, and checked foreign reference-counted objects. Extend cleanup and ownership rules to exceptional exits and suspension. [SAF-009–011](#saf-009), [SAF-019–020](#saf-019), [SAF-024](#saf-024), [SAF-026](#saf-026). |
| TForth ownership and views | Both compilation paths verify owner transfers and local exclusive loans. A control-flow analysis checks shared slice last use before writes and tracks possible origins at `THEN`. Shared reborrows suspend their mutable parents, and checked splitting produces disjoint mutable views. Hosted AOT and JIT cases compare read-only C slice entries with optimization on and off. | Infer changing origins on loop back-edges, extend last-use checks to other operations, and add nested exclusive reborrows and checked foreign handles. [SAF-009–012](#saf-009), [SAF-015](#saf-015). |
| Nullability and provenance | C and Vala can eliminate some redundant null checks, and checked slices emit bounds guards. | Qualify checked nullable access end to end and track allocation identity, extent, alignment, and permissions for any admitted raw-pointer conversion. [SAF-007](#saf-007), [SAF-017](#saf-017), [SAF-023](#saf-023). |
| Integer safety | The ordinary C path checks signed arithmetic and left shifts, division faults, full-width shift counts, and integer conversions to signed destinations. Unsupported frontend combinations are rejected. | Qualify the remaining targets and cover floating-point conversions and unchecked length and offset arithmetic. [SAF-025](#saf-025). |
| Thread safety | Hosted ARM64 checked C transfers owned slices and keeps shared slice loans live until join. C validates atomic alignment and orderings for covered targets. TForth transfers an owned slice through generated C on hosted ARM64. Vala can join a checked GLib worker that exclusively accesses a local owned integer array. | Add shared TForth and Vala worker loans and broaden payloads. Add scoped borrowed captures and synchronized mutation. [SAF-013](#saf-013), [SAF-014](#saf-014). |
| Coroutines | Checked Vala verifies owned integer arrays and dead views across GIO idle and direct async calls, including a caught error. | Verify suspended frames, resume and cleanup edges, and callback lifetimes. Add a hosted stackless subset for TForth and checked C. [SAF-026](#saf-026). |
| No undefined behavior | Checked paths verify selected operations and emit runtime guards where required by their subset. | Combine the guarantees by mode and target and qualify them through lowering and optimization. [SAF-003](#saf-003), [SAF-012](#saf-012), [SAF-015](#saf-015), [SAF-027](#saf-027). |

## Current compiler

The shared checked IR verifies definite initialization and explicit
whole-local moves for booleans and signed 64-bit integers. The checked C
adapter emits copies for scalar assignments and lowers local C borrows.
The IR also tracks loans of heap storage and uses trusted lowering hooks
for heap allocation and cleanup. Vala checks an opt-in array-view subset
before its ordinary lowering.
[Checked IR](../../src/ir/checked.h) ·
[Checked C adapter](../../src/frontend/c/c_checked.c)

Vala lowers typed source directly to the netlist. It already emits retain,
copy, release, and scope cleanup. Its `(owned)` transfer leaves `null` in the
source. The parser retains `?` on reference types. Existing Vala
compilation can lower a nullable dereference to a plain load. The GObject
profile runs cleanup on error propagation and exchanges errors with native
functions through `GError **`. Checked ownership needs to account for those
exceptional exits. Vala's `requires` and
`ensures` clauses currently lower to runtime checks, with warnings for
provable violations. A successful precondition can justify a fact along
the success edge. A failed postcondition warns and still returns its
value, so a caller needs a separate proof before relying on that clause.
[Vala type parsing](../../src/frontend/vala/parser.c) ·
[Vala expressions](../../src/frontend/vala/expr.c) ·
[Vala method contracts](../vala.md#method-contracts) ·
[Vala error handling](../vala.md#errors) ·
[Vala compatibility roadmap](../../src/frontend/vala/ROADMAP.md)

TForth checks stack types, owner transfers, and local shared and exclusive
loans in its frontend before generated C or direct lowering. Both paths use
the same TForth checks. The frontend shares the backward liveness solver
with checked IR. Its transfers account for copies and moves on two stacks,
including parallel assignments on loop back-edges. A write through an
owner is allowed when all shared slice views have reached their last use.
Owner release and transfer still require the views to be discarded.
Private words can return one owner or one shared slice tied to an input
with `slice@name`. Each return checks the declared input origin, and callers
propagate that origin from the argument to the result.

Both native paths guard read-only slice descriptors and dynamic indexed
accesses and subslices. Generated C also guards byte and string descriptors
and checks for overlap involving owned arguments. C callers still establish
the real allocation extent, initialization, lifetime, and aliases beyond
the supplied descriptors. Raw imports require the host opt-in and an
unsafe word. TForth retains its own ownership transfers while the shared
checked IR has different call, cleanup, and result rules.
[TForth ownership](../tforth/ownership.md) · [TForth C ABI](../tforth/interop.md) ·
[TForth roadmap](../../src/frontend/tforth/ROADMAP.md#13-verify-ownership-and-borrowing-on-the-same-graph)


Fab and the legacy micro-frontends translate to C. Fab emits `restrict` for
pointer types, and the C parser currently consumes that qualifier without
recording it at that point. C records GNU `nonnull` and `returns_nonnull` on
direct function declarations. The shared optimizer uses those contracts
and dominating tests of stable pointer parameters to fold comparisons
against zero. A frontend using the verifier needs to preserve source-level
ownership, lifetime, and nullability before translation or through an
explicit interface to lowering.
[Fab lowering](../../src/frontend/fab/fab_synth.c) ·
[Micro frontend pipeline](../../src/micro/micro_common.c) ·
[C declaration parser](../../src/frontend/c/c_decl.c) ·
[Null-check optimization](../../src/ir/opt.c)

MicroRust currently translates a numeric and HLS subset to C. Rust source
ownership needs a frontend that preserves Rust types, places, and lifetime
information through checked IR construction ([SAF-021](#saf-021)).
[Frontend support matrix](../M10_RELEASE_READINESS.md#2-supported-language-matrix)

The netlist uses 16-byte nodes and 16-bit wire indices. It carries atomic
loads, stores, read-modify-write operations, compare-exchange, fences, and
thread-local address resolution. ARM64 and Metal support different subsets
of these operations.
[Netlist definitions](../../src/ir/cfabric_ir.h) ·
[Atomic and TLS support](#current-atomic-and-tls-support)

Verilog lowers branches and memory operations into separate FSM states. Its
memory ports have a write enable but no read-request signal. A branch can
skip the state that samples read data. Suppressing a transaction at an
attached device requires a protocol that indicates when a read is issued.
The emitter currently warns about some unsupported opcodes and continues.
[Verilog emitter](../../src/fpga/verilog.c)

## Adoption and build cost

<a name="saf-001"></a>
### SAF-001 · Make checked compilation opt-in

Select checked semantics explicitly through the frontend or its compilation
mode. For an existing frontend such as Vala, keep the current mode available.
A future language that specifies checked semantics can select the verifier as
part of its language mode. Once selected, verification is required at every
optimization level and through each supported CLI, library, and object-output
entry point. An unsupported operation in checked code is a compilation error.

Keep the existing compilation path free of verifier graph construction,
analysis passes, and per-node or per-wire safety metadata. Make it possible to
exclude the verifier from compiler builds that contain no checked frontend.
Use the existing frontend build configuration to include the verifier once
a checked frontend is enabled. If a binary built without the verifier receives
a checked-mode request, report that the mode is unavailable.
[Frontend configuration](../../src/frontend/config.h) ·
[Frontend dispatch](../../src/frontend/frontend.c)

#### Checked C source entry point

`--checked` feeds the existing C lexer and preprocessor into the typed
graph builder before code generation. It supports function definitions
with `_Bool` and signed `long long` parameters, locals, and results.
The subset admits scoped blocks, declarations, assignments, `if` / `else`
and `while` on a boolean place, and returns. Copies require matching
types. Signed decimal literals within the signed 64-bit range can use
`L` or `LL` suffixes. The adapter reports unsupported source and
uninitialized reads using the C lexer's source line mapping.

On hosted ARM64, a declaration such as `const long long *p = &x;`
borrows a local. A second shared binding can copy that reference, and
`*p` reads the borrowed value.
Without `const` on the pointee, the loan is exclusive and `*p = value`
writes through it. The verifier rejects copying an exclusive reference
and accessing its referent directly while the loan is active.
The verifier uses the last use of the reference and its copies on each
control-flow path. A possible future use after a join or on a later
loop iteration keeps a loan active. The adapter also emits explicit
ends at block exits and after evaluating return expressions. Borrow
bindings have an initializer and cannot be reassigned.

The hosted ARM64 checked C extension also exposes `__checked_slice`
owners and the shared `__checked_view` and exclusive `__checked_mut_view`
types. Owners are declared in the function's outer block. Test
`__checked_alloc_slice(owner, length)` and
`__checked_resize_slice(owner, length)` as conditions of an `if`.
A successful allocation creates an owner and a failed resize leaves the
old buffer usable. Declare a view with `&owner` and use `view[index]`
for a bounded access. Use `const long long *entry = &owner[index]` to
borrow a single entry after checking its bounds. Entry loans protect
the whole owner against writes through another loan, moves, and release.
Finish using the borrow before resizing or calling
`__checked_release_slice(owner)`. A declaration initialized with
`__checked_move_slice(owner)` transfers ownership to a new slot.
Remaining owners are dropped automatically on return.

The checked CLI entry points in this slice are native `--emit-only`,
hosted ARM64 `-c`, and `--verilog`. Use `-O0` to disable optimization
while still requiring verification. Build with `CHECKED_C=0` to omit
the checked C adapter and verifier from the compiler.

```sh
./cfabric --checked -O0 --emit-only --netlist join.c
./cfabric --checked -c -o join.o join.c
./cfabric --checked --verilog -o join.v join.c
```

`make test-checked` covers both omitted-assignment cases, nested scopes,
and invalid syntax. On ARM64 it links and runs the emitted object. The
Verilog test simulates both branch values with nonzero bits above the input
boolean byte.
[Checked C adapter](../../src/frontend/c/c_checked.c) ·
[Source acceptance tests](../../tests/test_checked_ir.py)

<a name="saf-002"></a>
### SAF-002 · Establish and enforce performance baselines

Before enabling the first frontend, record total compilation time, compiler
binary size, and peak memory for the existing C and Vala paths. Extend
`--stats` to time verification separately when it runs. Compare compiler
builds with the verifier excluded, included with checked mode off, and
included with checked mode on. Measure checked builds on small functions,
branch-heavy functions, large functions, and borrow-heavy loops. Record
verifier time, peak scratch memory, scratch allocation count, emitted code
size, guard count, and drop-flag count.

Record before-and-after results for each SAF work item as it lands. Use the
revision immediately before the item and its completed revision, with the
same inputs, flags, host, toolchain, and optimization setting. Report
compiler wall time and generated-code execution time separately. For
native execution, time a repeatable workload that runs the generated
function enough times to distinguish its cost from process startup. For
Verilog report clock cycles from accepted start through completion at the
same clock configuration. Where the item changes the RTL, also report
synthesized maximum frequency when the same FPGA toolchain and constraints
are available. Keep simulator wall time separate from hardware execution
latency.

Record the revisions, commands, workload sizes, warmup and sample counts,
median, tail, and relative change. Include both the disabled path and the
checked path when supported. Measure the same accepted input on both
revisions for a direct comparison. If a checked feature is newly available,
report its checked cost alongside the comparable legacy workload and label
the difference in guarantees. For compile-only work, report compiler
measurements, compare the emitted output, and mark generated execution
timings as unavailable only when there is no executable workload. Attach
the results to the corresponding SAF review so later items can be measured
independently.

The disabled path should stay within baseline measurement noise and preserve
legacy golden output. Set checked-mode budgets from the first measured
implementation before widening the supported subset. Keep check elimination
out of the correctness requirement when a language permits a cheap runtime
guard.
[Compile telemetry](../../src/ir/codegen.c) ·
[Compile benchmarks and golden checks](../../Makefile)

#### Checked C source measurements

The source benchmark compares `4e175d3` with the checked C adapter on
ARM64 macOS using the same initialized branch-and-join function. It runs
25 samples after five warmups. Compile wall time measures
`--emit-only` from process launch through exit. Native execution measures
10 million alternating calls to the emitted object. Legacy builds use
`CF_NO_OPT=1` for the unoptimized comparison. Checked C uses `-O0`.

| Optimization and mode | Compile wall ms, median (p95) | Compiler µs, median (p95) | Native execution ms, median (p95) | Native code bytes |
| --- | ---: | ---: | ---: | ---: |
| On, legacy before | 4.108 (4.522) | 184.3 (210.0) | 12.292 (12.419) | 28 |
| On, legacy after | 4.077 (4.353) | 186.2 (193.2) | 12.276 (12.353) | 28 |
| On, checked | 4.129 (4.491) | 149.2 (169.5) | 12.284 (12.363) | 32 |
| Off, legacy before | 4.079 (4.390) | 143.8 (162.5) | 20.479 (20.568) | 36 |
| Off, legacy after | 4.138 (4.391) | 146.5 (159.8) | 20.506 (20.601) | 36 |
| Off, checked | 4.032 (4.562) | 111.0 (127.4) | 20.510 (20.634) | 32 |

Both checked Verilog branches completed in three cycles after start
was accepted, with optimization on and off. The default CLI binary
grew from 1,496,728 to 1,513,576 bytes. A single `time -l` sample measured
maximum resident set sizes of 3,702,784 bytes before the change, 3,735,552
bytes in the new legacy mode, and 3,358,720 bytes in checked mode.

Repeat the native comparison with
`python3 tests/test_checked_ir.py build/test_checked_ir --compiler ./cfabric --baseline /path/to/before/cfabric`.

## Semantics and verification

<a name="saf-003"></a>
### SAF-003 · Define the checked semantics and unsafe boundary

Specify initialization and valid representations for supported types, along
with the rules for alignment, bounds, lifetime, and aliasing. Distinguish
owned values, shared borrows, exclusive borrows, optional values, and raw
pointers. A safe reference carries a valid pointee and a lifetime guarantee.
A nonzero raw address establishes only non-nullness. Creating a reference from
a raw address requires an explicitly trusted operation with obligations for
the allocation, bounds, alignment, initialization, lifetime, and aliases.

For each checked frontend mode, list the supported types and operations,
the guarantees they provide, and any restrictions relative to its existing
language mode. Define how value copies, ownership transfers, retains,
releases, and borrows map to the checked IR. Specify which forms of shared
mutation are permitted and which checked primitive or trusted contract
controls them.

Authorize unsafe operations individually. Keep initialization, typing, and
borrow checks active around them. The compiler, checked lowering and backend,
runtime, and trusted unsafe or foreign code form the trust boundary. Specify
arithmetic behavior and failure semantics for the subset as part of this
contract. Start with single-threaded checked code. On hosted ARM64, a failed
runtime check traps. For the first checked Verilog fixture, it completes the
invocation with an error indication. Add unwinding only when the graph and
runtime can represent and test cleanup on unwind edges.
[Rust Reference on undefined behavior](https://doc.rust-lang.org/reference/behavior-considered-undefined.html) ·
[Unsafe Rust](https://doc.rust-lang.org/book/ch20-01-unsafe-rust.html)

<a name="saf-004"></a>
### SAF-004 · Build a compact typed control-flow IR

Represent a function as basic blocks with explicit successors, typed locals
and temporaries, and stable place IDs for storage such as `x`, `x.field`, or
an indexed element. Keep source spans on operations. Represent copy, move,
borrow, read, write, call, branch, and drop explicitly. Include normal exits,
early returns, loop exits, and any failure edges the frontend supports.
Record where storage and temporary lifetimes begin and end. Keep enough type
and projection information to follow reference values through assignments,
aggregate fields, and control-flow joins. Represent implicit reborrows and
potential destructor calls explicitly so verification can see their effects.
Use distinct successors for failed and successful spawn, and for suspension,
resume, and terminal cleanup. Record each capture's source place and whether
it is copied, moved, or borrowed with shared or exclusive permission.
Keep suspended state visible to the verifier, including values needed only
for cleanup. [Thread transfer](#saf-014) · [Suspended frames](#saf-026)

Keep language parsing, ABI representation, and runtime hooks in the frontend
or target. For example, Vala can encode an ownership transfer followed by a
null assignment, while a move-only frontend can leave the source unavailable.

Add a structural verifier for types, operands, place projections, control
flow, call signatures, permissions, and allowed origins of references and
other restricted values. Run it before lowering every checked function.
Use small IR fixtures to test it directly. Start the frontend adapters with
direct C functions and Vala reference types. Preserve C's GNU `nonnull` and
`returns_nonnull` on resolved function signatures, including across
redeclarations. Preserve Vala's `?` in its source types and validate
behavior against the compatibility policy defined in its roadmap. Both
adapters feed the same verifier before emitting netlist nodes. Treat boxed
nullable scalars and weak reference representation as separate ABI and
runtime work. Fab can reuse the C adapter for contracts carried through its
generated C and needs its own mapping when source ownership and lifetimes
become available.
[Rust MIR](https://rustc-dev-guide.rust-lang.org/mir/) ·
[Vala compatibility roadmap](../../src/frontend/vala/ROADMAP.md) ·
[GNU function attributes](https://gcc.gnu.org/onlinedocs/gcc/Common-Attributes.html#nonnull)

<a name="saf-005"></a>
### SAF-005 · Solve facts per function with reusable scratch space

Assign dense IDs to blocks, tracked values, places, and loans. Allocate their
tables from bounded scratch storage owned by the compilation context. Acquire
scratch on demand and reset it after lowering each function so capacity can
be reused. Use flat arrays and avoid individual allocations for blocks,
operations, and facts. Track only values relevant to each analysis.

Use a linear transfer pass for straight-line bodies and queue blocks whose
input changes when handling joins and loops. Store common facts in packed
bitsets at block boundaries. Create projected place and region data only
when needed. For bodies with joins or loops, report diagnostics and decide
which checks can be removed using the converged facts. Use one dataflow
framework while keeping each analysis's transfer rules explicit. Diagnose
capacity failures in checked compilation.
[Rust MIR dataflow](https://rustc-dev-guide.rust-lang.org/mir/dataflow.html) ·
[CFabric register liveness](../../src/ir/pnr.c#L432) ·
[CFabric capacity limits](../architecture.md#7-capacity-limits)

<a name="saf-006"></a>
### SAF-006 · Check initialization, moves, and reinitialization

Track definite initialization for uses and possible initialization for cleanup.
A value is definitely initialized at a join only if every reachable incoming
path initializes it. Moving a value removes initialization from its source.
Reinitializing the place restores availability. Check copies against the type's
copy rules and carry move state around loop back edges. Start with whole
locals. Keep a distinct moved-from cause for diagnostics so a user can find
the transfer that invalidated a use. A frontend can express a replacement
value after a move when its language defines one.
[Rust move paths](https://rustc-dev-guide.rust-lang.org/borrow-check/moves-and-initialization/move-paths.html)

#### Initial checked control-flow fixture

`make test-checked` exercises the typed graph through the existing native
and Verilog backends. The fixture uses boolean and signed 64-bit places
with constant assignments, copies, jumps, branches, and returns. Its
structural verifier checks operation ranges, place types, and successors.
The initialization worklist intersects facts from reachable predecessors,
then verifies each read using the converged state. The accepted fixture
returns 19 or 23 depending on the branch. Omitting either assignment
produces an error at the read of `x` before lowering. Tests cover a loop
back edge, an unreachable block, and optimization on and off.

The fixture exercises the graph, verifier scratch space, and definite
initialization from SAF-004 through SAF-006.
[Typed IR and verifier](../../src/ir/checked.c) ·
[Fixture and benchmark](../../tests/test_checked_ir.py)

The measurements compare the equivalent legacy C function from base
revision `5755152` with the checked graph. Both paths use the same backend
on ARM64 macOS and execute 10 million calls with alternating inputs.
Compile time is in-process wall time through code emission. The C path
includes parsing and the checked path starts with an already constructed
graph. The table shows medians and p95 from 25 runs after five warmups.

| Optimization | Compile µs, median (p95) | Native execution ms, median (p95) | Native code bytes |
| --- | ---: | ---: | ---: |
| On | 184.042 (209.833) → 116.875 (135.417) | 12.276 (12.459) → 12.276 (12.359) | 28 → 28 |
| Off | 136.458 (153.208) → 78.250 (84.625) | 20.447 (20.530) → 20.452 (20.499) | 36 → 32 |

The verifier alone took 101 ns per function at the median and 102 ns at
p95. It uses 17,152 bytes of reusable scratch capacity and performs no
heap allocations. Icarus Verilog simulated both the legacy C and checked
modules. Both branches took three clock cycles after start was accepted
at both optimization levels. The fixture measures execution latency in
simulation. Synthesized frequency is unavailable for this run.

Repeat the native comparison with
`python3 tests/test_checked_ir.py build/test_checked_ir --bench`.

#### Whole-local moves and reinitialization

The checked IR has an explicit whole-local move. It requires an initialized
source and distinct, matching places. It initializes the destination and
clears the source's availability. A subsequent assignment restores the
source. C assignments continue to lower as copies.

The worklist carries availability across joins and loop back edges. If a
read fails, the verifier traces reachable predecessors back to a possible
move, stopping where a write reinitializes the place. It reports the read
and one move site. Successful checks track only availability, with no
per-place diagnostic state. Once verified, a move lowers to an ordinary
value transfer on native and Verilog targets.

`make test-checked` rejects a read after a move on one branch. It accepts
the same read after that branch restores the source from the destination.
The tests cover an uninitialized move source, a move on a loop back edge,
and a join where a reinitialized move must be excluded from the diagnostic.
[Move fixture](../../tests/test_checked_ir.c)

The benchmark compares the same graph with a copy on base revision
`a3affe3`, a copy after the change, and an explicit move after the change.
Each native workload calls the function 10 million times with alternating
branch inputs on ARM64 macOS. The table shows medians and p95 from 25 runs
after five warmups. Compile time is in-process wall time through emission.

| Optimization and mode | Compile µs, median (p95) | Native execution ms, median (p95) | Verifier ns, median (p95) |
| --- | ---: | ---: | ---: |
| On, copy before | 130.042 (157.583) | 12.344 (12.578) | 94 (100) |
| On, copy after | 127.542 (141.750) | 12.348 (12.515) | 106 (107) |
| On, move after | 126.208 (139.875) | 12.329 (12.420) | 104 (106) |
| Off, copy before | 75.500 (90.250) | 20.464 (20.560) | 94 (95) |
| Off, copy after | 75.584 (88.709) | 20.472 (20.625) | 105 (118) |
| Off, move after | 72.916 (84.166) | 20.483 (20.708) | 103 (110) |

All variants emit 36 bytes of native code and use 17,152 bytes of
reusable verifier scratch. Icarus Verilog simulated both branch values
in three cycles after start was accepted, with optimization on and off.

To repeat the comparison, build the library at the base revision, then
link the current fixture against that library. The baseline invocation
uses the fixture's copy operation.

```sh
make test-checked
cc -O2 -std=c99 -Isrc -Isrc/ir -Iinclude tests/test_checked_ir.c \
    -L/path/to/baseline -lcfabric -Wl,-rpath,/path/to/baseline -o /tmp/before_move
python3 tests/test_checked_ir.py build/test_checked_ir --move-baseline /tmp/before_move
```

<a name="saf-007"></a>
### SAF-007 · Refine nullability and bounds across control flow

Associate refinements with the exact tested value. After `if (p == null)
return`, the surviving edge proves that the tested value is non-null.
Copies preserve the fact for the copied value and assignment changes which
value a place holds. At a join, keep only the guarantees that hold on every
reachable incoming edge. Calls and stores invalidate facts about storage
they may write through an alias. An unchanged local snapshot can
retain the null fact, while a separate lifetime proof establishes whether
its pointee remains live. Similarly, matching `Some(xs)` in an optional slice
proves that the slice exists. Indexing still requires a proof or a runtime
check of the index against the slice length before forming the access.

Lower a proven operation directly. When a proof is missing, either emit the
language-defined guard with its failure edge or issue a source diagnostic if
the language requires a static proof. Keep checks for validity distinct from
null tests. Use only facts established on every incoming path to eliminate
checks, and preserve the evaluation of expressions with side effects.
[LLVM reference on non-null and dereferenceable pointers](https://llvm.org/docs/LangRef.html)

<a name="saf-008"></a>
### SAF-008 · Elaborate cleanup on each exit

Determine which scopes and live owners each edge leaves, including through
`return`, `break`, `continue`, and ordinary scope exit. Drop a replaced value
when its language requires it. Emit a direct drop for a definitely initialized
owner, omit cleanup for a definitely moved or uninitialized place, and use
a runtime drop flag or an existing equivalent representation when ownership
depends on the path taken. Preserve the frontend's drop order and use its
concrete cleanup hooks, including Vala's existing release operations. Track
field-level obligations once partial moves are supported. Transfer those
obligations with moved fields and drop exactly the initialized fields of the
active enum variant when a partially initialized value leaves scope. Check
implicit cleanup against the loan rules before emitting drops and flags.
Preserve the frontend's evaluation order for replacement, including when
the previous value is destroyed. Add failure and unwind edges alongside
their corresponding language features. A pending join is a cleanup
obligation on every normal or recoverable scope exit. A suspended frame
carries initialization and drop obligations through terminal cleanup. End
callback access before releasing the storage or loans it can observe. [Thread transfer](#saf-014) ·
[Suspended frames](#saf-026)
[Vala cleanup](../../src/frontend/vala/parser.c) ·
[Rust drop elaboration](https://rustc-dev-guide.rust-lang.org/mir/drop-elaboration.html)

#### Normal-return cleanup

A checked function can list whole-function owning places in cleanup order.
The verifier intersects definite availability and unions possible
availability for owners. A move transfers the cleanup obligation. A copy
involving an owner, a write that may replace a live owner, and a return of
an owning place are rejected in this slice.

Lowering evaluates the scalar return value before cleanup. It drops a
definitely live place directly, skips unavailable places, and guards a
possibly live place with a flag. A slot gets a runtime flag only if
some reachable return can see both ownership states. The lowering hook
supplies the drop effect. The optimizer preserves its order and guards
and limits cleanup functions to dead-code elimination in this slice.

The fixture traces drops through a native test word and a register on
the RTL memory bus. A conditional move to `y` records exactly one drop.
The trace identifies `x` on the path that keeps it and `y` on the path
that moves it. The tests also cover an early return on each branch,
cleanup order for two live owners, and a return with no live owners.
Scope exits, replacement cleanup, unwinding, and frontend resource
hooks build on this normal-return slice.
[Cleanup verifier and lowering](../../src/ir/checked.c) ·
[Cleanup fixture](../../tests/test_checked_cleanup.c)

The ARM64 macOS benchmark uses 25 samples after five warmups. Each sample
executes 10 million alternating calls. The scalar copy fixture compares
base revision `9263a11` with the new implementation. The two cleanup
variants both record one drop per call. Each direct return has a known
owner, and the shared return has two conditional owner slots.

| Optimization and fixture | Compile µs, median (p95) | Native execution ms, median (p95) | Verifier ns, median (p95) | Native bytes |
| --- | ---: | ---: | ---: | ---: |
| On, scalar before | 107.000 (112.833) | 9.476 (9.679) | 82 (84) | 36 |
| On, scalar after | 105.250 (122.792) | 9.450 (9.778) | 90 (92) | 36 |
| On, direct returns | 77.916 (95.334) | 19.044 (19.531) | 99 (102) | 76 |
| On, shared return | 79.542 (109.167) | 24.910 (25.613) | 124 (126) | 104 |
| Off, scalar before | 66.083 (72.542) | 15.607 (16.153) | 81 (84) | 36 |
| Off, scalar after | 64.708 (73.625) | 15.572 (16.205) | 90 (92) | 36 |
| Off, direct returns | 63.458 (72.458) | 18.938 (19.160) | 98 (99) | 80 |
| Off, shared return | 67.375 (74.917) | 24.611 (24.743) | 122 (126) | 104 |

The verifier uses the existing 17,152 bytes of caller scratch.
Functions with owners use 17,536 additional bytes of temporary analysis
and lowering storage. The analysis performs no heap allocations. In
Icarus Verilog, the shared return took six cycles when keeping `x` and
seven when moving to `y`. The direct returns took four cycles each.
These counts exclude the start-acceptance edge and hold at both
optimization levels.

Build `build/test_checked_ir` at the base revision, then compare it
with the current fixtures.

```sh
make test-checked
python3 tests/test_checked_ir.py build/test_checked_ir \
    --cleanup-fixture build/test_checked_cleanup \
    --move-baseline /path/to/baseline/build/test_checked_ir
```

<a name="saf-009"></a>
### SAF-009 · Check lexical borrows and overlap

Record a loan for each borrow with its source place, permission, scope, and
parent loan, if any. Track the possible loans carried by each reference value
through permitted copies, moves, assignments, aggregate fields, and calls.
At control-flow joins, conservatively retain possible loans from every
reachable predecessor, including loop back edges. Reassigning one reference
variable leaves the loans carried by other values in force. In the lexical
subset, give each loan an explicit scope bound from the body or a lifetime
bound from the signature. Reject references that escape their loan's bound
or outlive their referent.

Shared loans permit reads and block conflicting writes, moves, and drops.
Exclusive loans block overlapping access outside their own access path and
its permitted reborrows. A child loan can only use permissions granted by
its parent. While a child loan is active, suspend any incompatible access
through the parent to that overlapping place, and allow it again once the
conflicting child loans end and the parent is still live. Apply these rules
to explicit operations, calls, and implicit cleanup. Treat unknown
projections as potentially overlapping. Accept known disjoint fields when
the layout guarantees disjointness. Point diagnostics at the loan's origin
and the conflicting operation.

For checked Vala, `unowned` describes the absence of an owning reference.
Determine the view's lifetime and access permissions from its source and
operations. Vala supports writes through `unowned` slices. Admit such a write
when the verifier proves exclusive access or a trusted shared-mutation
contract covers it. Diagnose cases outside the documented checked subset.
[Vala slice fixture](../../tests/test_vala.py) ·
[Rust borrow checker](https://rustc-dev-guide.rust-lang.org/borrow-check.html)

<a name="saf-010"></a>
### SAF-010 · Extend borrow checking to inferred lifetimes and partial moves

Infer regions over control-flow points using reference liveness and outlives
constraints. Include uses through copies, aggregates, reborrows, and calls,
as well as implicit destructor uses when a destructor may observe the
reference. A loan can end when no remaining use or outlives obligation
requires it along that path. Instantiate signature lifetime relationships at
each call and check that borrowed results remain valid for the required
region. Solve region constraints only in bodies that need them.

Track ownership and initialization for permitted move paths rooted in owned
storage. Define which projections support moves, including fields, indexing,
and dereferences. After a partial move, independently initialized siblings
remain available. A whole-value use requires all fields to be initialized,
considering only the active variant for an enum. Reinitializing the missing
fields restores that use. A Rust-style mode rejects moving fields out of a
value with a custom destructor and moving ownership out through a borrowed
reference. A frontend that permits partial moves with custom destructors
must specify which initialized fields each destructor may observe and check
those requirements before cleanup.

Keep a captured loan live until the worker joins or terminal cleanup
establishes that a coroutine and its callbacks can no longer access it.
A last use in the parent can end a local copy of a view while an
independently captured loan remains live.
Include these uses in liveness alongside destructor uses. Track possible
origins at joins. A later write, move, resize, or drop must be valid for
every possible live origin. [Thread transfer](#saf-014) ·
[Suspended frames](#saf-026)
[Rust region inference](https://rustc-dev-guide.rust-lang.org/borrow-check/region-inference.html) ·
[Rust move paths](https://rustc-dev-guide.rust-lang.org/borrow-check/moves-and-initialization/move-paths.html)

<a name="saf-011"></a>
### SAF-011 · Verify calls using contracts

Record which arguments a function copies, consumes, borrows, or writes
through and which references it can retain. For borrowed results, record
their possible origins and permissions, the input lifetimes that bound them,
and which operations can invalidate their storage. A collection can outlive
a view into an entry that a later call removes. Specify whether an effect
applies to a whole argument or receiver or to a known projection. Treat a
call that may invalidate a live loan as a conflict, including when it acts
through an alias. Check definitions against their contracts and calls against
the declared signatures. Use summaries across functions and translation
units. Check generic bodies once against their declared bounds where possible,
then resolve layout and type capabilities and verify any obligations specific
to a specialization. Assume a conservative effect when a fact is unavailable
and reject the call in checked code if its safety cannot be established.

Require a trusted declaration or wrapper for foreign functions that create,
write through, or retain references. Validate representation properties at
the ABI boundary when they can be checked locally. A null test can validate
an address property, while the wrapper still owes the lifetime and aliasing
guarantees. Include asynchronous callbacks and out parameters when those
forms gain checked support.

For native callbacks, record whether the callee can invoke the callback
synchronously, retain it, reenter checked code, or invoke it on another
thread. Record the execution context, whether invocation is one-shot or
repeatable, who owns each capture, and what signals that the callee and its
callbacks have stopped accessing their captures. Check the callback's
capture lifetime and effects on live loans. A foreign nonlocal exit that
can bypass cleanup or a required join needs an explicit control-flow edge
and a cleanup contract. Reject such a boundary when either is unavailable.
[Coroutine callbacks and cancellation](#saf-026)

In checked code, a C `nonnull` parameter requires a non-null argument and
`returns_nonnull` requires a non-null result. Check the obligation at the
call or definition, use a boundary guard when the checked mode permits one,
or record an explicitly trusted foreign contract. Seed analysis facts only
from an established obligation. Keep GNU C's optimization semantics for the
attribute distinct from the checked-mode guarantee. Vala declarations feed
the same analysis, with the Vala adapter defining which boundaries require
validation. Borrowing from either language also requires known storage and
access permissions.
[Vala native calls](../vala.md#native-calls) ·
[Vala binding ownership](https://docs.vala.dev/developer-guides/bindings/writing-a-vapi-manually/05-00-fundamentals-of-binding-a-c-function/05-02-ownership.html)

## Lowering, atomics, and concurrency

<a name="saf-012"></a>
### SAF-012 · Preserve safety through lowering and optimization

Lower verified IR to the existing netlist and erase source-level proof facts
after their immediate uses. Make runtime guards, failure edges, and cleanup
explicit. The lowering contract must preserve the order of guard-dependent
accesses, exactly-once cleanup on modeled exits, and atomic ordering. The
current netlist validator checks structural details such as table indices.
It supplies a starting point for structural checks after lowering. The
optimizer already includes conditional load speculation and loop-invariant
load motion, so audit both netlist rewrites and backend instruction
selection for checked code.

Start with a per-function checked marker and gate transformations until their
preservation rules are established, including cross-mode inlining. Re-enable
them incrementally with tests for guarded loads, cleanup, and side effects.
Keep the 16-byte `Node` layout. Consider scoped alias or dereferenceability
facts for the optimizer only once the netlist needs them and transformations
know how to maintain them. Keep guards when a transformation cannot establish
their redundancy.

Use the same guard and failure edges for ARM64 and Verilog. Lower an
unproven access to a guard that controls entry to the access state. Map
failure to a native trap on ARM64 and a clocked error completion on Verilog.
Define result validity and reset behavior for that completion. Keep
guard-dependent requests and writes off the failure path. For external
memory, require an explicit request indication before admitting checked
reads with observable transactions. Start with a statically identified
memory region and the access widths supported by the fixture. Reject
unsupported checked operations before emitting RTL.
[Netlist validator](../../src/ir/netlist_dump.c) ·
[Optimization passes](../../src/ir/opt.c) ·
[Node layout](../../src/ir/cfabric_ir.h) ·
[Verilog emitter](../../src/fpga/verilog.c)

<a name="saf-013"></a>
### SAF-013 · Share target-aware atomic validation and lowering

Provide a common path for building atomic loads, stores, read-modify-write,
compare-exchange, and fences. Validate legal orderings per operation, including
both compare-exchange orders, storage width and alignment, and target support.
Keep atomics as ordered side effects according to the memory model. Give
checked code explicit atomic object access rules, including how an exclusively
owned atomic may be accessed and how mixed atomic and ordinary accesses are
controlled. Begin with the existing ARM64 operations. Qualify additional targets
by operation, width, and required runtime or ISA features. Reject unsupported
combinations during compilation. Measure generated code separately for atomic
loads and stores, fences, and contention in read-modify-write retry loops.

Raw C builtin addresses on ARM64 are checked for natural alignment
before the atomic operation. The C frontend validates compare-exchange
failure ordering against success ordering and rejects unsupported Metal
widths. Hosted regression tests cover all four ARM64 widths, invalid
orders, misalignment, contention, and release/acquire publication.
Checked atomic access rights and qualification on additional targets
remain open.
[ARM64 atomic emitter](../../src/arch/bitstream_arm64.c) ·
[Metal atomic support](../gpu-targets.md) ·
[Atomic ordering](https://doc.rust-lang.org/std/sync/atomic/enum.Ordering.html)

#### Current atomic and TLS support

| Target or entry point | Supported operations and evidence | Gaps |
| --- | --- | --- |
| Ordinary C on ARM64 | Integer and pointer atomics. Hosted tests cover 1, 2, 4, and 8 byte accesses, compare-exchange, contended fetch-add, and release/acquire publication. Codegen uses acquire/release loads and stores, exclusive retry loops for read-modify-write, and barriers for fences. The optimizer preserves an atomic fetch-add whose result is unused. | The virtual `<stdatomic.h>` covers a subset of C11. Probes rejected `atomic_flag`, `atomic_is_lock_free`, and the C11 spelling `atomic_thread_fence`. The GNU spelling `__atomic_thread_fence` works. Nonconstant order arguments use a conservative compile-time fallback. |
| Ordinary C targeting Metal | 32-bit device atomics through builtins. Relaxed fetch-add and ordered store and compare-exchange emitted MSL. Ordered operations and device fences require MSL 4.1. | The frontend rejects `_Atomic` and 64-bit builtin objects. Source emission was verified. Device execution requires a Metal device. |
| Other C targets and checked C | Checked C transfers a unique slice to a joinable worker on hosted ARM64. | The C atomic builtin path rejects x86-64, RV64, wasm, CUDA, HIP, and Verilog. GPU internals can still emit atomics for operations such as allocator bookkeeping. Checked IR has no atomic access rights or cross-thread strong handles. |
| Ordinary C on macOS ARM64, native objects | File-scope `_Thread_local` definitions and `extern` declarations, including block-scope `extern`. C23 accepts `thread_local` with `-std=c23`. Mach-O stores a TLV descriptor in `__thread_vars` and the initial template in `__thread_data`. `TLS_ADDR` resolves the current thread's address through the descriptor thunk. A separate-object pthread test verified initialized data and thread isolation at `-O0` and `-O2`. | JIT, ELF and other target ABIs, block-scope TLS definitions, and GNU `__thread` are unsupported. The ELF writer rejects TLS definitions and imports before serializing an object, including when cross-compiling from macOS. Zero-initialized TLS uses regular template bytes. Checked IR has no TLS lifetime or escape rules. |

[Hosted atomics tests](../../tests/test_hosted.py) ·
[C virtual atomics header](../../src/frontend/c/c_virtual_headers.c) ·
[Metal atomics](../gpu-targets.md#supported-netlist-subset) ·
[Mach-O TLS lowering](../../src/arch/bitstream_arm64_macho.inc) ·
[TLS object tests](../../tests/test_tooling.py)

<a name="saf-014"></a>
### SAF-014 · Check thread transfer and shared mutation

Compute `Send`-style ownership transfer and `Sync`-style shared access
separately. Check worker arguments, closure captures, results, and cleanup
on the thread that executes it. Derive these permissions from the fields,
aliases, and trusted runtime contracts of each type. A thread-bound value
also carries the thread or executor on which it may be used and released.
Check worker access to globals and thread-local storage transitively through
calls. Start with scalars and uniquely owned buffers. Admit a shared
immutable object only after its lifetime, contents, and retain and release
operations are qualified. Permit shared mutation through checked atomics or
a lock whose guard carries the access right.

Use a noncopyable join handle. Every normal or recoverable error exit from
its scope must consume that handle by joining, or prove that scope cleanup
joins before dropping captured storage. Start with explicit join. Reject a
second join and a handle escaping the scope that owns the join obligation.
The initial subset uses joinable workers. Admission of detached workers
requires a separate contract for owned or static captures, shutdown, and
release on the worker thread.

An atomic pointer can publish an address with release/acquire ordering. Its
pointee still needs a lifetime guarantee, such as a retained owner or a lock
that prevents reclamation. A reference-counted value can cross threads only
if its retention, release, and contained data satisfy the concurrency rules.
CFabric's libc-backed Vala classes use ordinary loads and stores for
reference counts. In the GObject profile, generated fundamental classes
use GLib atomic reference counts and GObject subclasses use the GObject
runtime. Checked thread transfers still need to verify the contained data
and any mutation protocol. Define the synchronization contract of each
runtime hook. A successful spawn publishes captured state to the worker.
A successful join makes the worker's writes visible before returning the
owner or ending its loans. Preserve these boundaries through optimization.
[Libc reference-count lowering](../../src/frontend/vala/ir.c) ·
[GType reference-count lowering](../../src/frontend/vala/gtype.c) ·
[Rust thread transfer and sharing](https://doc.rust-lang.org/nomicon/send-and-sync.html) ·
[Rust scoped threads](https://doc.rust-lang.org/std/thread/fn.scope.html)

#### Initial checked C thread transfer

Define a worker first as `__checked_worker void worker(__checked_mut_view data, long long count)`.
In a checked caller, declare a `__checked_thread` local and test
`__checked_spawn_thread(handle, owner, worker)` in an `if`. On success
the caller's owned slice moves to the worker. On failure the caller keeps
the slice. `__checked_join_thread(handle, destination)` consumes the
handle and transfers the original slice and length to an empty owner.
The worker gets exclusive access with bounds checks against the original
length. The verifier rejects a second join, a return with an unjoined
child, and a spawn that would invalidate a live borrow.

The first hosted ARM64 object implementation uses POSIX `pthread_create`
and `pthread_join`. Worker input is limited to the slice and its length.
A join error traps before any parent access resumes. Thread-safe
reference-counted objects and locks remain open.
[Checked thread tests](../../tests/test_checked_ir.py)

For a scoped shared borrow, declare the worker's first parameter as
`__checked_view` and use a `__checked_shared_thread` local. Call the same
`__checked_spawn_thread(handle, owner, worker)`. A success attaches a
shared loan to the handle and leaves the owner with the parent.
`__checked_join_thread(handle)` consumes the handle and ends the loan.
A handle can hold a loan of different owners on different incoming
paths. The verifier retains the possible loan origins at the join and
ends all origins of that handle when it is joined. Parent and worker
can read concurrently. Mutation, resize, move, and release of the
owner require all worker loans to end. Failed spawn preserves the owner
and creates no loan. The hosted ARM64 tests exercise both outcomes, two
handles borrowing the same slice, and a write after both have been joined.

#### Shared atomic slices

On hosted ARM64, allocate a `__checked_atomic_slice` with the checked
slice allocator and borrow it as a `__checked_atomic_view`. Indexing uses
bounds-checked sequentially consistent loads and stores. An atomic worker
declares `__checked_atomic_view` and uses a shared thread handle, so the
parent can access the same buffer atomically while the worker runs. An
atomic slice cannot be borrowed as an ordinary view. Moving, resizing, or
releasing it still requires all local views and worker loans to end.
The native fixture exercises a shared store, an observed worker write
after join, and spawn failure with optimization on and off.
[Checked thread fixtures](../../tests/test_checked_ir.py)

#### Frontend delivery for checked threads

| Frontend | First checked thread surface | Follow-up |
| --- | --- | --- |
| C | Hosted ARM64 supports the owned and scoped read-only slice contracts. Treat raw pthread calls and unknown worker effects as foreign boundaries. | Admit exclusive captures after reborrowing checks. Add checked synchronization and qualify more targets. |
| TForth | A declared `thread-worker` receives and returns an owned slice. In `spawn-thread name IF`, success supplies a unique join handle and failure supplies the original owner. Checks cover both stacks and every `EXIT`. | Add scoped shared views with the same handle-bound lifetime. Reject worker access to shared mutable `VARIABLE` or `BASE` state until those accesses have a verified synchronization or isolation rule. |
| Vala | `__checked_thread (worker, array)` grants exclusive access to a local owned integer array until join and returns a scalar. On spawn failure it executes the same checked worker inline. | Qualify retained payloads, capture eligibility and cleanup in each runtime profile, and delivery of a result to the owning main context. |

A successful scoped shared spawn derives a loan independent of the parent's
copies of the view. Joining the handle ends only that worker's loan. If two
workers share the same owner, the parent's conflicting operations remain
blocked until both loans have ended. A later exclusive worker capture must
suspend all overlapping parent access through owner or view paths. Admit
nonoverlapping access only after the projection or split establishes
disjointness ([SAF-009](#saf-009), [SAF-020](#saf-020)).
[GLib threading contracts](https://gnome.pages.gitlab.gnome.org/gtk/glib/threads.html) ·
[TForth concurrency roadmap](../../src/frontend/tforth/ROADMAP.md#threads-and-coroutines)

## Acceptance and delivery

<a name="saf-015"></a>
### SAF-015 · Test the guarantees at each compiler boundary

Use verifier fixtures and frontend compile-pass and compile-fail tests for
joins, loops, stale null facts, moved values, overlapping borrows, escaping
references, and foreign call effects. For code generation, check that a
proven access emits no redundant guard, an unproven dynamic access reaches
the failure path before the memory operation, and each eligible owner is
dropped on the right exits. Compare observable behavior with optimization on
and off. Inspect optimized netlist and emitted code for the safety-critical
cases. Compare the linear fast path with the general solver on generated
straight-line bodies, and test the worklist on small graphs with joins and
back edges.

TForth's paired native cases build generated-C and direct objects and
run the same C caller through AOT and JIT with optimization on and off.
They cover valid empty and overlapping shared slices, malformed descriptors,
dynamic subslice bounds, and a load guarded by a branch. Separate ownership
cases cover conflicts through either stack, loop back-edges, private borrowed
results, and exact cleanup of transferred owners on normal exits. Extend
the matrix when new view types, checked foreign handles, or targets are
admitted. [TForth regression suite](../../tests/test_tforth.py)

For concurrency, check frontend decisions against the same ownership
scenarios on the shared verifier:

| Boundary | Accept and run | Reject or trap before conflicting access |
| --- | --- | --- |
| Spawn and join | Failure keeps the owner. Successful join restores it once. Two shared workers may read and the parent may write after both join. | Pending join at an early exit, lost handle, double join, owner access during an exclusive capture, and mutation or release with any shared worker outstanding. |
| Suspension and cleanup | A frame holds an owner across two suspensions, returns it on completion, and drops remaining initialized owners in order on error or acknowledged cancellation. A view used only before suspension ends locally. | A frame captures a dead stack slot, a loan whose owner can resize during suspension, or a guard that the first profile forbids across suspension. Reentrant or late callbacks cannot resume a running or completed frame or use freed captures. |
| Runtime and foreign ABI | Run same-context resume and worker-to-context result delivery with the declared bindings. Instrument initialization, transfers, drops, joins, and callback teardown. | Reject transfer of thread-bound state, unverified callback retention, and unload while a worker or continuation can still execute generated code. |

Use deterministic synchronization to exercise both spawn outcomes and
cancellation ordering. Record native execution separately for each hosted
target, lowering, and optimization setting. Add stress tests for later
cross-thread cancellation and synchronization support.

Simulate the first shared bounded-access fixture on Verilog. Check that the
success path accesses the expected address and returns the expected value.
Check that the failure path completes with an error and issues no memory
request. Run both cases with optimization on and off.

Add tests for checked CLI and library entry points as they are enabled.
Compare supported Vala behavior with the pinned `valac` reference. When safe
threads land, cover rejected transfers, memory-ordering litmus tests, and
multithreaded stress tests on each supported target. Keep the legacy golden
check and performance baseline from [SAF-002](#saf-002) in the release criteria.
[Vala conformance criteria](../../src/frontend/vala/ROADMAP.md#conformance-criteria) ·
[Hosted atomic tests](../../tests/test_hosted.py) ·
[GPU atomic tests](../../tests/test_gpu_targets.py) ·
[Verilog simulation tests](../../tests/test_fpga_hls.py)

<a name="saf-016"></a>
### SAF-016 · Deliver the first checked slice on ARM64 and Verilog

Opt-in dispatch, the typed graph, definite initialization, whole-local moves,
and stack-local lexical borrows are in place ([SAF-001](#saf-001),
[SAF-004](#saf-004) through [SAF-006](#saf-006), [SAF-009](#saf-009)).
The initial heap slice also qualifies cleanup on conditional moves and
returns with a typed heap owner ([SAF-008](#saf-008), [SAF-018](#saf-018),
[SAF-022](#saf-022)). Checked C exposes shared and exclusive stack borrows,
and Vala offers opt-in shared array views and verified direct call effects.
Use Vala's existing retain and release hooks when adding checked
`unowned` views of storage with a known owner. Check call effects before
admitting views that can escape or be invalidated through calls
([SAF-011](#saf-011), [SAF-019](#saf-019), [SAF-024](#saf-024)).

Continue the C and Vala nullability work under [SAF-007](#saf-007) and
[SAF-017](#saf-017). Qualify guard-preserving lowering on hosted ARM64
and in the Verilog bounded-access fixture ([SAF-012](#saf-012),
[SAF-015](#saf-015)). Deliver inferred lifetimes and partial moves
([SAF-010](#saf-010)) with the acceptance cases in [SAF-020](#saf-020).
Track Rust source support under
[SAF-021](#saf-021) if it becomes a delivery target. The shared atomic builder
can proceed independently ([SAF-013](#saf-013)). Enabling safe threads requires
the borrow and call rules and verified synchronization primitives
([SAF-014](#saf-014)). Apply [SAF-015](#saf-015) at each milestone before
expanding the checked subset.

#### Initial lexical borrows of stack locals

The shared checked IR supports shared and exclusive references to
initialized, whole boolean and signed 64-bit scalar places. Shared
references can be copied. Exclusive references transfer by move. A borrow
site defines a loan ID, and the IR ends that loan explicitly on scope-exit
edges. A storage-lifetime operation can end or restart the scalar slot's
lifetime. A restart requires reinitializing the slot before borrowing it.
References in this slice stay within the function and point to ordinary
scalar storage. The checked C adapter lowers source borrows to this IR.
Raw addresses, pointer parameters and returns, projections, and reborrows
remain open.

The worklist intersects definite initialization and unions possible active
loans and reference origins. It checks conflicts against the converged facts.
Ending a loan invalidates every copy, even if a loop later executes the same
borrow site. The verifier reports the loan origin alongside a conflicting
access or a use after the loan ends. Borrow facts use bounded temporary
storage only in functions with loans.

On hosted ARM64, borrowed places live in aligned stack slots, with
indirect accesses emitted as ordinary loads and stores. The netlist has
no runtime null guard for these accesses. Optimization of borrow functions
is limited to dead-code elimination at this stage. The typed-IR fixture
checks shared copies and exclusive moves, scope exits, joins, back edges,
and both optimization modes. Verilog still accepts the scalar checked
fixtures and rejects stack-reference IR before lowering.
[Checked IR](../../src/ir/checked.h) ·
[Borrow fixture](../../tests/test_checked_borrows.c)

On ARM64 macOS, the borrow benchmark compares the same pointer selection
in legacy C and checked IR on the borrow implementation. It measures
in-process compilation and 10 million alternating calls over 25 samples
after five warmups. The legacy compilation includes source parsing, while
checked compilation starts with a typed graph.

| Optimization and fixture | Compile µs, median (p95) | Native execution ms, median (p95) | Native bytes |
| --- | ---: | ---: | ---: |
| On, legacy C | 158.750 (177.042) | 9.311 (9.428) | 56 |
| On, checked borrow | 75.917 (83.917) | 15.523 (15.754) | 60 |
| Off, legacy C | 123.375 (139.042) | 15.578 (15.883) | 64 |
| Off, checked borrow | 72.041 (84.917) | 15.601 (16.094) | 64 |

The borrow verifier alone took 491 ns (p95 499 ns) with optimization
enabled and 492 ns (p95 504 ns) with optimization disabled. It uses
the existing 17,152 bytes of caller scratch and a temporary loan table for
each block. With the normal-return cleanup patch applied in both builds,
the scalar checked baseline measured 115.500 → 122.833 µs optimized and
73.666 → 69.333 µs unoptimized. Its verifier medians were 97 → 111 ns and
98 → 107 ns respectively. Scalar native code size stayed at 32 and 36 bytes.

Repeat with `python3 tests/test_checked_ir.py build/test_checked_borrows --bench`.

<a name="saf-017"></a>
#### SAF-017 · Qualify C and Vala nullability end to end

In checked Vala, a guarded nullable access emits one necessary null branch,
and an unguarded access at a static-proof site produces a source diagnostic.
Exercise a stale refinement after reassignment as well.

In C, exercise an annotated prototype followed by a definition, argument
indices on a mixed scalar and pointer signature, and a call result with
`returns_nonnull`. For both frontends, check that a second test of the same
value is redundant after an early null return. Keep the second test when the
place has been reassigned from a possibly null source or reloaded after a
call that can modify it through an alias. Inspect the optimized netlist and
emitted Verilog for the shared lowering fixture.

##### Initial nullability optimization measurements

The [benchmark](../../bench/safety_nullability.py) compares base revision
`33e6fcc` with the first nullability patch. Both compilers were built with
Apple clang 21 and the default `make` flags on ARM64 macOS 27.2.1. Each
native fixture calls its load function 10 million times. The harness
alternates compiler order over five warmups and 25 measured runs per
configuration. Compiler wall time includes launching `--emit-only`.
Execution time is CFabric's measurement of generated native code.

| Fixture | Compile wall ms, median (p95) | Native execution ms, median (p95) | Emitted native bytes |
| --- | ---: | ---: | ---: |
| C, optimized | 4.134 (4.677) → 4.094 (4.612), −1.0% | 26.744 (26.909) → 26.308 (26.791), −1.6% | 152 → 136 |
| Vala, optimized | 4.505 (5.033) → 4.503 (4.959), <0.1% | 26.768 (26.964) → 26.265 (26.626), −1.9% | 204 → 176 |
| C, optimization disabled | 3.947 (4.673) → 3.978 (4.788), +0.8% | 26.992 (27.222) → 27.019 (27.218), +0.1% | 180 → 180 |
| Vala, optimization disabled | 4.270 (4.668) → 4.258 (4.515), −0.3% | 33.904 (34.390) → 33.866 (34.151), −0.1% | 252 → 252 |

Run `python3 bench/safety_nullability.py /path/to/baseline/cfabric ./cfabric`
to repeat the comparison. The compiler-only median reported by `--stats`
was 232.0 → 224.1 µs for optimized C and 266.9 → 255.0 µs for optimized Vala.
These small fixtures establish a reference for the nullability optimization.

For the same load functions emitted as standalone Verilog modules, the
non-null path takes three clock edges after start is accepted in C and four
in Vala, both before and after the patch. The removed comparisons become
unconditional transitions in the emitted FSM. Those counts come from
inspecting the RTL. Simulation and synthesized frequency were unavailable
on the benchmark host.

<a name="saf-018"></a>
#### SAF-018 · Qualify conditional moves and cleanup end to end

In typed-IR fixtures, a conditional move makes a subsequent unconditional
use fail verification. With the invalid use removed, instrumented cleanup
runs exactly on the paths that still own the value. The hosted ARM64 heap
fixture also exercises early returns, explicit release before a join, and
allocation failure before and after releasing a previous owner.

<a name="saf-019"></a>
#### SAF-019 · Qualify lexical borrows and call contracts end to end

Use typed-IR fixtures and source tests for the supported checked frontend
features. Accept overlapping shared loans, simultaneous exclusive borrows
of disjoint fields, and access through a parent once a conflicting reborrow
ends. Reject conflicting overlapping loans, incompatible parent access
during a reborrow, a move or drop of borrowed storage while a loan is live,
and a reference escaping a local's lifetime. Check that the diagnostic
identifies both the loan and the conflict.

Exercise a Vala `unowned` slice whose backing storage and write permission
can be proven. Use a collection binding or a controlled wrapper to test a
borrowed entry result. Accept a read while the entry is valid and reject
an invalidating call through a collection alias when the result's loan is
still live, even though the collection remains owned.

The initial Vala source slice is `--checked-views`. It verifies
syntactically restricted top-level function bodies before normal Vala
lowering. It tracks local array loans, validates direct call bodies for
non-escape, and propagates parameter writes through calls, including
forwarded arguments. Unknown calls are outside this source slice.
The existing Vala array representation supplies each view's address and
length. The compiler emits bounds checks for indexing and slicing.
Vala also accepts read-only borrowed results derived from a function's
sole array parameter. At a direct call, the resulting view carries the
loan of the corresponding argument. The shared IR supports direct calls
to already verified helpers with one shared i64 reference input and a
result derived from that input. The Vala fixed-index collection example
returns a one-element view from a lookup. The checker rejects removal
through a potentially aliased parameter while that result is live.
Checked C exposes a shared reference to a single slice entry.
Vala also checks local `GLib.HashTable<string,string>` lookups and rejects
mutation through a table alias while a borrowed result is live.
General container bindings and per-entry alias analysis remain open.
[Vala checked views](../vala.md#checked-array-views) ·
[Checked Vala examples](../../examples/vala/README.md)

<a name="saf-020"></a>
#### SAF-020 · Qualify inferred lifetimes and partial moves end to end

Accept mutation after the last use of a reference. Reject the same mutation
when a copy of the reference is used after a branch join or on a later loop
iteration, or when a destructor can still observe it. Accept a returned
borrow tied to an input by its signature and reject one that originates in
a local. Run source cases for each checked frontend that exposes the feature.

Checked C opts into backward reference liveness in the shared IR.
It accepts a write on a branch with no later use and accepts resize or
release after the last use of a slice or entry loan. Tests also reject
writes with a use through a copied reference after a join or on a loop
back-edge. Typed IR callers can opt in with `infer_loan_ends`.
Vala's `--checked-views` uses backward liveness over the supported source
control flow. It tracks view uses through copies, borrowed results, and
call arguments, including uses in postconditions. Borrows observable
through destructors remain open.
[Vala last-use example](../../examples/vala/checked_view_last_use.vala)

The typed IR supports flattened structs with disjoint fields. A whole
move requires every field to be initialized. The heap fixture verifies
conditional field moves, sibling access, and exactly-once drops on
success and allocation failure with optimization on and off. Nested
projections, active enum variants, and custom destructors remain open.
[Field ownership fixture](../../tests/test_checked_heap.c)

<a name="saf-021"></a>
#### SAF-021 · Define the checked Rust source subset

If Rust source compatibility is a delivery target, specify the edition,
reference `rustc` version, and supported ownership features before enabling
checked Rust. Preserve source-level places, ownership, borrow expressions,
and lifetime relationships through checked IR construction. Define the
supported forms of implicit reborrows, lifetime elision, and two-phase
borrows, including whether calls such as `v.push(v.len())` are supported.
List deferred features such as escaping captures or borrows across suspension
until their checking and lowering rules are available. Compare accepted and
rejected source cases in the supported subset against the reference compiler.
[Rust lifetime elision](https://doc.rust-lang.org/reference/lifetime-elision.html) ·
[Rust two-phase borrows](https://rustc-dev-guide.rust-lang.org/borrow-check/two-phase-borrows.html)

<a name="saf-022"></a>
#### SAF-022 · Check heap allocation, release, and resizing

Give each supported allocation operation a typed owner with a known
allocator and release operation. Represent allocation failure and transfer
the cleanup obligation with the owner. Check overwrite, release, and
resize against live loans. A successful resize that replaces the allocation
invalidates interior references even when the numeric address is reused.
Model the failure edge according to the allocator's contract. For a
`realloc`-style operation with a nonzero requested size, failure leaves
the original owner live.

##### Initial checked heap cell

The checked IR supports a unique owner of one zero-initialized signed
64-bit heap cell. Allocation is a terminator. Only its success edge
initializes the owner and adds a cleanup obligation. A trusted allocator
returns null or a fresh, writable, aligned cell that the paired release
hook can free. The compiler tests for failure before initializing the cell.
The IR can borrow the pointee with the existing shared and exclusive loan
rules. An owner moves only after its loans end and is released either
explicitly or by normal-return cleanup. Reusing an owner slot requires
releasing or moving out its previous cell first.

The hosted ARM64 fixture uses an instrumented allocator and release hook
backed by `malloc` and `free`. It injects failures, verifies exactly one
release per successful allocation, and checks that old references stay
expired after replacement. It exercises allocation, moves, early returns,
and release with optimization on and off. Owner arguments and results
remain open.
[Heap ownership fixture](../../tests/test_checked_heap.c) ·
[Checked IR](../../src/ir/checked.h)

On ARM64 macOS, the checked heap fixture and equivalent legacy C compiled
through the same JIT and called the same instrumented allocation and release
hooks. Each sample executed 10 million calls with alternating paths. The
table reports medians and p95 from 25 runs after five warmups. Legacy
compilation includes source parsing and checked compilation starts from IR.

| Optimization and fixture | Compile µs, median (p95) | Native execution ms, median (p95) | Native bytes |
| --- | ---: | ---: | ---: |
| On, legacy C | 196.833 (215.625) | 147.407 (155.684) | 220 |
| On, checked heap | 88.458 (103.708) | 146.998 (156.773) | 244 |
| Off, legacy C | 153.000 (200.958) | 149.287 (164.638) | 248 |
| Off, checked heap | 84.791 (125.208) | 150.240 (207.808) | 248 |

The heap verifier took 657 ns (p95 675 ns) with optimization enabled and
663 ns (p95 762 ns) with it disabled. Against base revision `2c90b54`,
the existing checked stack-borrow fixture's verifier medians were
490 → 515 ns optimized and 489 → 504 ns unoptimized. Its native code size
stayed at 60 and 64 bytes, respectively.

##### Checked heap slices

The typed IR supports nonempty buffers of signed 64-bit elements and
shared or exclusive views of their full extent. An owner or view carries
its address and element count through moves or permitted copies.
The verifier rejects release or resize while a view is live. Lowering
checks the requested length before multiplying it by the element size
and checks each signed index before forming an address. Out-of-bounds
access traps on hosted ARM64. Allocation and resize have explicit
failure edges. The trusted resize hook preserves the old allocation on
failure and preserves the common prefix and zeroes the new tail on
success. The fixture verifies failure, zero-fill, and bounds traps with
optimization on and off. Checked C exposes this slice through native
object emission. Subrange views in the shared IR remain open.

<a name="saf-023"></a>
#### SAF-023 · Preserve reference validity across representation changes

Define how checked code handles pointer casts, integer round trips, union
overlays, byte copies, and packed storage. Keep allocation identity,
extent, alignment, and permissions tied to the originating storage. An
integer address or a copy of pointer bytes cannot establish those facts
on its own. Restrict unchecked conversions to the trusted operations in
[SAF-003](#saf-003). For slices, check overflow in element-to-byte offsets
and verify the full access width, including accesses at the end of the
allocation. Qualify those rules before exposing raw-pointer conversions
or byte-oriented native APIs to checked code.

<a name="saf-024"></a>
#### SAF-024 · Check shared ownership of reference-counted objects

Distinguish a retained strong reference from an exclusive owner. Retaining
an object keeps it alive and can create aliases. Exclusive mutation still
requires proof of uniqueness or a trusted access protocol. Tie each
`unowned` view to a strong reference that stays live across its uses.
Track view invalidation separately when an object remains alive but a
call can replace the storage behind the view.

##### Native strong handles

On hosted ARM64, checked C supports `__checked_ref` locals in the outer
function block. `__checked_alloc_ref(handle, initial)` in an `if`
condition allocates an immutable signed 64-bit cell. The handle is live
only on the success edge and must be empty before allocation.

```c
long long read_ref(long long initial) {
    __checked_ref source;
    __checked_ref retained;
    if (__checked_alloc_ref(source, initial)) {
        retained = __checked_retain(source);
        __checked_release_ref(source);
        const long long *view = &retained;
        return *view;
    }
    return -1;
}
```

Compile the function to an object with
`./cfabric --checked -c -o read_ref.o read_ref.c`. The caller uses the
ordinary C ABI for the scalar parameter and result.

- Use `__checked_retain(source)` to initialize an empty handle that owns
  the same cell. Use `__checked_move_ref(source)` to transfer the handle
  and empty the source without changing the count.
- A `const long long *` borrowed with `&handle` leaves the count alone.
  The verifier ties the view to the handle used to create it. To use the
  cell after releasing that handle, borrow through a different live
  handle. A release or move can follow the last use of the original view.
- `__checked_release_ref(handle)` consumes the handle immediately. Each
  normal return releases any handles still live in reverse declaration
  order. The final release frees the cell. Allocation failure leaves
  the destination empty.

Frontends that build checked IR use `CF_CHECKED_STRONG_I64`,
`CF_CHECKED_ALLOC_STRONG`, and `CF_CHECKED_RETAIN` alongside the existing
move, borrow, release, and cleanup operations. Lowering manages the count
and checks for overflow before incrementing it. The allocation and free
hooks supply and reclaim storage. This first type is local, immutable,
and thread-confined. Its borrows and handles cannot cross the function's
ABI or transfer to a worker.

Vala's native class lowering uses the same netlist helper for updating a
count. It uses its own object layout and finalizers, and GObject references
use their existing runtime hooks. Checked Vala object borrows, generic
payloads, weak upgrades, synchronized access, and cleanup through errors
or suspension remain open. For Vala, qualify strong-reference copies,
transfers, and cleanup using the existing reference-management hooks.
Cover rebinding or releasing the last known strong reference with a live
`unowned` view as well as storage invalidation through collections.

[Checked IR](../../src/ir/checked.h) ·
[Checked C adapter](../../src/frontend/c/c_checked.c) ·
[Native counter lowering](../../src/ir/builder.c) ·
[Instrumented cleanup tests](../../tests/test_checked_heap.c)

<a name="saf-025"></a>
#### SAF-025 · Define and verify integer behavior

The ordinary C path's `--overflow-checks` emits guards for signed
arithmetic overflow and integer division or remainder faults. Shifts
check the full count against the promoted left operand's width. Signed
left shift also checks that the left operand is nonnegative and the
result fits the promoted signed type. Integer conversions to signed
destinations check the destination's range, including narrowing stores
to signed bit-fields. Integer conversions to unsigned types preserve
modulo behavior.

The constant evaluator diagnoses invalid evaluated integer arithmetic,
shifts, and signed conversions. Runtime invalid values trap. TForth enables
the same lowering for signed arithmetic and narrowing by default and offers
explicit wrapping operators. The flag accepts ordinary C and TForth. It
rejects other frontend combinations, including Vala's `--checked-views` and
C's `--checked`. CLI target selection admits ARM64, x86-64, RV64, and wasm. The regression fixtures
cover wide and negative counts, signed shift value boundaries, and
integer conversions. Wasm fixtures exercise valid results and trap paths
when Node is available.

Continue with floating-point-to-integer conversions and the remaining
length and offset arithmetic used before allocation or pointer formation.
Qualify promotions, constant evaluation, and dynamic guards with
optimization on and off. Record separately which targets execute the
tests and which only compile or emit code.
[C arithmetic lowering](../../src/frontend/c/c_synth.c) ·
[Arithmetic regression tests](../../tests/test_correctness_fixes.py) ·
[C11 draft, §6.3.1.3 and §6.5.7](https://www.sigbus.info/n1570)

<a name="saf-026"></a>
#### SAF-026 · Verify lifetimes on error and suspension edges

Start with stackless coroutines that resume serially on one verified
executor. A suspension stores live values in a typed frame and records the
resume point. The verifier checks the frame layout and cleanup obligations
before lowering. When an operation completes immediately, take its ready
edge directly. A pending operation transfers control to the executor.
Treat code that runs while the coroutine is suspended as able to call back
and invalidate shared state, even on a single thread.

The first resumable subset stores scalars and eligible owned values.
Require local loans to end before suspension. Later, admit a shared
external loan only when its origin outlives the coroutine and its permitted
access is preserved through terminal cleanup. Prevent move, release,
resize, and conflicting writes for that period. A reference
into the frame itself needs stable storage and verified projections so that
neither moving the frame nor replacing a borrowed field invalidates it.
Keep self-referential frames and exclusive loans across suspension pending
those proofs. The first executor profile requires releasing lock guards
before a suspension that can run other tasks.
[Lifetime inference](#saf-010) · [Rust address stability and pinning](https://doc.rust-lang.org/std/pin/)

##### Frame ownership and callback lifetime

- Model start, run, suspend, resume, completion, error, and cancellation
  edges. Transfer a result or error once. Drop only the initialized values
  still owned by the frame, in frontend cleanup order, and release the
  frame after callbacks can no longer access it.
- Treat a cancellation request and acknowledgement as separate events.
  Keep captured storage and loans valid until acknowledgement and until
  pending callbacks lose access. A runtime adapter must drain callbacks or
  retain the state and loans they can still observe until they retire.
  Enforce a single active resume, including when a callback fires during
  registration or arrives after the operation is terminal.
- Verify where frame values can be accessed and released. A context that
  dispatches callbacks serially may still be run by different OS threads.
  Require a fixed-thread guarantee for thread-affine values. Moving a
  pending task between threads additionally requires transfer eligibility
  for the frame, registered captures, result, and cleanup. Defer migration
  until these rules and their synchronization are verified.
- Keep generated code and runtime data alive through the last worker or
  continuation. The initial JIT scope must drain checked tasks before code
  unload or session reset. Qualify longer-lived tasks through an explicit
  lifetime contract with the embedder.

##### Frontend delivery for checked coroutines

| Frontend | First suspension surface | Acceptance target |
| --- | --- | --- |
| Vala | Checked `async` admits scalar signatures and local owned integer arrays. An idle pair schedules on the task's acquired main context, and a checked async call awaits its GIO completion. Resume and frame destruction check the recorded starting thread. Live unowned views across suspension or propagated errors are rejected. | Extend owned captures and qualify cancellation acknowledgement and additional callback lifetimes. |
| TForth | Hosted generated C supports a single `task-word` taking and returning an owned slice. At `task-yield`, both stacks may contain only scalars and owners. The caller resumes or cancels an exclusive handle. | Qualify direct lowering, additional frame value types, and loans whose lifetime includes suspension. Current fixtures cover states before first resume, after two yields, and on cancellation. |
| C | A hosted ARM64 `__checked_coroutine` lowers `__checked_yield()` to an opaque frame and uses the checked IR's move, loan, and cleanup rules. | Broaden the signature and state types. Add checked callers that track frame-handle consumption through the source verifier. |

The first checked C declaration is
`__checked_coroutine long long name(long long input)` with a local
`__checked_slice`. The generated C ABI exports three functions.

```c
void *name_start(long long input);
_Bool name_resume(void *frame, long long *result);
void name_cancel(void *frame);
```

A null result from start signals frame allocation failure. A false result
from resume leaves the frame pending and keeps the caller's result slot
untouched. A true result writes the scalar, drops any remaining slices, and
consumes the frame. Cancel consumes a pending frame and releases its
initialized owners. The C caller supplies a valid writable result slot and
uses a single live frame without copying its ownership or resuming it
concurrently. The compiler rejects local borrows that would be used after
a yield. Native tests cover cancellation before resume and in two
suspension states, including one where an owner has been released.

Represent TForth's logical stacks as checked values. Synchronous words
still use ordinary native calls. Each suspended task stores its live state
and cleanup obligations in its frame. Track stackful context switching,
detached tasks, and coroutine migration separately. Give each admitted
frontend, runtime, and target an entry in the qualification matrix.
[Qualification matrix](#initial-qualification-matrix)
[Vala async compatibility](../../src/frontend/vala/ROADMAP.md#checked-threads-and-coroutines) ·
[Vala async lowering](../../src/frontend/vala/async.c) ·
[GIO task callbacks](https://gnome.pages.gitlab.gnome.org/gtk/gio/class.Task.html) ·
[GLib execution contexts](https://developer.gnome.org/documentation/tutorials/main-contexts.html)

<a name="saf-027"></a>
#### SAF-027 · Qualify the no-UB claim by mode and target

Maintain a support matrix for each checked frontend, entry point, and
target. Record whether each class of operation is proved valid, guarded
before execution, rejected, or allowed through an explicitly trusted
boundary. Cover initialization and valid representations, pointer
provenance and alignment, bounds, aliasing and lifetime, integer behavior,
and data races. Include which failure paths trap or return a defined
error and which exits run cleanup. Give the first claim to the
single-threaded hosted ARM64 subset and expand it as other configurations
pass the same checks.

Use the matrix to drive source rejection tests, runtime guard tests, and
lowering checks with optimization on and off. Ensure unsupported entries
fail compilation before producing output. At foreign boundaries, check
the signature, effects, and locally verifiable representation properties
before admitted operations can rely on them. Add release checks for any
mode and target advertised with the full guarantee.
[Checked modes and trust boundary](#saf-003) · [Lowering](#saf-012) · [Acceptance tests](#saf-015)

##### Initial qualification matrix

| Mode and evidence | Current guarantee for the admitted operations | Open qualification |
| --- | --- | --- |
| Hosted ARM64 checked C and typed IR. Source diagnostics, native execution, and instrumented drops. | Definite initialization and moves, disjoint field ownership in typed IR, stack loans, and cleanup on modeled normal returns. Heap slice accesses use a bounds guard before computing the address. Allocation and release trust the paired runtime hooks. | Add checked nullable access and more projected borrows. Verify trusted ABI entry contracts and inspect the optimized failure path for each admitted memory operation. [Checked IR fixtures](../../tests/test_checked_ir.py) · [Heap and field fixtures](../../tests/test_checked_heap.c) |
| Hosted ARM64 checked C strong handles. Source diagnostics, native objects, and instrumented frees. | Immutable cells, retained aliases, handle moves, shared borrows, and exactly one free on final release. Normal returns clean up conditionally live handles. | Qualify foreign object hooks, generic payloads, and thread transfer. [SAF-024](#saf-024) |
| Hosted ARM64 checked C with joinable workers. Source diagnostics and native execution. | A worker can take an owned slice, borrow a read-only slice, or share a bounds-checked atomic slice until join. The lowering trusts the POSIX spawn and join contracts. | Exclusive scoped captures, more atomic operations and targets, and lock guards. [SAF-014](#saf-014) |
| Vala `--checked-views`. Source diagnostics and native examples. | Last-use checking for read-only array views, direct call effects, and local string HashTable entry borrows. Array indexing and slicing are bounds-guarded. | Checked reference-counted object borrows, nullable dereferences, and cleanup through errors or suspension. [Vala regression tests](../../tests/test_vala.py) |
| Vala `--checked-views --pkg gio-2.0` native JIT. | Checked scalar signatures, owned integer arrays through resume and caught errors, and rejection of unowned views across yield. Guards check the starting thread at resume and destruction. | Qualify GIO cancellation acknowledgement, additional callback lifetimes, and more frame types. [SAF-026](#saf-026) |
| Hosted ARM64 checked C coroutine objects and TForth tasks through generated C. | Explicit serial resume and cancellation. C drops initialized owners in its opaque frame. TForth accounts for owners on both stacks. | Add checked C handle users and qualify TForth direct lowering and further targets. [SAF-026](#saf-026) |
| Ordinary C `--overflow-checks`. Hosted ARM64 and wasm runtime fixtures. | Guards for covered signed arithmetic and left shifts, divide and remainder faults, full-width shift counts, and integer conversions to signed destinations. | Cover floating-point-to-integer conversions and qualify x86-64 and RV64 runtime execution. [Arithmetic regression tests](../../tests/test_correctness_fixes.py) |
| TForth. Hosted ARM64 JIT and native executable fixtures, plus wasm scalar execution. | Static stack and ownership checks, runtime slice and ABI descriptor guards, and checked signed arithmetic and narrowing. | Foreign allocation provenance and effects remain trusted. Qualify runtime execution on additional native targets. [TForth regression tests](../../tests/test_tforth.py) |
| Checked Verilog scalar entry point. RTL emission and scalar simulation fixtures. | The verifier checks the supported scalar control flow before emission. | Run a bounded external-memory simulation and show that the failure path completes without issuing a memory request. [SAF-012](#saf-012), [SAF-015](#saf-015). |

For each claim promoted to release criteria, record a positive case, a
rejected or trapping case, and the flags and target used for each.
Execute runtime cases on the claimed target with optimization on and off.
For a failed guard, check that the protected operation and its side
effects are absent on the failure path. Keep emitted-code evidence
separate from runtime or RTL simulation evidence.

### Next implementation milestones

1. Extend [SAF-025](#saf-025) to floating-point-to-integer conversions and
   allocation size and offset arithmetic. Record execution and lowering
   evidence for each target in the [SAF-027](#saf-027) matrix.
2. Extend projected ownership to nested fields and explicit reborrows
   under [SAF-020](#saf-020). Use an object-valued GObject collection
   to qualify the distinction between retaining an element and borrowing
   it from the collection under [SAF-024](#saf-024).
3. Use the hosted ARM64 checked C worker as the reference for
   [SAF-014](#saf-014). Use its join-scoped shared loan tests, including
   a failed spawn and two simultaneous shared workers. The TForth owned handoff is available through generated C and Vala has
   a checked GLib worker adapter. Qualify TForth direct lowering and
   additional Vala captures.
4. Implement the first serialized, owned coroutine frame under
   [SAF-026](#saf-026). Vala verifies thread-affine resume and error cleanup through GIO. TForth verifies
   explicit resume and cancellation through generated C. Checked C exports hosted start, resume, and cancel functions. Add
   cancellation acknowledgement for GIO and checked C callers that consume
   frame handles directly.
5. Extend scoped worker captures to exclusive projections and shared
   references with richer lifetimes. Checked C has shared atomic slices.
   TForth has shared reborrows and checked splitting with disjoint
   mutable views. Qualify lock guards and synchronization on more
   targets under [SAF-013](#saf-013) and [SAF-014](#saf-014).
