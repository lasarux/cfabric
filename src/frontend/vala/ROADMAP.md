# Vala compatibility roadmap

Use `valac 0.56.19` as the initial conformance reference. Compare which
programs compile, their behavior, and their interoperability with C and Vala
libraries under the GObject and POSIX profiles. Track features from newer
releases against their own version.

The frontend lowers Vala directly to CFabric's shared netlist and native
backends. Keep `make FRONTENDS=vala` buildable and keep tests for the CLI and
embedding API. The [frontend guide](../../../docs/vala.md) documents how to use
the implemented features.

## Current baseline

### Done

Each item is complete for the scope described. Broader compatibility work
appears in [Remaining work](#remaining-work).

- [x] **Build and CLI.** The Vala frontend builds on its own. Vala options
  appear under `--help-vala` only when the frontend is compiled in. Shared
  package resolution stays available through `--pkg`. The library exposes
  `cf_compile_vala()` and `cf_compile_vala_with_profile()`.
- [x] **Source units and semantics.** Multiple `.vala` files share
  declarations and keep file-local imports. The frontend checks definite
  assignment and member and signature visibility. It supports inferred
  locals, constants, namespaces, multiline strings and templates, default
  arguments, enums and flags, common control flow, and specialization of
  top-level generic functions with explicit type arguments.
- [x] **Mutable namespace fields.** Source units share top-level and
  namespace fields. Scalar and struct fields support constant initializers,
  and owning references can be assigned at runtime.
- [x] **Main blocks.** File-scope statements form an implicit void entry
  point. A block with `yield` uses the GObject async entry path.
- [x] **Source contracts.** Functions, constructors, and virtual or abstract
  methods support `requires` and `ensures`. The compiler diagnoses provable
  violations and emits runtime checks for contracts it cannot resolve
  statically.
- [x] **Assertions.** Both profiles support `assert` with their runtime
  diagnostics. GObject also supports the terminating `assert_not_reached`.
- [x] **Structs, classes, and interfaces.** Struct methods use a typed
  receiver. Classes support inheritance, virtual and abstract methods and
  properties, explicit base calls, constructor and destructor chaining,
  and nested types. Interfaces support prerequisites, default and abstract
  members, and interface-qualified implementations. Class and interface
  references support runtime `is` and `as` tests.
- [x] **Generic GObject classes.** Source classes with type parameters share
  their GType across instantiations. Fields, constructors, and instance
  methods use the type, copy, and destroy metadata supplied for each
  instance. Source subclasses can fix or forward generic base arguments.
  Virtual and abstract methods can be overridden using substituted signatures.
  C and `valac` clients exercise exported hierarchies, and CFabric also
  consumes their `valac`-generated VAPIs.
- [x] **Generic GObject interfaces.** Source implementations can specialize
  or forward interface type arguments. Calls use the substituted signature
  and the erased interface ABI. Default methods can load instance metadata
  through `[GenericAccessors]`.
- [x] **Class storage and construction.** Static fields, properties, and
  initialization are supported. In the GObject profile, `class` fields and
  `class construct` use per-type storage and initialization for GObject and
  fundamental classes. Class-bound methods use the receiver's runtime class
  and can be called from class initialization or bound to an instance.
  Class-bound properties support default and custom accessors. Qualified
  access uses the named class and instance access uses its runtime class.
  GObject construction supports named properties via
  `Object (...)` and instance `construct` blocks. Scoped and unscoped locks
  work for supported instance and static members.
- [x] **Native GType integration.** Source GObject subclasses, fundamental
  classes, and supported interfaces register their GTypes and use native
  layout, dispatch, and lifetime operations. GObject classes register
  supported public properties, including construction properties and
  change notifications. String-array properties use `G_TYPE_STRV` for native
  access and construction. Source enums and flags register GTypes for
  `typeof`, native properties, and signal signatures.
- [x] **Errors.** The GObject profile supports typed catches, `finally`,
  rethrows, and the native `GError **` convention. Public error domains
  expose a quark getter and an enum GType getter with code names, nicknames,
  and values. `typeof (Domain)` yields the boxed `GError` type. The POSIX
  profile accepts error domain constants and rejects exception syntax.
- [x] **Signals.** Supported signals can return scalar, string, pointer,
  or GObject values. Source signals support default handlers, virtual
  handler overrides, detail selectors, and `.connect()` and
  `.connect_after()` with lambdas and named handlers. Named handlers can
  receive the sender or omit trailing parameters. Bound GObject handlers
  are disconnected when their targets are destroyed. Named handlers can
  also be disconnected explicitly, with an optional detail selector.
  Imported GObject classes support
  `notify["property"]` and typed `GLib.ParamSpec` handler arguments.
  Native C tests cover registration metadata and emission.
- [x] **Delegates, boxes, and managed structs.** Source delegates support
  named functions, bound methods, and shared lambda captures. Calls to native
  APIs support targetless, borrowed, retained, and one-shot callbacks, as
  well as stateful delegates passed by `ref` or `out`. Native GObject
  virtual calls and overrides support owned and borrowed delegate results.
  Both profiles support
  nullable scalar and supported struct boxes. Structs can own strings,
  objects, delegates, and boxes, with copy and cleanup on assignment and
  supported `ref` and `out` calls.
- [x] **Async entry points and dispatch.** The GObject profile with GIO
  supports `.begin()`, `.end()`, `yield`, error propagation, and resumption
  via idle or timeout callbacks. Source virtual and abstract async methods
  dispatch through classes and GObject interfaces. An `async main` can
  return `void` or `int` and take `string[] args`.
- [x] **Arrays, iteration, and collections.** Rectangular multidimensional
  arrays support row-major indexing and iteration with checked bounds.
  One-dimensional arrays also support slicing and append. Arrays of strings and
  retainable objects manage their elements on assignment, slicing, overwrite,
  and cleanup, including arrays received from native bindings. Object arrays
  support nullable elements and upcasts of the element type. Source struct
  arrays preserve managed fields on copy and cleanup. Arrays of nullable
  scalars and supported structs copy and release each element's box.
  Namespace, instance, static, class, and struct array fields preserve their
  lengths and ownership through assignment and append. Array properties
  support automatic and custom accessors, borrowed and owned getters,
  ownership-taking setters, and virtual dispatch. An `owned` array argument
  transfers storage to the callee and supports explicit moves.
  Array `ref` and `out` parameters pass both the data pointer and length by
  reference. Failed calls leave the caller's `out` array unchanged.
  `foreach` supports
  arrays, supported collections, `size` with `get(index)`, and
  `iterator()` with `next()` and `get()` or nullable `next_value()`.
  Supported GLib collections include `HashTable`, `List`, `SList`, `Queue`,
  and `GenericArray`. Gee support includes `ArrayList` and `HashMap`.
  These collections retain GObject elements.
- [x] **VAPI discovery and imported dispatch.** `--pkg` resolves `.pc`
  metadata and loads installed VAPIs and their `.deps`. `--vapidir` adds
  binding search paths. Supported bindings cover opaque compact handles,
  registered enums and flags, GObject classes and interfaces, signals, and
  native calls. Supported native array results use either explicit lengths
  or zero terminators. Counted results support `array_length_pos` and
  common signed, unsigned, and pointer-sized length types. Virtual slots
  marshal counted and zero-terminated results across both
  C and Vala implementations. Ordinary native
  record parameters use a copy of the value, and record results use
  caller-allocated storage. `[SimpleType]` records passed by value use a
  hosted C header bridge, with fixtures for packed, floating-point, and
  larger records. The ordinary record fixture covers a managed string
  field and the trailing error argument. Fixtures
  implement `GLib.Initable` and override a GTK class
  vfunc using an offset derived from installed headers.
- [x] **Shared-library outputs.** Hosted ARM64 builds emit C headers, VAPIs,
  and GIR for public enums, flags, and error domains, supported functions,
  and opaque GObject classes with supported constructors, methods, property
  accessors, and GType getters. Functions and methods returning supported
  arrays export an optional length output and record ownership in GIR.
  Exports returning borrowed delegates use a single optional target output
  and describe it in C headers, VAPIs, and GIR.
  Exported owned and unowned delegate `ref` and `out` parameters expose
  their corresponding callback and target addresses in all three formats.
  The fixtures compile the GIR and run C, CFabric Vala, and `valac`
  clients against the generated library when the corresponding tools
  are installed.
- [x] **Runtime profiles and checked views.** GObject and POSIX have
  separate runtime defaults and conditional symbols. POSIX can explicitly
  import native packages. CFabric's optional `--checked-views` mode checks
  the lifetime of borrowed local integer array views and supported local
  `HashTable<string,string>` entries, including last-use mutation and
  borrowed results from direct calls.

## Remaining work

| Area | Work needed for parity |
| --- | --- |
| Source syntax and declarations | Cover remaining acceptance, visibility, and diagnostic differences exposed by the upstream suite. |
| Generic types | Add generic methods, inferred type arguments, imported generic interfaces, subclassing of imported generic classes, and support for boxed arguments and compound signatures involving type parameters. Compare generic property overrides and expand use of instantiated generic types in imported declarations. |
| Arrays and ownership | Extend array ownership to elements without a retain operation where supported. Compare nullable-reference behavior with `valac`. |
| GLib and Gee collections | Add more containers, boxed value types, and callback-based operations. Verify key and element ownership for mutable entries and iterator results. |
| GType, properties, and signals | Add native interface properties and more property types. Extend signal marshalling to arrays, records, and boxed values. Support delegate-valued handlers. |
| Native delegates and aggregate ABI | Add aggregate and array callback signatures and owning array captures. Verify managed struct layouts and ownership across C and Vala, including by-value records. Support native result arrays whose elements require ABI conversion or managed ownership. Extend public variadic signatures to types that require ABI adaptation. |
| Async | Support suspension inside larger expressions and through more callback forms. Extend async signatures to arrays, records, delegates, and `ref` and `out` parameters. Cover imported async virtual methods and the associated start and finish ABI. |
| VAPI and imported APIs | Complete `[CCode]` argument, receiver, array length, callback target, and ownership handling. Resolve native constants, external fields, macros, and inline APIs exposed by bindings. Use GIR metadata where needed and support availability annotations, dynamic objects, and D-Bus generation. Broaden imported interface and vfunc coverage across packages and hosted targets. |
| Library exports | Extend C headers, VAPIs, and GIR to structs, interfaces, signals, async methods, and class-bound methods and properties. Cover more delegate signatures and export returned arrays whose elements need native ABI conversion or managed ownership. Cover more parent types, native subclassing, and virtual override declarations in generated headers. |
| Runtime and target coverage | Audit implicit packages, predefined symbols, and runtime calls against each reference profile. Extend libc-only link checks across supported hosted targets. Qualify runtime-independent WebAssembly and Verilog separately from native features that require GLib or GIO. |

The opt-in checked view subset is a CFabric extension. Broader ownership
verification is tracked in the [optional safety verification RFC](../../../docs/rfc/safetyplan.md).

## Implementation order

1. Extend native ABI lowering alongside C fixtures for aggregates, callbacks,
   and imported interfaces. Keep the existing GLib and GTK vfunc fixtures
   passing.
2. Apply that ABI coverage to properties, signals, async methods, and
   shared-library exports. Exercise both callers and implementations across
   the C and Vala boundary.
3. Extend generics and aggregate ownership with tests for copying,
   destruction, mutation, and aliasing. Add reference fixtures for the
   missing source syntax and semantic checks.
4. Run conformance comparisons as each area lands. Record remaining failures
   by version, profile, package, and target ABI.

## Checked threads and coroutines

- [x] Check the exclusive handoff of a local integer array to a named
  joinable GLib worker, then return its scalar result to the caller.
- [ ] Qualify retained payloads, shared captures, and context affinity.
  [Shared thread contract](../../../docs/rfc/safetyplan.md#saf-014)
- [x] Check owned integer arrays and unowned views across GIO idle suspension
  and yielded checked calls. Cover error propagation into a checked catch,
  and guard resume and frame destruction with the starting thread identity.
- [ ] Qualify GIO cancellation acknowledgement, additional callback
  lifetimes, and more capture types.
  [Shared coroutine contract](../../../docs/rfc/safetyplan.md#saf-026)

## Conformance criteria

- [x] The [focused Vala suite](../../../tests/test_vala.py) compares selected
  acceptance, rejection, and execution cases with `valac`. It covers both
  profiles, tests the embedding API, runs native link fixtures on hosted
  ARM64, and includes a scalar WebAssembly smoke test.
- [x] The suite builds [gtkhello.vala](../../../examples/vala/gtkhello.vala)
  with the stock GTK 4 VAPI when available. It also exercises GIO interface
  implementation, GTK vfunc overrides, and async calls that report errors.
- [x] The focused suite passes on macOS ARM64 in the default and Vala-only
  builds. The C-only build passes the Vala help gating checks and skips
  the Vala compiler tests.
- [ ] Run the full pinned upstream suite. Record accepted and rejected
  programs, diagnostics, and observable results for both profiles. Keep
  test skips visible by host and optional package.
- [ ] Run the native interoperability matrix on each claimed hosted target.
  Cover C and `valac` libraries called from CFabric and generated
  CFabric libraries called from C and `valac`. Include managed records,
  arrays, virtual dispatch, signals, delegates, async calls, and error
  propagation in each applicable direction.
- [ ] Run the frontend build matrix on the other supported hosts. Verify
  that plain POSIX executables link without GLib unless a GLib package is
  selected explicitly.

## References

- [Vala Reference Manual](https://gnome.pages.gitlab.gnome.org/vala/manual/index.html)
- [Vala runtime profiles](https://docs.vala.dev/tutorials/main/04-00-advanced-features/04-15-profiles.html)
- [Vala asynchronous methods](https://docs.vala.dev/tutorials/main/04-00-advanced-features/04-08-asynchronous-methods.html)
- [GNOME Vala 0.56 release archives](https://download.gnome.org/sources/vala/0.56/)
