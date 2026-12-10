#!/usr/bin/env python3
"""Report stack accesses that fall outside a function's own frame.

    python3 tools/frame_check.py [--cc ./cfabric] PROG.c [PROG.c ...]

A function's prologue allocates a frame (`stp x29, x30, [sp, #-N]!` and
optionally `sub sp, sp, #N`). Check direct SP accesses and constant SP-relative
addresses derived within a basic block. An access outside that frame can
corrupt another frame. Under the JIT that can corrupt CFabric's own stack:
the emitted program prints a correct answer and the driver then aborts on a
stack-canary mismatch, which looks nothing like a codegen bug.

This check found exactly that: `k()` in a fuzzed program had a 368-byte frame
and accessed `[sp, #0x170]` eleven times, because the frame size was computed
as an independent sum while the spill and local bases each rounded up to 16.

Note the offsets are HEX (`#-0x170`). An earlier version of this scan matched
decimal only and reported zero violations on the program that was crashing.

Exit status: 0 when every function is clean, 1 when a violation is found,
2 when a program could not be compiled.
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

NUM_NC = r"(?:0x[0-9a-f]+|\d+)"
NUM = "(" + NUM_NC + ")"
SHIFT = r"(?:,\s*lsl\s*#(" + NUM_NC + r"))?"
PROLOGUE = re.compile(r"stp\s+x29, x30, \[sp, #-" + NUM + r"\]!")
SUB_SP = re.compile(r"sub\s+sp, sp, #" + NUM + SHIFT)
ADD_SUB_IMM = re.compile(r"(add|sub)\s+(x\d+), (sp|x\d+), #" + NUM + SHIFT)
MOV_REG = re.compile(r"mov\s+(x\d+), (sp|x\d+)\b")
REG_REF = re.compile(r"\[(sp|x\d+)(?:, #(-?" + NUM_NC + r"))?\]")
WRITEBACK = re.compile(r"\[(x\d+)\b[^\]]*\](?:!|, #)")
GPR = re.compile(r"[xw](\d+)\b")
BRANCH = re.compile(r"(?:b(?:\.[a-z]+)?|bl|blr|br|cbz|cbnz|tbz|tbnz|ret)\b")
BRANCH_TARGET = re.compile(r"(?:\s|,)(0x[0-9a-f]+)(?:\s*;.*)?$")


def to_int(text, shift=None):
    val = int(text, 16) if text.lstrip("-").startswith("0x") else int(text)
    if shift is not None:
        val <<= int(shift, 16) if shift.lower().startswith("0x") else int(shift)
    return val


def disassemble(obj):
    if not subprocess.run(["which", "otool"], capture_output=True).returncode == 0:
        return ""
    return subprocess.run(["otool", "-tv", obj], capture_output=True, text=True).stdout


def scan_object(obj):
    """Return [(function_addr, offset, frame, instruction)] for every violation."""
    rows = []
    for line in disassemble(obj).splitlines():
        if not re.match(r"^[0-9a-f]{8,16}\t", line):
            continue
        addr, rest = line.split("\t", 1)
        rows.append((int(addr, 16), rest.strip()))

    starts = [i for i, (_, ins) in enumerate(rows) if PROLOGUE.match(ins)]
    targets = set()
    for _, ins in rows:
        if BRANCH.match(ins) and (target := BRANCH_TARGET.search(ins)):
            targets.add(to_int(target.group(1)))
    bad = []
    for idx, start in enumerate(starts):
        end = starts[idx + 1] if idx + 1 < len(starts) else len(rows)
        frame = to_int(PROLOGUE.match(rows[start][1]).group(1))
        from_sp = {}
        for addr, ins in rows[start + 1:end]:
            if addr in targets:
                from_sp.clear()
            if BRANCH.match(ins):
                from_sp.clear()
                continue
            m = SUB_SP.match(ins)
            if m:
                frame += to_int(m.group(1), m.group(2))
                from_sp.clear()
                continue
            m = ADD_SUB_IMM.fullmatch(ins)
            if m:
                op, dst, src, imm, shift = m.groups()
                base = 0 if src == "sp" else from_sp.get(src)
                if base is None:
                    from_sp.pop(dst, None)
                else:
                    delta = to_int(imm, shift)
                    from_sp[dst] = base + (delta if op == "add" else -delta)
                continue
            m = MOV_REG.fullmatch(ins)
            if m:
                dst, src = m.group(1), m.group(2)
                if src == "sp":
                    from_sp[dst] = 0
                elif src in from_sp:
                    from_sp[dst] = from_sp[src]
                else:
                    from_sp.pop(dst, None)
                continue
            for m in REG_REF.finditer(ins):
                base = 0 if m.group(1) == "sp" else from_sp.get(m.group(1))
                if base is None:
                    continue
                off = base + (to_int(m.group(2)) if m.group(2) else 0)
                if off < 0 or off >= frame:
                    bad.append((rows[start][0], off, frame, ins))
            for reg in WRITEBACK.findall(ins):
                from_sp.pop(reg, None)
            # Inspect addresses before invalidating destinations: a load can
            # use and overwrite the same register. A W write also kills its X alias.
            parts = ins.split(maxsplit=1)
            if len(parts) != 2:
                continue
            mnemonic, operands = parts
            if mnemonic in {"cmp", "cmn", "tst", "ccmp", "ccmn"}:
                continue
            if mnemonic.startswith("st") and not mnemonic.startswith(("stxr", "stlxr", "stxp", "stlxp")):
                continue
            outputs = 2 if mnemonic.startswith(("ldp", "ldnp", "ldxp", "ldaxp")) else 1
            for operand in operands.split(",", outputs)[:outputs]:
                if dest := GPR.fullmatch(operand.strip()):
                    from_sp.pop("x" + dest.group(1), None)
    return bad


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("programs", nargs="+")
    ap.add_argument("--cc", default=os.path.join(ROOT, "cfabric"))
    ap.add_argument("--quiet", action="store_true", help="only print violations")
    args = ap.parse_args()

    if not os.path.exists(args.cc):
        print(f"error: {args.cc} not built", file=sys.stderr)
        return 2

    violations = 0
    failed_compile = 0
    with tempfile.TemporaryDirectory() as td:
        for path in args.programs:
            obj = os.path.join(td, "a.o")
            cc = subprocess.run([args.cc, "-c", "-o", obj, path],
                                capture_output=True, text=True, cwd=ROOT)
            if cc.returncode != 0:
                failed_compile += 1
                print(f"  [SKIP] {os.path.basename(path)}: did not compile", file=sys.stderr)
                continue
            bad = scan_object(obj)
            if bad:
                violations += len(bad)
                print(f"  [FAIL] {os.path.basename(path)}: {len(bad)} access(es) outside the frame")
                for func, off, frame, ins in bad[:5]:
                    print(f"         func@0x{func:x} offset={off} frame={frame}  {ins}")
            elif not args.quiet:
                print(f"  [ OK ] {os.path.basename(path)}")

    print(f"{len(args.programs) - failed_compile} program(s) scanned, "
          f"{violations} out-of-frame access(es)")
    if violations:
        return 1
    return 2 if failed_compile else 0


if __name__ == "__main__":
    sys.exit(main())
