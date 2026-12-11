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
./cfabric examples/v/fixed_arrays_test.v
./cfabric examples/v/interpolation_test.v
./cfabric examples/v/options_test.v
./cfabric examples/v/record_pointers_test.v
./cfabric examples/v/generics_test.v
./cfabric examples/v/results_test.v
./cfabric examples/v/sum_types_test.v
./cfabric examples/v/unions_test.v
./cfabric examples/v/compile_time.v
./cfabric -D trace examples/v/compile_time.v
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
  boolean or enum exhaustiveness. Branches can produce values or exit early.
  Integer patterns compare at their original width, so a rune outside the
  byte range cannot match a string byte by truncation.
- Bare, condition, and C-style `for` loops, including parallel assignment
  in an initializer or post clause. `for … in` supports half-open integer
  ranges, read-only arrays, and string bytes. Array and string loops
  can bind the index and value. `break` and `continue` can name an outer loop.
- `return`, lexical `defer`, function-scope `defer(fn)`, and function-local
  `goto` inside `unsafe`. Ordinary deferred blocks run on structured exits
  from their scope. The compiler evaluates return expressions before cleanup.
  `exit` and `panic` terminate execution, with panic recovery still pending.
  Direct calls to functions marked `@[noreturn]` terminate their branch.
  A V function with that attribute cannot return or fall through.
- Compile-time `$if` and `$else` in declarations, statements, and value
  expressions. Conditions can use platform and architecture flags, the
  `test` flag, and boolean operators. A custom `name ?` query and source
  variants such as `_d_name.v` use the shared `-D name` option.
- Fallible functions return `!T` or `!`. Calls can use `or` fallbacks or
  `!` propagation. Scalar and scalar-only struct payloads use caller-owned
  storage, and `error(message)` supplies the message exposed by `err.msg()`.
- Option types `?T` can be used in fields and function signatures, including
  optional `IError` values. Tagged errors retain their concrete struct
  type through propagation and dispatch `msg()` and `code()` on that
  struct. Stateless errors and literal message errors use static storage.
  Options support `none`, `or` fallbacks,
  comparisons with `none`, and `?` propagation to an option-returning function.
  Pointers to options, such as `&?rune`, can read or update the option in
  place. Writes through the pointer require `unsafe`.
- An `if value := call()` guard binds an option or result payload in the
  successful branch. A direct `else` can access the error from a result.
- An array or string index can use an `or` fallback or an `if` guard to
  handle an out-of-range index.
- Runtime map literals evaluate key and value expressions in order. Later
  entries whose keys evaluate to the same value replace earlier entries.
- Option checks against `none` expose the payload to member access, local
  bindings, and typed arguments in guarded branches and short-circuit
  expressions.
- A standalone call can handle an option or result with an `or` block that
  performs side effects or is empty.
- `if`, `match`, and `or` branches can yield multiple values for unpacking
  into locals or returning as a tuple.

The frontend supports functions with `int`, `u8`, `bool`, `f32`, `f64`, and
`string` values, plus read-only arrays. Strings use a C-compatible
representation. Indexing reads an array element or a string byte and checks
its bounds. String `println` calls libc's `puts` through the C ABI.
V functions accept `&string` references and can read their `.str` and
`.len` members or dereference them. Taking a local string's address moves
its pointer cell into application-owned storage. The existing bytes stay in
place, and later assignments to the binding remain visible through the reference.
Multiline strings can interpolate scalar values with `${expression}`.
Structs with a `str() string` method use that method during interpolation.
Numeric interpolation accepts width and padding such as `${hour:02}` and
floating-point precision such as `${value:.3f}`.
Interpolated enums use their member names or a custom `str()` method.
An enum value without a declared member is formatted as a decimal integer.
`Enum.from(value)` checks integer values and member names, returning a result.
`Enum.from_string(name)` returns an option.
Interpolated `IError` values use their message and append a positive error code.
`+` and `+=` concatenate strings into one allocation and preserve embedded
NUL bytes when the operand lengths are tracked.
`bytestr()` copies byte arrays into string storage. The application or test
owns these runtime strings until its entry point returns, so ordinary
functions can return them without a garbage collector.

