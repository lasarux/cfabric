# Digital PDP-11 target

`cfabric --arch=pdp11` compiles the 16-bit integer C subset to **PDP-11
machine code**. The output is a flat image loaded at `01000`, the way
absolute-loader and paper-tape programs ran: no operating system, no
relocation table, and a single 64 KiB address space.

```sh
# Raw image at 01000 (run it with the in-tree interpreter)
./cfabric --arch=pdp11 -o hello.bin examples/hello_pdp11.c
tests/pdp11_run hello.bin

# DEC absolute-loader image (`load` reads the entry point from the file)
./cfabric --arch=pdp11 -o hello.lda examples/hello_pdp11.c
pdp11
sim> set cpu 11/70
sim> load hello.lda
sim> run

# Or load the raw image explicitly
sim> load hello.bin 01000
sim> run 01000
```

`--arch=pdp`, `--arch=pdp-11`, `--target=pdp11` and `--target=pdp11-bare` are
aliases.

## Image layout

The writer emits a flat binary whose first byte is loaded at `01000`. A 10-word
startup stub runs first:

| Address | Words | Meaning |
| --- | --- | --- |
| `01000` | 2 | `MOV #160000, SP` — stack top at the top of RAM |
| `01002` | 2 | `JSR R5, init` (global initializers) or two `NOP`s |
| `01004` | 2 | `JSR R5, main` |
| `01006` | 3 | wait for the DL11 transmitter to drain, then |
| `01012` | 1 | `HALT` — the status is left in `R0` |

Compiled code starts at `01014`, followed by the string pool and the global
data arena. The drain loop matters: a program that prints a character and then
stops immediately would otherwise leave the last byte in flight (SIMH drops
it, since it models the write as a scheduled event).

Naming the output `*.lda` instead writes the same image in DEC absolute-loader
format (6-byte block headers at 252 data bytes per block, a checksum byte, and
a final count-6 block carrying the transfer address), which SIMH's `LOAD`
command reads directly.

### RT-11 images

`-o *.sav` selects the RT-11 runtime.  RT-11 loads a memory image at the
address in its first word and the program must return through the monitor, so
this variant differs in three places:

| | raw / `.lda` | `.sav` |
| --- | --- | --- |
| startup stub | `MOV #160000,SP`, calls, drain, `HALT` | calls, then `EMT 350` |
| `putchar` | poll DL11 `XCSR`, write `XBUF` | `EMT 341` (`.TTYOUT`) |
| `getchar` | poll `RCSR`, read `RBUF` | `EMT 340` (`.TTYIN`) |
| `exit` | drain, `HALT` | `EMT 350` (`.EXIT`) |

The file is the documented RT-11 memory image: a load-address word (`01000`),
a length in 512-byte blocks, then the image padded to a whole number of
blocks.

```sh
./cfabric --arch=pdp11 -o hello.sav examples/hello_pdp11.c
# Under RT-11 (the distribution is not shipped here):
#   .R HELLO
```

This container has **not** been exercised under a real RT-11 monitor, because
no redistributable RT-11 image is available to test with.  The EMT codes are
from the RT-11 System Reference Manual (`.TTYIN` = 340, `.TTYOUT` = 341,
`.EXIT` = 350), and `tests/test_pdp11_sav.py` checks the container, the stub
and those calls in the in-tree interpreter; treat RT-11 compatibility as
unverified until it has been run on a real monitor. The image must end below `0xD000`, leaving 4 KiB of stack below
`0xE000`; `0xE000..0xFFFF` is the I/O page, where the console lives.

String and global references are absolute 16-bit addresses patched after the
final code size is known, so the image needs no relocation entries. Code
labels are absolute too: `JMP @#addr` and `JSR R5, @#addr` reach anywhere in
the 64 KiB, and a conditional branch is an inverted `Bcc` over that `JMP`
(PDP-11 branches only reach ±256 bytes).

## Code generation

- **Registers:** `R0` is the accumulator and return value, `R1`/`R2`/`R3` are
  scratch (shift counts, the `ASHC` pair, multiply halves), `R4` is the frame
  pointer, `R5` is the link register from `JSR`, `R6`/`R7` are `SP`/`PC`.
- **Frames:** `R4` points at the saved return address. Incoming arguments are
  at `6(R4) + 2*k`; spilled locals are at `-2*(slot+1)(R4)`; local arrays and
  structs sit at the bottom of the frame. Every callee saves and restores the
  caller's `R4` and reloads the return address from `0(R4)` before returning,
  so nested calls are safe. `RTS` is the hardware form: it jumps through the
  link register and then pops the caller's old value from the stack, so the
  epilogue leaves `SP` on the word `JSR` pushed.
- **Calling convention:** the caller pushes arguments right-to-left
  (`MOV slot(R4), -(SP)`) and pops them with `ADD #2*n, SP`. The result comes
  back in `R0`.
- **Addressing:** the eight PDP-11 modes are the operand model, so most IR
  operations are one instruction with a memory source: `ADD -6(R4), R0`
  replaces a load/op/store triple. Values are still spilled between
  operations; nothing is kept live in a register across IR nodes.
- **Shifts:** `ASH` for left and arithmetic right shifts (the count register
  is signed). A logical right shift uses `ASHC` on a zero-extended `R2:R3`
  pair, because `ASH` is arithmetic only.
- **Division:** hardware `DIV` is unsigned. `UDIV`/`UMOD` use it directly;
  `SDIV`/`SMOD` call a small helper emitted with the image that splits off the
  signs, divides the magnitudes, and re-applies the signs.
