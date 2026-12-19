# CFabric — quad-target (ARM64, x86-64, RV64 & wasm32) FPGA-HLS C99 Compiler & Micro-JIT
# Zero external dependencies. Supports macOS (ARM64 & x86-64/Rosetta) & Linux (ARM64, x86-64 & RV64).

UNAME_S := $(shell uname -s)
UNAME_M := $(shell uname -m)

CC      := cc
CFABRIC_VERSION := $(shell cat VERSION 2>/dev/null || echo unknown)
CFLAGS  := -O2 -Wall -Wextra -std=c99 -Isrc -Isrc/ir -Isrc/frontend -Isrc/arch -Isrc/gpu -Isrc/fpga -Isrc/micro -Isrc/link -Iinclude -MMD -MP

FRONTENDS ?= c fab vala v ts tforth lisp swift rust holyc
LEGACY_MICRO ?= $(if $(filter c,$(FRONTENDS)),1,0)
CHECKED_C ?= $(if $(filter c,$(FRONTENDS)),1,0)

ifeq ($(strip $(FRONTENDS)),)
    $(error FRONTENDS must select at least one of c, fab, vala, v, ts, tforth, lisp, swift, rust, holyc)
endif
ifneq ($(filter-out c fab vala v ts tforth lisp swift rust holyc,$(FRONTENDS)),)
    $(error unknown frontend in FRONTENDS=$(FRONTENDS))
endif
ifeq ($(filter c,$(FRONTENDS)),)
    ifneq ($(filter fab tforth lisp swift,$(FRONTENDS))$(filter 1,$(LEGACY_MICRO) $(CHECKED_C)),)
        $(error Fab, Typed Forth, Lisp, Swift, the legacy micro-languages, and checked C require the C frontend)
    endif
endif