Pass an application directory to compile its V files together. Local
imports resolve from the nearest directory containing `v.mod`. Qualified
calls and selective imports respect module visibility. `alias.v` can redirect
an import through `@VMODROOT`, including for nested modules.
`@VMOD_FILE` embeds the contents of the nearest `v.mod` for its source file.
`@VEXEROOT` expands to the discovered V installation root. Constant string
expressions can concatenate it with a relative path.
Before a program or test entry point, module `init()` functions run after
their dependencies' initializers, including dependencies imported as `_`.
The package named in `v.mod` can keep its own sources in `base_url`, as
VTK does with `lib/`. Package-qualified submodules resolve from the checkout root.
CFabric searches the installed V standard library after project modules.
It uses `VLIBROOT` if set, then `VROOT/vlib` if `VROOT` is set. By default
it locates the checkout with `v env VROOT` when an import needs it.
Imported function declarations are registered up front. Function bodies are
lowered when reached through a call or function value, or required for module
initialization, C exports, or `@[markused]`.
Run `cfabric --help-v` for V frontend options.
Use `-Dname=value` to override a scalar `$d('name', default)` value.
Hosted module loading accepts `.c.v` sources and selects platform-specific
files before falling back to the corresponding `_default` sources.
Architecture suffixes such as `.arm64.v` and `.amd64.v` select sources for
the target. A matching declaration in the same file family can override a
portable function. When both an architecture-specific implementation and a
`.c.v` implementation are available, the C implementation takes precedence.
On the host target, active `#include`, `#insert`, and `#define` directives
provide C bindings. A target prefix such as `#include linux <sys/timerfd.h>`
selects the header for the named target. `#insert` copies the contents of a quoted C source or
header into the bridge. Fixed-signature C declarations following a directive in the same
file can call header functions and macros through compiled C wrappers. The V
functions still emit native code directly. Declarations marked `@[c_extern]`
and variadic declarations call separately linked C symbols.
Missing C function declarations can resolve from the installed
`vlib/builtin/cfns.c.v`. The lookup selects compile-time branches for the
target. An explicit declaration takes precedence.
`@[noalloc]` on a C declaration is accepted as metadata.
A direct C call can pass a local C struct's address to a parameter of the
matching pointer type.
Unsafe code can take the address of a runtime-initialized struct constant
that contains no borrowed arrays.
`import math` resolves through the project's modules and the installed vlib.
When neither provides `math`, the frontend falls back to native definitions
of `sqrtf`, `sqrt`, `abs`, `min`, `max`, and `is_finite`.
Structs support scalar fields, nested structs stored by value, and read-only
array fields, including nested arrays
such as `[][]string` and arrays of structs such as v3d's `[]Keyframe`. Array
elements that are structs use their native layout and can be indexed, sliced,
and iterated over. Struct update literals can copy a base with `...base`
and override named fields. A struct-valued field can use a typed struct literal
as its default. The literal is evaluated in the declaring module whenever
construction omits the field. Struct literals enforce `@[required]` fields,
including those in implicitly constructed nested structs. JSON field
annotations can appear without affecting native layout.
Arrays can be passed to functions and stored in local structs. Array slices
borrow the original elements. Local array literals
use the creating frame for storage. Returning an array or an array-bearing
value copies the active data into storage owned by the caller. The caller
releases that storage at function exit after its defers. This also applies
to options, results, and calls through V function values. Mutable arrays
support indexed writes. A `mut` array parameter or slice borrows the caller's
elements, so writes are visible to the caller. Returning recursively nested
array types still needs support.
`for mut` can iterate over the writable array returned by `filter`.
`copy(mut destination, source)` supports overlapping fixed and dynamic array
slices. A string can supply bytes for a `[]u8` destination.
Indexed `insert`, `delete`, and `delete_many` preserve order and leave
existing slices on their original backing storage.
Replacing a struct or option that contains arrays copies its active arrays
into the current function's storage for local targets, or into application
storage when the target is retained or borrowed from another function.
The internal `array` type used by `os.write_file_array` borrows the
backing data of a dynamic array and exposes its length, capacity, and
native element size.
Fixed arrays support `[value, ...]!` literals
and `[N]T` types in fields and parameters. Array literals also accept elements
on separate lines without commas. Fixed array lengths can use
compile-time integer expressions and are part of the type.
The array type table grows on demand as code introduces new element types
and fixed lengths.
Constant fixed arrays support `[N]T{}` and `[N]T{init: value}` when `value`
is a compile-time constant.
Runtime array constructors evaluate `init` once for each element. The `index`
binding is the zero-based position in the array being initialized.
Zero-initialized fixed global arrays provide stable storage for word-sized
values. Their element addresses can be passed through the C ABI.
Dynamic global arrays can start empty and accept appends with `<<` in
applications and tests. The array storage and any collections in the
appended elements live until application exit.
With `<<`, a mutable dynamic array can append one element or every element
of a dynamic array of the same element type, including itself. Appended
collections transfer to the destination's allocation owner. Mutable locals
use the current function's scope. Borrowed mutable parameters and receivers
use the caller's scope for appends and whole dynamic array replacement.
`prepend` inserts one element or a matching dynamic array before the existing
elements. It uses the destination's allocation owner and detaches storage
when shifting would overwrite a slice or an overlapping input.
`filter` returns a dynamic array of the matching elements in their original
order. It accepts a Boolean expression with scoped `it` or a function that
takes one element and returns `bool`. Nested arrays in the result transfer
to the result's allocation owner.
Dereferencing an array reference with `*` yields the array value, including
the underlying array of a named alias such as `strings.Builder`.
Array `.data` exposes the backing pointer. Unsafe code can offset a byte
pointer with `+`, `-`, `+=`, `-=`, `++`, or `--` and call `vmemmove`,
`vmemcpy`, `vmemset`, or `vmemcmp` through the native C ABI.
Arithmetic on typed scalar pointers scales the offset by the pointee size.
Mutable dynamic array headers support bitwise flag updates such as
`values.flags |= .noslices`.
Unsafe `vbytes(len)` wraps a `voidptr` or `&u8` in a byte array without
copying. The caller manages the backing memory. Returning the view or
storing it in a struct preserves the backing pointer. `clone()` copies its
elements into owned storage. A mutable loop can iterate directly over a
cloned or returned array or map. References in those collections still point
to the original records.
Array `.offset` reports the byte distance from the backing buffer's start.
Nested slices accumulate the offset, and a copy into fresh storage resets it.
`clear()` keeps the capacity of an unshared array. It detaches a slice or
an array with existing slices, leaving their backing live in its owning scope.
`trim(n)` preserves capacity for an unshared array and copies the retained
prefix when slices exist. Negative lengths raise a runtime diagnostic.
`first()` and `last()` read the endpoint element with its array element type.
Both panic on an empty array.
`pop()` returns the last element and shortens a mutable dynamic array.
Existing slices retain their contents when the array detaches. Popping
an empty array raises a runtime diagnostic.
`delete_last()` removes the last element and clears its former slot when
the storage is unique. It preserves any existing slices and rejects an empty
array.
`ensure_cap(n)` reserves at least `n` elements and `grow_cap(n)` reserves at
least the current capacity plus `n`. Both preserve the array length, update
the live header through typed array references, and retain the old
backing for existing views until the allocation owner exits.
Unsafe code can assign a mutable dynamic array's `.len` within `0..cap`
after initializing any newly visible elements through its backing pointer.
Unsafe `push_many` appends numeric or boolean elements from a pointer.
It handles overlapping storage and grows through the array's allocation owner.
Mutable dynamic array fields in native V structs support `<<` and replacement.
Each field keeps its own header and allocation owner, so growth through a
mutable receiver survives the call and earlier views keep their lengths.
Dynamic array flags support `has`, `set`, and `clear`, including on aliases
such as `strings.Builder`. Growth respects `.nogrow` and slices report
`.is_slice`. Backing storage follows the owning scope even when an array
sets `.noslices`.
Mutable arrays support stable in-place `sort()` and comparator expressions
such as `sort(a.score > b.score)`.
Scalar globals have writable storage. In applications, their parameterless
function initializers run after constants and before module `init()` calls.
Globals with option types can start at `none`, including a typed initializer
such as `?&Driver(none)`.
Scalar-only structs support value returns into caller-owned storage.
Named unions support scalar, pointer, non-borrowing struct, and inline fixed-array
fields that share storage.
Union literals start with zeroed storage and can initialize one named
field. Passing and returning unions preserves their stored bits.
Packed structs use the declared alignment cap. Fixed array fields with scalar
or struct elements store their elements inline. Arrays use native element
sizes instead of reserving a full word for every scalar.
Explicit literals of a struct marked `@[noinit]` are allowed in its defining module.
Scalar field defaults can reference typed `C` constants defined in a header.
Construction reads the constant through the same bridge as a direct `C` reference.
Struct pointer types work in globals, function signatures, and struct fields,
including pointers to the containing type. Pointer field defaults can use
`unsafe { nil }`.
Mutable parameters and receivers borrow structs from callers. They can update
individual fields while preserving borrowed array storage.
Mutable map parameters can update values through `for key, mut value in map`
and replace the whole map. Replacement data belongs to the destination's
function scope. Returning a map makes a copy in the caller's scope.
Anonymous embedded structs promote their fields. The built-in empty `Error`
struct can be embedded and provides default `msg()` and `code()` methods.
Fields declared in a `mut` section can be updated through those borrows.
Named scalar, array, and struct types support explicit conversions and methods.
Dynamic arrays and maps also support methods declared in the module that
defines their element or value type.
Numeric alias casts can initialize compile-time constants.
References to V structs support field reads and read-only method calls.
Explicit reference literals such as `&Item{value: 1}` allocate
application-owned storage. Nested arrays transfer to the same owner so
references returned from a function keep their contents.
Local `@[heap]` structs use application-owned storage and can coerce to a
matching reference while keeping the original receiver.
Type-qualified static methods such as `Time.new(t)` take no receiver
argument. Calls can use the declaring module qualifier or a selective type
import. Generic static methods accept explicit type arguments.
Functions, methods, and callbacks support up to 127 native argument slots,
including receiver and implicit return storage when present.
Comparison methods can define `==` and `<` with two values or two struct
references of the same type. The frontend derives `!=`, `>`, `<=`, and
`>=` from those methods.
Named arrays can be borrowed method receivers. Array references such as
`&[]u8` share the existing buffer and allow indexing in `unsafe` blocks.
Taking the address of an already borrowed array uses its existing header
for reference comparisons.
An element of an array parameter can be borrowed with `&values[index]`.
The reference follows the lifetime of the caller's backing storage.
An element of a local fixed array can be borrowed as a pointer argument,
including through an explicit pointer cast. The backing stays in the frame.
Taking the address of a scalar local in a hosted application moves its cell
to application-owned storage on first use, so a returned reference remains
valid until the application exits.
Structs with a `next() ?T` method can drive `for` loops. The loop advances a
private copy of the value until `next()` returns `none`.
Struct aliases reuse the original layout and can call methods on the original
type. The frontend accepts `vtk.Cell` as an alias of `render.Cell`.
Empty interfaces store a concrete type tag and an inline scalar or pointer.
They work in parameter, return, and option types, and support `is`, `!is`,
and checked `as` expressions. Interfaces with methods accept structs with
matching signatures and dispatch through native function pointers.
Converting a struct value to an interface copies it into application-owned
storage. Nested managed arrays are copied to the same owner. Converting a
struct pointer keeps the original receiver and its lifetime.
Interfaces can embed other interfaces and convert to interfaces whose
methods they provide. Converted values keep the concrete receiver.
Mutable methods require a mutable interface receiver. Interface type tests
narrow the checked value in guarded branches and short-circuit expressions.
Methods defined directly on an interface can call through its method table.
Interface fields still need support.
Sum types store a tag and the active variant inline. A variant converts to
its sum type at a typed parameter, field, or return, or through an explicit
conversion such as `SeparatorOptions(',')`. A `match` on a local sum value
narrows that local in single-variant arms. Construction and matching require
variant types that the frontend can distinguish, such as `string | Separator`.
`is` and `!is` narrow a checked sum value in guarded branches. `as` checks
the tag before retrieving the requested variant.
Generic struct declarations acquire a layout when used with concrete type
arguments, such as `Pair[string, int]`. Generic functions accept explicit
type arguments. A parameter declared directly as a type parameter can
infer its type from a literal, a typed variable, field, or array element,
or a call whose return type can be inferred, including a nested generic
call returning one of its type parameters. Inference also checks
parenthesized, arithmetic, comparison, and string concatenation arguments.
Methods can use the concrete receiver's type arguments and declare
additional ones, as shown in `examples/v/generics_test.v`.
Sum-type constraints such as `[T Number]` limit specialization to the
variants of the named sum, including variants of nested sums.
Generic `$if` branches can compare bound types and local types with `is`
and `!is`, check type groups such as `$array_dynamic`, and match a
method interface. The `.unaliased_typ` property unwraps aliases while
preserving enum types. The `.pointee_type` property removes one pointer
level in compile-time type tests and matches.
Type-based `$match` accepts a generic type, a variable's type, or a reflected
field type. It compiles the first matching arm and can yield a value.
Compile-time loops over generic or concrete struct fields expose field
names, types, attributes, and embedding.
`value.$(field.name)` reads or updates the corresponding member.
`&value.$(field.name)` takes the member's address. A local record with an
addressed field can use application storage so that a returned reference
remains valid. References to fields of borrowed records follow the
referenced record's lifetime.
`T{}` and `$zero(T)` use the bound type's default values.
`static` locals in unsafe code support scalar constants and nil typed
references. Each generic specialization keeps its own storage.
Static structs with scalar fields and constant defaults also use persistent
storage. Taking their address preserves the same storage across calls.
Options structs use `@[params]` and can receive named fields or defaults.
Scalar field defaults can refer to compile-time constants, including
backtick rune literals that fit the field's integer type.
Built-in integer limits such as `max_i64` work in both compile-time and
runtime expressions.
Scalar, array, and struct-valued field defaults can call a function, and
struct-valued defaults can refer to a named constant.
Array fields can use literals whose elements take the declared field's
element type.
Dynamic array constructors accept `len` and `cap`, including in field
defaults. Returned arrays retain their capacity in caller-owned storage.
Arrays and maps can be cloned into the current function's scope.
Indexed assignment on mutable map bindings inserts missing keys and replaces
existing values. Numeric updates start from the element's default when the
key is absent, and nested collections stored as values use the map's owner.
Mutable maps support `delete(key)` and `clear()`. Deleting a missing key
leaves the map intact, and deleting an entry preserves the order of the rest.
Local mutable arrays can be reassigned to another array of the same type.
The `compile_time.v` example combines named options, a `$if` branch,
and a conditional trace function.
Platform conditions and C directives recognize the OS names used by module
file selection, including `dragonfly`, `termux`, and `solaris`. Each
condition evaluates against the compilation target.
Function values can reference named functions and function literals. A
capturing literal snapshots its variables into application-owned storage.
A `mut` capture can change its private value across calls. Native callback
signatures preserve `mut` parameters and require matching `mut` arguments
at the call site. C callbacks use noncapturing functions. Function-valued
fields can default to noncapturing literals and can be called directly on
the struct.
Variadic V functions and methods receive their final `...T` parameter as an
array. Calls can supply individual elements or forward an array with
`...values`.
Functions can return tuples, including tuple payloads in options and results.
Assignments can unpack those tuples into multiple variables.
Channels support typed handles, `chan T{cap: n}`, blocking sends and receives,
buffered FIFO delivery, and handoffs between threads on unbuffered channels.
The supported members are `cap`, `len`, `closed`, and `close()`. Receives drain
buffered values after close and can use `or` when no value remains. A send
copies array storage, including arrays nested in structs, into application
storage so it can outlive the sender's frame. Reclaiming that storage after
the receiver is done with it remains open.
A `select` statement handles send and receive arms, waits on buffered
channels, and polls open channels when it has an `else` arm.
`try_push` and `try_pop` report the operation's
`ChanState`. A successful `try_pop` assigns the received value, including
queued values from a closed channel.
On macOS and Linux, `spawn fn_name(args)` starts a detached worker for a
named void function. Workers accept channels, strings, scalar values, and
structs composed of those values. String arguments are copied before launch.
If a worker is still running when the application returns, process exit
reclaims shared storage. Thread handles, joining, and worker arguments
containing arrays or references remain open.
`@[no_profile]` excludes functions from profile instrumentation, and
`@[no_trace]` is accepted on functions.
Conditional function attributes such as `@[if debug ?]` omit disabled
direct calls and their argument evaluation while preserving type checks.
The `arguments()` builtin borrows the hosted process argument vector. Slices
such as `arguments()[1..]` keep that backing and allocate no heap storage.
Hosted applications and tests can register `at_exit(fn ())` callbacks.
Callbacks run in reverse registration order before application storage is
released on return from the entry point, or before `exit` exits the process.
Byte methods classify letters, digits, and whitespace independently of the
host locale. The frontend compiles these predicates from the installed
vlib when available and uses its native definitions as a fallback.
A `rune` coerces to `u8` by retaining its low eight bits.
Taking `&text[start..]` returns a reference to a string slice with stable
storage. A suffix reuses the terminated bytes. A bounded slice copies
when it needs its own terminator.
When a call has no native implementation, the frontend looks for the
requested function or method in the installed `vlib/builtin` sources selected
for the target. It loads builtin structs, enums, methods, and compile-time
constants as needed. Private declarations are available to builtin code.
Builtin code can call into vlib modules already loaded by the program.
A runtime struct constant can be passed directly to a read-only reference
parameter. The reference uses the application's constant storage, including
the backing of any collection fields.
Unsafe code can take an element address in a scalar constant array.
Those elements use one static allocation per constant, and `.len` reads
the recorded length without building an array.
Struct values also coerce to read-only reference parameters. A direct call
can borrow the existing storage for field reads or checked forwarding,
including an explicit `&value` argument.
Calls that might retain the reference use application-owned storage.
Source-backed string methods such as `repeat` and
`to_lower_ascii` receive the receiver's byte length and return a byte length
with string results, including results with embedded NULs.
`ascii_str` and `repeat` preserve raw byte values and their
length, including NUL. `str`, `str_escaped`, `hex`, and `hex_full`
produce the corresponding text representations.
String search returns byte offsets with `index` and `last_index` and also
supports `contains`, `starts_with`, and `ends_with`. `index_after` and
`index_after_` search from a supplied byte offset and return an option
or `-1` for no match, respectively. `contains_u8`, `index_u8`, and
`last_index_u8` search the bytes within the string length, including
embedded NUL bytes. `replace` processes non-overlapping matches and
allocates a single result buffer. `replace_once` replaces the first match
and inserts at the beginning for an empty needle.
String expressions with embedded NUL escapes preserve their length for
local operations, including search and comparison. Carrying these lengths
through ordinary function calls and aggregate storage remains open.
`trim`, `trim_left`, and `trim_right`
use byte matching for ASCII cutsets and rune matching for Unicode cutsets.
The `trim_space` variants strip ASCII whitespace. String suffix slices
reuse the source's terminator. Bounded slices that need a new terminator
copy into application-owned storage.
Clamped array and string slices use `#[start..end]`. Negative bounds count
from the end, and reversed ranges produce an empty slice.
Array equality compares the lengths and elements, including string values
and nested arrays.
`string.split` preserves empty fields and splits into UTF-8 runes when the
delimiter is empty. The parts share a single backing buffer when copying
is needed. `[]string.join` allocates a single result buffer and reuses the
original string for a one-element array.
`string.runes()` decodes Unicode code points and yields U+FFFD for each
malformed byte, using the same UTF-8 validation as `split('')`.
String literals accept `\uHHHH` and `\UHHHHHHHH` for Unicode scalar values.
Rune literals accept single-digit octal escapes such as `\0` and three-digit
byte escapes such as `\000`. They retain their rune type in local variables
and match arms. Bytes can be compared with runes and tested for membership
in rune arrays.
`[]rune.string()` encodes to one application-owned UTF-8 buffer and replaces
invalid scalar values with U+FFFD.
`utf32_decode_to_buffer` encodes into a caller-provided byte buffer.
`utf32_to_str_no_malloc` adds a NUL terminator and returns a borrowed string
with its byte count tracked within the current function.
`string.clone()` copies the bytes into application-owned storage and adds a
terminator. The copy can outlive a borrowed source buffer.
The `@[markused]` constant attribute preserves argument initialization even
when the constant is unused.
Structs, type declarations, and functions also accept `@[markused]`. Normal
compilation lays out all concrete types and emits all concrete functions,
including unused ones.
Scalar and array literal constants and integer constant expressions can be
referenced locally or through imports, including from other constants.
Floating-point constant expressions support arithmetic, including reciprocals
of integer shifts such as the constants in `vlib/rand/rand.v`.
Constant maps accept integer and string keys, including entries without commas.
They support indexing, lookup fallback with `or`, `if value := map[key]`
guards, `in`, `!in`, and `.len`.
The current representation uses read-only key and value arrays with linear lookup.
Constant arrays can contain struct literals with compile-time field values.
Arrays of enums can use shorthand members after the first typed element.
Assignments can use shorthand members such as `state = .running` when the
destination's enum type is known.
A constant array can use an explicit type on its first element and infer
that type for the remaining numeric literals.
Integer constant expressions preserve explicit widths and unsigned arithmetic.
Runtime `u32` arithmetic keeps the low 32 bits and uses unsigned division
and right shifts.
They can refer to other compile-time constants, including forward references
and constants imported from another module.
`sizeof(T)` returns a `u32` byte count for native scalars, pointers, and
fixed arrays of those types. CFabric currently lowers `int` to 32 bits.
Explicit numeric casts convert `true` to 1 and `false` to 0.
Explicit floating-point to integer casts truncate toward zero. At compile
time, CFabric diagnoses values that exceed the destination integer range.
In applications and tests, constant initializers can call V and C functions, use a
result fallback, construct structs, and read their fields. Runtime constant
initializers run once before module initialization. Collections and structs
containing collections are copied into application-owned storage. Reading
such a constant produces an owned copy in the current function scope.