- **Comparisons:** PDP-11 `MOV` sets `N` and `Z` (unlike x86), so a boolean is
  materialized by branching first and loading `0`/`1` afterwards.

## Code density

The emitter takes every encoding shortcut the ISA offers, with no `--density`
knob because none of them cost anything:

- a plain pointer dereference is one instruction: `MOV @slot, R0` reads the
  pointer out of the frame and dereferences it, instead of materialising the
  address first (stores are `MOV R1, @slot`);
- a branch on a value tests the frame slot directly, `TST slot` + `Bcc`,
  instead of loading it into `R0` first;
- `CLR slot` replaces `MOV #0, slot`, and `INC`/`DEC` replace `ADD #1` /
  `SUB #1`;
- string and global addresses are immediates (`MOV #addr, R0`), and constants
  are stored straight into their slot.

Measured across the examples (`tests/test_pdp11_emu.py` programs are tiny, so
these are representative): hello 978 -> 942 bytes (-3.7%), the Fibonacci demo
694 -> 670 (-3.5%), the decimal printer 826 -> 796 (-3.6%). Code dominated by
far conditional branches gains almost nothing (a 300-way `if` chain:
13930 -> 13916), because each far branch already costs an inverted `Bcc` plus
a 2-word `JMP @#target`.

## Console runtime

The only wired extern is the DL11 console at its real register addresses, so
an image runs on hardware, under SIMH, and in `tests/pdp11_run.c` unchanged:

| C declaration | DL11 register |
| --- | --- |
| `int putchar(int c);` | wait for `XCSR` bit 7, write `XBUF` (`177566`) |
| `int getchar(void);` | wait for `RCSR` bit 7, read `RBUF` (`177562`) |
| `void exit(int status);` | `HALT` with the status in `R0` |

`_exit`, `_Exit`, `putch`, `_putch` and `fputc` map to the same primitives.
Any other extern call evaluates to zero; `printf`, file I/O and `malloc` are
not implemented.

## Data model and limitations

- `int` and pointers are 16 bits, `long` is 32 bits in the type system; the
  runtime arithmetic is 16-bit, so 32-bit `long` values beyond the 16-bit range
  are not computed correctly. The Z80, 6502 and 8086 targets share this
  limitation. Making it real means generalising the frontend's wide-integer
  lowering (today it splits 64-bit values into 32-bit limbs for IA-32) to
  16-bit limbs, which is a frontend project rather than a backend one.
- Target is the 11/34-and-later instruction set: `MUL`, `DIV`, `ASH`, `ASHC`,
  `XOR` and `SOB` (EIS) are used. The 11/04, 11/05 and 11/20 lack them.
- No floating point, no MMU, no traps, no `argv` for `main`.
- `DIV` traps on divide-by-zero and quotient overflow rather than following C
  semantics; `SDIV`/`SMOD` still fault through it.
- Conditional branches reach ±256 bytes, so far branches cost an extra `JMP`.
- The encoder is validated against a golden-vector table
  (`tests/test_pdp11_enc.py`) rather than a byte-for-byte reference assembler,
  because there is no maintained PDP-11 assembler on the usual hosts. The
  semantics are cross-checked on SIMH.

## Testing

```sh
# Instruction encoder golden vectors (60 forms)
make test-pdp11-enc

# 35 C programs at -O2 and -O0 in the in-tree interpreter
make test-pdp11-emu

# The same 35 programs as RT-11 `.sav` images with EMT console I/O
make test-pdp11-sav

# The same 35 programs under SIMH's pdp11 (skips when it is not installed)
make test-pdp11-simh

# All four
make test-pdp11

# The example image
make pdp11-example
```

`tests/test_pdp11_simh.py` matters because the emitter and the in-tree
interpreter were written together and can share a misunderstanding of the ISA.
Running the same images on SIMH, an independent implementation, caught three
of them during development: `MOV` sets `N`/`Z`, `CMP` compares source against
destination (not destination against source), and `RTS` restores its register
from the stack. SIMH is not a build dependency; point `SIMH_PDP11` at a binary
built with `make -C simh pdp11` if it is not on `PATH`.

`tests/pdp11_run.c` is a small interpreter for the integer subset the backend
emits plus the DL11, and returns `R0` as the process exit status.
`tests/test_pdp11_emu.py` uses the same 34-program corpus as the 8086 target,
which covers arithmetic, signed and unsigned comparisons, multiply/divide
including signed division, shifts, loops, recursion, multi-argument calls,
function pointers, globals and initializers, string pointers, structs, local
arrays, `switch` and `putchar`.

## Demo

```sh
make pdp11-mandelbrot
tests/pdp11_run build/pdp11/mandel.bin
```

`examples/mandelbrot_pdp11.c` renders the set on a VT52-class 80x24 terminal
using 6.6 fixed point (no floating point and no 32-bit integers), and runs
identically under SIMH. `make pdp11-screenshot` renders the program's actual
output to `docs/img/mandel_pdp11.png` with `tools/pdp11_screenshot.py`
(needs Pillow), since the target has no framebuffer to photograph.

## See also

The Z80, 6502, 68000 and 8086 backends follow the same design: a small
per-target encoder (`pdp11_enc.c`), an emitter (`bitstream_pdp11.c`) and an
image writer (`bm_pdp11.c`) with a `--arch` dispatch in `src/main.c`.
