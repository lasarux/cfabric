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
- Linker scripts: addresses come from `CfLinkOptions` (defaults per machine)
  rather than a script, so kernels that assume a fixed memory map need the
  bases passed in.

## Testing

`tests/test_linker.py` compiles IA-32 TUs, links them with
`cfabric --linker=cfabric` (plain objects and an `ar` archive), boots the
image under QEMU and checks the exit code. It also checks that an unresolved
symbol is diagnosed instead of being zero-filled.
