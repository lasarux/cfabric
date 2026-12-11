#!/usr/bin/env python3
"""Differential test for the ONE-BIT fantasy console example."""

import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CFABRIC = ROOT / "cfabric"
EXAMPLE = ROOT / "examples/c/onebit"
CART = EXAMPLE / "carts/pattern.h"

GOLDEN = (
    "frame 0 hash ae044eaf cycles 6222240\n"
    "frame 1 hash 983b72f2 cycles 12444496\n"
    "frame 2 hash f117b44c cycles 18666728\n"
)


def run(args, **kwargs):
    result = subprocess.run(args, capture_output=True, text=True, timeout=120, **kwargs)
    if result.returncode:
        raise AssertionError(f"{args} exited {result.returncode}:\n{result.stderr}")
    return result


def build():
    run([sys.executable, str(EXAMPLE / "asm.py"), str(EXAMPLE / "carts/pattern.asm"),
         "-o", str(CART), "-n", "pattern_cart"], cwd=EXAMPLE)
    binaries = {}
    for name, command in {
        "cfabric": [str(CFABRIC), "-o", "onebit", "main.c", "cpu.c", "video.c", "--jobs", "8"],
        "clang": ["cc", "-std=c99", "-O2", "-o", "onebit-cc", "main.c", "cpu.c", "video.c"],
    }.items():
        run(command, cwd=EXAMPLE)
        binaries[name] = EXAMPLE / ("onebit" if name == "cfabric" else "onebit-cc")
    return binaries


def main():
    binaries = build()
    outputs = {}
    for name, binary in binaries.items():
        outputs[name] = run([str(binary), "--headless", "--frames", "3", "--steps", "200000"],
                            cwd=EXAMPLE).stdout
    assert outputs["cfabric"] == outputs["clang"], (outputs["cfabric"], outputs["clang"])
    assert outputs["cfabric"] == GOLDEN, outputs["cfabric"]
    hashes = [line.split()[3] for line in outputs["cfabric"].splitlines()]
    assert len(set(hashes)) == len(hashes), "the demo should animate"
    print("PASS: ONE-BIT CPU, cartridge and framebuffer match reference C")


if __name__ == "__main__":
    main()