FRONTEND_FLAGS := -DCF_FRONTEND_C=$(if $(filter c,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_FAB=$(if $(filter fab,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_VALA=$(if $(filter vala,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_V=$(if $(filter v,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_TS=$(if $(filter ts,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_TYPED_FORTH=$(if $(filter tforth,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_LISP=$(if $(filter lisp,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_HOLYC=$(if $(filter holyc,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_SWIFT=$(if $(filter swift,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_RUST=$(if $(filter rust,$(FRONTENDS)),1,0) \
                  -DCF_LEGACY_MICRO=$(if $(filter 1,$(LEGACY_MICRO)),1,0) \
                  -DCF_FRONTEND_CHECKED_C=$(if $(filter 1,$(CHECKED_C)),1,0)
# ts_json.c is the input of tools/gen_ts_json_unit.py: JSON reaches programs as
# catalog text, not as a linked object.
FRONTEND_SRCS := src/frontend/frontend.c src/frontend/assembly.c src/frontend/diag.c \
                 $(foreach lang,$(sort $(FRONTENDS)),$(wildcard src/frontend/$(lang)/*.c)) \
                 $(if $(filter 1,$(LEGACY_MICRO)),$(wildcard src/micro/micro_*.c))
FRONTEND_SRCS := $(filter-out src/frontend/ts/ts_json.c,$(FRONTEND_SRCS))
ifneq ($(CHECKED_C),1)
    FRONTEND_SRCS := $(filter-out src/frontend/c/c_checked.c,$(FRONTEND_SRCS))
endif

CORE_SRCS := src/runtime.c src/util.c src/link_api.c src/pkgconfig/pkgconfig.c $(FRONTEND_SRCS) \
             src/link/link_core.c src/link/link_elf.c src/link/link_image.c src/link/link_targets.c \
             src/ir/builder.c src/ir/codegen.c src/ir/debug_lines.c src/arch/dwarf.c src/ir/function_gc.c src/ir/types.c \
             src/ir/rt_caps.c src/rt_core.c \
             $(if $(filter 1,$(CHECKED_C)),src/ir/checked.c) \
             src/ir/opt.c \
             src/ir/timing.c \
             src/ir/pnr.c \
             src/arch/bitstream_arm64.c \
             src/arch/bitstream_x64.c \
             src/arch/bitstream_x86.c \
             src/arch/elf32_x86.c \
             src/arch/bitstream_rv64.c \
             src/arch/rv64_enc.c \
             src/arch/bitstream_rv32.c \
             src/arch/bm_rv32.c \
             src/arch/bitstream_ppc32.c \
             src/arch/bm_ppc32.c \
             src/arch/elf32_ppc.c \
             src/arch/bitstream_mips32.c \
             src/arch/bm_mips32.c \
             src/arch/elf32_mips.c \
             src/arch/bitstream_or1k.c \
             src/arch/bm_or1k.c \
             src/arch/elf32_or1k.c \
             src/arch/elf32_riscv.c \
             src/arch/bitstream_xtensa.c \
             src/arch/xtensa_enc.c \
             src/arch/bitstream_z80.c \
             src/arch/z80_enc.c \
             src/arch/bitstream_6502.c \
             src/arch/m6502_enc.c \
             src/arch/bitstream_68k.c \
             src/arch/m68k_enc.c \
             src/arch/bitstream_8086.c \
             src/arch/i8086_enc.c \
             src/arch/bitstream_pdp11.c \
             src/arch/pdp11_enc.c \
             src/arch/bitstream_arm32.c \
             src/arch/arm32_enc.c \
             src/arch/arm32_thumb_enc.c \
             src/arch/bitstream_arm32_thumb.c \
             src/arch/elf32_arm.c \
             src/arch/bitstream_llvm.c \
             src/arch/bitstream_wasm.c \
             src/arch/jvm_classfile.c \
             src/arch/object.c \
             src/arch/coff_x64.c \
             src/arch/pe_x64.c \
             src/arch/pe_x86.c \
             src/arch/x64_object.c \
             src/arch/elf32_hosted.c \
             src/arch/rv64_object.c \
             src/arch/macho_x64.c \
             src/arch/elf_x64.c \
             src/gpu/gpu_emitter.c \
             src/gpu/gpu_runtime.c \
             src/gpu/gpu_metal.c \
             src/gpu/gpu_autoloop.c \
             src/arch/bm_arm64.c \
             src/arch/bm_x64.c \
             src/arch/console.c \
             src/arch/bm_x86.c \
             src/arch/bm_rv64.c \
             src/arch/bm_xtensa.c \
             src/arch/bm_z80.c \
             src/arch/bm_6502.c \
             src/arch/bm_68k.c \
             src/arch/bm_8086.c \
             src/arch/bm_pdp11.c \
             src/arch/bm_arm32.c \
             src/fpga/verilog.c \
             src/ir/netlist_dump.c \
             src/ir/stack_verify.c \
             src/ir/stack_lower.c \
             src/binopt/arm64_dec.c \
             src/binopt/binopt_arm64.c

CLI_SRCS := src/main.c $(CORE_SRCS)
LIB_SRCS := src/api.c  $(CORE_SRCS)

CLI_OBJS := $(patsubst src/%.c,build/%.o,$(CLI_SRCS))
LIB_OBJS := $(patsubst src/%.c,build/%.o,$(LIB_SRCS))

TARGET   := cfabric

ifeq ($(UNAME_S),Darwin)
    LIB_TARGET     := libcfabric.dylib
    LDFLAGS        :=
    LIB_LDFLAGS    := -dynamiclib -install_name @rpath/libcfabric.dylib
    # On Apple Silicon, also support building an x86-64 slice testable under Rosetta 2
    X64_CFLAGS     := $(CFLAGS) -arch x86_64
    X64_CLI_OBJS   := $(patsubst src/%.c,build_x64/%.o,$(CLI_SRCS))
    X64_LIB_OBJS   := $(patsubst src/%.c,build_x64/%.o,$(LIB_SRCS))
    X64_TARGET     := cfabric-x64
    X64_LIB_TARGET := libcfabric-x64.dylib
else
    LIB_TARGET     := libcfabric.so
    CFLAGS         += -fPIC -D_GNU_SOURCE
    # Keep libm/libdl as NEEDED even though the compiler itself only reaches
    # them through dlsym: with GNU ld's default --as-needed they were dropped,
    # so a gcc-built cfabric could not resolve sin/cos/... at JIT time.
    LDFLAGS        := -Wl,--no-as-needed -ldl -lm
    LIB_LDFLAGS    := -shared -Wl,-Bsymbolic -Wl,--no-as-needed -ldl -lm
endif

.PHONY: all lib x64 clean test test-rust test-gpu test-par test-portable test-vala test-v test-v-upstream test-ts test-tforth test-checked check asan size fuzz install uninstall test-jvm test-llvm test-jvm-diff bench-jvm test-fifo test-sched test-fpga-hls test-lisp test-holyc test-holyc-upstream test-swift test-swift-rtl test-swift-synth test-swift-all test-micro-q2 test-micro-malformed test-rtl-budgets \
        bench-gpu-objects \
        test-xtensa-enc test-xtensa-qemu test-rv64-enc test-oracles density-report \
        test-arm32 test-arm32-enc test-arm32-thumb-enc test-arm32-qemu test-arm32-object \
        test-rv32-qemu test-rv32-object test-ppc32-qemu test-ppc32-object \
        test-mips32-qemu test-mips32-object test-or1k-qemu \
        test-coverage test-coverage-run \
        test-pdp11 test-pdp11-enc test-pdp11-emu test-pdp11-sav test-pdp11-simh \
        pdp11-example pdp11-mandelbrot pdp11-screenshot \
        test-windows test-macho test-elf-vm test-bsd-vm clean-bsd-vm clean-elf-vm test-sqlite test-8086 test-8086-emu test-8086-dosbox 8086-example \
        test-dos32 test-dos32-dosbox test-console-images gb-dos dos32-mandelbrot dos32-mandelbrot-run \
        golden golden-check bench bench-rv64 bench-wasm bench-wasm-cfabric \
        bench-examples bench-compile bench-par bench-doom bench-gpu bench-gpu-examples bench-gpu-batch bench-gpu-compile profile-gpu-compile specialize-gpu-compile bench-cpu-gpu-parallel bench-cpu-gpu-parallel-hip bench-gpu-kernels bench-gpu-all-kernels bench-cpu-gpu-matrix bench-pi-digits \
        demo-tigr demo-tigr-window demo-tigr-cocoa demo-tigr-pong \
        demo-juggler demo-juggler-ham demo-gameboy demo-gameboy-wasm \
        demo-gameboy-web demo-gameboy-web-serve fpga-mosaic netlist-graph \
        doom-progress doom-link doom-graph doom-run doom-play doom-wad

all: $(TARGET) $(LIB_TARGET)

lib: $(LIB_TARGET)

build:
	mkdir -p build

# Rebuild objects when the compile flags change.  `make check`, `make asan` and
# `make size` each rebuild with a different CFLAGS; without this stamp the next
# plain `make` would happily link those objects with the default flags -- an
# ASan object linked without -fsanitize fails at link time.  The stamp is only
# rewritten when its contents actually change, so an ordinary build stays a
# no-op.
.PHONY: FORCE
FORCE:
build/.cflags: FORCE | build
	@printf '%s\n' '$(CPPFLAGS) $(FRONTEND_FLAGS) $(CFLAGS)' > $@.tmp
	@if ! cmp -s $@.tmp $@ 2>/dev/null; then mv $@.tmp $@; else rm -f $@.tmp; fi

# Embed the HolyC prelude so installed compilers need no source tree.
build/holyc_prelude.inc build_x64/holyc_prelude.inc: src/frontend/holyc/prelude.hc
build/holyc_extensions.inc build_x64/holyc_extensions.inc: src/frontend/holyc/extensions.hc
build/holyc_exe.inc build_x64/holyc_exe.inc: src/frontend/holyc/exe.hc
HOLYC_INCLUDES = holyc_prelude.inc holyc_extensions.inc holyc_exe.inc
$(addprefix build/,$(HOLYC_INCLUDES)) $(addprefix build_x64/,$(HOLYC_INCLUDES)):
	@mkdir -p $(dir $@)
	@sed 's/\\/\\\\/g; s/"/\\"/g; s/^/"/; s/$$/\\n"/' $< > $@
build/frontend/holyc/holyc.o: build/holyc_prelude.inc build/holyc_extensions.inc
build/frontend/holyc/exe.o: build/holyc_exe.inc
build_x64/frontend/holyc/holyc.o: build_x64/holyc_prelude.inc build_x64/holyc_extensions.inc
build_x64/frontend/holyc/exe.o: build_x64/holyc_exe.inc

build/%.o: src/%.c src/ir/cfabric_ir.h include/cfabric.h build/.cflags | build
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(FRONTEND_FLAGS) $(CFLAGS) -Ibuild -c -o $@ $<


# -MMD -MP (see CFLAGS) keeps a .d beside every .o, so a header edit rebuilds
# whatever includes it -- including headers added later, which the previous
# hand-written two-header prerequisite list would have silently missed.
-include $(CLI_OBJS:.o=.d) $(LIB_OBJS:.o=.d) $(X64_CLI_OBJS:.o=.d) $(X64_LIB_OBJS:.o=.d)

$(TARGET): $(CLI_OBJS)
	$(CC) $(CFLAGS) -o $@ $(CLI_OBJS) $(LDFLAGS)

$(LIB_TARGET): $(LIB_OBJS)
	$(CC) $(CFLAGS) $(LIB_LDFLAGS) -o $@ $(LIB_OBJS)

ifeq ($(UNAME_S),Darwin)
build_x64:
	mkdir -p build_x64

build_x64/.cflags: FORCE | build_x64
	@printf '%s\n' '$(CPPFLAGS) $(FRONTEND_FLAGS) $(X64_CFLAGS)' > $@.tmp
	@if ! cmp -s $@.tmp $@ 2>/dev/null; then mv $@.tmp $@; else rm -f $@.tmp; fi

build_x64/%.o: src/%.c src/ir/cfabric_ir.h include/cfabric.h build_x64/.cflags | build_x64
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(FRONTEND_FLAGS) $(X64_CFLAGS) -Ibuild_x64 -c -o $@ $<

$(X64_TARGET): $(X64_CLI_OBJS)
	$(CC) $(X64_CFLAGS) -o $@ $(X64_CLI_OBJS) $(LDFLAGS)

$(X64_LIB_TARGET): $(X64_LIB_OBJS)
	$(CC) $(X64_CFLAGS) -dynamiclib -install_name @rpath/$(X64_LIB_TARGET) -o $@ $(X64_LIB_OBJS)

x64: $(X64_TARGET) $(X64_LIB_TARGET)
else
x64: all
endif

# x64 is part of the test matrix on Apple Silicon; build it so the x86-64 slice
# under Rosetta never runs stale code.
test: all x64
	python3 tests/backends/gpu/test_gpu_targets.py
	python3 tests/differential/run_tests.py --wasm
	python3 tests/backends/test_llvm.py $(FRONTENDS)
	python3 tests/integration/test_libcfabric.py
	$(MAKE) test-checked
	python3 tests/frontends/vala/test_vala.py
	$(if $(filter v,$(FRONTENDS)),python3 tests/frontends/v/test_v.py)
	$(if $(filter rust,$(FRONTENDS)),python3 tests/frontends/micro/test_microrust.py)
	python3 tests/frontends/ts/test_ts.py
	$(if $(filter swift,$(FRONTENDS)),python3 tests/frontends/swift/test_swift.py --tier fast,@:)
	$(if $(filter 1,$(LEGACY_MICRO)),python3 tests/frontends/micro/test_micro_java.py)
	$(if $(filter tforth,$(FRONTENDS)),python3 tests/frontends/tforth/test_tforth.py)
	$(if $(filter lisp,$(FRONTENDS)),python3 tests/frontends/lisp/test_lisp.py)
	$(if $(filter holyc,$(FRONTENDS)),python3 tests/frontends/holyc/test_holyc.py)
	$(if $(filter swift,$(FRONTENDS)),python3 tests/frontends/swift/test_swift.py --tier fast,@:)
	python3 tests/integration/test_pkgconfig.py
	python3 tests/backends/fpga/test_verilog_and_bm.py
	python3 tests/backends/rv64/test_rv64_qemu.py
	python3 tests/integration/test_tigr.py
	python3 tests/integration/test_juggler.py
	python3 tests/frontends/c/test_2d_arrays.py
	python3 tests/integration/test_ffi_surface.py
	python3 tests/backends/test_wasm.py
	python3 tests/integration/gameboy/test_gameboy.py
	python3 tests/integration/gameboy/test_gameboy_web.py
	python3 tests/frontends/c/test_include_limits.py
	python3 tests/frontends/c/test_pp_lines.py
	python3 tests/frontends/c/test_many_locals.py
	python3 tests/integration/test_hosted.py
	python3 tests/frontends/c/test_boundaries.py
	python3 tests/core/test_correctness_fixes.py
	python3 tests/core/test_sroa_objects.py
	python3 tests/core/test_timing.py
	python3 tests/frontends/c/test_redeclarations.py
	python3 tests/core/test_switch_dispatch.py
	python3 tests/integration/test_tooling.py
	python3 tests/integration/test_dwarf.py
	python3 tests/core/test_parallel.py
	python3 tests/linker/test_varargs.py
	python3 tests/linker/test_link.py
	python3 tests/linker/test_link_parallel.py
	python3 tests/fuzz/fuzz_diff.py --cases 6 --seed 20261129 --targets native,wasm

# Same suites as `test`, but independent ones run concurrently.  Every suite
# uses its own temp directory; this is the fast local gate.
test-par: all x64
	python3 tools/run_suites.py

# Golden-output regression: freeze generated code for the whole corpus, then
# check it after a compiler change.  `--disasm` is deliberately not included
# (it embeds the randomised JIT slab address).
golden:
	python3 tools/golden.py --write .golden.txt

golden-check:
	python3 tools/golden.py --check .golden.txt

# Xtensa encoder round-trip against the Espressif assembler (the first
# milestone of the ESP32/S3 backend).  The Espressif toolchain is not a build
# dependency: without it the test skips (exit 77).  Point XTENSA_TOOLCHAIN at an
# install of `xtensa-esp-elf` to run it.
test-xtensa-enc:
	@python3 tests/backends/xtensa/test_xtensa_enc.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-z80-enc:
	@python3 tests/backends/z80/test_z80_enc.py

z80-mandelbrot: $(TARGET)
	@mkdir -p build/z80
	./$(TARGET) --arch=z80 -o build/z80/mandel_cpm.com examples/mandelbrot_z80.c
	./$(TARGET) --arch=z80 -o build/z80/mandel_spectrum.sna examples/mandelbrot_spectrum.c
	./$(TARGET) --arch=z80 -o build/z80/mandel_msx.rom examples/mandelbrot_msx.c

gb-mandelbrot: $(TARGET)
	@mkdir -p build/gb
	./$(TARGET) --arch=gb -o build/gb/mandel_gb.gb examples/mandelbrot_gb.c
	$(CC) -O2 -std=c99 examples/c/gameboy/gb_cli.c -o build/gb/gb_cli

test-6502-enc:
	@python3 tests/backends/6502/test_6502_enc.py

test-6502-emu: $(TARGET)
	@python3 tests/backends/6502/test_6502_emu.py

6502-mandelbrot: $(TARGET)
	@mkdir -p build/6502
	./$(TARGET) --arch=6502 -o build/6502/mandel_c64.prg examples/mandelbrot_6502_c64.c
	./$(TARGET) --arch=6502 -o build/6502/mandel_apple2.a2 examples/mandelbrot_6502_apple2.c
	./$(TARGET) --arch=6502 -o build/6502/mandel_apple1.a1 examples/mandelbrot_6502_apple1.c
	./$(TARGET) --arch=6502 -o build/6502/mandel_apple1.mon examples/mandelbrot_6502_apple1.c

test-68k-enc:
	@python3 tests/backends/68k/test_68k_enc.py

test-68k-emu: $(TARGET)
	@python3 tests/backends/68k/test_68k_emu.py

# ARM32 (AArch32 ARMv7-A): A32 encoder diff against clang's assembler and the
# bare-metal differential probe under qemu-system-arm.  Missing tools skip (77).
test-arm32-enc:
	@python3 tests/test_arm32_enc.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-arm32-thumb-enc:
	@python3 tests/test_arm32_thumb_enc.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-arm32-qemu: $(TARGET)
	@python3 tests/test_arm32_qemu.py

test-rv32-qemu: $(TARGET)
	@python3 tests/test_rv32_qemu.py

test-rv32-object: $(TARGET)
	@python3 tests/test_rv32_object.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-ppc32-qemu: $(TARGET)
	@python3 tests/test_ppc32_qemu.py

test-ppc32-object: $(TARGET)
	@python3 tests/test_ppc32_object.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-mips32-qemu: $(TARGET)
	@python3 tests/test_mips32_qemu.py

test-mips32-object: $(TARGET)
	@python3 tests/test_mips32_object.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-or1k-qemu: $(TARGET)
	@python3 tests/test_or1k_qemu.py

test-or1k-object: $(TARGET)
	@python3 tests/test_or1k_object.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-arm32-object: $(TARGET)
	@python3 tests/test_arm32_object.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-arm32: test-arm32-enc test-arm32-thumb-enc test-arm32-qemu test-arm32-object

# Cross-target coverage matrix (tests/coverage/target_matrix.py): compile every
# tests/programs program on every 32-bit target, or run them under QEMU with
# the bare-metal runtime.
test-coverage: $(TARGET)
	@python3 tests/coverage/target_matrix.py

test-coverage-run: $(TARGET)
	@python3 tests/coverage/target_matrix.py --run

# Digital PDP-11: encoder golden vectors plus the integer C subset running in
# the in-tree interpreter (no external emulator required).
test-pdp11-enc:
	@python3 tests/backends/pdp11/test_pdp11_enc.py

test-pdp11-emu: $(TARGET)
	@python3 tests/backends/pdp11/test_pdp11_emu.py

# RT-11 memory images (`-o *.sav`): the container, the RT-11 stub and the
# EMT 340/341/350 console calls, run in the in-tree interpreter.
test-pdp11-sav: $(TARGET)
	@python3 tests/backends/pdp11/test_pdp11_sav.py

# The same images on SIMH's pdp11, an independent implementation.  SIMH is not
# a build dependency: skips (77) when `pdp11` is not installed.  Point
# SIMH_PDP11 at a build outside PATH.
test-pdp11-simh: $(TARGET)
	@python3 tests/backends/pdp11/test_pdp11_simh.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-pdp11: test-pdp11-enc test-pdp11-emu test-pdp11-sav test-pdp11-simh

pdp11-example: $(TARGET)
	@mkdir -p build/pdp11
	./$(TARGET) --arch=pdp11 -o build/pdp11/hello.bin examples/hello_pdp11.c
	./$(TARGET) --arch=pdp11 -o build/pdp11/hello.lda examples/hello_pdp11.c
	./$(TARGET) --arch=pdp11 -o build/pdp11/hello.sav examples/hello_pdp11.c

pdp11-mandelbrot: $(TARGET)
	@mkdir -p build/pdp11
	./$(TARGET) --arch=pdp11 -o build/pdp11/mandel.bin examples/mandelbrot_pdp11.c
	./$(TARGET) --arch=pdp11 -o build/pdp11/mandel.sav examples/mandelbrot_pdp11.c

# Render the demo's real terminal output to docs/img/mandel_pdp11.png.
# Needs Pillow (`python3 -m pip install pillow`).
pdp11-screenshot:
	@python3 tools/pdp11_screenshot.py

# Intel 8086 / MS-DOS real-mode .COM images, executed in QEMU's real mode via
# a boot shim with a minimal INT 21h.  Needs nasm + qemu-system-i386; skips
# (77) without them.
test-8086-emu: $(TARGET)
	@python3 tests/backends/8086/test_8086_emu.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

# The same .COM images under DOSBox with real MS-DOS INT 21h.  Skips (77)
# when dosbox is not installed.
test-8086-dosbox: $(TARGET)
	@python3 tests/backends/8086/test_8086_dosbox.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-8086: test-8086-emu test-8086-dosbox

# MS-DOS 32-bit protected-mode MZ target (.EXE, direct GDT/CR0 switch, no
# DPMI host).  Skips (77) when dosbox is not installed.
test-dos32-dosbox: $(TARGET)
	@python3 tests/backends/dos32/test_dos32_dosbox.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-console-images: $(TARGET)
	@python3 tests/backends/dos32/test_console_images.py

test-dos32: test-console-images test-dos32-dosbox

gb-dos: $(TARGET)
	@mkdir -p build/gb
	./$(TARGET) --target=i386-dos -o build/gb/GBDOS.EXE examples/c/gameboy/gb_dos.c

dos32-mandelbrot: $(TARGET)
	@mkdir -p build/dos32
	./$(TARGET) --target=i386-dos -o build/dos32/MANDEL.EXE examples/mandelbrot_dos32.c

dos32-mandelbrot-run: dos32-mandelbrot
	dosbox -c "mount c $(CURDIR)/build/dos32" -c "c:" \
	       -c "MANDEL.EXE hold" -c "exit" -exit

8086-example: $(TARGET)
	@mkdir -p build/8086
	./$(TARGET) --arch=8086 -o build/8086/hello.com examples/hello_8086.c
	./$(TARGET) --arch=8086 -o build/8086/hello.exe examples/hello_8086.c

68k-mandelbrot: $(TARGET)
	@mkdir -p build/68k
	./$(TARGET) --arch=68000 -o build/68k/mandel_atari.tos examples/mandelbrot_68k_atari.c
	./$(TARGET) --arch=68000 -o build/68k/mandel_amiga.adf examples/mandelbrot_68k_amiga.c

# End-to-end ESP32/Xtensa images under QEMU's `sim` machine.  QEMU is not a
# build dependency; without it (or before building) the test skips (77).
test-xtensa-qemu: all
	@python3 tests/backends/xtensa/test_xtensa_qemu.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

# Before/after code size for every target that honours --density.
density-report: all
	@python3 tools/density_report.py

# RV64 Linux user-mode under qemu-riscv64.  Needs a riscv64 build of cfabric
# (make CC=riscv64-linux-gnu-gcc) and qemu-user, so it skips (77) elsewhere.
test-rv64-linux:
	@python3 tests/backends/rv64/test_rv64_linux.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

# RV64C encoders vs LLVM's assembler (skips 77 without llvm-mc).
test-rv64-enc:
	@python3 tests/backends/rv64/test_rv64_enc.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

# Every optional-tool oracle in one target: both encoder oracles and both
# bare-metal QEMU suites.  A missing toolchain/QEMU skips with 77 and does not
# fail the aggregate; a real mismatch does.  The density report runs last so
# every compact-encoding target is exercised too.
test-oracles: all
	@rc=0; \
	for t in tests/backends/xtensa/test_xtensa_enc.py tests/backends/rv64/test_rv64_enc.py \
	         tests/backends/rv64/test_rv64_qemu.py tests/backends/xtensa/test_xtensa_qemu.py \
	         tests/backends/8086/test_8086_emu.py \
	         tests/test_arm32_enc.py tests/test_arm32_qemu.py; do \
	    python3 $$t; r=$$?; \
	    if [ $$r -ne 0 ] && [ $$r -ne 77 ]; then rc=$$r; break; fi; \
	done; \
	if [ $$rc -ne 0 ]; then exit $$rc; fi
	@python3 tools/density_report.py >/dev/null
	@echo "oracle suites passed (optional tools may have skipped)"

test-gpu: all
	python3 tests/backends/gpu/test_gpu_targets.py

bench-gpu: all
	python3 bench/gpu_vs_cpu.py

bench-cpu-gpu-matrix: all
	python3 bench/cpu_gpu_matrix.py

bench-pi-digits: all
	python3 bench/pi_digits.py

bench-gpu-examples: all
	python3 bench/gpu_examples.py

bench-gpu-batch: all
	python3 bench/gpu_batch.py

GPU_COMPILE_CASES ?= 32:32 1024:8 1024:64 4096:64
GPU_COMPILE_PROFILE_CASES ?= 32:32 1024:8 1024:64 4096:64 65536:8
GPU_COMPILE_SPECIALIZE_CASES ?= 1024:8 1024:64 4096:64 65536:8
GPU_COMPILE_SAMPLES ?= 21
GPU_COMPILE_WORKERS ?= 8
GPU_OBJECT_ARGS ?=
NVCC ?= nvcc
GPU_COMPILE_CUDA_FLAGS ?= -arch=native

GPU_COMPILE_INPUTS := bench/gpu_compile_demo.c bench/gpu_compile_fold.h \
                      bench/gpu_compile_specialize.inc bench/gpu_compile_cuda.h $(LIB_TARGET)

ifeq ($(UNAME_S)-$(UNAME_M),Darwin-arm64)
GPU_COMPILE_DEMO := build/gpu_compile_demo
build/gpu_compile_demo: $(GPU_COMPILE_INPUTS) | build
	$(CC) $(CFLAGS) -o $@ $< -L. -lcfabric -Wl,-rpath,@loader_path/..
else ifeq ($(UNAME_S),Linux)
GPU_COMPILE_BACKEND ?= $(if $(shell command -v $(NVCC) 2>/dev/null),cuda,cpu)
GPU_COMPILE_DEMO := build/gpu_compile_$(GPU_COMPILE_BACKEND)

build/gpu_compile_cpu: $(GPU_COMPILE_INPUTS) | build
	$(CC) $(CFLAGS) -o $@ $< -pthread -L. -lcfabric -Wl,-rpath,'$$ORIGIN/..'

build/gpu_compile_cuda_host.o: $(GPU_COMPILE_INPUTS) | build
	$(CC) $(CFLAGS) -DCF_BENCH_CUDA -o $@ -c $< -pthread

build/gpu_compile_cuda_device.o: bench/gpu_compile_cuda.cu bench/gpu_compile_cuda.h bench/gpu_compile_fold.h | build
	$(NVCC) -O3 $(GPU_COMPILE_CUDA_FLAGS) -o $@ -c $<

build/gpu_compile_cuda: build/gpu_compile_cuda_host.o build/gpu_compile_cuda_device.o $(LIB_TARGET)
	$(NVCC) -o $@ $(filter %.o,$^) -Xcompiler=-pthread -L. -lcfabric -Xlinker=-rpath -Xlinker='$$ORIGIN/..'
endif

ifdef GPU_COMPILE_DEMO
bench-gpu-compile: $(GPU_COMPILE_DEMO)
	@for workload in $(GPU_COMPILE_CASES); do \
		GPU_COMPILE_WORKERS=$(GPU_COMPILE_WORKERS) ./$(GPU_COMPILE_DEMO) "$${workload%:*}" "$${workload#*:}" "$(GPU_COMPILE_SAMPLES)" || exit; \
	done

ifneq ($(GPU_COMPILE_BACKEND),cpu)
profile-gpu-compile: $(GPU_COMPILE_DEMO)
	@for workload in $(GPU_COMPILE_PROFILE_CASES); do \
		GPU_COMPILE_WORKERS=$(GPU_COMPILE_WORKERS) ./$(GPU_COMPILE_DEMO) "$${workload%:*}" "$${workload#*:}" "$(GPU_COMPILE_SAMPLES)" --profile || exit; \
	done
else
profile-gpu-compile:
	@printf '%s\n' 'SKIP: CUDA profiling requires nvcc and a CUDA GPU'
endif
else
bench-gpu-compile profile-gpu-compile:
	@printf '%s\n' 'SKIP: the GPU compiler-pass experiment requires Linux or Apple Silicon macOS'
endif

ifneq ($(filter Darwin-arm64 Linux-aarch64 Linux-arm64,$(UNAME_S)-$(UNAME_M)),)
bench-gpu-objects: $(GPU_COMPILE_DEMO) $(TARGET)
	python3 bench/gpu_compile_objects.py --runner $(GPU_COMPILE_DEMO) --driver ./$(TARGET) \
		$(if $(filter cpu,$(GPU_COMPILE_BACKEND)),,--gpu) $(GPU_OBJECT_ARGS)
else
bench-gpu-objects:
	@printf '%s\n' 'SKIP: object generation requires Linux or macOS ARM64'
endif

ifeq ($(UNAME_S)-$(UNAME_M),Darwin-arm64)
specialize-gpu-compile: build/gpu_compile_demo
	@for workload in $(GPU_COMPILE_SPECIALIZE_CASES); do \
		GPU_COMPILE_WORKERS=$(GPU_COMPILE_WORKERS) ./build/gpu_compile_demo "$${workload%:*}" "$${workload#*:}" "$(GPU_COMPILE_SAMPLES)" --specialize || exit; \
	done
else
specialize-gpu-compile:
	@printf '%s\n' 'SKIP: specialization profiling requires Apple Silicon macOS'
endif

bench-cpu-gpu-parallel: all
	python3 bench/cpu_gpu_parallel.py

bench-cpu-gpu-parallel-hip: all
	python3 bench/cpu_gpu_parallel.py --target hip

bench-gpu-kernels: all
	python3 bench/gpu_kernels.py

bench-gpu-all-kernels: all
	python3 bench/gpu_all_kernels.py

# Portable subset: the native differential suite plus every script that runs
# without macOS-only hosts or optional tools (QEMU, Verilator, Chromium, SDL2).
# This is the Linux CI gate; `make test` is the full macOS matrix.
test-vala: all
	python3 tests/frontends/vala/test_vala.py

test-v: all
	python3 tests/frontends/v/test_v.py

V_TEST_TIMEOUT ?= 15
V_TEST_REPORT ?= build/v-upstream.jsonl
V_TEST_REPORT_ONLY ?= 0
test-v-upstream: $(TARGET)
	$(if $(filter v,$(FRONTENDS)),,$(error test-v-upstream requires the V frontend in FRONTENDS))
	$(if $(strip $(VROOT)),,$(error set VROOT to a V source checkout))
	python3 tests/frontends/v/run_upstream.py --compiler "./$(TARGET)" --vroot "$(VROOT)" \
		$(if $(filter 1,$(V_TEST_REPORT_ONLY)),--report-only) \
		--timeout "$(V_TEST_TIMEOUT)" --report "$(V_TEST_REPORT)"

test-ts: all
	python3 tests/frontends/ts/test_ts.py

# Synthesized runtime capabilities (src/ir/rt_caps.c): catalog, native JIT, and
# the same nodes through Verilator when it is installed.
test-rt: all
	python3 tests/rt/test_rt_caps.py

# Phase D: a channel between two FSMDs (port capability + cf_fifo module).
test-fifo: all
	python3 tests/backends/fpga/test_fifo.py

# Phase G: the scheduler's decision over three queues, four native threads and RTL.
test-sched: all
	python3 tests/backends/fpga/test_sched.py

# Kernel-level HLS: C through --verilog and Verilator, plus synthesis numbers.
test-fpga-hls: all
	python3 tests/backends/fpga/test_fpga_hls.py

test-tforth: all
	python3 tests/frontends/tforth/test_tforth.py

test-holyc: all
	$(if $(filter holyc,$(FRONTENDS)),,$(error test-holyc requires the HolyC frontend in FRONTENDS))
	python3 tests/frontends/holyc/test_holyc.py

AHOLYC_ROOT ?= ../aholyc
test-holyc-upstream: $(TARGET)
	$(if $(filter holyc,$(FRONTENDS)),,$(error test-holyc-upstream requires the HolyC frontend in FRONTENDS))
	python3 tests/frontends/holyc/run_upstream.py "$(AHOLYC_ROOT)" $(if $(filter c,$(FRONTENDS)),--with-c)

HOLYC_LANG_ROOT ?= ../holyc-lang
.PHONY: test-holyc-lang
test-holyc-lang: $(TARGET)
	$(if $(filter holyc,$(FRONTENDS)),,$(error test-holyc-lang requires the HolyC frontend in FRONTENDS))
	python3 tests/frontends/holyc/run_holyc_lang.py "$(HOLYC_LANG_ROOT)"

# Lisp source through the compiler: compile-time reader, native JIT, Verilog HLS.
test-lisp: all
	python3 tests/frontends/lisp/test_lisp.py

# Swift source through the compiler: direct IR lowering, native checksums.
# Verilator and Yosys run in separate tiers (parallel/content-addressed cache).
SWIFT_TEST_JOBS ?= 4
test-swift: all
	python3 tests/frontends/swift/test_swift.py --tier fast
test-swift-rtl: all
	python3 tests/frontends/swift/test_swift.py --tier rtl --jobs $(SWIFT_TEST_JOBS)
test-swift-synth: all
	python3 tests/frontends/swift/test_swift.py --tier synth --jobs $(SWIFT_TEST_JOBS)
	python3 tests/performance/rtl_budgets.py
test-swift-all: all
	python3 tests/frontends/swift/test_swift.py --tier all --jobs $(SWIFT_TEST_JOBS)
test-rust: all
	python3 tests/frontends/micro/test_microrust.py
test-micro-q2: all
	python3 tests/frontends/micro/test_micro_q2.py
test-micro-malformed: all
	python3 tests/fuzz/fuzz_micro.py --cases 120
test-rtl-budgets: all
	python3 tests/performance/rtl_budgets.py

CHECKED_TEST_OBJS := $(if $(filter 1,$(CHECKED_C)),,build/ir/checked.o)
build/test_checked_ir build/test_checked_cleanup build/test_checked_borrows build/test_checked_heap: build/%: tests/core/checked/%.c $(CHECKED_TEST_OBJS) $(LIB_TARGET)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $< $(CHECKED_TEST_OBJS) ./$(LIB_TARGET) -Wl,-rpath,'$(CURDIR)'

test-checked: build/test_checked_ir build/test_checked_cleanup build/test_checked_borrows build/test_checked_heap $(TARGET)
	python3 tests/core/checked/test_checked_ir.py build/test_checked_ir --cleanup-fixture build/test_checked_cleanup --heap-fixture build/test_checked_heap --compiler ./$(TARGET) $(if $(filter 1,$(CHECKED_C)),,--disabled)
	env -u CF_NO_OPT ./build/test_checked_borrows
	CF_NO_OPT=1 ./build/test_checked_borrows

test-llvm: $(TARGET)
	python3 tests/backends/test_llvm.py $(FRONTENDS)

.PHONY: test-llvm-diff test-llvm-holyc-upstream
test-llvm-diff: $(TARGET)
	$(if $(filter c,$(FRONTENDS)),,$(error test-llvm-diff requires the C frontend in FRONTENDS))
	python3 tests/differential/run_tests.py --llvm

test-llvm-holyc-upstream: $(TARGET)
	$(if $(filter holyc,$(FRONTENDS)),,$(error test-llvm-holyc-upstream requires the HolyC frontend in FRONTENDS))
	python3 tests/frontends/holyc/run_upstream.py "$(AHOLYC_ROOT)" --llvm --with-c

test-jvm: all
	python3 tests/test_jvm_target.py

# The differential corpus through --jvm vs clang.  Prints the supported count
# and groups the unsupported programs by the feature they need.  The same
# corpus then runs again through the method splitter at a tiny budget, which
# is the only way the state-array trampoline sees every construct.
test-jvm-diff: all
	python3 tests/jvm_diff.py
	python3 tests/jvm_diff.py --split=64

# JVM target benchmark: CFabric --jvm vs javac vs the native JIT vs clang.
# Needs a JDK (JAVA_HOME or a Homebrew openjdk); see bench/jvm/run.py.
bench-jvm: all
	python3 bench/jvm/run.py

test-portable: all
	python3 tests/core/test_target_triples.py
	python3 tests/linker/test_elf_selfcontained.py
	python3 tests/linker/test_bsd_elf.py
	python3 tests/linker/test_bsd_vm_helpers.py
	python3 tests/linker/test_macho_selfcontained.py
	$(MAKE) test-checked
	$(MAKE) test-rt
	$(MAKE) test-sched
	python3 tests/test_jvm_target.py
	python3 tests/jvm_diff.py
	python3 tests/frontends/vala/test_vala.py
	$(if $(filter v,$(FRONTENDS)),python3 tests/frontends/v/test_v.py)
	$(if $(filter rust,$(FRONTENDS)),python3 tests/frontends/micro/test_microrust.py)
	python3 tests/frontends/ts/test_ts.py
	$(if $(filter 1,$(LEGACY_MICRO)),python3 tests/frontends/micro/test_micro_java.py)
	$(if $(filter tforth,$(FRONTENDS)),python3 tests/frontends/tforth/test_tforth.py)
	$(if $(filter lisp,$(FRONTENDS)),python3 tests/frontends/lisp/test_lisp.py)
	$(if $(filter holyc,$(FRONTENDS)),python3 tests/frontends/holyc/test_holyc.py)
	python3 tests/integration/test_pkgconfig.py
	python3 tests/backends/gpu/test_gpu_targets.py
	python3 tests/differential/run_tests.py
	python3 tests/frontends/c/test_boundaries.py
	python3 tests/core/test_correctness_fixes.py
	python3 tests/core/test_sroa_objects.py
	python3 tests/core/test_timing.py
	python3 tests/frontends/c/test_redeclarations.py
	python3 tests/core/test_switch_dispatch.py
	python3 tests/frontends/c/test_2d_arrays.py
	python3 tests/integration/test_ffi_surface.py
	python3 tests/frontends/c/test_include_limits.py
	python3 tests/frontends/c/test_pp_lines.py
	python3 tests/frontends/c/test_many_locals.py
	python3 tests/core/test_parallel.py
	python3 tests/integration/gameboy/test_gameboy.py
	python3 tests/integration/test_juggler.py
	python3 tests/integration/test_tooling.py
	python3 tests/integration/test_dwarf.py
	python3 tests/linker/test_link.py
	python3 tests/linker/test_link_parallel.py

# Windows x64 cross-target: PE32+/COFF generation, Win64 ABI probes and, when
# Wine is installed, native execution of the generated executables.
test-windows: all
	python3 tests/linker/test_windows_target.py
	python3 tests/linker/test_windows_other_targets.py

test-macho: all
	python3 tests/linker/test_macho_selfcontained.py

test-elf-vm: all
	CF_ELF_VM=1 python3 tests/linker/test_elf_runtime.py

# Remove extracted Linux rootfs directories and generated initramfs images
# while keeping the downloaded kernels and rootfs archives in build/elfvm/.
clean-elf-vm:
	rm -rf build/elfvm/*/rootfs build/elfvm/*/initramfs.cpio.gz

test-bsd-vm: all
	CF_BSD_VM=1 python3 tests/linker/test_bsd_vm.py

# Remove decompressed BSD VM images and generated seed ISOs while keeping the
# downloaded archives and extracted OpenBSD libc/ld.so libraries.  The BSD VM
# runtime suite re-creates the working images on demand.
clean-bsd-vm:
	rm -f build/bsdvm/freebsd/freebsd.qcow2 build/bsdvm/freebsd/seed.iso \
	      build/bsdvm/freebsd-arm64/freebsd.qcow2 build/bsdvm/freebsd-arm64/seed.iso \
	      build/bsdvm/freebsd-riscv64/freebsd.qcow2 build/bsdvm/freebsd-riscv64/seed.iso \
	      build/bsdvm/netbsd/live.img build/bsdvm/netbsd/seed.iso \
	      build/bsdvm/netbsd-arm64/install.img build/bsdvm/netbsd-arm64/seed.iso \
	      build/bsdvm/openbsd-riscv64/seed-fat.img \
	      build/bsdvm/riscv64-fw/u-boot-qemu.deb \
	      build/bsdvm/dragonfly/dfly.img build/bsdvm/dragonfly/seed.iso
	rm -rf build/bsdvm/openbsd/seed build/bsdvm/openbsd-arm64/seed build/bsdvm/openbsd-riscv64/seed

# Opt-in: build the upstream SQLite amalgamation with CFabric and run a
# differential smoke test.  Downloads a pinned zip into build/sqlite/ on first
# use; exit 77 (no network) is reported as a skip.
test-sqlite: all
	@python3 tests/integration/sqlite/test_sqlite.py; rc=$$?; \
	if [ $$rc -eq 77 ]; then echo "test-sqlite: skipped (no network)"; exit 0; fi; exit $$rc

# Random differential fuzzing (UB-free generated C, clang as the oracle).
#   make fuzz                                  # 16 cases, native + wasm
#   make fuzz FUZZ_CASES=200 FUZZ_SEED=7 FUZZ_TARGETS=native,wasm,x64
FUZZ_CASES   ?= 16
FUZZ_SEED    ?= 1
FUZZ_TARGETS ?= native,wasm
fuzz: all x64
	python3 tests/fuzz/fuzz_diff.py --cases $(FUZZ_CASES) --seed $(FUZZ_SEED) \
	                           --targets $(FUZZ_TARGETS)

bench: all
	python3 bench/benchmark_vs_clang.py

# How much of a real legacy codebase the frontend accepts.  Needs a Doom
# checkout; see docs/doom.md.  Not part of `make test` (external dependency).
#   make doom-progress DOOM_SRC=/path/to/doomgeneric
doom-progress: all
	@test -n "$(DOOM_SRC)" || { echo "set DOOM_SRC=/path/to/doomgeneric"; exit 1; }
	python3 tools/doom_triage.py --doom "$(DOOM_SRC)"

# Separate compilation: link the whole engine (M2).  DOOM_LINK_RUN=1 also runs
# it, which without an IWAD executes the startup sequence and stops at the
# missing WAD.  See docs/doom.md.
doom-link: all
	@test -n "$(DOOM_SRC)" || { echo "set DOOM_SRC=/path/to/doomgeneric"; exit 1; }
	python3 tools/doom_link.py --doom "$(DOOM_SRC)" $(if $(DOOM_LINK_RUN),--run,)

# The linked program as a graph: every node, every wire.  Needs the linker's
# per-TU netlist hook (CF_LINK_NETLIST) and a temp copy of the tree for the two
# constructs the frontend does not accept; see tools/doom_graph.py.
doom-graph: all
	@test -n "$(DOOM_SRC)" || { echo "set DOOM_SRC=/path/to/doomgeneric"; exit 1; }
	python3 tools/doom_graph.py --doom "$(DOOM_SRC)"

# Run the linked engine against a WAD.  wads/doom1.wad is the freely
# redistributable shareware IWAD, fetched with `make doom-wad`; it is ignored
# by git.  The headless port captures one frame and exits.
#   make doom-run DOOM_SRC=/path                     # title/demo frame 90
#   make doom-run DOOM_SRC=/path DOOM_FRAME=200      # capture a later frame
#   make doom-run DOOM_SRC=/path DOOM_ARGS="-warp 1 1"   # start E1M1
DOOM_WAD   ?= wads/doom1.wad
DOOM_FRAME ?= 90
DOOM_ARGS  ?=
doom-run: all
	@test -n "$(DOOM_SRC)" || { echo "set DOOM_SRC=/path/to/doomgeneric"; exit 1; }
	@test -f "$(DOOM_WAD)" || { echo "no WAD at $(DOOM_WAD) (try: make doom-wad)"; exit 1; }
	python3 tools/doom_link.py --doom "$(DOOM_SRC)" --run --iwad "$(DOOM_WAD)" \
	    --frame "$(DOOM_FRAME)" \
	    $(if $(DOOM_ARGS),--args "$(DOOM_ARGS)",) \
	    --port examples/c/doom/port_headless.c --driver examples/c/doom/driver.c

# Play it in a native Cocoa window: the engine is JIT-linked by libcfabric and
# calls the six DG_* hooks as host functions -- no SDL, no third-party deps.
#   make doom-play DOOM_SRC=/path
#   make doom-play DOOM_SRC=/path DOOM_ARGS="-warp 1 1"
doom-play: all
	@test -n "$(DOOM_SRC)" || { echo "set DOOM_SRC=/path/to/doomgeneric"; exit 1; }
	@test -f "$(DOOM_WAD)" || { echo "no WAD at $(DOOM_WAD) (try: make doom-wad)"; exit 1; }
	$(CC) -O2 -fobjc-arc -DNORMALUNIX -DLINUX -Iinclude -I"$(DOOM_SRC)" \
	      -o doom_mac examples/c/doom/doom_mac.m examples/c/doom/doom_audio.m \
	      -L$(CURDIR) -lcfabric -framework Cocoa -framework AudioToolbox \
	      -Wl,-rpath,$(CURDIR)
	./doom_mac --doom "$(DOOM_SRC)" --iwad "$(DOOM_WAD)" $(DOOM_ARGS)

# The shareware IWAD is redistributable; fetch it from a public mirror.
doom-wad:
	@mkdir -p wads
	curl -sSL --fail -o wads/doom1.wad \
	    https://raw.githubusercontent.com/Akbar30Bill/DOOM_wads/master/doom1.wad
	@test "$$(head -c4 wads/doom1.wad)" = "IWAD" || { echo "not an IWAD"; rm -f wads/doom1.wad; exit 1; }
	@ls -l wads/doom1.wad

# CFabric --parallel vs gcc -fopenmp on the shared benchmark kernels.
#   make bench-par            # 5 reps, all CPUs
#   make bench-par REPS=10
REPS ?= 5
bench-par: all
	python3 bench/benchmark_parallel.py --reps $(REPS)

bench-rv64: all
	python3 bench/rv64/benchmark_rv64.py

bench-wasm:
	python3 bench/benchmark_wasm.py

bench-wasm-cfabric:
	python3 bench/benchmark_cfabric_wasm.py

bench-examples: all
	python3 bench/examples_matrix.py

bench-compile: all
	python3 bench/compile_matrix.py

# Doom (82 TUs) compile-time / code-size row.  Needs a doomgeneric checkout.
#   make bench-doom DOOM_SRC=/path/to/doomgeneric
bench-doom: all
	@test -n "$(DOOM_SRC)" || { echo "set DOOM_SRC=/path/to/doomgeneric"; exit 1; }
	python3 bench/doom_matrix.py --doom "$(DOOM_SRC)"

# --- TIGR demo (real 2D rasteriser, see examples/c/tigr/README.md) ---
TIGR_DIR  := $(CURDIR)/examples/c/tigr
SDL2_DIR  := $(shell brew --prefix sdl2 2>/dev/null || echo /opt/homebrew)

demo-tigr: all
	./cfabric examples/c/tigr/tigr_demo.c
	@echo "wrote tigr_demo.ppm  (open tigr_demo.ppm)"

demo-tigr-window: all
	$(CC) -O2 -Iinclude -Iexamples/c/tigr -I$(SDL2_DIR)/include/SDL2 \
	      -DTIGR_DIR='"$(TIGR_DIR)"' -o tigr_sdl examples/c/tigr/tigr_sdl.c \
	      -L$(CURDIR) -lcfabric -L$(SDL2_DIR)/lib -lSDL2 \
	      -Wl,-rpath,$(CURDIR) -Wl,-rpath,$(SDL2_DIR)/lib
	@echo "running tigr_sdl (ESC to quit)..."
	./tigr_sdl

# Same cart, native Cocoa window: no SDL, no GL — AppKit + CoreGraphics only.
demo-tigr-cocoa: all
	$(CC) -O2 -fobjc-arc -Iinclude -Iexamples/c/tigr \
	      -DTIGR_DIR='"$(TIGR_DIR)"' -o tigr_cocoa examples/c/tigr/tigr_cocoa.m \
	      -L$(CURDIR) -lcfabric -framework Cocoa -framework ImageIO -framework AudioToolbox \
	      -Wl,-rpath,$(CURDIR)
	@echo "running tigr_cocoa (ESC to quit)..."
	./tigr_cocoa

# Same host, auto-playing Pong cart
demo-tigr-pong: all
	$(CC) -O2 -fobjc-arc -Iinclude -Iexamples/c/tigr \
	      -DTIGR_DIR='"$(TIGR_DIR)"' -o tigr_cocoa examples/c/tigr/tigr_cocoa.m \
	      -L$(CURDIR) -lcfabric -framework Cocoa -framework ImageIO -framework AudioToolbox \
	      -Wl,-rpath,$(CURDIR)
	@echo "running Pong (ESC to quit)..."
	./tigr_cocoa --cart tigr_pong.c

# --- The Juggler: Eric Graham's 1987 raytracer + scene, realtime (Cocoa only) ---
# The cart is four translation units that the host inlines into one JIT input;
# see examples/c/tigr/tigr_host.h and examples/c/juggler/README.md.
JUGGLER_PARTS := --include examples/c/juggler/graham_rt1.c \
                 --include examples/c/juggler/bvh.c \
                 --include examples/c/juggler/scene.c \
                 --include examples/c/juggler/juggler_core.c

# Depends on $(LIB_TARGET): the host links -lcfabric, so a rebuilt library has
# to relink this binary or it keeps running stale code (an rpath baked in by an
# older build is what made `make test` fail on a moved checkout).
tigr_cocoa: $(LIB_TARGET) examples/c/tigr/tigr_cocoa.m examples/c/tigr/tigr_host.h
	$(CC) -O2 -fobjc-arc -Iinclude -Iexamples/c/tigr \
	      -DTIGR_DIR='"$(TIGR_DIR)"' -o tigr_cocoa examples/c/tigr/tigr_cocoa.m \
	      -L$(CURDIR) -lcfabric -framework Cocoa -framework ImageIO -framework AudioToolbox \
	      -Wl,-rpath,$(CURDIR)

demo-juggler: tigr_cocoa
	@echo "running the Juggler (ESC to quit)..."
	./tigr_cocoa $(JUGGLER_PARTS) --cart examples/c/juggler/juggler_cart.c

demo-gameboy-web: all
	@mkdir -p build
	./cfabric --wasm -o build/gb_core.wasm examples/c/gameboy/gb_core.c
	@echo ""
	@echo "Game Boy WebAssembly demo ready (build/gb_core.wasm)."
	@echo "Serve the repo root, then open the page:"
	@echo "  make demo-gameboy-web-serve          # or: python3 examples/c/gameboy/web/serve.py"
	@echo "  open http://localhost:8000/examples/c/gameboy/web/"

# Builds the module, then serves the repo root so the page can fetch
# build/gb_core.wasm and the vendored ROMs. Ctrl-C to stop.
# Override the port with:      make demo-gameboy-web-serve PORT=8080
# Expose to phone/LAN with:    make demo-gameboy-web-serve BIND=0.0.0.0
PORT ?= 8000
BIND ?= 127.0.0.1
demo-gameboy-web-serve: demo-gameboy-web
	@echo ""
	@python3 examples/c/gameboy/web/serve.py --port $(PORT) --bind $(BIND) --root .

demo-gameboy-wasm: all
	@echo "building the Game Boy core to WebAssembly and running Libbet for 600 frames..."
	@mkdir -p build
	./cfabric --wasm -o build/gb_core.wasm examples/c/gameboy/gb_core.c
	node examples/c/gameboy/gb_wasm.js build/gb_core.wasm examples/c/gameboy/roms/libbet.gb 600

demo-gameboy: tigr_cocoa
	@echo "running the Game Boy -- Libbet (arrows/X/Z/Return/Shift, ESC to quit, sound on)..."
	./tigr_cocoa --include examples/c/gameboy/gb_core.c --cart examples/c/gameboy/gb_cart.c

# The generated code, drawn: the Game Boy core's netlist tiled by node kind,
# aggregated by RTL role, and attributed to the biggest IP cores. Regenerate
# after codegen changes; the figure is derived, never hand-edited.
fpga-mosaic: all
	@python3 tools/netlist_svg.py examples/c/gameboy/gb_core.c -o docs/img/gb_netlist.svg

# The wiring, not just the composition: every node and every edge of the core,
# as a poster plus a self-contained pan/zoom viewer, plus one labelled core.
netlist-graph: all
	@python3 tools/netlist_graph.py examples/c/gameboy/gb_core.c \
		--poster docs/img/gb_netlist_graph.svg \
		--viewer docs/netlist/gb_netlist.html \
		--core gb_render_line --core-svg docs/img/gb_netlist_core.svg

# The same render, quantised to 15 levels per channel with a 2x2 ordered dither,
# i.e. roughly what a 4-bit-per-channel HAM-6 display could show.
demo-juggler-ham: tigr_cocoa
	@echo "running the Juggler, HAM-6 style (ESC to quit)..."
	./tigr_cocoa --define JUGGLER_HAM=1 $(JUGGLER_PARTS) --cart examples/c/juggler/juggler_cart.c

clean:
	rm -rf build build_x64 $(TARGET) $(LIB_TARGET) cfabric-x64 libcfabric-x64.dylib \
	       tigr_sdl tigr_cocoa doom_mac \
	       tigr_demo.ppm juggler.ppm prog.wasm doom_frame.ppm cf_hosted_surface.tmp

# Rebuild everything with warnings as errors.  The default build uses -Wall
# -Wextra but does not fail on them, so this is the gate that makes a new
# warning visible.
check:
	$(MAKE) clean
	$(MAKE) CFLAGS="$(CFLAGS) -Werror" all

# Sanitizer build (opt-in: `make asan`, then `make test`).
#   make asan                       # AddressSanitizer + UBSan
#   make asan SAN=undefined         # UBSan alone
# Note the JIT slab is mmap'd and mprotect'd by design, so ASan reports about
# that region are expected; see docs/architecture.md.
SAN ?= address,undefined
asan:
	$(MAKE) clean
	$(MAKE) CFLAGS="$(CFLAGS) -fsanitize=$(SAN) -fno-omit-frame-pointer -g" \
	           LDFLAGS="$(LDFLAGS) -fsanitize=$(SAN)" \
	           LIB_LDFLAGS="$(LIB_LDFLAGS) -fsanitize=$(SAN)" all

# Profile-guided build of the compiler itself (compile speed is a headline
# metric, and clang's PGO is worth several percent on the synthetic pipeline).
# Requires clang and llvm-profdata (Xcode ships both; `xcrun llvm-profdata`).
#   make pgo            # instrument -> run the corpus -> rebuild guided
#   make pgo-bench      # also print the pipeline-time geomean vs the plain build
PGO_PROFRAW ?= pgodata/cfabric.profraw
PGO_PROFILE ?= pgodata/cfabric.profdata
PGO_CFLAGS  := -O3 -flto=thin -Wno-profile-instr-unprofiled -fprofile-use=$(PGO_PROFILE)

pgo:
	$(MAKE) clean
	$(MAKE) CFLAGS="$(CFLAGS) -O3 -flto=thin -fprofile-instr-generate=$(PGO_PROFRAW)" all
	@mkdir -p $(dir $(PGO_PROFILE))
	@rm -f $(PGO_PROFRAW) $(PGO_PROFILE)
	@LLVM_PROFILE_FILE=$(PGO_PROFRAW) python3 tools/pgo_run.py
	@xcrun llvm-profdata merge -output=$(PGO_PROFILE) $(PGO_PROFRAW)
	$(MAKE) clean
	$(MAKE) CFLAGS="$(CFLAGS) $(PGO_CFLAGS)" all
	@rm -f $(PGO_PROFRAW) $(PGO_PROFILE)

pgo-bench: pgo
	python3 bench/compile_stages.py 2>/dev/null || true

# Reproduce the binary-size claim in README.md (302 KB Linux ELF / 391 KB
# macOS Mach-O, stripped -Os).  Rebuilds with -Os first, because the default
# build is -O2.
size:
	$(MAKE) clean
	$(MAKE) CFLAGS="$(subst -O2,-Os,$(CFLAGS))" all
	@cp $(TARGET) /tmp/cfabric-size && strip /tmp/cfabric-size && \
	  printf 'stripped -Os: %s bytes (%s KB)\n' \
	  "$$(wc -c < /tmp/cfabric-size | tr -d ' ')" \
	  "$$(( $$(wc -c < /tmp/cfabric-size) / 1024 ))"; \
	  rm -f /tmp/cfabric-size

PREFIX  ?= /usr/local
DESTDIR ?=
INSTALL ?= install

# Install the CLI, the public header, the library and a pkg-config file.
#   sudo make install                 # /usr/local
#   make install PREFIX=$HOME/.local  # per-user
install: all
	$(INSTALL) -d $(DESTDIR)$(PREFIX)/bin
	$(INSTALL) -d $(DESTDIR)$(PREFIX)/include
	$(INSTALL) -d $(DESTDIR)$(PREFIX)/lib/pkgconfig
	$(INSTALL) -m 755 $(TARGET) $(DESTDIR)$(PREFIX)/bin/$(TARGET)
	$(INSTALL) -m 644 include/cfabric.h $(DESTDIR)$(PREFIX)/include/cfabric.h
	$(INSTALL) -m 644 include/cfabric-ts.h $(DESTDIR)$(PREFIX)/include/cfabric-ts.h
	$(INSTALL) -m 644 include/cfabric-native.d.ts $(DESTDIR)$(PREFIX)/include/cfabric-native.d.ts
	$(INSTALL) -m 644 $(LIB_TARGET) $(DESTDIR)$(PREFIX)/lib/$(LIB_TARGET)
ifneq ($(TS_RUNTIME),)
endif
	@printf 'prefix=%s\nexec_prefix=$${prefix}\nlibdir=$${exec_prefix}/lib\nincludedir=$${prefix}/include\n\nName: cfabric\nDescription: CFabric C99 compiler and embeddable micro-JIT\nVersion: %s\nLibs: -L$${libdir} -lcfabric\nCflags: -I$${includedir}\n' \
	  '$(PREFIX)' '$(CFABRIC_VERSION)' > $(DESTDIR)$(PREFIX)/lib/pkgconfig/cfabric.pc

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(TARGET) \
	      $(DESTDIR)$(PREFIX)/include/cfabric.h \
	      $(DESTDIR)$(PREFIX)/include/cfabric-ts.h \
	      $(DESTDIR)$(PREFIX)/include/cfabric-native.d.ts \
	      $(DESTDIR)$(PREFIX)/lib/$(LIB_TARGET) \
	      $(DESTDIR)$(PREFIX)/lib/pkgconfig/cfabric.pc
