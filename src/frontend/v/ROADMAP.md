# Native V frontend

CFabric compiles V directly to its netlist. The shared optimizer and native
backends produce JIT code and object files. Hosted executable builds link
those objects with the platform linker.

## Hello world

Build CFabric with `make` or select the standalone frontend with
`make FRONTENDS=v`. Run these commands from the repository root.

```sh
./cfabric examples/v/hello.v
./cfabric -c -o /tmp/cfabric-v-hello.o examples/v/hello.v
./cfabric -o /tmp/cfabric-v-hello examples/v/hello.v
/tmp/cfabric-v-hello
```

The initial subset accepts an optional `module main`, a parameterless
`fn main()`, and `println` calls with single-line string literals. Both quote
styles are supported, along with escapes for newline, carriage return, tab,
quotes, backslash, and dollar sign. `println` lowers to a call to libc's
`puts` through the C ABI. Use `--lang=v` to select the frontend for inline
source or for a file with another extension.

## Next milestones

1. **Functions and scalars.** Add a token stream and source spans as the
   grammar grows. Resolve function signatures before lowering bodies.
   Support `int` and `bool`, inferred locals with `:=`, `mut`, returns,
   conditionals, and loops. Compare diagnostics and execution with the
   reference V compiler.
2. **C interoperability.** Parse typed `fn C.name(...)` declarations and
   `C.name(...)` calls. Start with fixed-arity scalar and pointer signatures
   and C string literals. Use the existing native symbol resolution and
   linker for C objects and libraries. Add explicit C-callable exports, then
   cover structs and callbacks with mixed-language ABI tests.
3. **V strings and data.** Define the native representation and lifetime
   rules for length-bearing strings, then add interpolation, structs, arrays,
   and slices. Keep conversions to C strings and pointers explicit.
4. **Modules and library code.** Resolve imports and compile multi-file
   modules. Grow the supported standard-library surface as the requisite
   language features land.
