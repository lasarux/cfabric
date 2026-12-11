# Reference V compatibility notes

## A generic mutable parameter can specialize to a scalar

**Fixed in https://github.com/vlang/v/pull/33875**

Reference V 0.5.3 (`3845720`) on macOS ARM64 prints `updated` for this
program with `v -gc none run main.v`.

```v
fn replace[T](mut value T, next T) {
	value = next
}

fn main() {
	mut value := 'original'
	replace(mut value, 'updated')
	println(value)
}
```

Changing the signature to `fn replace(mut value string, next string)`
causes the checker to reject the mutable parameter. CFabric preserves this
distinction and passes the original storage to generic specializations.

## Interface calls can bypass an implementation's unsafe annotation

**Fixed in https://github.com/vlang/v/pull/33891**

Reference V 0.5.3 (`3845720`) on macOS ARM64 prints `7` for this program
with `v -gc none run main.v`.

```v
interface Reader {
	read() int
}

struct Device {}

@[unsafe]
fn (d &Device) read() int {
	return 7
}

fn main() {
	device := &Device{}
	value := Reader(device)
	println(value.read())
}
```

Calling `device.read()` directly requires an `unsafe` block. CFabric
retains the implementation's annotation in the interface value and checks
it at dispatch. For example, `rand` calls the interface's `free()` in an
`unsafe` block when the concrete `WyRandRNG.free()` is annotated.

## Empty generic literals bypass required-field checks

Reference V 0.5.3 (`3845720`) on macOS ARM64 prints `0` for this program
with `v -gc none run main.v`.

```v
struct Config {
	name string @[required]
}

fn make_default[T]() T {
	return T{}
}

fn main() {
	println(make_default[Config]().name.len)
}
```

Changing the expression to `Config{}.name.len` gives a compile-time error
because `Config.name` must be initialized. The installed `json2` decoder
uses the generic form when decoding a nested `null` into a struct. CFabric
follows reference V for the empty generic literal and checks required fields
on the named struct literal.

## Addressing an option field differs between named and reflected fields

Reference V 0.5.3 (`3845720`) on macOS ARM64 accepts this program with
`v -gc none run main.v`.

```v
struct Token {
mut:
	letter ?rune
}

fn set(field &?rune) {
	unsafe { *field = `é` }
}

fn set_reflected[T](mut token T) {
	$for field in T.fields {
		$if field.typ is ?rune {
			set(&token.$(field.name))
		}
	}
}

fn main() {
	mut token := Token{}
	set_reflected(mut token)
	println(token.letter or { `X` })
}
```

It prints `é`. Replacing the reflective call with
`set(unsafe { &token.letter })` rejects the named field address and reports
`?&rune` where `&?rune` is required. CFabric's unsafe field address points
to the whole option.

## Comparison methods can return a value whose type differs from the expression

Reference V 0.5.3 (`3845720`) on macOS ARM64 accepts this program with
`v -gc none run main.v`.

```v
struct Token { n int }

fn (a Token) == (b Token) int {
	return a.n - b.n
}

fn main() {
	a := Token{n: 2}
	b := Token{n: 5}
	println(typeof(a == b).name)
	println(a == b)
	if a == b { println('selected') }
}
```

It reports the expression as `bool`, prints `-3` for its value, and takes
the true branch. CFabric requires comparison methods to return `bool`.

## Comparing a value with its own reference can lose its address

Reference V 0.5.3 (`3845720`) on macOS ARM64 prints `false` for both
comparisons in this program with `v -gc none run main.v`.

```v
struct Handle { id int }

fn (a &Handle) == (b &Handle) bool {
	return voidptr(a) == voidptr(b)
}

fn main() {
	handle := Handle{id: 7}
	reference := unsafe { &handle }
	println(handle == reference)
	println(reference == handle)
}
```

The generated C copies the referenced object into a temporary and passes
the temporary's address. CFabric passes the original addresses and prints
`true` for both comparisons.

## Returning a constant map can expose its values to mutation

