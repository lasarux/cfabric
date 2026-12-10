# Vala frontend

CFabric parses Vala in [src/frontend/vala](../src/frontend/vala/) and lowers typed
values, calls, and control flow directly to its netlist. The shared optimizer and
code generators consume the same IR for Vala and C.

## Build and run

The default build includes C, Fab, Vala, and the legacy micro-language
translators. Select a smaller build with FRONTENDS.

    make FRONTENDS=vala
    make FRONTENDS=vala test-vala
    ./cfabric example.vala
    ./cfabric --lang=vala -e 'void main () { print ("hello\n"); }'

Use FRONTENDS='c fab vala' LEGACY_MICRO=0 for the three first-class
frontends without the legacy translators. Fab currently uses C for lowering,
so a build that includes Fab also includes C.

Run `./cfabric --help-vala` for Vala-specific options. This help topic and
its options are available in builds that include the Vala frontend.

The CLI supports JIT execution, native object and executable output on hosted
ARM64, and the existing scalar WebAssembly and Verilog targets. The library
exposes cf_compile_vala() alongside cf_compile() and cf_compile_fab().

## Source files and local variables

Pass multiple `.vala` files to share declarations in one compilation unit.
Each file keeps its own `using` directives. Use `--` before program
arguments when running a multi-file program.

    ./cfabric --profile=posix main.vala helper.vala -- argument
    ./cfabric --profile=posix -o app main.vala helper.vala

Typed locals can be declared before assignment. The compiler checks that an
assignment reaches each read on every path. An `out` argument is assigned
after the call completes. Class members without a visibility modifier are
private by default. Calls through a virtual method use the visibility of
its original declaration.

Mutable fields can be declared at file or namespace scope. Use a constant
initializer or assign to the field from a function. Owned references start
out null and acquire ownership on assignment. Struct fields also accept
constant brace initializers.

Statements at file scope start an implicit `void main ()` block. Put
namespace declarations and helper functions before the block or in another
source file. A main block containing `yield` runs as an async entry point in
the GObject profile with GIO.

## Constants

Declare numeric, boolean, and string constants with `const` inside a function,
at file or namespace scope, or on a struct or class. The frontend evaluates
initializers during compilation. Constants can reference other constants and
provide an array size, such as `new int[ROWS * COLUMNS]`.
Scalar arrays also accept runtime lengths. A local initialized with a
literal or immediate length can use a stack buffer when its binding is
stable. Dynamically allocated local arrays own their storage, and assigning
an existing array to another owning variable copies its elements.
Vala-defined functions can return an owning scalar array with its length.
Owning arrays accept `+=` to append an element. Slices such as
`array[start:end]` can borrow the original storage or copy it into an
owning variable.

Rectangular arrays support up to 16 dimensions in both runtime profiles.
Declare a matrix with `int[,] grid = new int[rows, columns]` or initialize
it with `int[,] grid = {{1, 2}, {3, 4}}`. Use `grid[row, column]` to access
an element and `grid.length[0]` or `grid.length[1]` to read a dimension.
The dimension selector must be a constant. `foreach` traverses elements in
row-major order. Each index must be in bounds for its dimension. Slicing and
append are available for one-dimensional arrays. Use `value in array` to
test whether any element equals a value. The search evaluates both operands
once, scans in row-major order, and stops at the first match.

Owning copies and moves carry every dimension, including when arrays contain
managed elements or live in a field. Function parameters and results pass
one length per dimension, with pointer lengths for `ref`, `out`, and
returns. This also applies to supported native bindings and C/VAPI exports.
GIR marks multidimensional signatures as non-introspectable because it can
associate an array pointer with only one length.

