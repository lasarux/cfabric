# Building SQLite's amalgamation with CFabric

Status: **works on macOS ARM64** with the pristine single-file source
(`sqlite3.c`, no patches).  The output is a hosted Mach-O object that links and
runs; an API smoke test produces byte-identical output to a clang build.

Tested with SQLite **3.55.0** (`sqlite-amalgamation-3550000.zip`), SHA3-256
`d1ae05ff834bde94ce8d795034d3727ea12fae09711b96703539ba580b824214`:

```sh
make test-sqlite
```

The harness caches the zip in `build/sqlite/` (git-ignored), compiles
`sqlite3.c` with CFabric, links `tests/sqlite/smoke.c` against it, builds the
same smoke test from the same source with clang, and diffs stdout + exit code.
Exit 77 means the download was unavailable; `make test-sqlite` reports that as
a skip.

By hand:

```sh
cd build/sqlite
curl -fsSLO https://www.sqlite.org/2026/sqlite-amalgamation-3550000.zip
unzip -q sqlite-amalgamation-3550000.zip
cd sqlite-amalgamation-3550000

# Compile the library (the amalgamation is 9.8 MB / 276,609 lines).
../../../cfabric -c --grow-buffers \
  -DSQLITE_WITHOUT_ZONEMALLOC -DSQLITE_ENABLE_LOCKING_STYLE=0 \
  -I . -o sqlite3.o sqlite3.c

# Compile and link the smoke test with the system linker.
../../../cfabric -c --grow-buffers -I . -o smoke.o ../../../tests/sqlite/smoke.c
cc smoke.o sqlite3.o -o smoke -lpthread -lm
./smoke

# The interactive CLI (shell.c) also compiles with CFabric.
../../../cfabric -c --grow-buffers -I . -o shell.o shell.c
cc shell.o sqlite3.o -o sqlite3-cf -lpthread -lm
./sqlite3-cf :memory:
```

## Why those flags

| Flag | Reason |
| :--- | :--- |
| `--grow-buffers` | 9.8 MB source, 4 MiB preprocessed output, 3,390 macros, and the per-function local/label caps. The static defaults diagnose this explicitly. |
| `-c` (or `--link`) | The hosted object pipeline batches IR per function, so the 276k-line translation unit does not need to fit one 64K-node netlist. |
| `-DSQLITE_WITHOUT_ZONEMALLOC` | Otherwise macOS pulls `<malloc/malloc.h>` and `<sys/sysctl.h>` for the zone allocator. |
| `-DSQLITE_ENABLE_LOCKING_STYLE=0` | Avoids the macOS AFP/NFS proxy-locking machinery. Plain POSIX advisory locks are used instead. |

`CF_OBJECT_JOBS=1` is only needed on x86-64 (serial object batching); ARM64
batches automatically.  `--exe` on macOS ARM64 is demoted to the object
pipeline and works too.

Measured on an Apple-silicon host: **~0.8 s** to compile the amalgamation,
**~50 MB** peak RSS, **~1.1 MB** object.  The compile is not a JIT run: the
whole library is only built as a hosted object/executable.

## What is covered

`tests/sqlite/smoke.c` exercises the paths that matter for a real application:

- `sqlite3_open(":memory:")`, `sqlite3_exec`, `prepare`/`bind`/`step`/`reset`/
  `finalize`.
- 100 inserts, ordered aggregate query with a `sqlite3_exec` callback.
- `BEGIN`/`ROLLBACK`, unique-constraint error (`SQLITE_CONSTRAINT`).
- BLOB round-trip.
- File-backed database: create, close, reopen, read, `PRAGMA integrity_check`,
  unlink (pager, VFS, POSIX locks, journal).
- The interactive `shell.c` CLI, through a scripted session: `.schema`,
  `.dump`, `.backup`, `.open`, ordered queries and `PRAGMA integrity_check`.
  `make test-sqlite` diffs this session against a clang-built shell.

## Compiler changes that made it work

The amalgamation surfaced a handful of missing pieces in CFabric's virtual
libc surface.  They are generally useful, not SQLite-specific:

- `<unistd.h>`: `fchown`, `symlink`, `gethostname`.
- `<sys/types.h>`: host-width `dev_t`, `ino_t`, `nlink_t` (the POSIX path only
  provided `uid_t`/`gid_t`/`id_t`).
- `<errno.h>`: `EBUSY`, `ENOLCK`, `ENOTSUP`, `EOPNOTSUPP`, `ENXIO`,
  `EOVERFLOW`.
- `<fcntl.h>`: `struct flock` with the host layout, plus
  `F_GETLK`/`F_SETLK`/`F_SETLKW`/`F_RDLCK`/`F_WRLCK`/`F_UNLCK`.
- `<sys/time.h>`: `utimes`, `futimes`.
- `<sys/resource.h>`: `struct rusage`, `getrusage`, `RUSAGE_SELF` /
  `RUSAGE_CHILDREN`.
- `<stdio.h>`: `FILENAME_MAX`.
- `<time.h>`: `nanosleep`.
- `<sys/ioctl.h>` (Darwin): `__uint32_t`, which `_IOR`/`_IOW` spell out.
- `<sys/mount.h>` (Darwin): host-accurate `struct statfs`, `statfs`/
  `fstatfs`, `MNT_RDONLY`/`MNT_LOCAL`.
- `src/frontend/c/c_decl.c`: parenthesized array declarators
  `(name[...])`, as in `static const char *(azHelp[])`.
- `src/frontend/c/c_synth.c`: the address-taken prescan now recognizes
  `&(x)` and `&((x))` in addition to `&x`.  SQLite's `getVarint32` expands to
  `(u32 *)&(B)`, which previously left the local as a Flip-Flop and failed with
  "cannot take address of non-memory expression".  The local is now stack
  allocated from the start.

## Limits

- **Hosted only.** The whole library is not JIT-compiled, and there is no
  wasm32/bare-metal/Verilog SQLite build.
- **Single source file.** This documents the amalgamation.  Building the
  canonical split source tree is not covered.
- The `shell.c` coverage is a scripted differential session, not the full
  upstream shell test matrix.
- Disabling the zone allocator and the Apple locking styles changes allocator
  and network-filesystem behaviour.  For a drop-in system library, keep using
  the platform's SQLite.
- First milestone is macOS ARM64.  Linux x86-64 needs `CF_OBJECT_JOBS=1` and is
  the next host to validate; the object/link path is already target-independent.