Reference V 0.5.3 (`3845720`) on macOS ARM64 prints `changed` for this
program with `v -gc none run main.v`.

```v
const preset = {'HOME': 'root'}

fn environment() map[string]string {
	return preset
}

fn main() {
	mut values := environment()
	for _, mut value in values {
		value = 'changed'
	}
	println(preset['HOME'])
}
```

The returned map shares its value storage with the constant. CFabric copies
the map into the caller's scope and prints `root`.

## Printing a temporary fixed-array clone can read incorrect values

With reference V 0.5.3 (`3845720`) on macOS ARM64, this program prints
`[1, 2]` for the first call and incorrect values for the second using
`v -gc none run main.v`.

```v
fn main() {
	fixed := [1, 2]!
	copied := fixed.clone()
	assert copied[0] == 1 && copied[1] == 2
	assert fixed.clone()[0] == 1
	println(copied)
	println(fixed.clone())
}
```

## Embedded interfaces can silently discard a conflicting method

Reference V 0.5.3 (`3845720`) accepts these declarations on macOS ARM64.

```v
interface IntReader { read() int }
interface TextReader { read() string }

interface Reader {
	IntReader
	TextReader
}
```

A struct whose `read() int` method implements only `IntReader` can be
converted to `Reader`. Passing that `Reader` to a function expecting
`TextReader` fails because its `read` method has the wrong signature.
CFabric reports the conflicting signatures at the embedding declaration.

## Implicit integer overflow checks differ for scalars and arrays

Reference V 0.5.3 (`3845720`) on macOS ARM64 accepts this program with
`v -gc none run main.v`. It prints `8` and `2147483648`.

```v
const rounds = [0x80000000]

fn main() {
	println(sizeof(int))
	println(rounds[0])
}
```

Changing the declaration to `const rounds = 0x80000000` and the last
statement to `println(rounds)` produces an overflow diagnostic for the
implicit `int`. The uncast SHA-256 round constants in
`vlib/crypto/sha256/sha256block_generic.v` rely on the array behavior.

## Embedded structs can lose anonymous callback defaults

Reference V 0.5.3 (`3845720`) emits an empty C initializer for `run` in
this program with `V_C_ERROR_BUG_REPORT_DISABLED=1 v -gc none run main.v`.

```v
struct Inner {
	run fn () int = fn () int { return 7 }
}

struct Outer {
	Inner
}

fn main() {
	value := Outer{}
	println(value.run())
}
```

The generated initializer contains `.run = }`, which Clang rejects.
CFabric prints `7`.

## The reference checker rejects a high-bit `u64` enum value as negative

Reference V 0.5.3 (`3845720`) on macOS ARM64 rejects this initializer with
`v -gc none run main.v`.

```v
enum Marker as u64 {
	high = u64(1) << 63
}

fn main() {
	assert u64(Marker.high) == u64(1) << 63
}
```

The diagnostic prints the initializer as `-9223372036854775808` and cites
the unsigned range as the reason. CFabric preserves the `u64` value and the
assertion passes.

## Asserting that an optional empty interface is `none` can emit invalid C

Reference V 0.5.3 (`3845720`) on macOS ARM64 fails to compile this application.

```v
interface Context {}

struct Holder {
	data ?Context
}

fn main() {
	assert Holder{}.data == none
}
```

Run `V_C_ERROR_BUG_REPORT_DISABLED=1 v -cc clang -gc none run main.v`.
Clang reports an assignment from `int` to `string` in the generated C.
Using the same comparison in an `if` statement builds and takes the true
branch. The assertion also builds when the field type is `?int`.

## A checkout rename can break imports of its own package

With reference V 0.5.3 (`3845720`) on macOS ARM64, a project that imports its
own package can fail to build when the checkout directory is renamed. This
was observed in VTK at `a2e66a9`. The same sources built successfully in a
scratch directory named `vtk`.

A minimal fixture uses three files.

