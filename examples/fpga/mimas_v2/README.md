# Numato Mimas V2 (`XC6SLX9-2CSG324`) Examples

Two ready-to-synthesize CFabric `--verilog` examples for the **Numato Mimas V2** (Spartan-6 `XC6SLX9-2CSG324`) using **Silinx**.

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
