# Typed Forth

TForth is CFabric’s statically typed Forth dialect. A word declares what it
consumes and produces. The compiler checks both stacks and resource ownership
before generating native code. Calls pass typed values through the target ABI.
The same source can run immediately through the JIT or build to an executable.

```sh
make
./cfabric examples/tforth/sum.tforth
./cfabric --lang=tforth -e '." Hello, Forth!" CR 21 2 * .'
make test-tforth
```

Typed Forth uses `.tforth` files and the `tforth` frontend name.
`--lang=typed-forth` also works as an alias. The legacy MicroForth mode uses `.fs`,
`.fth`, and `.4th`. To build with just C and Typed Forth, use
`make FRONTENDS='c tforth' LEGACY_MICRO=0`.

## Read the manual

| Chapter | Covers |
| --- | --- |
| [Language and types](language.md) | Definitions, stack effects, types, control flow, arithmetic, and storage. |
| [Ownership and safety](ownership.md) | Moving resources, borrowing, bounds checks, and what the compiler rejects. |
| [Text and bytes](text.md) | Bounded addresses, counted strings, and UTF-8. |
| [The REPL](repl.md) | Interactive input, supported words, and how the example stores values. |
| [I/O and source libraries](io.md) | Console, owned files, `INCLUDE`, and the JSON parser. |
| [C interop and unsafe words](interop.md) | `unsafe :` definitions, opt-in imports, and the native caller contract. |
| [Building and compiling](build.md) | Scripts, JIT linking, native executables and objects, and direct lowering. |

See the [compiler roadmap](../../src/frontend/tforth/ROADMAP.md) for planned language and implementation work.

## Examples

The batch examples print their results and exit with status zero when their
checks pass. The examples that use `extern` require `--tforth-unsafe`.

| Example | Demonstrates |
| --- | --- |
| [factorial.tforth](../../examples/tforth/factorial.tforth) | Recursive calls and conditional returns. |
| [fibonacci.tforth](../../examples/tforth/fibonacci.tforth) | Carrying two sequence values and a counter through a loop. |
| [gcd.tforth](../../examples/tforth/gcd.tforth) | Euclid's algorithm with a loop and remainder. |
| [sum.tforth](../../examples/tforth/sum.tforth) | Reading a borrowed slice in a loop. |
| [first_negative.tforth](../../examples/tforth/first_negative.tforth) | Searching a borrowed slice and mutating its owner after both views are consumed. |
| [ownership.tforth](../../examples/tforth/ownership.tforth) | Borrowing, mutating after the borrow ends, and transferring ownership. |
| [c_interop.tforth](../../examples/tforth/c_interop.tforth) | Calling C's `puts` and `abs`. |
| [string_compare.tforth](../../examples/tforth/string_compare.tforth) | Passing two C strings to `strcmp` and interpreting the result. |
| [strings.tforth](../../examples/tforth/strings.tforth) | Passing a Forth string's address and length to a word that prints it. |
| [stdlib/demo.tforth](../../examples/tforth/stdlib/demo.tforth) | Linking reusable TForth math and text words. |
| [json_demo.tforth](../../examples/tforth/json_demo.tforth) | Validating JSON and printing a token from the input buffer. |
| [repl.tforth](../../examples/tforth/repl.tforth) | Reading and evaluating integer stack words interactively. |
| [wrapping_counter.tforth](../../examples/tforth/wrapping_counter.tforth) | Using explicit wrapping arithmetic at the signed integer boundary. |