## C ABI and lifetimes

`fn C.name(...)` declares a C function. Call it as
`C.name(...)` and pass C objects, archives, or shared libraries to the
normal native linker. The accepted C ABI types include `int` or `i32`,
`bool`, `u8`, `u32`, `f32`, `f64`, `uint` (also `usize`), `C.ptrdiff_t`, and pointers
such as `&char`, `&u16`, `&C.dirent`, and `voidptr`. A `voidptr` value
can be assigned or passed to a typed pointer.
Variadic C calls apply the default C argument promotions.
Declarations such as `type C.time_t = i64` supply the scalar representation
of a C typedef. That representation is used in native signatures and casts.
CFabric accepts `@[trusted]` on C declarations, which can be called outside
`unsafe` blocks. `@[ignore_overflow]` uses the native wrapping arithmetic
already provided for integer operations.
Named and inline function types can cross the C interface when their
parameters and results use ABI-compatible scalars, `voidptr`, or `&char`.
Header wrappers preserve those callback signatures with C function pointer
types. Callbacks involving V records, arrays, or strings use the private V
calling convention.
Foreign `struct C.Name` and `@[typedef]` declarations can be used through
opaque pointers. Typed declarations such as `pub const C.memory_order_relaxed i32`
read C macro or enum values through the host bridge when used in V expressions.
`C.errno` can be read and assigned through the host thread's errno location.
On the host target, pthread synchronization types and `C.atomic_uintptr_t`
can also be embedded as opaque storage inside V structs. Their size and
alignment come from the host C headers, and their addresses can be passed
to C.
The host headers also supply the layout and field offsets for
`C.pollfd`, `C.timespec`, `C.timeval`, `C.tm`, `C.winsize`, and `C.stat`.
V can initialize them, store them in arrays, and read fields written by C.
Darwin builds also use the host layout for `C.mach_timebase_info_data_t`.
On macOS and glibc, `&C.termios(value)` can borrow a V struct inside
`unsafe` after checking its field offsets, widths, and alignment against
the host's terminal record.
`@[cinit]` can declare foreign global storage initialized by a C macro,
such as `PTHREAD_MUTEX_INITIALIZER`. V accesses this storage through a
pointer. The host C compiler supplies its layout and initializer.
`#flag` can select C compiler options, library search paths, linker options,
and C source, object, archive, or shared library inputs for a hosted link.
A missing `.o` can use its neighboring `.c` source. `#pkgconfig` uses the
shared CFabric package resolver to supply C and linker flags. It accepts
`--cflags`, `--libs`, and `--static`, and `$pkgconfig('name')` tests package
availability. When running a V app directly, CFabric links and runs a
temporary native executable if the source declares a linker input.
`c'...'` gives a pointer to a static NUL-terminated literal. Opaque native
handles can be paired with their release functions using `defer`.

