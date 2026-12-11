# Can CFabric compile Doom?

Short answer: **yes — Doom compiles, links, and plays.** All 80 engine
translation units compile, all 82 objects (engine + port) link with 0 undefined
symbols, and the linked engine loads the shareware IWAD, renders the title
screen, runs the attract demos and plays E1M1. On ARM64/macOS:

```sh
make doom-progress DOOM_SRC=/path/to/doomgeneric   # 80/80 compile
make doom-link     DOOM_SRC=/path/to/doomgeneric   # 82 TUs link, 0 undefined
make doom-link DOOM_SRC=... DOOM_LINK_RUN=1        # ...and run the startup
```

Reproduce:

```sh
git clone --depth 1 https://github.com/ozkl/doomgeneric /tmp/doom
make doom-progress DOOM_SRC=/tmp/doom
```

`tools/doom_triage.py` wraps each TU as `#include "<tu>.c"` plus an empty
`main`, compiles it with `--emit-only` (code generation and extern resolution,
no execution) and buckets the result:

| Bucket | Meaning |
|---|---|
| `PASS` | compiles and is self-contained |
| `LINK` | compiles to code, but references a symbol another TU must provide |
| `ERROR` | the frontend rejects it; the verbatim first diagnostic is printed |

`LINK` counts as success here: the TU got through the frontend and both
backends, and what it needs is a linker.

## Measured

doomgeneric @ `SRC_DOOM` (82 `.c` files, 2 of which define `main`):

| | TUs |
|---|---|
| PASS | 19 |
| LINK | 61 |
| ERROR | 0 |
| **compiles** | **80 / 80 (100%)** |

The last two holders were `i_system.c` and `m_misc.c`, which *define* variadic
functions (`I_Error`, `M_snprintf`, `M_vsnprintf`). They needed C99 varargs,
which now exists on ARM64 (see below).

Doom also needs a `doom1.wad` at runtime and a port, but those are not
compiler questions.

## Separate compilation and linking (M2, ARM64)

`--link a.c b.c …` compiles each TU independently and links them in-process:

- each TU gets a **code base** (`g_cf.jit_base_off`) in the JIT slab and a
  **data base** (`g_cf.data_base`) in the arena, so `static` objects and code
  never collide between TUs;
- string literals are copied into the arena after each TU's globals — the
  compiler's own `str_pool` is reset per TU, so leaving them there would alias;
- a reference to a symbol this TU neither defines nor finds in libc becomes a
  **relocation**: a fixed-width 4-instruction `movz/movk` address placeholder
  plus the symbol name. After every TU has been compiled, each is resolved
  against the link symbol table (then `dlsym`) and patched;
- only **non-static** functions and objects enter the symbol table. Doom has
  many file-local helpers with identical names; publishing them would bind the
  wrong one. `tests/test_link.py` pins this with two TUs that each define
  `static int counter` and `static int helper(void)`.

The linker is a real one, not a concatenation: forward references (a TU calling
a function defined in a later TU) go through the relocation path, backward
references resolve eagerly, and both orders are tested against clang.

Measured on doomgeneric:

| | |
|---|---|
| TUs linked | **82** (80 engine + headless port + driver) |
| code | **383,288 B** (originally 1,036,084 B before scalar `data_arena` pre-init, JIT `OP_GLOB_ADDR` folding, and cross-core epilogue sharing) |
| data | 455,648 B |
| cross-TU relocations patched | **5,787** |
| undefined symbols | **0** |
| link+compile time | ~0.08–0.10 s for all 82 TUs on the host this table was collected on; `--jobs 4` links the same 82 TUs in **2.2×** less time (`--jobs 1` is the sequential path) |

With `--jobs 4` the same 82 TUs link in 71 ms instead of 158 ms, and the linked
engine renders a **byte-identical** frame 90 with the shareware IWAD (see
[`compile-parallelism.md`](compile-parallelism.md) §3).

Running the linked engine without an IWAD prints the real startup sequence —
banner, `Z_Init` with its 600,000-byte zone, defaults, `.default.cfg`, IWAD
probing — and exits the way Doom does when no game data is found. That output
is byte-identical to a clang build of the same 82 files, except the malloc'd
zone address.

