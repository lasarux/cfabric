# Ownership and safety

[TForth manual](README.md)

An owner represents responsibility for releasing one resource. `slice-new`
puts an `owned-slice` on the stack. `SWAP` and `>R` move that value. `DUP`,
`OVER`, and `R@` can copy ordinary values and shared views, and reject
copying an owner or an exclusive view. Passing an owner to a word with an
`owned-slice` input transfers responsibility to that word. `DROP` releases
an owned buffer or closes an owned file.

A borrow is a bounded view derived from an owner. `borrow` leaves the owner
underneath a shared read-only view. `borrow-mut` creates an exclusive view.
A shared view prevents conflicting writes while it is needed. An exclusive view prevents
both reads and writes through the owner. Both prevent releasing or
transferring the owner while a view is live. A view keeps its origin when
copied, offset, or moved to the return stack.

## Read, end the borrow, and write

```forth
1 slice-new
0 21 slice!
borrow 0 slice@ . drop
0 42 slice!
0 slice@ . drop
```

This prints `21` and `42`. After the first `.`, the stack contains the owner
and the shared view. The following `drop` discards the view, so `slice!`
can mutate the owner. The final `drop` releases the buffer.

For shared slices the compiler also lets `slice!` write through the owner
after the last use of every view. Both compilation paths follow copies and
moves through the data and return stacks, branches, and loop back-edges.

```forth
1 slice-new borrow >r
r@ 0 slice@ . drop
0 42 slice!
r> drop
0 slice@ . drop
```

This prints `0` and `42`. The copy on the return stack is only discarded
after the write. A subsequent read, length query, or call using that copy
would make the write fail to compile. Discard all views before releasing or
transferring their owner. Byte and string views and exclusive borrows still
require explicit ends.

## Write through an exclusive view

```forth
1 slice-new borrow-mut
0 42 slice!
drop
0 slice@ . drop
```

`slice!` keeps the `mut-slice` on the stack, so it can write again. The first
`drop` ends the exclusive borrow. The owner can then read the updated value.
Both compiler paths enforce the borrow and the bounds of each write.

`split-mut` consumes a `mut-slice` and an element index, then leaves the
two disjoint mutable views in left-to-right order. The split index may
equal the input length. Either half can be split again. Each view retains
the owner's origin, so the owner stays exclusively borrowed until all
resulting views are discarded.

Use `reborrow` to read part of a mutable borrow through a shared view.
It leaves the mutable parent underneath the shared child. Discard every
child copy before accessing or discarding the parent. Subslice and
borrowed-result calls preserve that relationship. A disjoint sibling
from `split-mut` remains usable while the parent is suspended.

## Loans on the return stack

```forth
1 slice-new borrow >r
drop
r> drop
```

This example fails at `drop`. The view on the return stack still
borrows the allocation. A return must account for every owner and empty the
return stack. A word can read a view supplied by its caller, consume an
owned input, or return a view or owner under the rules below.

## Return an allocation

```forth
: make_slice ( i64 -- owned-slice ) slice-new ;

42 make_slice borrow slice-len . drop drop
```

This prints `42`. The call transfers the allocation to the caller. The caller
ends the borrow and releases the owner with the two `drop` words. The compiler
checks the same transfer on each `EXIT` and at the end of the definition.
Words returning `owned-slice` are private to the compiled TForth source,
including files loaded with `INCLUDE`.

## Return a view tied to an input

```forth
: second ( slice@src -- slice@src )
  1 1 slice-sub
;

3 slice-new 1 42 slice!
borrow second
0 slice@ . drop
drop
```

This prints `42`. The `@src` label binds the returned shared slice to the
input named `src`. The compiler checks the origin at every `EXIT` and at
the end of the definition. A result can be the input itself, a copy, a
subslice, or a result from another word that preserves that origin. Each
input label must be unique within the definition. A result must name one
shared slice input.

`slice-sub` takes a start index and an element count. It checks the range
against the input length and permits empty ranges at the end of the slice.
The returned view borrows the same allocation in the caller, so dropping
the owner or writing before a later use of the view is a compile-time
error. The result uses a private ABI within the TForth compilation.

## Transfer a slice to a thread

```forth
thread-worker : fill ( owned-slice -- owned-slice )
  0 42 slice!
;

: main ( -- i64 )
  1 slice-new
  spawn-thread fill if
    join-thread
  else
    0 17 slice!
  then
  0 slice@ swap drop
;
```

