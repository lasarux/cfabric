# Intel 8086 / MS-DOS target

`cfabric --arch=8086` compiles the 16-bit integer C subset to **MS-DOS
real-mode images**: flat `.COM` binaries loaded at `CS:0100` with
`CS = DS = ES = SS`, and small-model MZ `.EXE` files with separate code and
data/stack segments. Both run in DOSBox, DOSBox-X, FreeDOS, or any other
real-mode DOS.

```sh
./cfabric --arch=8086 -o hello.com examples/hello_8086.c
./cfabric --arch=8086 -o hello.exe examples/hello_8086.c

# DOSBox classic
dosbox -c "mount c ." -c "c:" -c "hello.com" -c "exit"

# DOSBox-X / DOSBox Staging
dosbox-x -c "mount c ." -c "c:" -c "hello.com" -c "exit"
```

The output format is chosen from the `-o` extension: `.com` (or any other
name) writes a flat `.COM` image; `.exe` writes an MZ executable.

`--arch=i8086`, `--arch=msdos`, `--arch=dos16`, `--target=i8086-msdos` and
`--target=msdos` are aliases.

## `.COM` image layout

The writer emits a `.COM` file with a 14-byte startup stub:

| Offset | Bytes | Meaning |
| --- | --- | --- |
| `0100` | `BC FE FF` | `mov sp, 0xFFFE` (explicit stack top) |
| `0103` | `FC` | `cld` (DOS does not promise `DF = 0`) |
| `0104` | `E8 xx xx` or `90 90 90` | `call __cf_init_globals` (global initializers), or NOPs |
| `0107` | `E8 xx xx` | `call main` |
| `010A` | `B4 4C` | `mov ah, 4Ch` (DOS terminate, return `AL`) |
| `010C` | `CD 21` | `int 21h` |

Compiled code starts at `010E`, followed by the string pool and the global
data arena. The image must end below `0xF000` so the stack (growing down from
`0xFFFE`) has at least 4 KiB. The writer errors out if it does not fit in one
64 KiB segment.

### MZ `.EXE` images

`.exe` output is a small-model MZ executable: **code in one segment** and
**data + stack in a second segment**.  The load module places the stub and
compiled code at code segment offset 0 (`CS = 0`, `IP = 0`); the data segment
starts at the next paragraph and holds a reserved null word at offset 0, the
string pool, globals, and an 8 KiB stack at the top.  The startup stub derives `DS`/`ES` from `CS` with an
immediate paragraph count, so the loader needs no relocation entries:

```
8C C8          mov ax, cs
05 xx xx       add ax, code_paras   ; data segment follows the code segment
8E D8          mov ds, ax
8E C0          mov es, ax
FC             cld
E8 xx xx       call __cf_init_globals (or NOPs)
E8 xx xx       call main
B4 4C          mov ah, 4Ch
CD 21          int 21h
```

`SS` is set by the header to the same data segment, so `DS == SS` and near
pointers work uniformly for globals and locals.  The header's `e_minalloc`
covers the 8 KiB stack.

This lifts the `.COM` restriction where code, data and stack share one 64 KiB
segment: code can use one segment and data+stack another.  With the default
8 KiB stack, the data image may be up to ~56 KiB; the combined code + data
can therefore exceed 64 KiB.  `tests/test_8086_dosbox.py` checks this with a
70 KiB image (18 KiB of code, 50 KiB of globals) that the `.COM` writer
rejects and the `.EXE` runs.

In both formats every pointer is a 16-bit offset and there is no relocation
table.  String and global references are offsets patched after the final code
size is known (within the data segment for `.EXE`); local labels and function
calls are encoded as 16-bit relative displacements.

## Code generation

- **Frames:** `BP` is the frame pointer. Locals and expression temporaries live
  at `-2*(slot+1)(BP)`; incoming arguments are at `+4+2*k(BP)`; local arrays
  and structs live below the slots at `-frame_bytes(BP)`.
- **Registers:** `AX` is the accumulator and return value, `BX` the secondary
  operand and effective-address scratch, `CX` the shift count, `DX` the
  multiply/divide extension and DOS call parameter. All C values are spilled
  to the frame between operations; the allocator does not keep values live in
  registers across statements.
- **Calling convention:** caller pushes arguments right-to-left as 16-bit
  words, calls with `E8 rel16`, and pops them after the call. The callee
  returns its value in `AX`.
