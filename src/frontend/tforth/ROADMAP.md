# Typed Forth roadmap

## Current baseline

TForth checks declared stack effects and ownership before generated-C or
direct lowering. Owners and exclusive views are noncopyable. Each normal
path consumes or transfers its owners. Shared slices block writes while a
view can still be used. Releasing or transferring an owner requires
discarding its views. Slice allocation, indexing, and dynamic subslices
have runtime guards.
Compiled `S"` pushes a bounded, read-only character address and a byte count.
`TYPE` accepts that pair, `."` prints a literal, and `CR` starts a new line.
[Typed Forth guide](../../../docs/tforth/ownership.md) ·
[String example](../../../examples/tforth/strings.tforth) · [Frontend](forth.c)

## 1. Make common Core definitions portable

Use Forth 2012 Core as the first compatibility target. TForth currently
implements a typed subset with extensions such as checked arithmetic,
ownership, and C imports. Track coverage word by word before claiming
conformance or adding whole optional word sets.
[Core glossary](https://forth-standard.org/standard/core) ·
[Compliance and labeling](https://forth-standard.org/standard/label)

| Area | TForth today | Forth 2012 baseline |
| --- | --- | --- |
| Definitions | Required typed stack effect, lowercase C identifier names, forward calls, and recursion by name | Stack-effect comments are optional. The dictionary resolves Forth names, and `RECURSE` calls the current definition. [Colon definitions](https://forth-standard.org/standard/core/Colon) · [RECURSE](https://forth-standard.org/standard/core/RECURSE) |
| Flags and logic | `AND`, `OR`, `XOR`, and `INVERT` support booleans and cells. `bool>flag` and `flag>bool` convert explicitly. Control flow consumes `bool`. | A standard true flag has all bits set, `IF` branches on zero, and `AND` and `OR` operate bitwise on cells. [Flags and cells](https://forth-standard.org/standard/usage) · [IF](https://forth-standard.org/standard/core/IF) · [AND](https://forth-standard.org/standard/core/AND) |
| Numbers and output | Checked decimal, hexadecimal, binary, and ASCII character literals. `.` prints one decimal line. | Input supports `BASE`, radix prefixes, and character literals. Free-field `.` uses `BASE` and a trailing space. [Numeric input and output](https://forth-standard.org/standard/usage) |
| Program entry | Top-level code compiles into an implicit entry point, or an explicit `main ( -- i64 )` can supply an exit status. | The text interpreter executes words in interpretation state as it reads them. [Text interpreter](https://forth-standard.org/standard/usage) |

- [x] Add `2DUP` and `2DROP` with the existing ownership checks.
- [x] Add `1+`, `1-`, `0=`, `0<`, `2OVER`, `EMIT`, and `SPACE`.
- [x] Add `#`, `$`, `%`, and printable ASCII character literals.
- [x] Add bitwise cell operators and explicit conversions between `bool` and cell flags.
- [x] Add `NEGATE`, `ABS`, `MIN`, `MAX`, `/MOD`, `LSHIFT`, `RSHIFT`, `U<`, and `U.`.
- [x] Add `EXIT` with result and ownership checks, and `RECURSE`.
- [x] Add `BEGIN ... UNTIL`, `BEGIN ... AGAIN`, `DO ... LOOP`, `?DO`, `I`,
  `LEAVE`, and `CASE ... OF ... ENDOF ... ENDCASE`. Check data stack
  effects and live loans on back-edges and at joins.
- [x] Add `+LOOP`, `J`, and `UNLOOP` with checked counted-loop state at merges.
- [x] Add `NIP`, `TUCK`, `DEPTH`, `PICK`, `ROLL`, and compile-time `?DUP`.
  Dynamic indexed access requires a homogeneous stack of copyable values.
- [ ] Decouple dictionary names such as `print-string`
  and `empty?` from generated C symbols. Define how standard word lookup
  and inferred effects can coexist with explicit typed signatures and
  forward calls.
- [x] Add source-order `HEX` and `DECIMAL`, a checked output `BASE` cell,
  and single-cell pictured formatting. Preserve decimal-line output by
  default.
- [ ] Apply base changes to interactive token parsing in a full interpreter.
- [ ] Port relevant Annex F cases for each supported word. Run them
  with optimization enabled and disabled, and run shared examples on
  a reference Forth implementation. [Forth 2012 test suite](https://forth-standard.org/standard/testsuite)

## 2. Add checked Forth storage and interpreted input

- [x] Add `C@` and `CHAR+` for bounded character storage, and `CHARS`
  for converting character counts to address units.
  [Core character access](https://forth-standard.org/standard/core/CFetch) ·
  [CHAR+](https://forth-standard.org/standard/core/CHARPlus)
- [x] Add `C!` for bounded writable byte storage through an exclusive view.
- [x] Add `CONSTANT`, `VARIABLE`, `@`, and `!` with typed, initialized cells.
- [x] Add `2VARIABLE`, `2@`, and `2!` for typed scalar pairs.
- [ ] Track backing lifetimes before allowing borrowed string pairs in cells.
  [VARIABLE](https://forth-standard.org/standard/core/VARIABLE) ·
  [2@](https://forth-standard.org/standard/core/TwoFetch) ·
  [2!](https://forth-standard.org/standard/core/TwoStore)
- [x] Compile file-level words with one checked stack and an implicit entry
  point. Allow definitions and declarations between top-level expressions.
- [x] Demonstrate a persistent integer stack and a fixed word set in a
  TForth-written REPL. [REPL example](../../../examples/tforth/repl.tforth)
- [ ] Add a checked top-level interpreter over the same compiler and verifier,
  then expose it in the REPL. Keep its data stack across input lines and
  publish new definitions and stack changes after successful checking. Keep
  existing execution tokens tied to their definitions after redefinition.
- [x] Compile escaped `S\"` and counted `C"` literals and add bounded `COUNT`.
- [x] Add `KEY`, bounded `ACCEPT`, `SPACES`, `CHAR`, and `[CHAR]`.
- [x] Add owned file handles with basic open, create, read, write, line,
  position, size, flush, and close operations.
- [x] Add `FILE-STATUS`, `DELETE-FILE`, `RENAME-FILE`, and `RESIZE-FILE`.
- [x] Load source at file scope through `INCLUDE`, `REQUIRE`, and the
  literal forms of `INCLUDED` and `REQUIRED`. Resolve nested paths relative
  to the including file and retain file-specific diagnostics.
- [ ] Add interpretation semantics for `S"` after the interpreter can
  track how long transient input buffers live. Core defines compiled `S"`
  and `."`. The optional File-Access word set defines interpreted `S"`.
  Treat escaped `S\"` as a Core Extension and use `C"` for the standard
  counted-string representation.
  [Core S"](https://forth-standard.org/standard/core/Sq) ·
  [File-Access S"](https://forth-standard.org/standard/file/Sq) ·
  [Escaped literals](https://forth-standard.org/standard/core/Seq) ·
  [Counted literals](https://forth-standard.org/standard/core/Cq)
- [ ] Build on checked data space for `CREATE ... DOES>`. Explore
  `POSTPONE` after the compiler can represent execution and compilation
  semantics separately.
  [DOES>](https://forth-standard.org/standard/core/DOES) ·
  [POSTPONE](https://forth-standard.org/standard/core/POSTPONE)

## 3. Make the C boundary explicit

Native entry guards check slice and character address extents and overlapping
argument ranges. C callers still establish allocation extent, lifetime, allocator
compatibility, and aliasing outside the argument list. A TForth `extern`
declaration also trusts the resolved symbol to match its stated ABI and
preserve the lifetime of passed values. [C interop contract](../../../docs/tforth/interop.md#calling-c)

- [x] Require host opt-in and an `unsafe :` caller for raw imports. Propagate
  the unsafe requirement through word calls, including forward references.
- [x] Compare the shared slice ABI across generated-C and direct AOT and JIT
  with optimization enabled and disabled. Include empty and overlapping
  read-only views, descriptor failures, bounds, and guarded reads.
- [ ] Add host-approved, typed imports and checked foreign export interfaces.
- [ ] Use runtime-issued buffer handles or trusted adapters for checked
  foreign buffers. Define who owns the allocation, which allocator releases
  it, and how long each view stays valid.
- [ ] Test import signature mismatches and invalid handles alongside the
  existing descriptor guard tests.
  [Default safety contract](#13-verify-ownership-and-borrowing-on-the-same-graph)

## 4. Carry ownership and lifetimes through stack effects

Words accept owner and shared slice inputs. A private word can return one
`owned-slice` or one shared slice tied to an input. Returning multiple values
requires richer output effects.

- [x] Support one `owned-slice` result in internal TForth calls. Verify the
  transfer on every return and keep the result ABI private.
- [ ] Support multiple outputs. Verify that each returned owner transfers
  once and each remaining owner is consumed on every normal return path.
- [x] Add an input-tied shared result with `slice@name` in the stack effect.
  Check the declared input origin at exits and preserve the caller's origin.
  [Borrowed results](../../../docs/tforth/ownership.md#return-a-view-tied-to-an-input)
- [ ] Extend lifetime relationships to multiple outputs and reborrows.
  [Lifetime signatures](https://doc.rust-lang.org/reference/lifetime-elision.html)

## 5. Track ownership across control flow

At `THEN`, two branches can supply distinct `owned-slice` owners to one slot.
Loop back-edges can replace an `owned-slice` once the old owner is consumed.
Both forms require the changing allocations to have no views on either
stack at the join.

- [x] Verify distinct `owned-slice` transfers across `THEN` with both
  stacks free of views of the selected allocations.
- [x] Track possible origins for shared slices crossing `THEN` while the
  owners stay available.
- [x] Permit owner replacement on loop back-edges for `owned-slice` with
  no carried views of the changing allocation. Check both stacks in both
  compilation paths.
- [x] Follow shared slice views across both stacks and loop back-edges when
  deciding whether a write through the owner conflicts.
- [x] Compare the shared checked IR with TForth's slice subset and share the
  backward fixed-point solver. TForth retains its stack transfers and ownership
  checks. The checked IR currently requires cleanup for slice owners and does
  not accept an owner return.
  [Checked IR types](../../ir/checked.h) · [TForth loans](borrow.c)
- [ ] Infer changing sets of possible origins at loop back-edges and extend
  branch joins to more borrowed value types.

## 6. Add exclusive views and reborrowing

Shared borrows live while any view copy remains on the stack. Exclusive
views are currently local to the borrowing word.

- [x] Add noncopyable exclusive byte and slice views. Block
  conflicting owner and alias access while the view is live.
- [x] Consume a mutable slice view with `split-mut` and produce two disjoint
  exclusive views. Keep the owner borrowed through both views.
- [x] Support a shared reborrow while retaining its suspended mutable parent.
  Preserve its origin through shared results and respect disjoint siblings.
- [ ] Extend the rules to nested exclusive reborrows.
  [Borrow splitting](https://doc.rust-lang.org/nomicon/borrow-splitting.html)
- [x] Infer last use of shared slices across stack copies, calls, and control
  flow before a write through the owner.
- [ ] Extend last-use analysis to moves, releases, and other view types.
  [Inferred lifetimes](../../../docs/rfc/safetyplan.md#saf-010)

## 7. Extend typed stack composition

- [ ] Add generic stack effects and element-typed slices. Give generic `dup`
  a `Copy` constraint to preserve the ownership rule for user-defined types.
- [x] Bind input types through `LOCALS|` and allow `TO` on scalar locals.
- [ ] Add destructuring and owned locals. Moving an owner out of a local
  marks it unavailable.
- [x] Add `>R`, `R>`, and `R@` and their pair forms with a separate typed
  return stack checked at calls, joins, and exits.
  [Forth locals](https://forth-standard.org/standard/locals) ·
  [Forth return stack](https://forth-standard.org/standard/usage)
- [ ] Give `EXECUTE` an execution token carrying the word's stack effect.
  Use stack row variables for combinators that operate on values underneath
  their immediate arguments. Add quotations, `curry`, and `compose`.
  Capturing an owner moves it into the closure, and capturing a borrow
  bounds the closure's lifetime. A reusable combinator such as `each`
  requires a quotation that can legally run more than once.
  [Forth EXECUTE](https://forth-standard.org/standard/core/EXECUTE) ·
  [Stack effect row variables](https://docs.factorcode.org/content/article-effects-variables.html)

## 8. Add records, variants, and typed collections

- [ ] Add records and tagged variants with exhaustive matching. Start with
  whole-value moves and drop owned fields of the active variant. Extend to
  field moves once the checker tracks which fields remain initialized.
- [ ] Define `Option<T>` and `Result<T, E>` as ordinary variants. Use them for
  lookup, allocation, parsing, and I/O. Error propagation must transfer the
  returned error and drop locally owned values once on the exit edge.
  [Rust result types](https://doc.rust-lang.org/stable/core/result/)
- [ ] Build fixed arrays, growable `Vec<T>`, and `Map<K, V>` over checked
  storage. Distinguish borrowed lookup, copying a `Copy` element, and removing
  an owned element. Resizing, removing, and rehashing require exclusive
  access to the affected storage. Specify the state of the collection after
  allocation failure.
- [ ] Explore an opt-in tagged `Value` for interactive tools and
  schema-free data. It can hold text, numbers, arrays, maps, and explicitly
  typed callable values. Matching or checked conversion recovers the
  concrete type and its permissions. tyForth's first-class objects and
  Lua-style tables are useful models for this library.
  [tyForth object model](https://github.com/rthelen/tyForth#readme) ·
  [Lua values and tables](https://www.lua.org/manual/5.4/manual.html#2.1)

## 9. Build text and byte libraries on checked storage

`/STRING`, `COMPARE`, and `SEARCH` operate on the bounded byte ranges used by
`S"` and `TYPE`. Borrowed UTF-8 views and owned strings use the same bounds
and ownership checks.
[Forth TYPE](https://forth-standard.org/standard/core/TYPE) ·
[Forth String word set](https://forth-standard.org/standard/string)

- [x] Add `/STRING`, `COMPARE`, and `SEARCH` over length-delimited bytes.
- [x] Add validated `str` views and owned growable `string` values. Preserve
  embedded NUL and check code point boundaries when slicing. Endow derived
  views with the same borrow origin as their source.
  [Rust string representation and invariants](https://doc.rust-lang.org/std/primitive.str.html#representation)
- [ ] Carry explicit lifetimes for returned byte and text views in stack
  effects. Support ownership transfer for strings across word boundaries.
- [ ] Add `u8` and a checked size type for lengths and offsets. Check signed
  inputs before conversion and check allocation-size arithmetic before
  creating a buffer.
- [ ] Add split, trim, and Unicode scalar iteration on validated text.
  Add normalization and grapheme traversal as explicitly named operations
  if needed.
- [ ] Add a string builder with spare capacity for repeated appends.
- [ ] Preserve the current `cstr` literal surface during migration. Add an
  explicit conversion to a scoped C string that checks for interior NUL and
  allocates room for the terminator. Export length-aware foreign adapters
  for APIs that take pointer and length.

## 10. Add modules and separately checked interfaces

Use Forth wordlists as the model for named dictionaries and Factor
vocabularies as the model for explicit file-local imports.
[Forth search order](https://forth-standard.org/standard/search) ·
[Factor vocabularies](https://docs.factorcode.org/content/article-tour-vocabularies.html)

- [ ] Start with named modules, private definitions, explicit exports, and
  qualified or selective imports. Let two modules define the same word.
  Diagnose ambiguous unqualified calls and show the candidate modules.
- [ ] Resolve imports from declared source roots and check the dependency
  graph before compiling bodies. Start with acyclic imports and collect
  declarations within each module to preserve local forward calls and
  recursion. Keep initialization explicit if modules gain state.
- [ ] Share checked interfaces across JIT and object builds. Include stack
  effects, type identities, ownership and lifetime contracts, and ABI
  versions in interface metadata. Reject stale or incompatible interfaces
  before linking. Treat native bindings as explicit imports under the C
  boundary rules.
- [ ] Organize the first standard-library modules around `core`, `bytes`,
  `text`, `collections`, `io`, and `json`. Give I/O words typed stream or
  file handles and propagate read, write, and close errors through `Result`.

## 11. Use JSON as a standard-library milestone

- [x] Parse complete JSON from a bounded character address and length. Expose
  byte offsets for syntax errors, source spans, and value kinds. Check UTF-8,
  escaped surrogates, and nesting depth. Run the same parser source in Gforth.
  [JSON library example](../../../docs/tforth/io.md#json)
- [ ] Build an owned document parser over length-delimited bytes. It should
  return a recoverable error with a byte offset and error kind. Parse full
  number tokens and preserve their decimal text for checked integer or
  floating-point conversion. Support array traversal, object lookup,
  scalar access, and serialization. Represent a missing key separately
  from JSON `null` and wrong-type access.
- [ ] Follow RFC 8259 grammar and document the Unicode and duplicate-key
  policy. Start with UTF-8, reject unpaired surrogate escapes, and reject
  duplicate keys after decoding their escapes. Set explicit limits on
  nesting and allocation. Clean up the partial document after syntax,
  limit, or allocation failures.
  [JSON grammar and interoperability](https://www.rfc-editor.org/rfc/rfc8259.html) ·
  [I-JSON profile](https://www.rfc-editor.org/rfc/rfc7493.html)
- [ ] Keep `JsonDoc` as the owner and tie `JsonRef<'doc>` and returned text
  views to its lifetime. Later add a borrowed parser that can point
  unescaped strings into the input and owns storage for decoded strings.
  Keep the input live for the borrowed document. Add pull-based streaming
  with event views tied to each buffer borrow, plus typed decoding to
  records and variants once the document API is exercised.
  [Serde deserializer lifetimes](https://serde.rs/lifetimes.html)
- [ ] Review CFabric's existing TypeScript JSON code for test cases and
  reusable parsing logic. Its public API takes UTF-16 strings and returns
  TypeScript runtime values. Use TForth byte offsets and recoverable errors
  in the TForth interface. [TypeScript JSON implementation](../ts/ts_json.c)

Illustrative stack effects use provisional word and type names. `json-get`
borrows its key only for lookup. The result remains tied to the document.

```text
str-slice   ( str<'a> usize usize -- Result<str<'a>, TextError> )
json-parse  ( bytes<'input> -- Result<JsonDoc, JsonError> )
json-root   ( &'doc JsonDoc -- JsonRef<'doc> )
json-get    ( JsonRef<'doc> str<'key> -- Result<Option<JsonRef<'doc>>, JsonTypeError> )
```

## 12. Compile verified stack effects directly to native code

TForth already erases the Forth data stack and user return stack for fixed
stack effects. The frontend tracks both as vectors of typed values, refers
to them as C locals or parameters, and emits parallel assignments at control
flow joins. The C frontend then lowers to the CFabric netlist. Native code can
still need call frames, register spills, addressable locals, and ABI argument
slots. Statically known stack effects let us erase the stack machinery while
computations on runtime inputs still execute normally.
[TForth frontend](forth.c) · [Generated C pipeline](../c/c_pipeline.c)

### ARM64 baseline

On macOS ARM64 at `cbc071b`, `otool -tvV` showed the following instruction
counts per word in Mach-O objects. Counts include the entire function body,
including cold trap paths. They measure code size on one target.

| Probe | Instructions | What the disassembly shows |
| --- | ---: | --- |
| `less`, CFabric TForth, default and `-O0` | 6 | Frameless leaf. `SWAP`, `>R`, and `R>` emit no stack loads or stores. The result is normalized twice. |
| `shuffle`, CFabric TForth, default and `-O0` | 111 | Two wrapping operations expand into signed-bit reconstruction with redundant overflow guards, a frame, and cold diagnostic paths. |
| `shuffle`, equivalent unsigned C, CFabric `--overflow-checks` | 4 | A register move, add, subtract, and return. The existing backend already emits compact modulo arithmetic. |
| `shuffle`, equivalent unsigned C, Apple Clang 21 `-O2` | 3 | Add, subtract, and return. |

After the wrapping-arithmetic fix, the TForth `shuffle` probe emits four
instructions with and without optimization, with no frame or trap path.

The TForth objects matched their C reference expressions on 81 pairs of
boundary inputs in each optimization mode. In `sum_slice`, the emitted loop
still checks the slice pointer and both index bounds before each load. A proof
that the counter starts at the slice length and decrements only when positive
would establish `0 <= index < length`. The entry contract already requires a
nonnull pointer for a nonempty slice. The accumulator can still overflow on
arbitrary data, so its checked addition needs a trap path.
[Sum example](../../../examples/tforth/sum.tforth) · [TForth regression suite](../../../tests/test_tforth.py)

Reproduce the two scalar probes from the repository root.

```sh
probe_dir=$(mktemp -d)
printf '%s\n' ': less ( i64 i64 -- bool ) swap >r r> < ;' > "$probe_dir/less.tforth"
printf '%s\n' ': shuffle ( i64 i64 -- i64 ) swap >r 5 wrap+ r> wrap- ;' > "$probe_dir/shuffle.tforth"
printf '%s\n' 'unsigned long long shuffle(unsigned long long a, unsigned long long b) { return b + 5ULL - a; }' > "$probe_dir/shuffle.c"
for word in less shuffle; do
    ./cfabric -c -o "$probe_dir/$word.o" "$probe_dir/$word.tforth"
    ./cfabric -O0 -c -o "$probe_dir/$word-o0.o" "$probe_dir/$word.tforth"
done
./cfabric --overflow-checks -c -o "$probe_dir/cfabric-c.o" "$probe_dir/shuffle.c"
clang -O2 -c -o "$probe_dir/clang-c.o" "$probe_dir/shuffle.c"
otool -tvV "$probe_dir"/*.o
```

### Lowering and optimization

Use a typed control-flow graph for checking and value flow. Within a basic
block, `SWAP`, `ROT`, and the return stack words manipulate compile-time value
IDs. `DUP` reuses a value ID after checking copyability. Join blocks take
typed arguments for live values that differ by predecessor. Back-edges pass
the next iteration's values. Lower edge arguments as parallel copies into
netlist destinations, coalescing copies and preserving cycles such as a swap
of two loop-carried values. Represent changing scalar locals with block
arguments or promote them to single assignment after building the graph.

Ertl's RAFTS compiled Forth through data-flow graphs and SSA. Factor used SSA,
unboxing, copy coalescing, and modular arithmetic optimization while retaining
its dynamic stack conventions. Wasmtime's Cranelift translator shows how
typed stack code maps to blocks with explicit parameters and sealed
predecessors. Gforth's stack caching is useful where an interpreter actually
maintains a runtime stack. [RAFTS](https://bernsteinbear.com/assets/img/ertl92.pdf) ·
[Factor compiler paper](https://factorcode.org/littledan/dls.pdf) ·
[Wasmtime translator](https://docs.wasmtime.dev/api/src/wasmtime_internal_cranelift/translate/func_translator.rs.html) ·
[Cranelift IR](https://github.com/bytecodealliance/wasmtime/blob/main/cranelift/docs/ir.md) ·
[SSA construction](https://publikationen.bibliothek.kit.edu/1000038481) ·
[Gforth stack caching](https://gforth.org/manual/1.0/Stack-caching.html)

| Approach | Role in TForth |
| --- | --- |
| Improve generated C | Targeted fixes can recover the wrapping-arithmetic win and give the direct path a stronger baseline. C remains a useful differential reference during migration. |
| Lower verified operations to CFabric's netlist | Preferred production path. Reuse register allocation, object output, and existing optimizations. Keep the typed CFG compact and preserve operation semantics until guards and cleanup are lowered. |
| Compare with Clang/LLVM or Cranelift | Use matched kernels to measure code quality and compilation cost. Consider an alternate backend only if it fills a measured gap worth its integration and target costs. |

- [x] Add an opt-in direct scalar path with wrapping and checked add,
  subtract, and multiply, comparisons, branches, loop back-edges, narrowing,
  and direct calls. Report the TForth source line on native arithmetic traps.
  [Direct scalar compilation](../../../docs/tforth/build.md#direct-scalar-compilation)
- [x] Add direct division, remainder, and logical shifts with explicit fault
  checks. Compare native and WebAssembly results with the generated-C path.
- [ ] Keep internal calls typed. Use the existing scalar ABI initially and
  represent multiple results in the graph before choosing their machine ABI.
  Use the platform ABI for foreign adapters. Validate descriptors at foreign
  entry points and use verified descriptor facts at internal calls. Inline
  small words and specialize on constants with a code-size budget. Allow tail
  calls when the ABI matches and the caller has no pending cleanup.
- [ ] Lower literal `PICK` and `ROLL` as value selection and permutation.
  Lower runtime indices over statically bounded, compatible slots as guarded
  selects or branches. A typed `EXECUTE` can compile to an indirect call
  with a fixed effect. Keep runtime source evaluation as an explicit checked
  interpreter service. Compiled batch words with fixed effects need no
  interpreter or persistent operand stack.
- [x] Lower bounded read-only slice inputs and indexed loads directly. Prove
  the countdown invariant in `sum_slice` and omit its per-element bounds
  guard with optimization enabled. Keep the guard on unproven accesses.
- [x] Lower local exclusive slice borrows and bounded `slice!` stores directly.
  Verify that a program can fill an owned slice and pass a shared view to
  `sum_slice` on both compilation paths.
- [ ] Extend guard elimination with dominating range facts and immutable extents.
  Treat traps, allocation, release, I/O, and unknown calls as effects.
  Invalidate facts on calls or mutations that can change the backing storage
  or extent. Pass alias facts to the optimizer only for the verified access
  range and loan lifetime. If evaluating LLVM, prove its `noalias`, `nsw`,
  and `inbounds` contracts independently. [LLVM language reference](https://llvm.org/docs/LangRef.html)

## 13. Verify ownership and borrowing on the same graph

Make memory safety the default contract for TForth. Safe code must use
initialized storage, respect allocation lifetimes and bounds, and prevent
overlapping conflicting access. Integer-to-pointer conversion and unchecked
foreign imports belong at an explicit unsafe boundary. A safe native import
needs a host-approved typed contract for effects, capture, and ownership
transfer. A raw pointer and length check cannot establish a foreign
allocation's true extent, lifetime, or allocator. Use trusted adapters or
runtime-issued handles for that boundary. Apply the same rules to AOT, JIT,
and checked REPL definitions before admitting them for execution. Safe
concurrency requires verified ownership transfer and synchronization rules
before it can expose mutable state across threads.
[C interop contract](../../../docs/tforth/interop.md#calling-c)

| Model | What to use in TForth |
| --- | --- |
| Austral's lexical regions | A small starting contract with noncopyable resources and explicit borrow ends. It gives the first verifier predictable rules while loans remain local to a word. [Austral spec](https://austral-lang.org/spec/spec.html) |
| Rust's non-lexical lifetimes (NLL) | Infer loan ends from uses along control flow and use declared lifetimes at word boundaries. Stack permutations preserve identity. Copies of a shared view contribute their own uses. [Rust compiler guide](https://rustc-dev-guide.rust-lang.org/borrow-check/region-inference.html) · [Oxide](https://arxiv.org/abs/1903.00982) |
| Polonius Alpha | Propagate possible loans through origins at individual program points. This can admit a conditional borrowed return while allowing a mutation on the other branch. Rust enabled Alpha on nightly in August 2026. A November preprint verifies a forward formulation on a core subset. Add this precision when TForth has concrete false rejections that need it. [Rust tracking issue](https://github.com/rust-lang/rust/issues/160456) · [Verified Polonius preprint](https://arxiv.org/abs/2611.06319) |
| RustBelt and Tree Borrows | Use RustBelt as a model for stating what trusted adapters owe safe callers. Tree Borrows models unsafe pointer accesses and helps explain when optimizations can rely on alias rules. The TForth static checker can start with ordinary shared and exclusive loans. [RustBelt](https://people.mpi-sws.org/~dreyer/papers/rustbelt/paper.pdf) · [Tree Borrows](https://plf.inf.ethz.ch/research/pldi25-tree-borrows.html) |

- [x] Share the backward liveness solver with checked IR. TForth uses its
  own stack transfers and checks last use of shared slice views before a
  write through the owner. Its call, owner cleanup, and result rules need
  different operations from the current shared checked IR.
  [TForth loans](borrow.c) · [Checked IR types](../../ir/checked.h)
- [x] Support a single private owner result or a shared slice result bound
  to a declared input. Check each return and propagate the caller's origin
  through calls and bounded subslices.
  [Ownership guide](../../../docs/tforth/ownership.md#return-a-view-tied-to-an-input)
- [x] Carry possible owners for shared slices through `THEN`, subslices,
  and input-tied calls. Reject a conflict on any possible origin.
- [ ] Infer changing loan origins across loop back-edges. Define when
  creating a new owner at a repeated loop site invalidates old loans.
- [ ] Extend last-use checking to moves, releases, and other view types.
  Preserve source locations for the loan and its next use so diagnostics
  can explain why a conflict occurs. Keep the explicit drop rules until
  each operation is represented in the analysis.
- [ ] Add reborrows with parent suspension and a checked split operation
  that proves child ranges are disjoint. Verify any richer lifetime
  relationships before letting views escape into variables or closures.
- [x] Compare descriptor guards, dynamic bounds, and conditional loads on
  generated-C and direct native paths with and without optimization.
  [TForth regression suite](../../../tests/test_tforth.py)
- [ ] Specify the meanings of copy, move, loan creation, invalidation, and
  cleanup in an executable reference model for the checked subset. Compare
  accepted programs against optimized and unoptimized builds. Include
  observable traps and I/O in the comparison. Bounded translation validation
  is a model for testing targeted rewrites. [Alive2 paper](https://web.ist.utl.pt/nuno.lopes/pubs/alive2-pldi21.pdf)

### Threads and coroutines

- [x] Support hosted ARM64 workers and unique join handles through generated C.
  Transfer an owned slice on successful spawn and preserve it on failure.
  Verify both stacks and every normal exit.
- [ ] Qualify direct lowering and admit scoped shared worker loans.
  [Shared thread contract](../../../docs/rfc/safetyplan.md#saf-014)
- [x] Add serialized stackless suspension through generated C. Save both
  stacks in a typed task frame and consume the handle on completion or
  cancellation.
- [ ] Qualify direct lowering, more frame value types, and loans across
  suspension.
  [Shared coroutine contract](../../../docs/rfc/safetyplan.md#saf-026)

## Acceptance tests

Use `strings.tforth` as the initial example shared with a reference Forth.
Cover empty strings, embedded NUL in byte buffers, and checked `TYPE` counts.
The next Core milestone should run a `DO ... LOOP` using `I` and `LEAVE`,
a recursive definition using `RECURSE`, and a reader for a stored character
address and length. Add rejection cases for out-of-bounds character access,
uninitialized cells, and a stored address that outlives its backing memory.

The first ownership milestone should cover a word returning a fresh owner,
a branch selecting an owner, a loop replacing an owner, and a helper returning
a view tied to a caller-owned input. Pair those with rejection cases for
dropping either possible owner while a merged view is live, carrying a stale
view across a loop back-edge, and returning a view into a local allocation.
Run the cases with optimization enabled and disabled.

After that milestone, build a small CLI that reads a UTF-8 JSON file, selects
an array of objects, and prints one field per row through a separate TForth
module. This exercises length-aware input and output, owned results,
borrowed fields, typed iteration, module interfaces, and error cleanup
together. Build the first version with explicit loops and an owned JSON
document. Use it to compare the later quotation, typed decoding, and
borrowed parsing APIs. Give each layer focused tests as well.

- **Text.** Preserve empty views and embedded NUL bytes in length-aware
  operations. Reject invalid UTF-8, splits inside a multibyte character, and
  interior NUL when converting to `cstr`.
- **Modules.** Resolve same-named words with qualification. Reject ambiguous
  imports, access to private words, dependency cycles, and stale interfaces.
- **JSON.** Round-trip nested documents, decode surrogate pairs and escaped
  NUL, and test malformed or truncated input, duplicate decoded keys,
  numeric overflow on conversion, and resource limits. Check cleanup on
  injected allocation failure. Reject retaining a document view after its
  owner is dropped.
- **Stack composition.** Reject a copied owner inside a record, a callable
  with the wrong stack effect, and a closure that outlives a captured view.
  Verify early exits and error propagation drop owned values once.

Run `make test-tforth` for native output, ABI guards, and WebAssembly
arithmetic coverage. Expand runtime coverage across hosted targets,
including RV64 as runners become available.
[TForth regression suite](../../../tests/test_tforth.py)

For direct AOT, disassemble the scalar probes and verify there is no operand
stack traffic or overflow trap on `shuffle`. Compare generated C and direct
lowering with optimization on and off for recursive calls, loops with cyclic
edge copies, dynamic indexed stack access, checked arithmetic failures, and
bounded memory operations. Record per-word code bytes, compile time, and
runtime for scalar kernels, `sum_slice`, and a multiword fixture. Use a C
baseline with the same overflow and bounds semantics. Start with hosted
ARM64, repeat on x86-64, and use WebAssembly to check portable scalar behavior.

The shared slice tests cover a borrow ending on one branch and an
overlapping access while a copy remains live, including a copy on the return
stack and a use in a later loop iteration. Extend the cases to nested exclusive
reborrows, overlapping versus disjoint
splits, stale views after release or resize, and cleanup on every normal exit
including recoverable error returns. Test that safe imports reject mismatched
signatures and invalid handles. Runtime tests should also cover valid inputs
whose bounds or arithmetic cannot be proved statically and invalid inputs
that must still trap after optimization.