Enums support scoped member names, explicit values, casts to and from
integers, and comparisons between values of the same type. A `[Flags]`
enum also supports bitwise combination and complement.
In the GObject profile, source enums and flags have a registered GType for
`typeof`, properties, and signal signatures. Use
`[CCode (has_type_id = false)]` to use the underlying integer GType.
Functions, methods, and constructors can declare default arguments.
Omitted expressions are evaluated at the call in the declaration's scope.
Switch statements work with integer, enum, and string values, with
compile-time case values and grouped labels.
Namespaces can be nested or written with dotted names. The same names work
in `using` directives and qualified symbol references.
Generic functions such as `T identity<T> (T value)` compile specialized
native functions for explicit type arguments such as `identity<int> (42)`.

## Generic classes

Source GObject classes can declare type parameters and use them in instance
fields, methods, and constructors.

    public class ValueBox<T> : GLib.Object {
        private T value;
        public ValueBox (T value) { this.value = value; }
        public T read () { return value; }
    }

    void main () {
        var box = new ValueBox<string> ("hello");
        assert (box.read () == "hello");
    }

All instantiations share the class's GType. Each instance carries the
GType, copy function, and destroy function for its own type arguments.
`typeof (T)` reads that GType, including inside the `construct` block for a
class derived directly from `GLib.Object`. Supported arguments include
strings, GObject references, pointers, enums, and integer types through
32 bits. Nested generic classes are valid type arguments.

Source classes can specialize a generic base as in
`class StringBox : ValueBox<string>` or forward their own type parameters
as in `class ForwardBox<T> : ValueBox<T>`. The base constructor receives
metadata for its resolved type arguments, and inherited fields, properties,
and methods use those types. The generic base definition and its subclass
are compiled together.

A subclass can override a virtual or abstract method with the signature
obtained by substituting the base's type arguments. For example, a subclass
of `ValueBox<int>` can implement `T map (T input)` as
`override int map (int input)`. Calls through either type use the same
virtual method slot. The compiler adapts the slot's pointer-sized generic
arguments and results when the implementation uses concrete scalars.

Hosted shared libraries can export these constructors and methods in C
headers and VAPIs. A C caller passes a `GType`, `GBoxedCopyFunc`, and
`GDestroyNotify` for each type parameter before the constructor's explicit
arguments. A Vala caller gets those arguments from the VAPI. CFabric and
`valac` clients can import the generic class hierarchy from a VAPI.

## Generic interfaces

Source GObject interfaces can declare type parameters. Implementations use
the substituted signature, and calls through the interface use one GType
and a pointer-sized ABI for the type parameters.

    interface Reader<T> : GLib.Object {
        public abstract T read ();
    }

    class TextReader : GLib.Object, Reader<string> {
        public string read () { return "hello"; }
    }

A generic class can also forward its own type parameters to an interface.
Use `[GenericAccessors]` when a default method needs the implementing
instance's type metadata, such as for `typeof (T)` or copying a value of
type `T`. This places the GType, copy-function, and destroy-function
accessors before the ordinary methods in the interface vtable.

## Custom indexing and membership

Classes, interfaces, and structs can provide a `get` method for `obj[key]`,
a `void set` method for `obj[key] = value`, and a `bool contains` method for
`value in obj`. Indexing accepts multiple arguments. Membership evaluates
the container before the value, and each operand is evaluated once.

## Iteration

`foreach` evaluates its collection expression once. For an indexed
collection with an integer `size` property and `get(index)`, it saves the
size and reads elements in index order. Otherwise it calls `iterator()`.
The iterator can expose `bool next()` and `get()` or return each element
from a nullable `next_value()`. A null result ends a `next_value()` loop.
Both methods work with class or struct iterators.

Use an explicit element type or `var`. A closure that captures the element
keeps that iteration's value. See [iterators.vala](../examples/vala/iterators.vala).

## Checked array views

Use `--checked-views` to check a single Vala source file in native JIT or
`--emit-only` mode on hosted ARM64 and x86-64. The mode accepts top-level
functions with scalar or borrowed array results, owning integer arrays,
and read-only `unowned` views. Borrow a whole multidimensional array with
`unowned int[,] view = grid`.
It checks each access against the array or view's length.