Use `@[export: 'symbol']` on a V function to publish a C-callable symbol.
The function signature uses the same fixed C ABI types as imports. A
library source can omit `main`. Compile it to an object for a static
archive, or ask CFabric to link it as a shared library.

```v
@[export: 'v_add']
fn add(a int, b int) int {
    return a + b
}
```

```sh
./cfabric -c -o api.o api.v
ar rcs libvapi.a api.o
./cfabric -shared -o libvapi.dylib api.v
```

In C, declare the symbol as `int v_add(int a, int b);` and link against
either library. Use a `.so` suffix for a shared library on Linux.

The [VTK smoke program](../../../examples/v/vtk_smoke.v) uses that path to
render a headless frame. On macOS, point `sdk` at a VTK build directory
containing `libvtk.dylib`.

```sh
./cfabric -o /tmp/vtk-smoke examples/v/vtk_smoke.v "$sdk/libvtk.dylib" "-Wl,-rpath,$sdk"
/tmp/vtk-smoke
```

### Ownership and cleanup

CFabric V uses scoped cleanup for arrays and maps without a garbage collector.
Mutable array bindings keep a stable header. Appends and whole-array
replacement through a mutable parameter use the caller's allocation scope.
Replacing an array copies nested collections before updating the binding.
Earlier slices keep their headers and can still use the old backing storage
until its owner exits, including when `.noslices` is set.

