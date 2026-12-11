# Numato Mimas V2 (Spartan-6 XC6SLX9-2CSG324) examples.
#
# The open-source flow can generate, lint, simulate and synthesize the design.
# A Spartan-6 *bitstream* still needs Xilinx ISE 14.7 (yosys cannot write one),
# and the board is programmed either with Numato's configuration tool or over
# JTAG (xc3sprog / iMPACT).  Those two steps are exposed as variables so they
# can be pointed at whatever is installed.

CFABRIC  ?= ../../../cfabric
VERILATOR ?= verilator
YOSYS    ?= yosys
BUILD    ?= build

# Silinx's open Spartan-6 toolchain.  The repository supports the Mimas V2,
# but the published silinx-fpga 0.6.2 CLI still builds Spartan-3E parts only
# and has no XC6SLX9 device data, so this needs a Silinx with Mimas V2 support.
SILINX_FPGA  ?= ./node_modules/.bin/silinx-fpga
SILINX_PART  ?= xc6slx9-2csg324

# A Xilinx .bit (JTAG) or .bin (Numato configuration tool) produced by Silinx
# or ISE.
BITSTREAM ?= $(BUILD)/top_mimas_vga.bit
# The board's JTAG is the FT2232H.  openFPGALoader runs on macOS, Linux and
# Windows; xc3sprog is a Linux/Windows alternative; the Numato GUI tool is
# Windows-only.
PROGRAMMER ?= openFPGALoader
PROGRAMMER_ARGS ?= -c ft2232

VGA_V := $(BUILD)/vga_bars.v
GCD_V := $(BUILD)/gcd8.v

all: $(VGA_V) $(GCD_V)

$(BUILD):
	mkdir -p $@

$(VGA_V): vga_bars.rs | $(BUILD)
	$(CFABRIC) --verilog -o $@ $<

$(GCD_V): gcd_mimas.zig | $(BUILD)
	$(CFABRIC) --verilog -o $@ $<

lint: all
	$(VERILATOR) --lint-only --Wno-WIDTH --top-module top_mimas_vga $(VGA_V) top_mimas_vga.v
	$(VERILATOR) --lint-only --Wno-WIDTH --top-module top_mimas_v2 $(GCD_V) top_mimas_v2.v

sim-vga: $(VGA_V)
	python3 ../../../tests/test_fpga_hls.py

synth: $(VGA_V)
	$(YOSYS) -p "read_verilog $(VGA_V) top_mimas_vga.v; synth_xilinx -family xc6s -top top_mimas_vga; stat"

silinx-install:
	npm install --no-save --no-package-lock silinx-fpga

bitstream: $(VGA_V)
	@test -x "$(SILINX_FPGA)" || { \
		echo "Silinx is not installed. Run 'make silinx-install' or set SILINX_FPGA."; \
		exit 1; }
	$(SILINX_FPGA) build $(VGA_V) top_mimas_vga.v --part $(SILINX_PART) \
		--ucf mimas_v2.ucf --top top_mimas_vga -o $(BITSTREAM)

prog:
	@test -f "$(BITSTREAM)" || { \
		echo "Missing $(BITSTREAM). Run 'make bitstream' first."; \
		exit 1; }
	$(PROGRAMMER) $(PROGRAMMER_ARGS) $(BITSTREAM)

clean:
	rm -rf $(BUILD)

.PHONY: all lint sim-vga synth silinx-install bitstream prog clean
