#!/usr/bin/env python3
"""Run generated PDP-11 images on a real simulator (SIMH).

The in-tree interpreter in tests/pdp11_run.c and the encoder were written
together, so they can share a misunderstanding of the ISA.  This suite closes
that gap: the same C programs are compiled to DEC absolute-loader images
(`-o prog.lda`) and executed by SIMH's `pdp11`, an independent PDP-11
implementation.

SIMH is not a build dependency.  Skips (77) when `pdp11` is not installed;
set SIMH_PDP11 to point at a build outside PATH, e.g.

    git clone https://github.com/simh/simh && make -C simh pdp11
    SIMH_PDP11=simh/BIN/pdp11 make test-pdp11-simh
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CFABRIC = os.path.join(ROOT, "cfabric")
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_pdp11_emu import TESTS  # shared 35-program integer corpus

R0_RE = re.compile(r"^R0:\s*([0-7]+)\s*$", re.M)


def find_simh():
    env = os.environ.get("SIMH_PDP11")
    if env and os.path.exists(env):
        return env
    return shutil.which("pdp11")


def run_simh(simh, image, timeout=120):
    cmds = "\n".join([
        "set noverify",
        "set cpu 11/70",
        "load " + image,
        "run",
        "examine r0",
        "quit",
        "",
    ])
    r = subprocess.run([simh, "-Q"], input=cmds, capture_output=True, text=True,
                       timeout=timeout)
    status = None
    m = R0_RE.search(r.stdout)
    if m:
        status = int(m.group(1), 8)

    # SIMH separates the program's console output from its stop message with
    # one blank line; drop that separator but keep the program's own newlines.
    text = r.stdout
    stop = text.find("HALT instruction")
    if stop >= 0:
        text = text[:stop]
    if text.endswith("\r\n"):
        text = text[:-2]
    elif text.endswith("\n"):
        text = text[:-1]
    return status, text.replace("\r\n", "\n")


def main():
    simh = find_simh()
    if not simh:
        print("[SKIP] pdp11 (SIMH) not found; set SIMH_PDP11 to a built binary",
              file=sys.stderr)
        return 77

    with tempfile.TemporaryDirectory() as td:
        failures = []
        for name, src, exp_exit, exp_out in TESTS:
            c_path = os.path.join(td, name + ".c")
            with open(c_path, "w") as f:
                f.write(src)
            lda = os.path.join(td, name + ".lda")
            r = subprocess.run([CFABRIC, "--arch=pdp11", "-o", lda, c_path],
                               capture_output=True, text=True)
            if r.returncode != 0:
                print(f"FAIL {name}: compile failed\n{r.stderr}", file=sys.stderr)
                failures.append(name)
                continue
            try:
                status, out = run_simh(simh, os.path.abspath(lda))
            except subprocess.TimeoutExpired:
                print(f"FAIL {name}: simulator timed out", file=sys.stderr)
                failures.append(name)
                continue
            got_out = out.replace("\r\n", "\n")
            if status is None:
                print(f"FAIL {name}: no R0 in simulator output", file=sys.stderr)
                failures.append(name)
            elif status != exp_exit or got_out != exp_out:
                print(f"FAIL {name}: exit={status} (want {exp_exit}) "
                      f"output={got_out!r} (want {exp_out!r})", file=sys.stderr)
                failures.append(name)
            else:
                print(f"test_pdp11_simh [{name}]: PASS")

    if failures:
        print(f"test_pdp11_simh: {len(failures)} failure(s): {', '.join(failures)}")
        return 1
    print(f"test_pdp11_simh: {len(TESTS)}/{len(TESTS)} tests passed under SIMH")
    return 0


if __name__ == "__main__":
    sys.exit(main())
