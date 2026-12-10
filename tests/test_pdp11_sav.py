#!/usr/bin/env python3
"""RT-11 memory-image (`.sav`) tests.

`-o *.sav` selects the RT-11 runtime: the startup stub leaves SP alone, exits
with EMT 350 (.EXIT), and putchar/getchar become EMT 341/.TTYOUT and EMT
340/.TTYIN. The image is wrapped in the documented RT-11 memory-image file:
a load-address word, a length in 512-byte blocks, then the image.

tests/pdp11_run.c knows both the container and those EMT codes, so the same
35 programs are compiled as `.sav` and checked for identical behaviour.

The container has not been exercised under a real RT-11 monitor, because no
redistributable RT-11 image is available to test with; the EMT codes come from
the RT-11 System Reference Manual (TTYIN=340, TTYOUT=341, EXIT=350).
"""
import os
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CFABRIC = os.path.join(ROOT, "cfabric")
RUNNER_SRC = os.path.join(ROOT, "tests", "pdp11_run.c")
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_pdp11_emu import TESTS

LOAD_ADDR = 0x1000


def main():
    with tempfile.TemporaryDirectory() as td:
        runner = os.path.join(td, "pdp11_run")
        r = subprocess.run(["cc", "-O2", "-std=c99", RUNNER_SRC, "-o", runner],
                           capture_output=True, text=True)
        if r.returncode != 0:
            print(r.stderr, file=sys.stderr)
            return 1

        failures = []
        for name, src, exp_exit, exp_out in TESTS:
            c_path = os.path.join(td, name + ".c")
            with open(c_path, "w") as f:
                f.write(src)
            sav = os.path.join(td, name + ".sav")
            r = subprocess.run([CFABRIC, "--arch=pdp11", "-o", sav, c_path],
                               capture_output=True, text=True)
            if r.returncode != 0:
                print(f"FAIL {name}: compile failed\n{r.stderr}", file=sys.stderr)
                failures.append(name)
                continue

            data = open(sav, "rb").read()
            load, blocks = struct.unpack_from("<HH", data, 0)
            if load != LOAD_ADDR:
                print(f"FAIL {name}: load address {load:#06x}, want {LOAD_ADDR:#06x}",
                      file=sys.stderr)
                failures.append(name)
                continue
            if len(data) != blocks * 512:
                print(f"FAIL {name}: file is {len(data)} bytes for {blocks} blocks",
                      file=sys.stderr)
                failures.append(name)
                continue
            # The image must end with the .EXIT EMT in the stub's 5-word slot.
            stub = struct.unpack_from("<5H", data, 4)
            if stub[4] != 0x88E8:            # 0104000 | 0350
                print(f"FAIL {name}: stub does not end with EMT 350: {stub!r}",
                      file=sys.stderr)
                failures.append(name)
                continue

            run = subprocess.run([runner, sav], capture_output=True, text=True,
                                 timeout=120)
            got_out = run.stdout.replace("\r\n", "\n")
            if run.returncode != exp_exit or got_out != exp_out:
                print(f"FAIL {name}: exit={run.returncode} (want {exp_exit}) "
                      f"output={got_out!r} (want {exp_out!r})", file=sys.stderr)
                failures.append(name)
            else:
                print(f"test_pdp11_sav [{name}]: PASS")

    if failures:
        print(f"test_pdp11_sav: {len(failures)} failure(s): {', '.join(failures)}")
        return 1
    print(f"test_pdp11_sav: {len(TESTS)}/{len(TESTS)} RT-11 images passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
