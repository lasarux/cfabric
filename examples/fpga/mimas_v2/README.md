# Numato Mimas V2 (`XC6SLX9-2CSG324`) Examples

Two ready-to-synthesize CFabric `--verilog` examples for the **Numato Mimas V2** (Spartan-6 `XC6SLX9-2CSG324`) using **Silinx**.

## Build, simulate, synthesize

```sh
make            # generate the Verilog kernels into build/
make lint       # Verilator lint of both top wrappers
make sim-vga    # Verilator VGA scanline simulation (tests/test_fpga_hls.py)
make synth      # Yosys synth_xilinx -family xc6s, with a cell report
```

`make synth` is the maximum the open-source flow can do here: Yosys can
synthesize and map the design for the Spartan-6, but it cannot write a
Spartan-6 bitstream.

## Programming the board

`make synth` is the maximum the flow installed here can do: Yosys can
synthesize and map the design for the Spartan-6, but writing the bitstream is
Silinx's or ISE's job.

The bitstream comes from one of:

- **Silinx's open Spartan-6 toolchain** (`make bitstream`, after
  `make silinx-install`). Silinx's repository supports the Mimas V2
  (XC6SLX9-2 in CSG324) and produces an ISE-identical bitstream, but the
  published `silinx-fpga` 0.6.2 CLI still builds Spartan-3E parts only and has
  no XC6SLX9 device data, so this target needs a newer Silinx.
- **Xilinx ISE 14.7** (or Vivado with Spartan-6 support): synthesize
  `vga_bars.v` and `top_mimas_vga.v` with `mimas_v2.ucf`, top module
  `top_mimas_vga`, and enable *Create Binary Configuration File* for the
  `.bin` that Numato's configuration tool loads.

Programming:

1. **JTAG** (macOS, Linux, Windows) with `openFPGALoader`, e.g.
   `openFPGALoader -c ft2232 design.bit`, or `xc3sprog -c ftdi design.bit` on
   Linux. The board's JTAG is the FT2232H. Writing the SPI flash instead of
   the FPGA's SRAM needs openFPGALoader's `spiOverJtag` bitstream for the
   XC6SLX9 CSG324 package and the `-f` option.
2. **Numato configuration tool** (Windows only): put the board's slider in
   programming mode, load the `.bin`, and program the SPI flash over USB.

Once a bitstream exists:

```sh
make prog BITSTREAM=build/top_mimas_vga.bit
```

`PROGRAMMER` and `PROGRAMMER_ARGS` are overridable. Neither ISE nor a JTAG
programmer is assumed to be installed.


## 1. VGA 640×480 @ 60 Hz Vertical Color Bars (`vga_bars.rs`)

Generates Verilog-2001 from a MicroRust `#[hw]` kernel (`vga_bars(x: u16, y: u16) -> u8` RGB332):

```sh
./cfabric --verilog -o examples/fpga/mimas_v2/vga_bars.v examples/fpga/mimas_v2/vga_bars.rs
```

Load `vga_bars.v`, `top_mimas_vga.v`, and `mimas_v2.ucf` into Silinx with top module `top_mimas_vga`. Connect a VGA monitor to see 8 vertical color bars (White, Yellow, Cyan, Green, Magenta, Red, Blue, Black). `SW[0]` (`M16`) is active-low reset.

## 2. DIP-Switch + LED 8-bit GCD (`gcd_mimas.zig`)

Generates Verilog-2001 from a MicroZig `// @hls kernel` (`gcd8(a: u8, b: u8) -> u8`):

```sh
./cfabric --verilog -o examples/fpga/mimas_v2/gcd8.v examples/fpga/mimas_v2/gcd_mimas.zig
```

Load `gcd8.v`, `top_mimas_v2.v`, and `mimas_v2.ucf` into Silinx with top module `top_mimas_v2`. Set two 4-bit inputs on `DIP[3:0]` and `DIP[7:4]`; `LED[7]` shows `done` and `LED[6:0]` displays `gcd(a, b)`.
