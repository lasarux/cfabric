# Building and compiling

[TForth manual](README.md)

## Entry points and embedded calls

Top-level code or a definition of `main` supplies the C entry point
`int main(void)`. Files containing only library words and declarations
compile without an entry point. The embedding API compiles with
`cf_compile_typed_forth()` and looks up words or the entry point with
`cf_get_fn()`. The hosted output modes can also compile `.tforth` files
to native objects or executables.

```sh
./cfabric -o /tmp/forth-sum examples/tforth/sum.tforth
/tmp/forth-sum
```

## Source files and linking

`INCLUDE` checks the included definitions in the same compilation. `--link`
links independent inputs. The example below uses raw `extern` signatures to
link separate TForth files. Calling through those signatures requires the
[unsafe opt-in](interop.md).

```sh
./cfabric --tforth-unsafe --link examples/tforth/stdlib/demo.tforth \
    examples/tforth/stdlib/math.tforth examples/tforth/stdlib/text.tforth
./cfabric -c -o /tmp/math.o examples/tforth/stdlib/math.tforth
```

See [loading source files](io.md#loading-source-files) for `INCLUDE` and `REQUIRE`.

## Direct scalar compilation

Use `--tforth-direct` to compile supported words through a typed control-flow
graph and the CFabric netlist. It uses the same stack checker as the default
generated-C path. Data and return stack values become function parameters,
instruction results, and block parameters. A loop transfers all its new
arguments together, so two values can trade places on the back-edge.

```forth
: rotate_values ( i64 i64 i64 -- i64 )
    begin dup 0 > while
        1 wrap- >r swap r>
    repeat
    drop drop
;

: main ( -- i64 ) 17 42 3 rotate_values ;
```

Save the example as `rotate.tforth`. It returns exit status 42.

```sh
./cfabric --tforth-direct --exe -o /tmp/rotate rotate.tforth
./cfabric --tforth-direct --netlist -c -o /tmp/rotate.o rotate.tforth
```

Direct mode supports explicit scalar definitions, scalar constants, stack
operators, direct calls, `IF` and `BEGIN` loops, comparisons, checked arithmetic,
logical shifts, wrapping arithmetic, and `i32` conversions. Hosted direct
compilation also supports local `slice-new`, shared and exclusive borrows,
`slice-len`, `slice@`, `slice!`, `slice-sub`, `DROP`, read-only slice parameters,
and private owned or input-tied shared slice results. A private word with an owned result can also take an
`owned-slice` input. Operations outside this subset produce a diagnostic.
The default compiler path supports the full language described in this manual.

## Direct slice bounds checks

Both native paths validate shared slice descriptors at entry and guard
dynamic indexed reads, writes, and subslices. A subslice checks its start
and count against the source length before adjusting the pointer. The direct optimizer can
remove a read guard for a countdown loop that starts at the slice length,
reads at `counter - 1` only while the counter is positive, and carries the
decremented counter and unchanged length back to the header. The sum still
uses checked addition, and writes keep their bounds checks. Use `CF_NO_OPT=1`
to emit the indexed read guard for comparison.

The following builds the `sum_slice` library word from the sample. The rest
of the example uses the default compiler path for its I/O.

```sh
sed '/^: main /,$d' examples/tforth/sum.tforth > /tmp/sum_slice.tforth
./cfabric --tforth-direct --netlist -c -o /tmp/sum_slice.o /tmp/sum_slice.tforth
CF_NO_OPT=1 ./cfabric --tforth-direct --netlist -c -o /tmp/sum_slice-o0.o /tmp/sum_slice.tforth
```

tyForth's tagged stack values served as a design reference. [tyForth](https://github.com/rthelen/tyForth)

tyForth’s tagged stack values served as a design reference. [tyForth](https://github.com/rthelen/tyForth)
