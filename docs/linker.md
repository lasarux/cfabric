# CFabric Universal Linker

CFabric can link relocatable objects itself instead of handing them to the
system linker:

```sh
cfabric --linker=cfabric --arch=i686 -o kernel.elf entry.o kernel.o libgcc.a
```

`--linker=system` (the default) keeps the previous behaviour and invokes the
host linker.

## Why

Object emission is already multi-target: CFabric writes ELF32 (IA-32),
ELF64 (ARM64, RV64), Mach-O, COFF and wasm objects. Linking was the part that
was outsourced per platform. The universal linker gives every target the same
static link path, so a cross build no longer needs a target `ld`.

## Architecture

Three layers, one core (`src/link/`):

| Layer | Files | Responsibility |
|---|---|---|
| Neutral model + driver | `link.h`, `link_core.c` | Symbol resolution, archive handling, `--gc-functions` reachability, section layout, relocation loop |
| Format I/O | `link_elf.c`, `link_image.c` | ELF32/ELF64 + `ar` reader; static ELF `ET_EXEC` writer |
| Target appliers | `link_targets.c` | `CfLinkTarget` descriptor: machine, ELF class, `apply()` per relocation type |

The driver is target-independent. A target contributes only a relocation
applier; the reader and writer are shared.

### Link model

- `CfLinkModule` - one input object: sections (index-preserving, so symbol and
  relocation section references stay valid), symbols and relocations.
- `CfLinkTarget` - `{ name, machine, is64, apply }`.
- Layout: an RX segment (executable and read-only alloc sections) followed by
  an RW segment (writable `PROGBITS`, then `NOBITS`, then `COMMON` symbols).
- Symbol ranking: strong definition > weak definition > common; duplicate
  strong definitions are an error.
- Archive members are pulled **lazily**: a member is linked only when it defines
  a symbol that is referenced but not yet defined (the standard `ld` rule). This
  is what lets `libgcc.a` be passed whole without duplicate helpers.

### Linker-defined symbols and GC roots

Two options stand in for the common parts of a linker script:

```sh
cfabric --linker=cfabric --arch=i686 --gc-sections \
  --defsym=__kernel_start=.text --defsym=__bss_start=.bss \
  --defsym=__bss_end=.end --defsym=__kernel_end=.end \
  --keep-section=.multiboot \
  -o kernel.elf entry.o kernel.o libgcc.a
```

- `--defsym=NAME=VALUE` defines a symbol. `VALUE` is a number or a layout
  keyword: `.text` (RX base), `.data` (RW base), `.bss` (first bss byte) or
  `.end` (end of image).
- `--keep-section=NAME` seeds `--gc-sections` reachability with every section
  whose name starts with `NAME` (e.g. a Multiboot header, which nothing
  references through a relocation).

`-T script.ld` is accepted but the script itself is not parsed; pass the bases
and symbols you need explicitly (as above). `--gc-sections`, `-nostdlib` and
`--no-warn-rwx-segments` are understood.

### Drop-in for a kernel link

A wrapper turns an `ld` line into a CFabric line:

```sh
#!/bin/sh
exec cfabric --linker=cfabric --arch=i686 --gc-sections \
  --defsym=__kernel_start=.text --defsym=__bss_start=.bss \
  --defsym=__bss_end=.end --defsym=__kernel_end=.end "$@"
```

With `LD=/path/to/wrapper` and `CC=cfabric --arch=i686`, BeOS Lite's existing
link line (`$(LD) -T linker.ld -nostdlib --no-warn-rwx-segments --gc-sections
-o kernel.elf ... libgcc.a`) links entirely through CFabric.

## Supported targets and relocations

| Target | ELF machine | Implemented relocations |
|---|---|---|
| IA-32 | `EM_386` (3) | `R_386_32`, `R_386_PC32`, `R_386_PLT32`, `R_386_16`, `R_386_8` |
| AArch64 | `EM_AARCH64` (183) | `ABS64/32/16`, `PREL64/32`, `ADR_PREL_PG_HI21`, `ADD_ABS_LO12_NC`, `LDST{8,16,32,64}_ABS_LO12_NC`, `JUMP26`, `CALL26` |
| RISC-V 64 | `EM_RISCV` (243) | `32`, `64`, `BRANCH`, `JAL`, `CALL`, `CALL_PLT`, `PCREL_HI20`, `HI20`, `LO12_I`, `LO12_S`, `ALIGN`, `RELAX` |

Unsupported relocation types are reported as errors with the object, target
and type, never patched silently. `R_RISCV_PCREL_LO12_*` needs the paired
`HI20` relocation to resolve and is not implemented yet.

## What is not covered yet

- Shared objects / dynamic linking (`.so`, `.dylib`, `.dll`) - keep using the
  system linker for `-shared` / `-fPIC`.
- GOT/PLT synthesis and TLS relocations.
- Mach-O, COFF and wasm object *inputs* (their object *output* already exists).
- Full linker-script parsing: simple scripts are reproduced with `--defsym`,
  `--keep-section` and explicit bases.

## Testing

`tests/test_linker.py` compiles IA-32 TUs, links them with
`cfabric --linker=cfabric` (plain objects and an `ar` archive), boots the
image under QEMU and checks the exit code. It also checks that an unresolved
symbol is diagnosed instead of being zero-filled.
