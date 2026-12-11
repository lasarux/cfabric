# ONE-BIT: a 1-bit fantasy console

A small fantasy console whose datapath is literally one bit wide. The only
arithmetic hardware is a 1-bit full adder/subtractor; every 8-bit and 16-bit
operation streams through it one bit at a time. Control state (program counter,
instruction register) is conventional, so "1-bit" describes the ALU, registers
and memory words, not the sequencer.

The display is a 128x64 monochrome framebuffer, rendered to a terminal with
half-block characters (two pixel rows per text row).

## Build and run

```sh
make run                 # build with cfabric and animate for 120 frames
make onebit-cc           # build the same sources with the host C compiler
./onebit --frames 30 --fps 30
./onebit --headless --frames 3 --steps 200000
./onebit --frames 1 --dump
```

Options:

| Option | Meaning |
| :--- | :--- |
| `--frames N` | frames to run (default 60) |
| `--steps N` | instructions per frame (default 200000) |
| `--fps N` | terminal refresh rate, 0 for none (default 30) |
| `--input HEX` | input button bits (default 0) |
| `--headless` | print a framebuffer hash per frame instead of drawing |
| `--dump` | print the final framebuffer as `#`/`.` text |

## Machine

| Part | Details |
| :--- | :--- |
| Memory | 64 Kibit (8 KiB), bit-addressed |
| Datapath | 1-bit accumulator `A`, 1-bit carry `C`, 1-bit zero `Z`, 1-bit ALU |
| Word length | 8 bits, processed serially least-significant bit first |
| Framebuffer | `0x2000`-`0x3fff`, 128x64 |
| Accumulator | `0x4000`-`0x4007` |
| Pointer | `0x4008`-`0x4017`, little-endian bits |
| Input / output | `0x5000` / `0x5008` |

Each instruction is 24 bits, fetched serially most-significant bit first:
5-bit opcode, 16-bit operand, 3 zero bits.

## Instruction set

| Opcode | Mnemonic | Operation |
| :--- | :--- | :--- |
| 0 | `NOP` | do nothing |
| 1 | `LDAI #imm` | accumulator = 8-bit immediate |
| 2 | `LDA addr` | accumulator = word at address |
| 3 | `STA addr` | word at address = accumulator |
| 4 | `ADD addr` | accumulator += word |
| 5 | `SUB addr` | accumulator -= word |
| 6/7/8 | `AND`/`OR`/`XOR addr` | bitwise operation |
| 9/10 | `SHL`/`SHR` | shift accumulator, carry = shifted-out bit |
| 11 | `JMP addr` | jump |
| 12 | `JZ addr` | jump if last result was zero |
| 13 | `JNC addr` | jump if last add did not carry |
| 14 | `IN addr` | accumulator = input bits, `A` = any input |
| 15 | `OUT addr` | output bits = accumulator |
| 16 | `HALT` | stop |
| 17 | `NOT` | invert accumulator |
| 18 | `CMP addr` | compare, set `Z` and `C`, keep accumulator |
| 19 | `STP` | store accumulator through the 16-bit pointer |
| 20 | `LDP` | load accumulator through the pointer |
| 21/22 | `INCP`/`DECP` | increment/decrement the pointer |
| 23 | `JA addr` | jump if the 1-bit accumulator is set |

## Cartridges

`asm.py` assembles a small assembly language into `carts/pattern.h`, a C string
of bits included by `main.c`:

```sh
python3 asm.py carts/pattern.asm -o carts/pattern.h -n pattern_cart
python3 asm.py carts/pattern.asm -l           # print the symbol table
```

Instruction words are emitted most-significant bit first; `.byte` data is
emitted least-significant bit first so that word operations read it back in
the expected order. Labels and simple arithmetic expressions are supported.
The demo cart walks the framebuffer with the 16-bit pointer and writes an
animated XOR pattern.

## Tests

```sh
python3 tests/test_onebit.py
```

The test assembles the cart, builds the console with both cfabric and the host
C compiler, and requires identical framebuffer hashes plus a golden output.

## FPGA

The portable core is intended to be reused by a Mimas V2 (Spartan-6) platform:
the bit-serial CPU becomes an HLS kernel with an external memory bus, the
framebuffer lives in on-chip RAM, and VGA scanout replaces the terminal
renderer. That platform is not part of this example yet.