On success, `IF` receives a noncopyable thread handle. `join-thread`
consumes it and returns the worker's owned slice. On failure, `ELSE`
receives the original owner. Discard its views before spawning. The handle
can move between both stacks and every normal exit must account for it.
Workers can call other declared workers and use checked scalar and slice
operations. Access to shared mutable cells and raw native calls is outside
the worker subset.

This surface is available on hosted ARM64 through generated C and the
POSIX thread runtime. See the [thread safety RFC](../rfc/safetyplan.md#saf-014).

## Suspend and resume an owned slice

```forth
task-word : fill_task ( owned-slice -- owned-slice )
  task-yield
  0 42 slice!
;

: main ( -- i64 )
  1 slice-new task-start fill_task
  task-resume if
    drop 1
  else
    task-resume if
      0 slice@ swap drop
    else
      task-cancel 2
    then
  then
;
```

`task-start` moves the input owner into a noncopyable task handle.
`task-resume IF` selects the completed or pending branch. The completed branch
receives the returned owner, and the pending branch receives the same
handle. `task-cancel` consumes a pending handle and releases its saved
owners, starting from the top of the return stack and then the data stack.

Only scalars and owned slices can remain on either stack at `task-yield`.
A task runs only during an explicit resume. The compiler stores the two
logical stacks in a typed frame at each yield. The first implementation
uses generated C on hosted native targets.
[Coroutine safety RFC](../rfc/safetyplan.md#saf-026)

## What the checks cover

| Check | When it happens |
| --- | --- |
| Stack depth, type, and declared result | During compilation at word uses, control-flow joins, and exits. |
| Copying, transferring, or releasing an owner with a live view | During compilation, including uses of either stack. |
| Index, length, and UTF-8 boundary checks | During execution where the value depends on input. |
| Integer overflow, narrowing, and invalid division | During execution for checked arithmetic. Wrapping words have explicit modulo behavior. |
| Imported native behavior and exported buffer lifetime | The caller and callee must uphold the [C boundary contract](interop.md). |

At `THEN`, both incoming paths can supply different `owned-slice` owners to
the same slot. Neither path may also carry a view of its selected owner on
the data or return stack. The joined slot owns whichever allocation the
branch produced.

A shared slice can also come from different owners on the two incoming
paths of `THEN`. Keep both owners available and the checker treats the
view as borrowing either one until it ends. Shared-result calls and
subslice operations carry the set of possible origins forward.

At a loop back-edge an `owned-slice` can replace the owner in the same slot.
The body must consume the old owner, and neither stack may carry a view of
the changing allocation into the next iteration. Unchanged owners and their
live views can still cross the edge. Each loop-carried view keeps the same
set of possible origins at the back-edge. TForth permits checked console and
filesystem operations available to the process.

## Slices and ownership

| Word | Stack effect |
| --- | --- |
| `slice-new` | `( i64 -- owned-slice )` |
| `borrow` | `( owned-slice -- owned-slice slice )` |
| `borrow-mut` | `( owned-slice -- owned-slice mut-slice )` |
| `slice-len` | `( S -- S i64 )` |
| `slice@` | `( S i64 -- S i64 )` |
| `slice-sub` | `( slice i64 i64 -- slice )` |
| `split-mut` | `( mut-slice i64 -- mut-slice mut-slice )` |
| `reborrow` | `( mut-slice -- mut-slice slice )` |
| `slice!` | `( W i64 i64 -- W )` |
| `bytes-new` | `( i64 -- owned-bytes )` |
| `borrow` | `( owned-bytes -- owned-bytes c-addr )` |
| `borrow-mut` | `( owned-bytes -- owned-bytes mut-c-addr )` |
| `bytes-len` | `( B -- B i64 )` |
| `C!` | `( i64 mut-c-addr -- )` |
| `drop` | Releases an owned buffer or discards other values. |

`S` is any slice type, `W` is `owned-slice` or `mut-slice`, and `B` is a byte
buffer or byte view. Indices start at zero. `slice!` takes the index below
the value. The allocation words return zero-filled buffers and abort on an
invalid length or allocation failure. `C!` consumes an exclusive byte view
and writes the first byte. It checks for a nonempty view and a value in
0 through 255. `C@`, `CHAR+`, and byte offsets also work with exclusive
byte views. Buffer words require a hosted native target.

Owned buffers can move around the stack or transfer to a word that takes
ownership. Each normal path must consume or transfer its owners.
A shared borrow permits reads until every copy of the view is consumed.
An exclusive borrow grants access through one noncopyable view and blocks
owner reads as well as writes and other borrows. Both kinds block releasing
or transferring the owner. Offsetting a view preserves its borrow origin.
Exclusive views are local to the word. Branches and loop back-edges check
the types, owners, and borrow origins they carry.