- **Branches:** 8086 conditional jumps are rel8 only, so a far conditional
  branch is emitted as an inverted `Jcc rel8` over an `E9 rel16`.
- **Arithmetic:** `mul`/`imul`, `div`/`idiv`, `cwd`, `cbw`, `shl`/`shr`/`sar`
  (count in `CL`), `neg`, `not`, and the full ALU set. Signed and unsigned
  comparisons use the standard x86 flags, including `LO/LS/HI/HS` as
  `B/BE/A/AE`.

No 0x66/0x67 operand-size or address-size prefixes are emitted: the images run
on an 8086. (QEMU's test harness executes them in real mode on a modern CPU,
and DOSBox emulates the 8086 faithfully.)

## DOS runtime surface

Only console calls are wired, through `INT 21h`:

| C declaration | DOS function |
| --- | --- |
| `int putchar(int c);` | `AH=02h` write character in `DL`; returns the character |
| `int getchar(void);` | `AH=01h` read character with echo |
| `void exit(int status);` | `AH=4Ch` terminate, status in `AL` |

`_exit`, `_Exit`, `dos_exit`, `putch`, `_putch` and `fputc` map to the same
console primitives where sensible. Any other extern call currently evaluates
to zero; file I/O, `printf`, malloc, and the rest of the libc surface are not
implemented yet.

## Data model and limitations

- **Pointers are 16-bit** (`sizeof(void *) == 2`), consistent with a single
  64 KiB `.COM` segment. `size_t`, `ptrdiff_t`, `intptr_t` and `uintptr_t`
  are 16-bit too; `wchar_t` is a 16-bit unsigned type.
- The shared C frontend models `int`/`long` as 32-bit types for `sizeof` and
  struct layout (1/2/4/4 bytes for `char`/`short`/`int`/`long`), but the 8086
  backend carries every scalar in 16-bit registers, so integer arithmetic
  wraps at 16 bits. Use `short` / `unsigned short` when the object layout
  matters. 64-bit integers, `float`/`double`, SIMD, atomics and variadic calls
  are not implemented. Because compile-time folding uses the 32-bit type
  model while the runtime is 16-bit, signed right shifts of values with bit 15
  set can differ between constant-folded and runtime results; use `unsigned`
  for bit manipulation.
- Dense `switch` statements that lower to a jump table (`OP_SWITCH_TBL`) are
  rejected; small switches lower to comparisons and work.
- `.EXE` output uses the small model: code and data are separate segments,
  but data and stack share one 64 KiB segment (8 KiB is reserved for the
  stack). Programs needing more than one data segment require far pointers,
  which are not implemented.
- `main` is called with no arguments (argc/argv decoding from the PSP command
  line is not implemented).
- Stack frames are limited to 32 KiB (16-bit `BP`-relative displacements).

## Testing

Two independent execution paths are provided:

```sh
# Real-mode execution in QEMU through a boot shim with a minimal INT 21h.
# Needs nasm + qemu-system-i386; skips the suite when either is missing.
make test-8086-emu

# The same programs as .COM and .EXE under DOSBox's real MS-DOS INT 21h.
make test-8086-dosbox

# Both of the above
make test-8086

# The example image
make 8086-example
```

`tests/test_8086_emu.py` places the `.COM` on a 1.44 MB floppy behind
`tests/i8086_dos_boot.asm`, which loads it at `0100:0100`, installs an
`INT 21h` handler on COM1, and reports the program's `INT 21h AH=4Ch` status
through QEMU's `isa-debug-exit` device. `tests/test_8086_dosbox.py` mounts a
temporary directory as `C:`, checks the MZ header structurally, and runs each
sample as both `.COM` and `.EXE`, comparing redirected output. It also builds
a ~70 KiB `.EXE` (18 KiB of code plus 50 KiB of globals) that the `.COM`
writer rejects and the small-model `.EXE` runs. The suite covers arithmetic,
signed/unsigned comparisons, multiply/divide, shifts, loops, recursion,
multi-argument calls, function pointers, globals and initializers, string
pointers, structs, local arrays, `switch`, and `putchar`.

## See also

The Z80, 6502 and 68000 backends follow the same design: a small per-target
encoder (`i8086_enc.c`), an emitter (`bitstream_8086.c`), and an image writer
(`bm_8086.c`) with a `--arch` dispatch in `src/main.c`. The 8086 emitter is
modelled on `bitstream_68k.c`; see [`docs/68k-targets.md`](68k-targets.md) for
the frame and fixup strategy it shares.