| File | Contents |
| --- | --- |
| `v.mod` | `Module { name: 'probe' base_url: 'lib' }` |
| `lib/answer.v` | `module probe` followed by `pub fn answer() int { return 42 }` |
| `app/main.v` | `module main`, `import probe`, and `fn main() { println(probe.answer()) }` |

Run `v -gc none run app/main.v` from the project directory. A checkout named
`probe` prints `42`. Rename it to `renamed` and the same command reports
`cannot import module "probe" (not found)`. The files and working directory
layout relative to `v.mod` are otherwise identical. CFabric resolves this
self-import using the manifest's `name` and `base_url`.

## Repeated `defer(fn)` registrations are grouped by source site

With reference V 0.5.3 (`3845720`), multiple function-scope defer sites in
one loop run in reverse source order, once per registration. They do not
interleave in reverse registration order across sites. The blocks see the
values of their bindings at function exit.

```v
fn main() {
	for _ in 0 .. 2 {
		defer(fn) { println('a') }
		defer(fn) { println('b') }
	}
}
```

This prints `b`, `b`, `a`, `a`. CFabric follows the observed order.

## A C compiler error can trigger an outbound bug report

Reference V 0.5.3 (`3845720`) invoked `v bug-report-send` after a
local C diagnostic while building a VTK C consumer. The connection
failed in the workspace. The driver would send the primary C diagnostic
and toolchain metadata on an ordinary build. Set
`V_C_ERROR_BUG_REPORT_DISABLED=1` for local differential tests that
should keep diagnostics offline.

## The reference ARM64 backend stops on C constants used by VTK

Reference V 0.5.3 (`3845720`) cannot build VTK's desktop with
`v -b native -gc none -o /tmp/vtk-desktop app/desktop.v` on macOS ARM64.
It reports unresolved C constants including `C.SIGSTOP` in
`os/process_nix.c.v` and `C.BRKINT` in VTK's `lib/platform_nix.c.v`.
The build also emits `build_expr: unsupported expr kind: assoc` diagnostics.

## The reference ARM64 backend mispasses `f32` to a C variadic call

On macOS ARM64, reference V 0.5.3 (`3845720`) builds this program with both
`v -b c -gc none` and `v -b native -gc none`.

```v
fn C.printf(&char, ...voidptr) int

fn main() {
    C.printf(c'%s %d %.1f\n', c'V', u8(7), f32(1.5))
}
```

The C backend prints `V 7 1.5`. The native backend prints `V 7 0.0`.
The C variadic ABI requires promoting the `f32` argument to `f64`.

## Implicit `int` literals use a narrower range than `int` storage

On macOS ARM64, both reference V 0.5.3 (`3845720`) backends report
`sizeof(int)` as 8 and print `2147483648` for the value in this program.

```v
fn main() {
    println(sizeof(int))
    value := int(2147483648)
    println(value)
}
```

Changing the assignment to `value := 2147483648` produces an overflow
diagnostic for the implicit `int` type on both backends. The reference
checker tests explicitly expect a signed 32-bit limit for implicit literals.

The reference C backend accepts the same magnitude in an inferred array.
`const values = [0x428a2f98, 0xb5c0fbcf]` has type `[]int` and reads back
`3049323471` at index 1. The standalone `const value = 0xb5c0fbcf` reports
an implicit `int` overflow. The SHA-256 round-constant table in
`vlib/crypto/sha256/sha256block_generic.v` relies on the array behavior.

## The reference ARM64 backend uses signed division for a `u64` constant

On macOS ARM64, reference V 0.5.3 (`3845720`) builds this program with both
`v -b c -gc none` and `v -b native -gc none`.

```v
const maximum = u64(18_446_744_073_709_551_615)

fn main() {
    println(maximum / u64(2))
    println(maximum % u64(2))
}
```

The C backend prints `9223372036854775807` and `1`. The native backend
prints `0` and `18446744073709551615`, consistent with treating the
dividend as signed `-1`. A separate probe that passed the same operands
to a function with two `u64` parameters produced the expected quotient
on both backends.