A mutable array operation that needs to grow or replace storage requires an
allocation owner. Appending to a nested array by index or through a mutable
iteration variable uses the enclosing collection's owner and replaces the
element descriptor. Earlier reads keep their original length. Passing such an
array element through a `mut` call still needs an owning mutable header.
Unsafe writes to an option through a reference keep its nested collections in
application storage, since the current pointer ABI carries no allocation
owner for an empty option.

An `array{}` literal provides a zero-initialized untyped header.
`sizeof` measures the native array descriptor. `vmemcpy` and `vmemmove`
recognize pointers to complete array descriptors, as in `strings.Builder.swap`.
Within one allocation scope, the swap exchanges backing pointers. Across
scopes, CFabric copies the backing into the destination's scope so it survives
cleanup of the source. Code that needs to preserve pointer identity across
scopes still needs a native ownership move. Keep descriptor pointers typed
through the copy so CFabric can apply these rules. An untyped scratch header
borrows its backing and is valid only while that backing is live.

Unsafe `string.free()` releases registered string buffers and empties the
receiver's binding when it has storage. Literal and borrowed buffers remain
with their original owners. Aliases of a released string must no longer be
used.

Unsafe `free()` accepts dynamic arrays, including read-only bindings and
typed references. Mutable headers are emptied. Read-only bindings, slices,
external views, and arrays marked `.nofree` keep their headers. The
allocation owner reclaims owned backing storage when its scope exits.
Immediate array reclamation needs a way to prove that no live aliases remain.
Ownership moves and general autofree also remain open.