Without an IWAD that is as far as any Doom binary gets. With the shareware IWAD
the headless port (`examples/c/doom/port_headless.c`) captures frames, so the
next section is about what it actually draws.

## The netlist, drawn

`make doom-graph DOOM_SRC=/path/to/doomgeneric` links the engine with
`CF_LINK_NETLIST` set, so the linker dumps each TU as it compiles, then renders
the whole program with `tools/netlist_graph.py`:

![Doom netlist without the table initialisers](img/doom_logic_graph.svg)

**82 TUs · 167,846 live nodes · 116,856 operand wires · 5,946 flip-flop edges ·
1,100 IP-core calls · 1,016 IP cores.** Every square is a node, every line an
operand wire, one cluster per IP core, area proportional to nodes.

The first finding is the shape itself: **84,216 nodes — half the netlist — are
`__cf_init_globals`**, the static-table initialisers in `tables.c` (53.0k:
finesine, finetangent, gammatable) and `info.c` (16.5k: the state table). They
are wide and shallow, with almost no logic, and they crowd out the engine in a
strictly area-proportional picture. The figure above therefore excludes them;
the complete graph is in `docs/img/doom_graph.svg`.

The engine's own 83,630 nodes then look like this:

- broad, deep cores are the real work: `Transform` (3,374, sha1), `WI_updateNetgameStats`
  (1,722), `M_Responder` (1,576), `R_StoreWallRange` (1,109);
- the deepest is `I_Stretch4x` (958 nodes, 27 dataflow layers) — the 4x scaler,
  as expected for a column loop;
- control and memory dominate the colours: `GLOB_ADDR` + `MEM_LD` + `MEM_ST`
  are 20,713 nodes — a quarter of the engine's netlist — and the biggest single
  opcode is `MEM_LD` at 13.8%.

One core in detail, `R_StoreWallRange` — the wall-range clipper, 1,109 nodes and
876 wires:

![R_StoreWallRange](img/doom_core.svg)

The interactive viewer is `docs/netlist/doom.html` (6.5 MB, self-contained):
pan/zoom, search by opcode/core/wire, click for fan-in/fan-out, and a 1,016-core
index. Open it straight from disk after `make doom-graph`:

```sh
open docs/netlist/doom.html
```

### What the adapter has to fix

Current doomgeneric HEAD needs two mechanical source fixes before CFabric's
frontend accepts it. `tools/doom_link.py` (and therefore `make doom-link`) and
`tools/doom_graph.py` apply them to a **throwaway copy** — your `DOOM_SRC` is
never modified and the copy is deleted. `--no-shim` compiles the tree as-is:

| upstream construct | why | fix |
| :--- | :--- | :--- |
| `struct color { uint32_t b:8; ... }` (i_video.h) | bitfields are outside the C subset | four `uint8_t` fields — identical 4-byte layout |
| `#include "stdlib.h"` (m_fixed.c) | quoted system header is looked up on disk, not in the virtual headers | `#include <stdlib.h>` |

Neither changes the generated structure; they are what makes the 82-TU link
above possible on today's tree. `make doom-progress` (the per-TU triage) uses
the raw tree and can still print an ERROR on a fresh clone, which is expected:
those TUs are the ones the link shim rewrites.

## Running it: the shareware IWAD

The freely redistributable shareware IWAD is not committed (4 MB binary); fetch
it with:

```sh
make doom-wad      # wads/doom1.wad, 4,196,020 bytes, 1264 lumps, IWAD magic
make doom-run DOOM_SRC=/path/to/doomgeneric

# capture a different frame, or pass engine flags:
make doom-run DOOM_SRC=/path/to/doomgeneric DOOM_FRAME=200
make doom-run DOOM_SRC=/path/to/doomgeneric DOOM_FRAME=150 DOOM_ARGS="-warp 1 1"
```

`DOOM_WAD` overrides the IWAD path. `DOOM_FRAME` defines
`DG_CAPTURE_FRAME` for the headless port (default 90); `DOOM_ARGS` is appended
to the engine's command line verbatim. The frame is written to
`doom_frame.ppm` in the current directory.

