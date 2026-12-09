# The TForth REPL

[TForth manual](README.md)

The repository includes a REPL written in TForth. The compiled TForth
program reads tokens and evaluates the supported words on its own bounded
data stack. Program files and `cfabric -e` use the full compiler.

## Run the REPL

Run the [interactive example](../../examples/tforth/repl.tforth) directly or compile it to a standalone executable.

```sh
./cfabric examples/tforth/repl.tforth
./cfabric --exe examples/tforth/repl.tforth
./a.out
```

Enter `." Hello World" CR` or `S" Hello World" TYPE CR` to print a line.
`S"` pushes the string's address and byte count for a later `TYPE`.
The stack persists across input lines, so you can also enter `S" Hello World"`
on one line and `TYPE CR` on the next. Enter `BYE` or send EOF to quit.
[Forth S"](https://forth-standard.org/standard/file/Sq) · [Forth TYPE](https://forth-standard.org/standard/core/TYPE)

## Supported input

The example uses `KEY` for input and maintains a checked 64-cell stack.
It accepts signed decimal `i64` values and the case-insensitive words
`+`, `-`, `*`, `.`, `DUP`, `DROP`, `."`, `S"`, `TYPE`, `CR`, `SPACE`,
`SPACES`, `EMIT`, and `BYE`. Arithmetic wraps modulo 2⁶⁴. Ordinary
tokens can be up to 20 bytes.

`."` and `S"` skip one separator byte and read up to the next quote or
end of line. `."` prints immediately without adding a newline. The two
most recent `S"` strings remain available to `TYPE`, each up to 4096 bytes.
An invalid `TYPE` range or `EMIT` value produces an error and leaves its
arguments on the stack. `EMIT` accepts byte values from 0 through 255.

The roadmap tracks a full TForth REPL that can compile definitions entered
interactively. [TForth roadmap](../../src/frontend/tforth/ROADMAP.md#2-add-checked-forth-storage-and-interpreted-input)

## Try a session

Enter `21`, then `DUP + .` on the next line. The REPL prints `42`. Enter
`S" hello"` and then `TYPE CR` to use the string stored across lines. An
interactive `S"` stores the address and length as two cells in the REPL's
stack. Its addresses refer to regions of the REPL's own checked buffer.