## `os.args_after` drops repeated cut words and skips `argv[0]`

With reference V 0.5.3 (`3845720`) on macOS ARM64, build this program with
`v -gc none -o /tmp/v-args-cut main.v` and run
`/tmp/v-args-cut skip cut keep cut tail`.

```v
import os

fn main() {
	println(os.args_after('cut')[1..])
	println(os.args_after(os.args[0])[1..])
	println(os.args_before(os.args[0])[1..])
}
```

The first line prints `['keep', 'tail']`, dropping the second `cut` from the
documented suffix. The next two lines print `[]` and
`['skip', 'cut', 'keep', 'cut', 'tail']`. Cutting at `argv[0]` should put
all extra arguments after the cut and none before it. Both loops in
`vlib/os/args.v` start searching at `argv[1]`. The existing `argv[0]` test in
`vlib/os/os_args_cut_test.v` runs with no extra arguments.

## The builtin string field comment overlooks embedded NUL bytes

The comment on `string.len` in `vlib/builtin/string.v` says it always equals
`strlen(.str)`. Reference V 0.5.3 (`3845720`) on macOS ARM64 prints `3` and
`1` for the program below with `v -gc none run main.v`.

```v
fn C.strlen(&char) uint

fn main() {
	text := [rune(97), rune(0), rune(98)].string()
	println(text.len)
	println(unsafe { C.strlen(&char(text.str)) })
}
```

The V string keeps the NUL at byte 1 and the `b` after it. The length field
counts both bytes while `strlen` stops at the first NUL.

## `strings.find_between_pair_string` loops with an empty opening marker

On macOS ARM64, a reference V 0.5.3 (`3845720`) executable built with
`v -gc none` failed to return within 1.5 seconds for this input.

```v
import strings

fn main() {
	println(strings.find_between_pair_string('abc', '', '!'))
}
```

The empty opening marker matches a zero-length slice. The match branch
subtracts one from `i` and the loop increment restores that same position.
The closing marker is never checked. A control run with nonempty markers
returned `x[b]y` for `strings.find_between_pair_string('a[x[b]y]z', '[', ']')`.

## Casting a local array alias to an array pointer can emit invalid C

Reference V 0.5.3 (`3845720`) on macOS ARM64 accepts this cast in the checker.
With `V_C_ERROR_BUG_REPORT_DISABLED=1 v -cc clang -gc none run main.v`, Clang
rejects the generated cast from an array struct value to an array pointer.

```v
type Bytes = []u8

fn main() {
	mut bytes := Bytes([u8(11)])
	reference := unsafe { &[]u8(bytes) }
	println((*reference).len)
}
```

Changing the operand to `&bytes` builds and prints `1`. The original cast also
works when `bytes` is a mutable method receiver. CFabric points both forms
at the live array header.

## Borrowed strings and owned clones share the same type

Reference V 0.5.3 (`3845720`) on macOS ARM64 compiles this program with
`v -cc clang -gc none`. It aborts when `free()` tries to release the stack
buffer.

```v
fn main() {
	mut buffer := [5]u8{}
	text := unsafe { utf32_to_str_no_malloc(u32(`A`), mut &buffer[0]) }
	unsafe { text.free() }
}
```

The call violates the unsafe ownership contract. The `string` type gives
the checker no distinction between this borrowed result and an owned clone.
Cloning before freeing works. In `strings.Builder.write_string_borrowed`,
the overlapping-buffer branch frees its clone after `write_string` has
copied the bytes. A separate reference V probe confirmed that the builder
retains the text after the clone is freed. CFabric checks its allocation
registry before releasing string storage.

## `array.trim()` can set a negative length in safe code

Reference V 0.5.3 (`3845720`) on macOS ARM64 prints `-1` for this program
with `v -cc clang -gc none run main.v`.

```v
fn main() {
	mut bytes := [u8(1), 2]
	bytes.trim(-1)
	println(bytes.len)
}
```