### Standard-library overrides

A proposed sparse overlay in `src/frontend/v/vlib` would replace individual
files by their vlib-relative paths and load the remaining files from the
installed V library. Apply replacements before platform and architecture
selection. Resolve shipped overrides independently of the caller's working
directory.

Use the overlay for verified library changes that need CFabric's allocation
model. Keep each replacement's upstream revision and license alongside the
reason for the change. Language and C ABI compatibility belong in the
frontend. For example, reference V accepts pointer equality with integer
zero, so `Builder.free` can retain its original null check.

Unsafe `malloc_noscan` calls return raw, caller-owned buffers through the C
allocator. `memdup_noscan` copies bytes into a buffer with the same ownership
rules. Tracking survives conversion between `voidptr` and `&u8`, so a string
can adopt the exact allocation. V's unsafe `free` releases caller-owned
buffers and checks adoption where the allocation is tracked. C clients can
release unadopted buffers with `free`. Indexing an
`&u8` for reads or writes requires `unsafe` and uses raw pointer offsets.
Allocation failures reported by installed builtin code use CFabric's native
panic path and format their diagnostic without allocating a V string.
`vstring` scans for the first NUL and respects the allocation size when it
is known. Both `vstring` and `vstring_with_len` can adopt a known `malloc_noscan` buffer within the
allocating function. It reuses that buffer when the requested length ends at
its terminator. For borrowed pointers and chained `.clone()` calls it copies
the requested bytes into application-owned storage. The caller retains the
original allocation in those cases.
`tos(ptr, len)` reuses a known NUL-terminated buffer. It adopts a tracked
`malloc_noscan` buffer or borrows a known byte-array buffer. When it cannot
verify the terminator within the buffer, it copies the supplied byte range
and adds a terminator. Keep borrowed input live and terminated during use.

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

