# Text and bytes

[TForth manual](README.md)

## Strings

`S" Hello"` pushes a read-only `c-addr` and an
`i64` byte count. The literal starts after the first delimiter following
`S"` and ends at the closing quote or the end of the line. Backslashes are
literal bytes. The address carries the backing storage's size for bounds
checks. `TYPE ( c-addr i64 -- )` writes exactly the requested number of
bytes and aborts if the count is negative or exceeds the available size.
Like CFabric's `CfStr`, the pair describes a length-delimited byte range.
`C@` loads the first byte as a nonnegative `i64`. `CHAR+` advances one
byte and reduces the available extent by one. Both abort on an empty
range. `CHARS` is the identity because a character occupies one byte.
`+` also accepts a `c-addr` and a nonnegative byte offset in either order.
The offset can reach the end of the range, and the resulting address
carries the remaining extent.
`." Hello"` prints a literal directly. `CR` prints a newline and `SPACE`
prints one space. `EMIT ( i64 -- )` writes one byte on a hosted target
and aborts for values outside 0 through 255.
[Forth Core S"](https://forth-standard.org/standard/core/Sq) ·
[Forth Core TYPE](https://forth-standard.org/standard/core/TYPE) ·
[Forth Core ."](https://forth-standard.org/standard/core/Dotq) ·
[Forth EMIT](https://forth-standard.org/standard/core/EMIT)

Bare double-quoted literals such as `"Hello"` push `cstr` for C interop.
They support `\n`, `\r`, `\t`, `\\`, and `\"`. TForth also accepts
`TYPE ( cstr -- )` to print a NUL-terminated string.

### Length-delimited strings

`S\" A\zB"` produces three bytes, including an embedded NUL. Escaped
literals support the Forth Core Extension escapes, including `\xHH`
for one byte. `C" hello"` produces a bounded counted string with a
one-byte length prefix. `COUNT` checks that prefix against the readable
extent and produces the payload address and length.
[Forth S\"](https://forth-standard.org/standard/core/Seq) ·
[Forth COUNT](https://forth-standard.org/standard/core/COUNT)

| Word | Stack effect | Behavior |
| --- | --- | --- |
| `/STRING` | `( c-addr i64 i64 -- c-addr i64 )` | Skips the requested number of bytes, from zero through the input length. |
| `COMPARE` | `( c-addr i64 c-addr i64 -- i64 )` | Compares unsigned bytes lexicographically and returns `-1`, `0`, or `1`. |
| `SEARCH` | `( c-addr i64 c-addr i64 -- c-addr i64 bool )` | Returns the suffix at the first match, or the original range and `false`. An empty needle matches at the start. |

These words validate supplied lengths against the backing extent. A
returned byte view borrows the same storage as its source.
[Forth String word set](https://forth-standard.org/standard/string)

### UTF-8 views and owned strings

| Word | Stack effect |
| --- | --- |
| `utf8?` | `( c-addr i64 -- bool )` |
| `utf8` | `( c-addr i64 -- str )` |
| `str-slice` | `( str start length -- str )` |
| `str-len` | `( str -- str i64 )` or `( string -- string i64 )` |
| `str>bytes` | `( str -- c-addr i64 )` |
| `string-new` | `( c-addr i64 -- string )` |
| `string-append` | `( string c-addr i64 -- string )` |
| `borrow` | `( string -- string str )` |
| `TYPE` | `( str -- )` |

`str` is a read-only UTF-8 view. `utf8?` tests the encoding of a valid
byte range. `utf8` and `string-new` abort on malformed UTF-8. `str-slice`
takes a byte offset and count and accepts endpoints at UTF-8 character
boundaries. Indexing, lengths, and output include embedded NUL bytes.

`string` holds uniquely owned UTF-8 storage. `string-new` copies its
input, and `string-append` validates and copies additional bytes into
grown storage. `drop` releases the allocation. A live view prevents
growth or release. Owned strings stay in the creating word or script.
A `str` can be passed to another word while its backing storage stays live.