In `vlib/builtin/array.v`, the nonnegative check only guards the shared-buffer
path. The negative argument falls through to the assignment to `a.len`.
CFabric raises a runtime diagnostic before updating the array.

## `tos` is used on builder bytes without a spare terminator slot

The comment on `tos` in `vlib/builtin/string.v` describes a zero-terminated
input, but the function stores the pointer and explicit length without
checking for a terminator. The `test_builder_append_borrows_own_buffer` case
in `vlib/strings/builder_append_test.v` passes a builder's live buffer to
`tos`, including when the byte count equals the builder's capacity.
CFabric copies that byte range into terminated storage when the source has
no spare byte for the terminator.

## A `filter` callback factory can reference an out-of-scope `it`

Reference V 0.5.3 (`3845720`) on macOS ARM64 accepts this call in the
checker. With `V_C_ERROR_BUG_REPORT_DISABLED=1 v -cc clang -gc none run main.v`,
Clang rejects the generated C with `use of undeclared identifier 'it'`.

```v
fn factory(n int) fn (int) bool {
	println(n)
	return fn (value int) bool { return value > 1 }
}

fn main() {
	println([1, 2, 3].filter(factory(it)))
}
```

The C backend evaluates the callback expression before the loop that binds
`it`. Passing `factory(1)` works. CFabric diagnoses the scope error during
frontend lowering.

## `vbytes()` accepts a negative length and produces an invalid header

Reference V 0.5.3 (`3845720`) on macOS ARM64 prints `-1` for both
fields with `v -cc clang -gc none run main.v`.

```v
fn main() {
	view := unsafe { voidptr(nil).vbytes(-1) }
	println(view.len)
	println(view.cap)
}
```

The unsafe constructor in `vlib/builtin/array.v` copies the length into
the header without checking that it is nonnegative. CFabric checks it
before constructing the view.

## Enum interpolation can change signedness when the backing type is implicit

Reference V 0.5.3 (`3845720`) on macOS ARM64 prints `kind=4294967293`
with `v -cc clang -gc none run main.v`.

```v
enum Kind {
	first
	second
}

fn main() {
	raw := -3
	kind := unsafe { Kind(raw) }
	println('kind=${kind}')
}
```

Changing the declaration to `enum Kind as int` prints `kind=-3`. Giving
`first` the value `-1` also prints `kind=-3` with implicit backing. This
only affects the numeric fallback for values outside the declared members.
CFabric formats the signed `int` backing value consistently with either
spelling.

## `\e` decodes differently in strings and runes

On macOS ARM64, reference V 0.5.3 (`3845720`) preserves the two bytes of
`'\e'` in both the C and native backends. The rune literal decodes to
U+001B. The C backend also decodes `c'\e'` to byte 27.

```v
fn main() {
	text := '\e'
	println(text.len)
	println(text[0])
	println(text[1])
	println(u32(`\e`))
}
```

The output is `2`, `92`, `101`, and `27`. The caret marker in
`vlib/json2/decode.v` uses the ordinary string form. CFabric preserves
those bytes in V strings and emits byte 27 for C string and rune literals.

## Fixed array endpoint methods reference undefined C symbols

Reference V 0.5.3 (`3845720`) on macOS ARM64 accepts the endpoint calls
below. With `v -cc clang -gc none run main.v`, the generated C fails to
link because `__2int__first` and `__2int__last` are undefined.

```v
fn main() {
	values := [7, 9]!
	assert values.first() == 7 && values.last() == 9
}
```

Changing the literal to a dynamic array builds and runs. CFabric reads
both endpoints using the fixed array's element type and length.

## Array predicates evaluate differently across backends

On V 0.5.3 (`3845720`) on macOS ARM64, the default C backend evaluates
every predicate in `array.any` and `array.all`. The `-b fastc` backend
stops after the first match for `any` and the first rejection for `all`.

```v
fn matches(value int) bool {
	println(value)
	return value == 1
}

fn main() {
	println([1, 9].any(matches(it)))
	println([0, 9].all(matches(it)))
}
```