## VTK desktop integration

From the VTK checkout, `cfabric app/clock.v` builds and runs the Clock app
with the installed V standard library on macOS ARM64. Its
`cfabric app/clock.v --app-info` output matches reference V. A terminal
smoke test renders the clock face and date and exits on Ctrl-Q.

On the same host, `cfabric app/manpages.v` builds and runs with the installed
standard library. A terminal test indexes a manual page from a temporary
`MANPATH`, renders the catalog entry received from a worker, and exits
on Ctrl-C. `cfabric app/word.v` builds and renders the Untitled document.
`cfabric app/irc.v` links against the installed mbedTLS and renders the IRC
window in a terminal smoke test.

From the VTK checkout, `cfabric app/desktop.v` builds and runs on macOS ARM64
with `v` on PATH. CFabric discovers the standard library and resolves C
headers and libraries from the source directives. The terminal smoke test
renders the desktop bar, opens Start, and exits through Quit.
`cfabric app/desktop.v --app-info` matches reference V.
On macOS ARM64, compilation accepts the poll helper header in `vlib/os/fd.c.v`
and the unsigned 16-bit `C.mkfifo` parameter in `vlib/os/fifo_nix.c.v`.
`FileBufferMode` resolves its C enum values through the host's standard headers,
`os.args` accepts its `@[markused]` attribute, and `C.sysconf` accepts its
`i64` return type. The frontend accepts `@[noinit]` on `os.Pipe`, the
eleven-argument `@[c_extern]` binding for `v_os_posix_spawn`, and the
instrumentation and conditional function attributes on the process and race
helpers. Compilation accepts the signal macro and callback in
`vlib/os/signal.c.v`, the `-lpthread` linker flag, and the scalar global
initializer in `vlib/os/signal_darwin.c.v`. It accepts the
`project_manifest` declaration in VTK's `lib/app_info.v`. A fixture covers
its call-and-fallback form. Compilation also accepts the unsigned shift in
`duration_parse_limit` in `vlib/time/duration_parse.v` and the generic
`ConcurrentShard[K, V]` declaration in `vlib/sync/concurrent_map.v`.
Compilation accepts `#insert`, `C.ptrdiff_t` bindings, and typed C constant
declarations in `vlib/sync/stdatomic/1.declarations.c.v` and the
`union DataConversion` declaration in `vlib/sync/tls.v`. It also accepts
the `u32(4294967295)` initializer in `vlib/sync/channels.c.v` and the
`@[noreturn]` declarations in `vlib/sync/sync.c.v`. CFabric also accepts
`@[trusted]` on the Darwin pthread binding and `@[ignore_overflow]` in
`vlib/sync/waitgroup.c.v`. It accepts the fixed-array constants `long_days`
and `month_days` and resolves the dependencies among the integer constants
in `vlib/time/time.v`, and accepts `@[markused]` on the `Time` struct.
It evaluates `sizeof(int)` in the `int_size` initializer in
`vlib/strconv/atoi.v` and accepts the sum-type declarations in
`vlib/strconv/format_thousands.v`. It also accepts floating-point literal
casts to `u64` in `vlib/strconv/tables.v` and infers `u8` for the elements
of the constant tables in `vlib/math/bits/bits.v`. The lexer scans multiline
interpolation in `vlib/time/parse.c.v`, and the frontend accepts the C type
alias `type C.time_t = i64` in `vlib/time/time.c.v` and the C call
`C.mach_absolute_time()` in a constant initializer in
`vlib/time/time_darwin.c.v`. It accepts the `&ZoneinfoLoaderNode` global
pointer type in `vlib/time/zoneinfo.c.v` and folds the `zoneinfo_vroot_zip`
initializer and the `@[cinit]` mutex declaration in
`vlib/time/zoneinfo_files_nix.c.v`. It parses the comma-free constant table in
`vlib/encoding/utf8/utf8_tables.v` and VTK's `ControlContext` interface.
It accepts the `@[markused]` function in `vlib/json2/attr_utils.v` and
the interfaces with methods in `vlib/json2/custom.v`. The record registry grows
in blocks and holds the types required by `vlib/json2/decode.v`. Record field
storage grows as needed, including for VTK's `Ctl` declaration. It parses
the `unicode_transform_escapes` constant map in `vlib/json2/scanner.v` and
the constant arrays of `RuneRange` in VTK's `lib/emoji_data.v`. The terminal
setup strings in `lib/presenter.v` use two-digit `\xHH` byte escapes.
That file's `active_driver` uses a global optional pointer.
It accepts the `u16`-backed enum in `vlib/encoding/csv` and resolves the
socket types and address families in `vlib/net/aasocket.c.v` from the host
headers. It accepts the fixed-array initializers in `vlib/net/address.c.v` and
the packed structures and union used by the Darwin socket address declarations.
It also parses the socket-option enum tables in `vlib/net/socket_options.c.v`.
It accepts the mbedTLS `$d` defaults and VTK's `title_prefix` initializer,
which concatenates a field from an app metadata constant with a suffix.
The SHA-256 constant table in `vlib/crypto/sha256/sha256block_generic.v`
infers 64-bit elements when its untyped literals exceed the frontend's
signed 32-bit `int` range.
Upstream V 0.5.3 uses platform-width `int` on 64-bit targets. CFabric
still uses 32-bit `int` there and needs to model C `int` independently
when it adopts the wider V type.
The zoneinfo loader callback can return `![]u8`. In v3d, `examples/cube/main.v`
passes the `cube_faces()` array return declaration and the tuple return types
in `vlib/strings/cut.v`. It reaches the mutable string builder.
The frontend accepts the `chan Time` and `chan bool` fields in `time.Ticker`.
The host layout accepts `sync.Mutex` and the atomic fields in `sync.Channel`.
It also accepts `sync.Channel.close_err` with an `IError` default of `none`.
The fixed byte arrays in the Base64 datablock unions share storage with the
corresponding integer fields.
VTK's terminal backend uses C types and constants from system headers.