`examples/c/doom/port_headless.c` is a headless port: it pumps
`doomgeneric_Tick()` and writes the framebuffer to `doom_frame.ppm` at a chosen
frame (`-DDG_CAPTURE_FRAME=N`, default 90), then exits. The linked engine runs
Doom's whole startup against the real WAD:

```
                           Doom Generic 0.1
Z_Init: Init zone memory allocation daemon.
zone memory: 0x..., 600000 allocated for zone
Using . for configuration and saves
V_Init: allocate screens.
M_LoadDefaults: Load system defaults.
saving config in .default.cfg
IWAD found: wads/doom1.wad
...
I_Init: Setting up machine state.
M_Init: Init miscellaneous info.
R_Init: Init DOOM refresh daemon - ...................
P_Init: Init Playloop state.
S_Init: Setting up sound.
HU_Init: Setting up heads up display.
ST_Init: Init status bar.
I_InitGraphics: framebuffer: 640x400, RGBA 8888
```

That is the whole WAD load, palette/texture/sprite/flat setup, status bar and
video setup; then the game starts and draws.

### Four miscompiles found by running it (all fixed)

Running the engine surfaced four real compiler bugs. None was a parse failure;
all were silent miscompiles:

**1. Unsized local arrays reserved no stack.** For `int a[] = { ... }` the
declarator has no length, so `cf_type_size()` returned 0 and the frame reserved
nothing — then the initializer wrote every element *past the frame*, into the
caller's saved registers. Doom's `S_Start` does exactly this with its
`int spmus[] = { mus_e3m4, ... }` table; the saved `x29`/`x30`/`x19`/`x20`
came back as pairs of small integers (22/20, 21/5, 16/13 — the music lump
numbers) and the `ret` jumped to `0x0000000500000015`.

The frame is now sized from the initializer (brace elements, or a string
literal for `char a[] = "..."`), an over-long initializer is a compile error
instead of a stack smash, and local arrays of structs with brace initializers
work too (they previously hit "cannot dereference non-pointer type").

**2. `colfunc()` was emitted as a direct call to the symbol.** Doom calls
through `void (*colfunc)(void);`, which is an *extern variable* in
`r_segs.c`/`r_plane.c` but defined in `r_main.c`. The frontend sent any
`name(...)` that was not a local or global to the direct-call path, found
`colfunc` in the extern table, and emitted an extern call — so in link mode the
relocation resolved to the *data* symbol and the renderer jumped into `.data`
at the address of `colfunc`. An `extern` variable of function-pointer type is
now loaded and called indirectly; a direct call to a variable is a hard error.

**3. Block-scope `extern` objects became uninitialised locals.**
`void RunTic(void) { extern boolean advancedemo; ... if (advancedemo) ... }`
(in `d_net.c`) created a *new local* named `advancedemo` instead of referring
to the global, so the test read stack garbage. The demo loop then restarted
every tick: `gamestate` flip-flopped between `GS_LEVEL` and `GS_DEMOSCREEN`,
which is also what made the screen wipe look like it never completed. Block-
scope `extern` objects (including arrays, e.g. `extern int forwardmove[2];`)
are now registered as extern variables and alias the real object.

**4. The address of an extern function resolved to the defining TU's base.**
`r_main.c` stores renderers in function-pointer globals —
`colfunc = basecolfunc = R_DrawColumn;` — and `r_things.c` assigns
`fuzzcolfunc`/`transcolfunc` the same way. In link mode a file-scope
declaration such as `void R_DrawFuzzColumn(void);` is a *core with no body*
in this TU, so `OP_CORE_ADDR` emitted a fixup against that empty slot. The
fixup patched `jit_buf + jit_offset`, and an undefined core's `jit_offset` is
0 — every function-pointer constant in the engine became the address of the
first function of the defining TU. Walls, planes and sprites all drew through
whichever function sat at offset 0, so the 3D view came out black while the
HUD (drawn by direct calls) was perfect. Nodes addressing an undefined core
now remap to the link symbol by name (via the existing extern table), the same
way undefined *call* nodes already did.