Using `-cc clang -gc none`, the default backend prints `9` in both calls.
Adding `-b fastc` omits both prints. CFabric follows the default backend's
predicate evaluation order.

## The C backend can leave an option field wrapped on the right of `||`

Reference V 0.5.3 (`3845720`) accepts this option check. On macOS ARM64,
`v -cc clang -gc none` fails to compile the generated C because it reads
`meter.reading.level` on the option wrapper, which has no `level` member.

```v
struct Gauge {
	level int
}

struct Meter {
	reading ?&Gauge
}

fn main() {
	meter := Meter{}
	assert meter.reading == none || meter.reading.level == 42
}
```

CFabric applies the presence check to the right operand and skips that
operand when the option is absent.

## `time.C.timeval` declares widths that differ from the Darwin C ABI

V 0.5.3 (`3845720`) declares both fields as `u64` in
`vlib/time/time.c.v`. On macOS ARM64, the C headers define `tv_sec` as
a signed 8-byte integer and `tv_usec` as a signed 4-byte integer.

```v
import time

fn main() {
	stamp := C.timeval{}
	println(typeof(stamp.tv_sec).name)
	println(typeof(stamp.tv_usec).name)
	println(sizeof(stamp.tv_usec))
	assert time.ticks() > 0
}
```

With `v -cc clang -gc none run`, this prints `u64`, `u64`, and `8`.
A C probe using `<sys/time.h>` reports `sizeof(stamp.tv_usec) == 4`.
The generated C can still call `gettimeofday` correctly because it uses
the system's `struct timeval`. CFabric uses the host headers for both the
layout and the integer loads.

## Implicit borrowing of a struct constant can return a stack address

V 0.5.3 (`3845720`) accepts this program with `-cc clang -gc none`:

```v
struct Table {
	values []int
}

const table = Table{values: [3, 5, 7]}

fn borrow(value &Table) &Table {
	return value
}

fn table_ref() &Table {
	return borrow(table)
}

fn main() {
	assert table_ref().values[1] == 5
}
```

In the default C backend, `table_ref` copies the global `table` to an
automatic local named `__ref_arg_0` and returns the address of that copy
through `borrow`. The copy's lifetime ends when `table_ref` returns.
CFabric borrows the constant directly from application storage.
The same escape occurs with an ordinary local. Replacing the body of
`table_ref` with `local := Table{values: [3, 5, 7]}` followed by
`return borrow(local)` produces `return borrow(&local)` in C, where
`local` has automatic storage. CFabric retains a copy for a call that
can return the reference.

## Address-taking can discard a local struct's static storage

V 0.5.3 (`3845720`) with `-cc clang -gc none` allocates a fresh
`Cache` on each call to `count`. The two references differ and the second
call starts the counter over at `1`.

```v
struct Cache {
mut:
	visits int
}

@[unsafe]
fn count() &Cache {
	mut static cache := Cache{visits: 1}
	cache.visits++
	return &cache
}

fn main() {
	unsafe {
		first := count()
		second := count()
		assert voidptr(first) == voidptr(second)
		assert second.visits == 3
	}
}
```

In the generated C, `count` initializes a heap copy with `memdup` on
every call. CFabric emits one instance in static storage and returns its
address.

## `termios.set_state` applies settings to descriptor zero

On macOS ARM64, V 0.5.3 (`3845720`) implements
`vlib/term/termios/termios_darwin.c.v:set_state(fd, new_state)` by
calling `tcsetattr(0, C.TCSANOW, ...)`. The Linux implementation uses
the same hardcoded descriptor.

```v
import term.termios

fn main() {
	mut original := termios.Termios{}
	assert termios.tcgetattr(0, mut original) == 0
	assert termios.tcsetattr(-1, C.TCSANOW, mut original) == -1
	println(termios.set_state(-1, original))
}
```

In a pseudoterminal, the last call prints `0` even though the supplied
descriptor is invalid. The test reuses the terminal's existing settings.

## Compile-time `is` and `$match` can ignore `.pointee_type`