## Upstream tests

Large V programs lower completed functions in batches so they can exceed
the 16-bit IR node limit across the program. Individual functions and
builds that request whole-program function collection still use the
existing IR limit. Standalone ARM64 and x86-64 object emission grows its code
buffer to fit larger applications such as VTK Desktop.

Run the selected upstream fixtures from a V source checkout.

```sh
python3 tests/test_v.py --vroot /path/to/v
```

The test runner executes the files listed in `tests/test_v.py` directly
from `vlib/v/tests`. Running the full suite will require broader language
and library support, module resolution, and support for the upstream test
tools. [V test suite guide](https://github.com/vlang/v/blob/master/TESTS.md)

## Next milestones

1. **Control flow over more types.** Add optional values and `if value := …`
   bindings, and extend result payloads and error information. Extend
   `match` to sum types. Add custom-iterator loops, select timeouts,
   unbuffered select handoffs, and joinable V threads.
   Expand the upstream test set as each feature lands.
2. **C interoperability.** Extend the C ABI to by-value structs and
   richer callback signatures.
3. **V strings and data.** Keep V strings NUL-terminated and track byte
   lengths and lifetimes. Add interpolation and writable, growable arrays.
   Keep conversions to C strings and pointers explicit.
4. **Library code.** Grow the supported standard-library surface as the
   requisite language features land.