Each is pinned by a test: `tests/programs/20_unsized_local_arrays.c` (all four
backends, diffed against clang), and four cases in `tests/test_link.py`
(extern function-pointer call in both link orders, addresses of extern
functions in both orders — including a global initializer — block-scope extern
scalar/array aliasing, and undefined-symbol diagnostics).

### What it renders

With the shareware IWAD the engine initialises, loads `doom1.wad`, builds the
BSP (236 nodes on E1M1), runs the attract demos and plays the game. Everything
is drawn by the real renderer: textured walls, floors and ceilings, sprites,
the full status bar, and the melt screen wipe between pages.
`examples/c/doom/port_headless.c` captures the framebuffer to a PPM so this is
checkable rather than anecdotal:

| run (640×400 RGB capture) | screen | FNV-1a |
|---|---|---|
| frame 30 | title screen (DOOM logo, marine, `id` logo) | `3945b019` |
| frame 60 | melt wipe from the title into the attract demo | `13dc3051` |
| frame 90 | attract demo in E1M1 | `40bc03a5` |
| frame 200 | demo corridor, "YOU GOT THE SHOTGUN!" | `8db2d52d` |
| frame 400 | "PICKED UP AN ARMOR BONUS", 200% armour | `3b05b325` |
| `-warp 1 1`, frame 150 | E1M1 start room, nukage pit, corpse | `2add42b5` |

The renderer path is exercised end to end: `R_DrawColumn` (walls),
`R_DrawSpan` (flats), `R_DrawMaskedColumn` (sprites), the light-level
`colormaps` tables, and `f_wipe.c`'s column-major melt.

## Playing it: `make doom-play`

`doom-run` is headless (it captures a PPM). To actually play, `doom-play`
builds a native macOS host — the same shape as the Game Boy demo in
`examples/c/gameboy`:

- the host is ordinary Objective-C compiled by clang, linking `libcfabric`;
  it owns an AppKit window and a CoreGraphics view. No SDL, no third-party
  dependency.
- the engine is compiled and linked at startup by `cf_link_files()` (the
  library face of `--link`), so all 81 TUs live in JIT memory.
- the six `DG_*` platform hooks are **host functions** registered with
  `cf_add_symbol()` before linking. The JIT'd engine calls them directly; the
  host reads the engine's `DG_ScreenBuffer` global through
  `cf_link_get_fn("DG_ScreenBuffer")` and hands keys back through
  `DG_GetKey()`.
- `DG_sound_module`/`DG_music_module` are host **data** symbols registered the
  same way; the engine calls their function pointers, which run host code.

```sh
make doom-play DOOM_SRC=/path/to/doomgeneric
make doom-play DOOM_SRC=/path/to/doomgeneric DOOM_ARGS="-warp 1 1"
make doom-play DOOM_SRC=/path/to/doomgeneric DOOM_ARGS="-iwad other.wad"
```

Controls: arrows move, Ctrl fires, Space opens doors, Shift runs, Alt strafes,
Esc opens the menu, F1 help, F2 save, F3 load, F4/F5 volume, F6 quicksave,
F9 quickload, F10/F11 brightness/quake.  Ctrl/Shift/Alt arrive as
`flagsChanged:` events (macOS does not send keyDown for modifiers); the view
translates them to `KEY_FIRE`/`KEY_RSHIFT`/`KEY_LALT`.

### Sound

doomgeneric's platform interface has no audio at all: the engine's sound layer
expects a `sound_module_t` from the platform, and upstream supplies it in
`i_sdlsound.c`/`i_allegrosound.c`.  Neither is in the engine TU set, so the
native host defines `DG_sound_module` and `DG_music_module` itself
(`examples/c/doom/doom_audio.m`) and registers them with `cf_add_symbol()`:

- **SFX** are DMX 8-bit unsigned mono lumps, mixed on demand into an AudioQueue
  at 44.1 kHz stereo with fractional resampling and panning.  Explosions,
  shots, doors, monster sounds and pickups all play.
- **Music** is a silent stub.  Doom's music is MUS/MIDI, which would need a
  synthesiser; the module exists so the engine's music path is satisfied, but
  no notes are produced.
- Sound is enabled by compiling the engine with `-DFEATURE_SOUND` (the headless
  `make doom-run` build stays silent).  If AudioQueue cannot start, the module
  reports failure and the game runs silently rather than aborting.