On V 0.5.3 (`3845720`) with `-cc clang -gc none`, the type accessor below
prints `true` and the compile-time condition prints `false`.

```v
fn matches[T](value T) bool {
	$if T.pointee_type is int {
		return true
	} $else {
		return false
	}
}

fn main() {
	number := 5
	address := &number
	println(typeof(address).pointee_type == typeof[int]().idx)
	println(matches(address))
}
```

`$match T.pointee_type` also skips the `int` arm for `T = &int`.
CFabric selects the same pointee type in both compile-time constructs.

## A plus flag silently changes hexadecimal interpolation to decimal

V 0.5.3 (`3845720`) with `-cc clang -gc none` prints `[42]` for
`'[${value:+6x}]'` with `value := 42`. It accepts the format and drops
both the hexadecimal conversion and the width. The interpolation
documentation defines `+` for decimal and floating-point values.
CFabric diagnoses the combination.

## Negative pointer indices depend on how the offset is written

V 0.5.3 (`3845720`) with `-cc clang -gc none` rejects
`unsafe { ptr[-1] }` as a negative index. Given `ptr := &values[1]`,
`back := -1`, and the same allocation, `unsafe { ptr[back] }` reads
the preceding element. The two forms use the same offset and address.

## A channel send shares nested array storage with the sender

V 0.5.3 (`3845720`) prints `9` with `-cc clang -gc none`, also
with `-autofree`.

```v
struct Batch {
	items []int
}

fn send(data chan []Batch, finished chan bool) {
	mut items := [1, 2]
	data <- [Batch{items: items}]
	items[0] = 9
	finished <- true
}

fn main() {
	data := chan []Batch{cap: 1}
	finished := chan bool{}
	spawn send(data, finished)
	done := <-finished
	batch := <-data
	assert done
	println(batch[0].items[0])
}
```

The second channel orders the mutation before the read. The example
demonstrates shared backing storage without concurrent access to the
same element. CFabric copies array storage on send and prints `1`.

## Vlib's `C.timeval` fields differ from the Darwin C declaration

V 0.5.3 (`3845720`) declares `tv_sec` and `tv_usec` as `u64` in
`vlib/os/fd.c.v` and `vlib/time/time.c.v`. On macOS ARM64, C static
assertions against `<sys/time.h>` confirm that the fields are a signed
64-bit `long` and a signed 32-bit `int`, respectively. CFabric uses
the native field widths and applies C integer conversion on initialization.

## Mutable iteration over a slice can write to an immutable array

V 0.5.3 (`3845720`) prints `23` in this program. Changing the loop's
source to `values` gives the error that the array is immutable.

```v
fn main() {
	values := [1, 2]
	for mut item in values[1..] {
		item = 23
	}
	println(values[1])
}
```

CFabric preserves the array's immutability when it creates a slice.
Mutable iteration over struct references in a slice can modify the
referenced struct or rebind the loop variable locally.

## Integer interpolation ignores precision without a conversion specifier

V 0.5.3 (`3845720`) formats the integer `5` as `05` with
`${value:02.0}` and as `5` with `${value:.3}`. The same precision
with an explicit decimal conversion, as in `${value:.3d}`, is rejected.
`vlib/time/format.v` uses the implicit form for week numbers. CFabric
accepts it and preserves the width and padding behavior.

## Flag enum reflection changes the comparison for bit 31

V 0.5.3 (`3845720`) with Clang on macOS ARM64 prints `2147483648`
twice and then `false`. CFabric prints the same numbers and `true`.

```v
@[flag]
enum Mode {
	low = 0
	high = 31
}

fn main() {
	$for member in Mode.values {
		if member.name == 'high' {
			println(u64(u32(member.value)))
			println(u64(u32(Mode.high)))
			println(member.value == Mode.high)
		}
	}
}
```

In the generated C comparison, V casts the reflected value to signed
`int` and emits the other operand as the positive literal `2147483648`.
CFabric compares both values in the enum's unsigned representation.
