# I/O and source libraries

[TForth manual](README.md)

## Console and file access

`KEY` returns the next input byte as an `i64` and returns `-1` at EOF.
`ACCEPT ( mut-c-addr i64 -- i64 )` consumes a writable view, reads up to
the requested limit or a newline, and returns the byte count without the
newline. `SPACES` writes a nonnegative count of spaces. `CHAR` and
`[CHAR]` take the first byte of the following source token.

File words operate on hosted targets. `R/O`, `W/O`, and `R/W` push a
mode. `BIN` keeps that mode, since the streams already use binary I/O.
Filenames use bounded `c-addr i64` ranges and reject embedded NUL.

| Word | Stack effect |
| --- | --- |
| `OPEN-FILE`, `CREATE-FILE` | `( c-addr i64 mode -- file ior )` |
| `CLOSE-FILE` | `( file -- ior )` |
| `READ-FILE` | `( mut-c-addr i64 file -- file count ior )` |
| `READ-LINE` | `( mut-c-addr i64 file -- file count bool ior )` |
| `WRITE-FILE`, `WRITE-LINE` | `( c-addr i64 file -- file ior )` |
| `FLUSH-FILE` | `( file -- file ior )` |
| `FILE-POSITION`, `FILE-SIZE` | `( file -- file i64 ior )` |
| `REPOSITION-FILE` | `( i64 file -- file ior )` |
| `RESIZE-FILE` | `( i64 file -- file ior )` |
| `FILE-STATUS` | `( c-addr i64 -- info ior )` |
| `DELETE-FILE` | `( c-addr i64 -- ior )` |
| `RENAME-FILE` | `( old-addr old-len new-addr new-len -- ior )` |

A file is a noncopyable handle local to the word. Operations return the
handle for the next operation, and `CLOSE-FILE` or `DROP` consumes it.
An `ior` of zero means success. On open failure, consume the unopened
handle with `DROP` or `CLOSE-FILE`. `CREATE-FILE` truncates an existing
file. `READ-LINE` stops at LF, which it consumes without storing, and
returns `false` when it reaches EOF before reading any bytes.

`RESIZE-FILE` takes a nonnegative byte count, keeps the handle, and
restores its position on success. `FILE-STATUS` currently reports existence,
with zero in both result cells for an existing path and `-1` for both on
failure. `DELETE-FILE` unlinks a file. `RENAME-FILE` uses the host rules
for replacing an existing destination.

## Loading source files

Use `INCLUDE path.tforth` or `INCLUDE "path with spaces.tforth"` at file
scope. `REQUIRE` accepts the same syntax and skips files already loaded
in the current compilation. Relative paths start from the resolved
directory of the including file. Inline source starts from the process
working directory.

```forth
REQUIRE lib/math.tforth
S" lib/messages.tforth" INCLUDED
```

`INCLUDED` and `REQUIRED` accept a preceding `S"` path literal at file
scope. Loading happens during compilation. Included definitions share
the current dictionary, and included executable words use the current
script's checked stack. Each file must finish its definitions and control
structures before returning to the including file. Recursive `INCLUDE`
reports the offending source location. [Forth file-access words](https://forth-standard.org/standard/file)

## JSON

[The JSON parser](../../examples/tforth/stdlib/json.tforth) reads the supplied
`c-addr i64` byte range and returns offsets into that buffer. It uses no
heap allocation. Numbers and strings retain their original spelling.

```sh
./cfabric --tforth-unsafe --link examples/tforth/json_demo.tforth examples/tforth/stdlib/json.tforth
```

| Word | Stack effect | Result |
| --- | --- | --- |
| `json_parse` | `( c-addr i64 -- i64 )` | The input length if it contains exactly one complete JSON value and optional surrounding whitespace. |
| `json_skip` | `( c-addr i64 pos -- i64 )` | The exclusive end of the value at or after `pos`, skipping leading JSON whitespace. |
| `json_whitespace` | `( c-addr i64 pos -- i64 )` | The start of the token after whitespace, or the end of the input. |
| `json_kind` | `( c-addr i64 pos -- i64 )` | The kind at a validated token start. Tags 1 through 7 mean null, false, true, number, string, array, and object. Tag 0 means no value starts there. |

Positions are zero-based byte offsets. `json_parse` and `json_skip`
return `-1 - offset` on malformed input or when the nesting limit of 128
arrays and objects is exceeded. Pass a nonnegative length within the
address's readable extent. The parser validates UTF-8 and Unicode escapes,
rejects unpaired escaped surrogates, and accepts duplicate member names in
source order. [RFC 8259](https://www.rfc-editor.org/rfc/rfc8259.html)

The parser source also loads in Gforth using standard words from Core,
Core Extensions, and Locals Extensions. It assumes decimal input literals,
8-bit address units, and cells at least 32 bits wide. The TForth types
appear inside Forth stack-effect comments. The Forth Foundation Library's
JSON input stream served as a reference for the address-and-length API.
[Forth LOCALS|](https://forth-standard.org/standard/locals/LOCALS) ·
[FFL JSON input stream](https://irdvo.nl/FFL/docs/jis.html)
