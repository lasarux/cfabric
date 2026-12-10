# CFabric Milestone 6: Real FPGA Synthesis Validation

## Overview
CFabric's compiler remains 100% dependency-free: FPGA synthesis, place-and-route, and simulation tools are invoked optionally by [test_fpga_synth.py](file:///Users/lasarux/ai/projects/compilers/cfabric/tests/test_fpga_synth.py) and [test_fpga_hls.py](file:///Users/lasarux/ai/projects/compilers/cfabric/tests/test_fpga_hls.py).

## Simulation vs. Synthesis vs. Hardware Testing
- **Simulation (Verilator)**: `test_fpga_hls.py` compiles generated Verilog-2001 RTL with Verilator and checks cycle-accurate numerical outputs against C reference values.
- **Synthesis (Yosys `synth_ice40`)**: `test_fpga_synth.py` maps generated RTL to Lattice iCE40UP5K primitives (`SB_LUT4`, `SB_DFF*`, `SB_RAM*`, `SB_MAC16`).
- **Place & Route (`nextpnr-ice40`)**: `test_fpga_synth.py` runs `nextpnr-ice40 --up5k --package sg48` to collect logic/DSP/RAM utilization.
- **Actual Hardware Testing**: No physical FPGA board was programmed or tested in this milestone; all results are from simulation, synthesis, and PnR tooling.

## Results (`benchmarks/fpga_synth_report.json`)
| Kernel | Verilator Lint | Yosys `synth_ice40` | `nextpnr-ice40 --up5k` | iCE40UP5K LUTs (`ICESTORM_LC`) | Fmax | DSP | RAM | Notes |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :--- |
| `dsp_fir` | Pass | Pass | Pass | 8 / 5280 | 225.38 MHz | 0 / 8 | 0 / 30 | Exact 32-bit `result` port fits `sg48` IO |
| `bitwise_popcount` | Pass | Pass | Pass | 123 / 5280 | 53.88 MHz | 0 / 8 | 0 / 30 | Exact 32-bit `result` port fits `sg48` IO |
| `control_gcd` | Pass | Pass | Pass | 672 / 5280 | 26.17 MHz | 0 / 8 | 0 / 30 | Multi-cycle `ST_DIV` FSM (down from 5808 LUTs) |
| `matrix_dot_2x2` | Pass | Pass | Pass | 8 / 5280 | 230.84 MHz | 0 / 8 | 0 / 30 | Exact 32-bit `result` port fits `sg48` IO |

## Tool Availability
- **Installed**: `verilator`, `yosys`, `nextpnr-ice40`
- **Not Installed**: `symbiyosys` (`sby` not available in Homebrew on this host)
