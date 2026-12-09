# Language and types

[TForth manual](README.md)

## Definitions and scripts

Put executable words at the top level to run a script.

```forth
21
: twice ( i64 -- i64 ) 2 * ;
twice .
```

Top-level words execute in source order using one checked stack. The stack
is preserved across definitions and `extern` declarations. Complete a control
structure before starting a declaration. Forward calls work as they do
inside definitions.
Top-level code must leave an empty stack on every exit and returns status
zero. Use `: main ( -- i64 ) ... ;` to supply a process exit status.
A source file uses either top-level code or an explicit `main`.

A word definition has the form `: name ( inputs -- result ) body ;`. The
rightmost input is on top of the stack. A word can take up to 16 inputs and
leave an empty output stack or return one value (`i32`, `i64`, `bool`, or
an `owned-slice` or `slice@name` for internal callers). A shared result
uses the lifetime label of one [shared slice input](ownership.md#return-a-view-tied-to-an-input).
Inputs also accept the buffer and view types listed below. Define names as
lowercase C identifiers starting with a letter. Calls and built-in words are
case-insensitive.
Definitions can call later definitions. `RECURSE` calls the current word.
`EXIT` returns immediately and checks the declared result and ownership
requirements on that path.

## What the types check

In `( i64 i64 -- i64 )`, the word consumes two signed integers and leaves
one. Values deeper on the caller's stack remain there. Read stack effects
from left to right with the top on the right. `21 2 *` produces `42`.
`21 true *` fails during compilation because `*` needs two `i64` values.
Conditions need `bool`. An explicit `flag>bool` converts an integer flag.

| Type | Meaning |
| --- | --- |
| `i64`, `i32` | Signed integers with explicit conversions between widths. Integer literals are `i64`. |
| `bool` | `true` or `false`, used by control flow and boolean words. |
| `cstr` | Read-only NUL-terminated string, primarily for C interop. |
| `c-addr`, `str` | Bounded read-only byte view or validated UTF-8 view. |
| `slice`, `owned-slice` | Shared view or unique owner of an `i64` buffer. |
| `owned-bytes` | Unique owner of a byte buffer. |

Words can also produce local resource types such as `file`, `string`,
`mut-slice`, and `mut-c-addr`. Only the types in the table appear in declared
stack effects. See [ownership and safety](ownership.md) for the rules on
moving and copying those values.

## Control flow and locals

Start a definition with `LOCALS| top bottom |` to bind stack inputs, top
first. Each local inherits the type of its input. Reading a local pushes
its current value. `TO name` replaces an integer or boolean local with a
value of the same type. `c-addr` and `cstr` locals are read-only.
[Forth LOCALS|](https://forth-standard.org/standard/locals/LOCALS)

`if` consumes a `bool`. Both sides of `if ... else ... then` must produce the
same stack shape. Omitting `else` gives the false branch an empty body.
`begin ... while ... repeat` runs the test up to `while`, which consumes a
`bool`. If true, execution runs the body and returns to `begin` with the
original stack shape. If false, execution continues after `repeat` with the
stack left by the test. `BEGIN ... UNTIL` runs the body and ends when its
test produces `true`. `BEGIN ... AGAIN` repeats unconditionally.

`DO` and `?DO` take `( limit start -- )` as two `i64` values. `DO` enters
the body immediately. `?DO` skips it when the bounds are equal. `LOOP`
increments the index modulo 2⁶⁴ and ends when it equals the limit. `I`
copies the innermost counted loop's current index, and `LEAVE` exits that
loop immediately. [Forth DO](https://forth-standard.org/standard/core/DO) ·
[Forth ?DO](https://forth-standard.org/standard/core/qDO)

`+LOOP` takes a signed step and ends when the index crosses the boundary
between the limit minus one and the limit in the direction of the step.
It uses the same modulo-2⁶⁴ index arithmetic as `LOOP`. `J` copies the
next outer counted-loop index. `UNLOOP` removes the innermost loop state.
Continuing to that loop's closing word after `UNLOOP` is a compile error.
[Forth +LOOP](https://forth-standard.org/standard/core/PlusLOOP)

`CASE` accepts an `i64`, `i32`, or `bool` selector. Each `OF` compares a
value of the same type with the selector. A match consumes both values,
runs the arm, and skips to the end at `ENDOF`. Otherwise the selector
remains available to the following arms and the default code. `ENDCASE`
drops the selector on the default path. [Forth CASE](https://forth-standard.org/standard/core/CASE)

Loop back-edges, `LEAVE` exits, and `CASE` arms check that stack types,
owners, and borrow origins agree where control flow joins.

## Literals and arithmetic

Use `( ... )` for comments and a backslash for a line comment. Integer
literals are checked signed `i64` values. The `#`, `$`, and `%` prefixes select
decimal, hexadecimal, and binary respectively. A sign follows the
prefix, as in `$-2a`. A printable ASCII character literal such as `'A'`
pushes its byte value. Boolean literals are `true` and `false`.
[Forth numeric input](https://forth-standard.org/standard/usage)

Integer words include
`+`, `-`, `*`, `/`, `mod`, `=`, `<>`, `<`, `<=`, `>`, and `>=`.
`1+` and `1-` increment and decrement an `i64`. Addition, subtraction,
and multiplication trap on signed `i64` overflow.
Division rounds toward zero. Division and remainder trap on a zero divisor
or on `INT64_MIN` with a divisor of `-1`. Use `wrap+`, `wrap-`, or `wrap*` for
explicit arithmetic modulo 2⁶⁴.
`NEGATE` and `ABS` also trap on signed overflow. `MIN` and `MAX` compare
signed integers. `/MOD` leaves the remainder under the quotient.
`LSHIFT` and `RSHIFT` shift bits with zero fill and require a count from
0 through 63. Runtime shift counts are checked on hosted native targets and
WebAssembly. `U<` and `U.`
compare and print the unsigned interpretation of an `i64` cell.
`0=` and `0<` test an `i64` for zero or a negative value and return `bool`.
`AND`, `OR`, and `XOR` act as logical operations on two `bool` values and
as bitwise operations on two `i64` values. `NOT` negates a boolean and
`INVERT` also complements the bits of an `i64`. `bool>flag` maps a boolean
to the Forth cell flag `-1` or `0`. `flag>bool` maps any nonzero integer
to `true` for use with `IF` or `WHILE`.

## Stack operations

Stack words are
`dup`, `over`, `swap`, `rot`, `-rot`, `2dup`, `2over`, `2swap`, `drop`, and
`2drop`. `2OVER ( a b c d -- a b c d a b )` applies the same ownership
copy checks as `DUP`. [Forth 2OVER](https://forth-standard.org/standard/core/TwoOVER)

`NIP` drops the value below the top, `TUCK` copies the top beneath the
next value, and `DEPTH` pushes the current stack depth. `PICK` copies
and `ROLL` moves the item at the supplied index, with index zero at the
top. A literal index can select across different types. Runtime indices
require a hosted target and a stack of copyable values of one type and
borrow origin. `?DUP` duplicates a known nonzero integer. TForth needs
its value at compile time to determine the resulting stack depth.

`>R` and `R>` move values between the data and return stacks. `R@` copies
the top return value. `2>R`, `2R>`, and `2R@` handle pairs in the same
order. Each word has its own return stack and must empty it on every
return. Branches and loops check both stacks. A view on the return stack
still borrows its owner, and copy operations obey the same rules as `DUP`.

`. ( i64 -- )` prints a signed integer followed by a newline, using
decimal by default. `U.` prints the unsigned interpretation.
`i32>i64` widens a signed integer.
`i64>i32` checks the range and traps on overflow. Checked arithmetic and
narrowing use CFabric's existing integer lowering on ARM64, x86-64, RV64, and
WebAssembly. Targets without integer traps reject these checked words.

## Number base and formatting

`HEX` and `DECIMAL` at file scope select the radix of following
unprefixed literals, including literals in subsequent definitions.
In scripts they also change the output base. Inside a definition they
change the output base when the word runs. Explicit `#`, `$`, and `%`
prefixes always select their own radix. `BASE @` reads the output base,
and `BASE !` sets it to a value from 2 through 36.

Pictured formatting works on the unsigned interpretation of one `i64`
cell. `<#` starts formatting. `#` prepends one digit and returns the
quotient. `#S` prepends digits until the quotient is zero, including one
digit for zero. `HOLD` prepends a byte, and `SIGN` prepends a minus sign
for a negative input. `#>` consumes the remaining quotient and returns
`( owned-bytes c-addr i64 )`. Consume the view before dropping its owner.

```forth
123 <# #S #> TYPE DROP CR
```

## Constants and variables

`CONSTANT` defines a word that pushes a scalar literal. `VARIABLE` defines
a word that pushes a typed cell reference. Variables default to `i64` and
can also be declared as `i32` or `bool`. Each cell starts at zero or `false`.

```forth
42 CONSTANT answer
VARIABLE counter
VARIABLE ready bool

answer counter !
true ready !
ready @ IF counter @ . THEN
```

`@` reads the referenced cell and `!` stores a value of its exact type.
A cell reference can be copied and rearranged on the stack. The compiler
limits access to the declared cell. Storage belongs to the source unit
and persists across calls in the program instance.
Hosts must synchronize concurrent calls that access the same mutable cell.
`2VARIABLE` reserves two adjacent cells of the same type. `2!` stores two
values and `2@` returns them in the same stack order. `@` and `!` access
the first addressed cell, which holds the value that was on top when
`2!` took the pair. [Forth 2@](https://forth-standard.org/standard/core/TwoFetch) ·
[Forth 2!](https://forth-standard.org/standard/core/TwoStore)