`--keytest` is a headless input check: it posts the real Ctrl `flagsChanged`
event, verifies that ammo drops (the pistol fired) and prints the mixer stats:

```
doom_audio: CoreAudio 44100 Hz stereo, 16 channels
doom_mac: keytest Ctrl down, ammo=50
doom_mac: keytest Ctrl up, ammo=50 -> 48: FIRED
doom_audio: mixed 92160 frames, 17667 non-silent samples, peak=128
```

Startup costs ~0.6 s to link 81 TUs, then the window opens at 640×400 scaled
2×. `--frames N --shot out.ppm` on `doom_mac` runs a fixed number of ticks and
writes the last frame, which is how the host is smoke-tested without a human:

```sh
./doom_mac --doom /path --iwad wads/doom1.wad --frames 60 --shot f.ppm -warp 1 1
```

`docs/doom.md` (this file) and `examples/c/doom/doom_mac.m` are the reference.

## C99 varargs (ARM64)

`va_start`, `va_arg`, `va_end` and `va_copy` are implemented for ARM64/Darwin,
in the callee. Two facts make it small:

- On Darwin/ARM64 variadic arguments are passed **on the stack** in a contiguous
  area, which CFabric's `OP_ARG` already did for calls to `printf` and friends.
- Therefore `va_list` is a plain pointer that walks that area, and
  `sizeof(va_list) == 8` — the same as clang. `va_list` is typedef'd to
  `char *`, so a `va_list` parameter (`M_vsnprintf`) and forwarding one to
  `vsnprintf` are ABI-exact.

`OP_VA_BASE` materialises the first variadic argument (`sp + frame_size +
named-stack bytes`); `va_arg` is ordinary IR — load at the pointer, then
`ap += 8` — so no new node type per type.

`tests/test_varargs.py` compares a variadic `sum`, a `va_copy`, a mixed
`(const char *, double, int, long long)` list and a `vsnprintf` forwarder
against a clang build byte for byte. Other targets reject variadic
*definitions* with a clear message rather than miscompiling: SysV and RV64 use
different `va_list` representations.

## What was missing (and is now implemented)

Each item below was a real rejection or a silent miscompile found by running the
triage tool, not by reading Doom:

| Construct | Where Doom uses it | Fix |
|---|---|---|
| `enum { false, true }` | `doomtype.h` | `true`/`false`/`NULL` lex as keywords; the enum parser now accepts them as names |
| Block-scope `enum { … };` with no declarator | `am_map.c` (`AM_clipMline`) | type-only local declaration |
| `register int i;` | `am_map.c` | storage-class keyword |
| `char *msg[] = { "…" }` | `dstrings.c`, `info.c`, `sounds.c` | string literals in global initializers (`OP_STR_ADDR` in `__cf_init_globals`) |
| `&array[i]` as a global initializer | `g_game.c`, `tables.c` | data-arena offset in the initializer (`OP_GLOB_ADDR`) |
| `sizeof("iddt")`, `sizeof(*tbl)` in a constant initializer | `am_map.c`, `m_config.c` | constant-context `sizeof` on literals, globals and dereferences |
| `char name[9]` field from a literal | `p_spec.c`, `p_switch.c`, `sounds.c` | string → char-array initializer for struct fields and rows |
| `char rows[3][8] = { "a", "b" }` | `d_main.c`, `m_menu.c` | string rows for char matrices (global and local) |
| Local `struct s x = { 1, {2,3} }` | `wi_stuff.c` | nested-brace initializers for local aggregates |
| `(p-1)->field = v`, `(x) \|= bit` | `p_maputl.c`, `am_map.c` | parenthesised lvalues as assignment targets |
| Multi-statement macro `DOOUTCODE` | `am_map.c` | the same fix: `(x) = 0;` is now an lvalue |
| Macro call spanning lines | `d_main.c` (`DEH_String`) | logical-line collection follows unbalanced parentheses |
| `\`-newline inside a string literal | `f_finale.c` | C99 line splicing |
| Macro bodies > 512 bytes | `d_englsh.h` (`E3TEXT`) | macro bodies live in a shared pool, no silent truncation |
| Block-scope `extern` prototype | `i_video.c` | registered as an extern, calls resolve |
| `extern` *variables* (`stdout`, `stderr`, `errno`) | `p_map.c`, `m_misc.c` | real extern-object support: address from `dlsym`, load at the object's type |

The last one is a genuine feature rather than a Doom patch: an `extern int x;`
used to reserve arena space and read zero. It now resolves the symbol and is a
proper lvalue, so `fprintf(stderr, …)` passes the host's `FILE *`.

Capacity constants were raised where Doom exceeded them — `MAX_INC_DEPTH` 4→12,
`MAX_MACROS` 512→4096, `MAX_ENUMS` 512→2048, `MAX_CORES` 512→1024,
`MAX_EXTERNS` 512→1024, `MAX_GLOB_INITS` 4096→65536 (Doom's sine tables are
12k entries), `MAX_STRUCT_FIELDS` 32→64. Only `MAX_TOKENS` matters for the
footprint and it did **not** need to grow: the heaviest Doom TU is 62k tokens
against a 131k cap. Node counts are also comfortable (3.3k for `v_video.c`
against 65,534).

## Why the remaining work is a linker, not a parser

Every `LINK` TU needs a symbol defined elsewhere. CFabric resolves externs with
`dlsym(RTLD_DEFAULT, …)`, so a cross-TU reference is a *runtime* miss, not a
link error — there is no way to combine two compiled TUs today. Doom is 80 such
TUs.

Amalgamating them into one file is not a shortcut: `clang` itself rejects the
80-file unity build (`anim_t` is defined differently in `p_*.c`), and the
whole-program caps (334k tokens, ~1M nodes) are far past the 16-bit wire-ID
ceiling by design.

So the sequence is:

- ~~**M1 — varargs**~~: done for ARM64/Darwin (above). x86-64 and RV64 need
  their own `va_list` layouts before those targets can define variadic
  functions.
- ~~**M2 — separate compilation + a linker**~~: done for ARM64 (above). Other
  targets need their own relocation patchers; the design (per-TU code/data
  base + symbol table + `movz/movk` fixups) carries over.
- **M3 — port**: doomgeneric's surface is six functions (`DG_Init`,
  `DG_DrawFrame`, `DG_SleepMs`, `DG_GetTicksMs`, `DG_GetKey`,
  `DG_SetWindowTitle`); TIGR is already in `examples/c/tigr` and opens a Cocoa
  window.

Doom is single-threaded and fixed-point, so `--parallel` does nothing for it
and there are no FP-rounding hazards.

## Debugging notes

- `CF_DUMP_PP=1 ./cfabric …` writes the preprocessed text exactly as tokenized
  to `/tmp/pp.txt`; compiler diagnostics report line numbers into that file.
  This is how the `E3TEXT` truncation and the line-spanning `DEH_String` call
  were found.
- `CF_LINK_TRACE=1` reports, on stderr, every published symbol, the time and
  emitted bytes of each TU, a `lex/synth/opt/pnr/emit` phase breakdown, and the
  finalize pass. That is how the preprocessor's linear macro scan was found:
  the 82-TU build was 398 ms, about half of it in preprocessing, and hashing the
  macro table brought it to 256 ms. The same breakdown then showed the
  synthesizer's six name tables being scanned linearly (`synth` was 101 ms) and the
  linker's 1,524-symbol table being walked once per relocation (`[link] finalize`
  was 5.4 ms); hashing both brought the build to 164.2 ms. Timing the two halves of
  the lex phase then showed 90% of it in preprocessing and, inside that, 37 ms of
  `open()`/`read()`/`close()` on the same ~40 headers — 3,608 times per run. Caching
  the text brought the build to 122.8 ms (see `docs/performance.md` §6.4).
- `CF_LINK_DUMP=path` writes the linked JIT image to `path` for disassembly.
- `--emit-only` compiles and emits but does not run, which is what makes
  "compiles" observable without a `main` that works yet.
- The triage tool must not use the wasm backend as its oracle: wasm cannot
  represent extern function addresses (`OP_CORE_ADDR` with `aux == 1`), so it
  reports failures the native backend handles.