An unowned view keeps its source storage under a shared loan through its
last possible use, including uses through copies and as call arguments.
You can replace, append to, or write to the owner after that use in the
same block. A possible future use after a branch join or on a later loop
iteration keeps the loan active. Direct helper bodies are checked for writes
to array parameters, including writes through forwarded arguments. Calls with
unknown effects are rejected in this mode.
A helper with exactly one array parameter can return an unowned integer
array view of that parameter. The verifier checks the result's origin on
each return and keeps the caller's array under a shared loan through the
last use of the result. Such a helper must leave its input read-only.
A checked `foreach` keeps a shared loan on the array during iteration.

With `--pkg gio-2.0`, checked top-level async functions can take scalar
parameters, return a scalar or `void`, and hold owned integer arrays across
`yield`. Use `GLib.Idle.add (name.callback); yield;` to suspend and resume
on the task's main context, or use `yield name (...)` for a checked async
call. The frame records its starting OS thread and checks it at resume
and destruction. The checker rejects an unowned view used after either suspension,
including uses in a catch handler. Checked `try` supports one catch clause.
An async `main` handles its errors locally.

In the GObject profile, `__checked_thread (worker, array)` lends a local
owned `int[]` exclusively to a named checked `int worker (int[] array)`.
The call joins before returning the scalar result and restoring access to
the array. A view used later cannot overlap this handoff. If GLib cannot
create the thread, the same checked worker runs on the caller's thread.
Workers use the checked function subset, including its restrictions on
foreign calls.
[GLib thread creation](https://docs.gtk.org/glib/ctor.Thread.try_new.html) ·
[GLib join](https://docs.gtk.org/glib/method.Thread.join.html)

The compiler drops bounds checks it can prove from a stable array shape and
constant indices. A remaining multidimensional access emits one guard for
all unproven indices. Flat `foreach` computes the element count once and
uses the loop condition to bound each access. Checked code can inline
short, straight-line scalar helpers without moving the surrounding memory
accesses or cleanup.

The [last-use example](../examples/vala/checked_view_last_use.vala) covers
append after a borrowed read, mutation on a branch, and fresh borrows in a
loop. The [checked Vala examples](../examples/vala/README.md) run under
`make test-vala`.

The GObject profile also checks local `GLib.HashTable<string,string>`
instances constructed with `GLib.str_hash` and `GLib.str_equal`. An owning
alias declared from another local shares the same table identity. A
`lookup` or `get` result can initialize an `unowned string?`. Table
mutations such as `replace` and `remove_all` are rejected through any
alias while an entry or a copy of it can still be used. The checker
currently accepts literal string keys and values and keeps table bindings
fixed after declaration. [Checked HashTable example](../examples/vala/checked_hash_entries.vala)

## Method contracts

`assert (condition)` evaluates a boolean once and terminates with the
profile's assertion diagnostic if it is false. In the GObject profile,
`assert_not_reached ()` terminates unconditionally.

    int half (int n)
        requires (n >= 0)
        ensures (result >= 0)
    {
        return n / 2;
    }

Functions and ordinary methods can declare multiple boolean `requires` and
`ensures` clauses. Preconditions run at entry. A failed precondition reports
the failure and returns the profile's fallback value without entering the
body. For example, a signed integer function returns `-1` under GObject and
`0` under POSIX. Postconditions run on each normal exit, including fallthrough
from a void function. A postcondition can read the return value as `result`
in a non-void function. Failure reports a warning and preserves the return
value.

The frontend warns about provable violations in simple constant expressions
and direct calls. The optimizer removes checks it can prove, including integer
checks implied by a successful precondition or an earlier branch. Inlined
calls can also use ranges known at the call site. Checks that can fail still
report a diagnostic, and contract expressions retain their side effects.
Constructors can declare both clauses. A failed class constructor
precondition returns null before instance allocation. Postconditions can read
the constructed instance through `this`. Virtual and abstract declarations
check their contracts around dispatch, and concrete implementations check
any contracts declared on their own bodies. Contracts on `extern` declarations
are type-checked and have no runtime effect.

## Errors

The GObject profile supports `errordomain`, `throws`, `throw`, and
`try`/`catch`/`finally`. A `throws` clause can list domains or individual
error codes. Catch clauses match in source order. Use `catch (Error error)`
or `catch { ... }` to handle any error.

    errordomain ParseError { INVALID }

    int positive (int value) throws ParseError {
        if (value <= 0) throw new ParseError.INVALID ("expected positive, got %d", value);
        return value;
    }

    int main () {
        try {
            return positive (-1);
        } catch (ParseError.INVALID error) {
            print ("%s\n", error.message);
            return 1;
        }
    }

A caught error exposes its `domain`, `code`, and `message`. An error can be
copied, rethrown, or tested with `is`. A `finally` block also runs on return,
break, continue, and propagation through the protected statement.

Throwing methods, constructors, and delegates use the GLib `GError **`
calling convention. A source `extern` declaration with `throws` calls a C
function with that error parameter. Supported stock VAPI declarations also
use it, including `GLib.Dir.open` and `GLib.File.read`. A public source
error domain exports a quark getter and an enum GType getter for C callers.
The enum GType reports the domain's numeric codes, names, and nicknames.
`typeof (Domain)` yields the boxed `GError` type, as it does in `valac`.

The POSIX profile accepts error domain declarations and rejects error
creation, `throws`, `throw`, and `try`, consistent with the Vala profile.

## Struct methods and classes

    struct Point {
        public int x;
        public int y;

        public Point (int x, int y) {
            this.x = x;
            this.y = y;
        }

        public void move (int distance) {
            x += distance;
        }

        public int sum () {
            return x + y;
        }
    }

    int main () {
        var p = Point (40, 0);
        p.move (2);
        return p.sum ();
    }

Calls pass a typed receiver directly. A method can read and write fields by
name or through this. Struct locals have value-copy semantics and struct
parameters are passed by reference. The optimizer can inline methods and
replace non-escaping fields with scalar registers. Plain classes have named
or default constructors, heap allocation, and reference counting for fields,
locals, and return values.

Source classes can inherit fields and methods from other source classes.
Derived constructors can call a base constructor with `base (...)` or
`base.name (...)`. The default base constructor runs when the derived
constructor omits the call. A base-class reference retains the full
instance, and finalization runs the derived and base destructors in order.
Non-compact source classes can declare virtual and abstract methods and
override them. Calls through a base reference dispatch to the actual instance
type. An explicit `base.method (...)` invokes the inherited implementation.
Mark a function or method `inline` to give its direct calls an inlining
preference in the shared optimizer. The optimizer still checks the call
and code size before inlining.
Mark a class `sealed` to prevent inheritance or use `new` to hide an inherited
member.
Interfaces can require a source base class and other interfaces. Source
classes can implement abstract and virtual interface methods, either by
name or with an interface-qualified implementation. Interface references
retain the instance and dispatch to the correct implementation.
Abstract properties can be implemented with automatic storage or custom
accessors. Virtual class and interface property access uses the same
dispatch as virtual methods.
Getters and setters can declare independent `public`, `internal`,
`protected`, or `private` visibility within the property's own visibility.
Virtual property overrides use the access rules of the original declaration.
`is` tests the runtime class or interface and `as` returns the typed reference
or null. These operators work on source classes and imported GObject types.
Classes derived from `GLib.Object` or a supported imported GObject class
register a native GType. They use the actual parent layout, private instance
storage, GObject reference operations, and native virtual method slots.
Public and protected instance fields follow the parent instance in the native
layout. Private fields and automatic property storage use GType private data.
Creation methods can chain to `this (...)` or `base (...)`. A GObject
creation method can pass supported native properties to `Object` before
instance construction, as in [gtkhello.vala](../examples/vala/gtkhello.vala).
A GObject `construct { ... }` block runs through the native constructor hook
after the parent constructor has initialized the instance.
Supported public properties on GObject subclasses register with the native
class. Use `get; construct;` for a construct-only property and
`get; set construct;` for a property writable during and after construction.
Automatic setters notify native listeners when the value changes.

Nullable numeric, boolean, enum, and supported struct values use pointer-sized
storage in both profiles. Assigning a value creates a box, assignment between
owning variables copies the payload, and `(owned)` moves the box. Use a cast
or a non-nullable destination to read the payload and `??` to provide a
fallback for null.

Structs can own delegates, boxed values, strings, and class references.
Copying a struct retains its references and copies its owned payloads.
`ref` updates the caller's storage, and `out` transfers the new value back
after a successful call. These rules also apply to managed fields nested
inside a struct.

In the GObject profile, `lock (member) { ... }` takes a recursive mutex for
a field or property declared by the current non-compact class. Scoped locks
release on fallthrough, `return`, `break`, and `continue`. Pair an unscoped
`lock (member);` with `unlock (member);`.
Static fields and properties use shared class storage and can be accessed by
type name. Constant initializers are available immediately. Runtime
initializers and `static construct` run once when the class is initialized.
Static members support locking in the GObject profile.

`class` fields in the GObject profile belong to the runtime class of the
receiver. A subclass starts with its parent's class state and can change
its own copy in a `class construct` block. GType runs each applicable
class construction block when initializing a class, including when a
subclass initializes for the first time.
Classes and interfaces can contain nested classes, interfaces, structs, enums,
and delegates. Use `Outer.Inner` to qualify a nested type outside its scope.
Declarations can refer to nested types defined later in the enclosing type.
Interfaces with a GObject prerequisite register with GType as well. Their
prerequisites and method tables are visible to native GObject callers.
Ordinary non-compact classes in the GObject profile register as fundamental
GTypes with native virtual methods, atomic reference counting, and a
`GValue` table. The POSIX profile uses CFabric's libc-backed class layout.

`[Compact]` classes have a native field layout without a reference count
header. An owning local releases the instance at scope exit, while an
`unowned` reference borrows it. Use `[Compact (opaque = true)]` for private
instance fields.
Use `~ClassName ()` to run a destructor before the compiler releases the
instance's fields and storage.
Native classes support automatic properties and custom `get` and `set`
accessors. Accessors call native methods, and automatic properties store
their value in the instance.

A `weak` reference borrows its target without increasing the reference
count. It keeps its stored pointer when the target is finalized. Use
`GLib.WeakRef` when you need `get()` to return null after finalization.
A weak automatic property can declare `owned get` to return a strong
reference while leaving its backing field weak. Parameters use `unowned`
to declare a borrow.

## Native calls

The frontend has built-in signatures for a subset of Posix, GLib, GIO, and
GTK 4. Add a package with `--pkg NAME` or `--pkg=NAME` before the source file.
CFabric reads the installed `.pc` files, follows versioned dependencies,
and collects compiler and linker flags. Use `PKG_CONFIG_PATH` to add search
directories and `PKG_CONFIG_LIBDIR` to override the default directories.

    ./cfabric --pkg glib-2.0 -o example example.vala
    ./cfabric --pkg gtk4 -o gtkhello examples/vala/gtkhello.vala

Imported GObject instances use the library's reference operations.
`typeof` returns the native `GLib.Type` for scalar and imported GObject
types. Its `name()` and `is_a()` methods call the GObject runtime.
Source GObject subclasses can declare signals that return scalar, string,
pointer, or GObject values. A signal declaration with a body provides its
default handler. Subclasses can override virtual default handlers.
With `[Signal (detailed = true)]`, use `object.signal["detail"]` to connect or
emit with a detail. Connect a lambda with `.connect()` or `.connect_after()`.
Captured objects and mutable scalars stay alive until disconnection, and a
capture that names the signal sender can use the callback's instance argument.
The installed GTK and GIO VAPIs supply these declarations for the GTK
Hello World example when available.
Delegates support named functions, bound class methods, and lambdas with
expression or block bodies. Closures share captured local variables and
keep their state alive when the delegate is returned or copied.

A function declared inside a block is available after its declaration.
It can capture and update enclosing locals, use the enclosing instance, and
be assigned to a compatible delegate. A `static` local function has no
runtime captures.

Use `[CCode (has_target = false)]` for a native function pointer. Other
delegate arguments pass a function pointer and user data. An `owned`
delegate argument to an extern or VAPI function also passes a destroy
notification. Use `[CCode (scope = "async")]` for a native API that will
invoke the callback once. An ordinary delegate argument borrows the callback
for the duration of the call.

Set `instance_pos` on a delegate to position its user data within the
callback. Use `pos`, `delegate_target_pos`, and `destroy_notify_pos` on
native parameters to arrange the arguments of the call itself.
Delegate signatures can include `ref` and `out` parameters. When a delegate
crosses the native ABI by `ref` or `out`, C receives addresses for the
function pointer and user data, plus a destroy-notifier address for an
owning delegate. An ignored `out` delegate passes null for all addresses.
A failed call keeps `ref` updates and discards any unpublished `out` delegate.
An owned delegate returned from a synchronous native function uses the
function's return value for the callback and two output pointers for the
user data and destroy notification. Use `delegate_target_pos` and
`destroy_notify_pos` on the function if the C signature reorders the outputs.
For both parameters and results, `destroy_notify_pos` defaults to the
delegate target position plus 0.01.
An `unowned` delegate result uses the callback return and a single
user-data output. The owner decides how long the callback and its
data remain valid, including when Vala stores or forwards the delegate.
GObject virtual calls, Vala overrides, and Vala implementations of native
interfaces support owned and borrowed delegate results, including calls
through wrapperless interface slots.
Generated library headers, VAPIs, and GIR describe supported public delegates.
A native caller passes the callback and its data to a borrowed parameter,
and also passes a destroy notification to an `owned` parameter. A shared
library returns the callback and writes its data through the target output.
An owned result also writes a destroy notification. A caller that only
checks for a borrowed callback can pass a null target output.

`--pkg NAME` also looks for `NAME.vapi` in the Vala data directories.
`--vapidir DIR` adds a search directory ahead of the installed bindings.
An adjacent `NAME.deps` lists further VAPI packages, one per line. A
binding package can omit its own `.pc` file when its symbols come from libc
or a declared dependency.

Installed VAPIs supply supported native functions, opaque compact classes,
GObject classes, constructors, interfaces, and signals with supported signatures.
CFabric links native entry points directly. For example, Vala code can call
`GLib.File.read` on an imported interface and catch its errors.
GObject subclasses can use the default C names derived from their namespace
and class even when a generated VAPI omits those names.
CFabric resolves enum and flags members through their GType getter at runtime.
For native enums and flags without a getter, it reads member
values from the binding's C headers on the native host. Compact boxed types
such as JSON-GLib's `Json.Node` use the VAPI's copy and free hooks. CFabric
passes the binding's GType to `g_boxed_copy` and `g_boxed_free`.

Source classes can implement imported interfaces such as `GLib.Initable` and
override supported virtual methods declared by imported classes. CFabric
uses the installed C headers and package flags to determine native vtable
offsets. Native virtual array calls use the binding's length positions
and types. Overrides support counted and zero-terminated results, including
methods on wrapperless interfaces. A borrowed zero-terminated result keeps
its original buffer, which must already have the terminator. For
`InetAddress.to_bytes()`, the receiver supplies the length.
A supported ordinary struct parameter passes a pointer to a copy
of its fields. A native function returning such a struct takes a pointer
to zero-initialized result storage after the regular parameters. Compatible
managed fields such as strings keep their Vala ownership in the result.
For C functions that pass or return plain-data structs by value, mark the
binding type with `[SimpleType]` and give its C name and header in
`[CCode]`. Select the function's header with `--vala-c-header` in a hosted
build. CFabric reads the field layout from the header and uses the host C
compiler to lower the call's aggregate ABI.
Bindings that require C macros or generic ABI lowering need further support.

On hosted ARM64 and x86-64 for macOS and Linux, a source function or
nonvirtual method can declare `...` after its fixed parameters. Use
`va_list ()` in its body, `args.arg<T> ()` for scalar and reference
arguments, and `va_list.copy (args)` to read independently from the same
position. A cursor can be passed to a native function with a `va_list`
parameter. Keep the cursor within the variadic call's lifetime. Vala
callers append a null sentinel by default. `[PrintfFormat]` and
`[ScanfFormat]` suppress the sentinel. Ordinary variadic methods can
choose a sentinel with `[CCode (sentinel = ...)]`. Use an explicit C name
to call a source variadic function from a linked C object. On macOS ARM64,
named scalar stack arguments follow
the platform's packed layout and the variadic arguments start at the next
eight-byte boundary.

With `--pkg gio-2.0` in the GObject profile, `async` functions and GObject
methods can start with `.begin()` and retrieve the result or error in a
completion callback with `.end()`. Within an async function, use `yield`
with a source or imported async call as a statement, local initializer,
local assignment, or return value. Use `GLib.Idle.add (method.callback)` or
`GLib.Timeout.add (interval, method.callback)` followed by `yield;` to resume
through a GLib source callback.

Virtual and abstract async methods dispatch both the start and finish calls
through the runtime type. This works with `yield`, `.begin()` and `.end()`,
and calls through GObject interfaces. An override can use `yield base.method ()`
to invoke its parent's implementation.

An `async main` can return `void` or `int` and take an optional
`string[] args` parameter. CFabric runs a GLib main loop until the entry
point finishes and uses its integer result as the process exit status.

`GLib.HashTable<K,V>` supports string, pointer, GObject, and up to 32-bit
integer keys and values. The constructor accepts native hash and equality
callbacks such as `GLib.str_hash` and `GLib.str_equal`. The table owns its
strings and GObject references. `lookup` and `get` borrow results.
The same element types work with `GLib.List<T>`, `GLib.SList<T>`,
`GLib.Queue<T>`, and `GLib.GenericArray<T>`. Lists support append, prepend,
insert, reverse, search by index, and `foreach`. Queues support push, peek,
and pop at the head, tail, or an index, plus reverse, length, and emptiness
checks. Generic arrays support insertion, removal, ownership transfer with
`steal_index`, indexed reads and writes, and `foreach`.
With `--pkg gee-0.8`, `Gee.ArrayList<T>` and `Gee.HashMap<K,V>` call libgee
directly. Both support indexed reads and writes, `clear`, and the `size`
property. Array lists support insertion, removal, membership checks, and
`foreach`. Hash maps support `has_key`, `has`, and `unset`.

Functions can also be declared directly in Vala source. Use extern to call
a symbol with the same name or CCode to specify its native name.
An `extern class` marked `[Compact]` can bind opaque C handles, with
`CCode` specifying its native function prefix and its retain, copy, or
cleanup hooks. Native methods can place the receiver last with
`instance_pos = -1`. Array parameters can omit or reposition their length
using `array_length` and `array_length_pos`.
`[ReturnsModifiedPointer]` stores a native method's returned pointer back
into the owning compact instance variable.

    [CCode (cname = "getpid", cheader_filename = "unistd.h")]
    extern int system_pid ();

    void main () {
        print ("%d\n", system_pid ());
    }

Extern calls use scalar and pointer ABI types. Ref and out parameters pass
the address of a typed local or field, including structs whose field layout
matches the native declaration. CFabric can link a native object alongside a
Vala file or resolve a symbol registered with cf_add_symbol() in an embedding
host.
Vala-defined functions also support scalar and struct `ref` and `out`
parameters.

## Building a shared library

On hosted ARM64, request a C header, VAPI, and GIR alongside the shared
library. Use the platform's shared-library suffix for the output.

    ./cfabric -shared -o libdemo.so --header demo.h --library demo --gir Demo-1.0.gir demo.vala

`--library demo` defaults the binding filename to `demo.vapi`. Use
`--vapi <path>` to choose another filename. A VAPI output also generates a
sibling header unless you specify `-H` or `--header`.
The GIR filename supplies its namespace and version.

The generated interface covers public enums, flags, and error domains.
It covers public functions with supported scalar,
string, pointer, input array, and ref/out types, and public GObject classes
with supported constructors, methods, and property accessors. The header
declares opaque GObject class types and their GType registration functions.
Public variadic functions and nonvirtual methods with native-compatible
parameters and results emit `...` in their C header and VAPI. The VAPI
preserves their sentinel and format attributes. Pass a borrowed `va_list`
to expose a companion entry point for callers that already have a cursor.
GIR describes both signatures with `introspectable="0"` because the
introspection runtime cannot marshal these arguments.

## Runtime profiles

Official Vala defaults to the GObject profile for GTK and other GType-based
libraries. Its POSIX profile targets a libc baseline and implicitly imports
`Posix`. The profile selects the default bindings, the `POSIX` or `GOBJECT`
conditional symbol, and the runtime operations used by compiler-generated code.

CFabric defaults to `--profile=gobject`. Its standard printing and owned
string operations use GLib. Select `--profile=posix` or its alias
`--profile=libc` for libc printing and owned strings and an implicit
`Posix` import. Use `#if POSIX` and `#if GOBJECT` to select
profile-specific declarations. The lexer also supports `#elif`, `#else`,
and `#endif`, with custom symbols defined by `-D NAME`.
The POSIX profile can still call libraries supplied
explicitly with `--pkg`. The library also exposes
`cf_compile_vala_with_profile()`. Use
[posix.vala](../examples/vala/posix.vala) as the libc reference and
[gtkhello.vala](../examples/vala/gtkhello.vala) as the GObject reference.
On the native host, CFabric loads the installed `posix.vapi` in the POSIX
profile. The GObject profile can opt in with `--pkg posix` and use qualified
names or `using Posix;`. The loader also searches `--vapidir` for the
binding. The functions supplied by libc need no `posix.pc` file.

The binding adds calls such as `getgid()`, `pipe()`, and `opendir()`.
The host C compiler supplies integer constants such as `O_CREAT` and
`EBADF` from the installed headers. `Posix.errno` accesses libc's
thread-local error value. The built-in subset remains available if
`posix.vapi` is missing. C record layouts such as `Posix.Stat` and
function-like C macros such as `S_ISDIR` still need binding support.

`"value=%d".printf (42)` returns a formatted string. The POSIX profile
uses libc `asprintf` for formatting where available. String templates
can interpolate scalars and strings using `$name` and `$(expression)`.
Quoted strings can span lines. Triple-quoted strings preserve newlines,
indentation, dollar signs, and backslashes verbatim.
Owning string locals and class fields release their contents when overwritten
or destroyed. String array elements and struct fields use borrowed storage.

Regular expression literals such as `/^https?:\/\//i` produce a `GLib.Regex`
using the installed `glib-2.0` VAPI. The compiler validates patterns with
GLib and each literal is compiled once on first use by the generated program.
Modifiers `i`, `m`, `s`, `x` and `o` select case-insensitive, multiline,
dot-all, extended and optimized matching, respectively. Use `\/` for a slash
inside the pattern. Other escapes are passed through to GLib.

Full upstream VAPI coverage, generic classes, and implicit generic argument
inference are outside the current subset.
