# C interop and unsafe words

[TForth manual](README.md)

## Calling C

TForth rejects raw imports and unsafe definitions by default. Compile trusted
source with `--tforth-unsafe` to enable both. Mark a word with
`unsafe : name ( inputs -- result ) ... ;` when it calls an `extern` or another
unsafe word. Ordinary definitions and top-level scripts can call safe words
only, even with `--tforth-unsafe`. Use `unsafe : main` as the entry point when
a program needs to call an unsafe word.

Unsafe definitions still undergo the same stack, ownership, and lifetime
checks and retain bounds and arithmetic traps. The marker permits calls whose
foreign behavior the compiler cannot verify. Built-in console, file, and
allocation words use the compiler's runtime adapters and are available in
ordinary definitions. Names used by those adapters are reserved.

Declare a fixed-arity C function with `extern name ( inputs -- result ) ;`
and call it by name. Match the C prototype using `i32` for `int`, `i64` for
`long long`, `bool` for `_Bool`, and `cstr` for `const char *` arguments.
Results can be `i32`, `i64`, `bool`, or empty for `void`. C callees receive
`cstr` arguments as read-only, NUL-terminated strings for the duration of
the call. A `c-addr` argument passes a read-only pointer and a byte extent
as two C parameters. `extern` is a trusted declaration. The callee must honor the ABI,
return normally, and preserve the lifetime of TForth values.

Words that return `owned-slice` or `slice@name` use a private TForth ABI
available to words in the same compilation, including through `INCLUDE`.
Expose public scalar-result words to C and use the slice-returning helpers
inside TForth.

```forth
extern puts ( cstr -- i32 ) ;

unsafe : main ( -- i64 )
    "Hello from TForth" puts drop
    0
;
```

Run the C interop example with `./cfabric --tforth-unsafe examples/tforth/c_interop.tforth`.
Use `./cfabric --tforth-unsafe --link caller.tforth helper.c` to JIT-link a C
source file, or `./cfabric --tforth-unsafe -o caller caller.tforth helper.c`
to make a hosted executable. The JIT resolves libc functions and symbols
registered through `cf_add_symbol()`. Embedders opt in per compilation with
`cf_compile_typed_forth_unsafe()`. Extern calls and printing require a hosted
native target.

## Calling TForth from C

Both native paths expose a shared `slice` parameter as
`const long long *` followed by a `long long` element count. A null
pointer can represent an empty slice. Entry guards reject negative or
oversized lengths, null pointers for nonempty slices, misaligned addresses,
and ranges whose end wraps. Two shared views can overlap.

Generated-C exports also support `owned-slice` as `long long *` with
the same count, and `owned-bytes` as `unsigned char *` with a byte count. A `c-addr` parameter expands to `const char *`
followed by a `long long` byte extent. For example, `( c-addr i64 -- )`
takes three C parameters, with the requested byte count last. The extent
must be nonnegative and may be zero with a null pointer. The bytes must
be readable for the duration of the call and the address range must not
wrap. A range that overlaps an owned argument, or shares its nonnull base
address, aborts before the word runs.
`cstr` entries also reject null. A `str` entry uses the same representation
as `c-addr` and also checks that the bytes are valid UTF-8.

C callers must supply readable, initialized storage covering the stated
extent for the entire call. Keep shared storage stable and free of
conflicting access, including through aliases outside the argument list.
Ownership transfers require a uniquely owned, `free`-compatible allocation
and grant TForth permission to write or release it. C string callers must
provide readable, NUL-terminated storage.

Invalid slice descriptors and out-of-bounds accesses abort. The same
shared-slice tests run through both native paths with optimization enabled
and disabled. Bounds traps terminate the process without unwinding.
Normal ownership cleanup follows the word's stack effect.
