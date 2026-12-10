# Native V frontend

CFabric compiles V directly to its netlist. The shared optimizer and native
backends produce JIT code and object files. Hosted executable builds link
those objects with the platform linker.

## Run a program or test

Build CFabric with `make` or select the standalone frontend with
`make FRONTENDS=v`. Run these commands from the repository root.

```sh
./cfabric examples/v/hello.v
./cfabric -c -o /tmp/cfabric-v-hello.o examples/v/hello.v
./cfabric -o /tmp/cfabric-v-hello examples/v/hello.v
/tmp/cfabric-v-hello
./cfabric examples/v/control_flow.v
./cfabric examples/v/control_flow_test.v
make test-v
```

Use `--lang=v` for inline source or for a file with another extension.
Programs use a parameterless `fn main()`. For a `_test.v` file, CFabric
generates an entry point that calls the parameterless `test_*` functions in
source order. It runs `testsuite_begin` and `testsuite_end` when present.
Assertions stop a failing run with exit status 1.

## Supported control flow

- `if`, `else if`, `else`, short-circuit `&&` and `||`, and `match`
  with scalar subjects, multiple patterns, inclusive integer ranges, and
  boolean exhaustiveness. Branches can produce values or exit early.
- Bare, condition, and C-style `for` loops, including parallel assignment
  in an initializer or post clause. `for … in` supports half-open integer
  ranges, read-only int arrays, and string bytes. Array and string loops
  can bind the index and value. `break` and `continue` can name an outer loop.
- `return`, lexical `defer`, function-scope `defer(fn)`, and function-local
  `goto` inside `unsafe`. Ordinary deferred blocks run on structured exits
  from their scope. The compiler evaluates return expressions before cleanup.
  `exit` and `panic` terminate execution, with panic recovery still pending.
- Compile-time `$if` and `$else` in declarations, statements, and value
  expressions. Conditions can use platform and architecture flags, the
  `test` flag, and boolean operators. Compiler-specific and custom flags
  are future work.

The frontend supports functions with `int`, `bool`, `f32`, `f64`, and
literal-backed `string` values, plus local read-only int arrays. Strings
use a C-compatible representation within this subset. String `println`
calls libc's `puts` through the C ABI.

Pass an application directory to compile its V files together. Local
imports resolve from the nearest directory containing `v.mod`. Qualified
calls respect module visibility, and `alias.v` can redirect an import
through `@VMODROOT`, including for nested modules.
The package named in `v.mod` can keep its own sources in `base_url`, as
VTK does with `lib/`. Package-qualified submodules resolve from the checkout root.
An unresolved local `math` import can use the native implementations of
`sqrtf`, `sqrt`, `abs`, `min`, `max`, and `is_finite`.
Structs with scalar fields support literals, field reads, value parameters
and returns, methods, and overloaded binary `+` and `-`. The internal
calling convention copies struct values into the callee's frame and
returns them into caller-owned storage.

## v3d integration

The Vec3 probe compiles the original `lib/v3d/vector.v` and resolves the
repository's `v3d/alias.v` through the local module loader. It exercises
vector arithmetic, dot and cross products, length, and normalization.

```sh
python3 tests/test_v.py --v3d ~/prg/v3d
```

The complete renderer also needs standard-library imports, writable
fields and arrays, reference receivers, option and result values, and
generic presenter functions.

## Upstream tests

Run the selected upstream fixtures from a V source checkout.

```sh
python3 tests/test_v.py --vroot /path/to/v
```

The test runner executes the files listed in `tests/test_v.py` directly
from `vlib/v/tests`. Running the full suite will require broader language
and library support, module resolution, and support for the upstream test
tools. [V test suite guide](https://github.com/vlang/v/blob/master/TESTS.md)

## Next milestones

1. **Control flow over more types.** Add option and result representations
   for `if value := …`, `or` blocks, and error propagation. Extend
   `match` to enums and sum types. Add map and custom-iterator loops as
   their representations land, and channel `select` with channel support.
   Expand the upstream test set as each feature lands.
2. **C interoperability.** Parse typed `fn C.name(...)` declarations and
   `C.name(...)` calls. Start with fixed-arity scalar and pointer signatures
   and C string literals. Use the existing native symbol resolution and
   linker for C objects and libraries. Add explicit C-callable exports, then
   cover structs and callbacks with mixed-language ABI tests.
3. **V strings and data.** Define the native representation and lifetime
   rules for length-bearing strings, then add interpolation, structs,
   writable and growable arrays, and slices. Keep conversions to C strings
   and pointers explicit.
4. **Library code.** Extend module resolution to installed libraries and
   grow the supported standard-library surface as the requisite language
   features land.
