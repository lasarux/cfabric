#!/usr/bin/env python3
"""Render the PDP-11 Mandelbrot demo as a terminal-style screenshot.

The PDP-11 target has no framebuffer: the demo draws on a VT52-class terminal,
so the "screenshot" is the program's real output rendered in the same dark
panel style as docs/img/mandel_{z80,6502,68k}.png.

    python3 tools/pdp11_screenshot.py            # writes docs/img/mandel_pdp11.png

Compiles examples/mandelbrot_pdp11.c with ./cfabric, runs the raw image in
tests/pdp11_run.c, and renders exactly what the program printed.
"""
import os
import subprocess
import sys
import tempfile

from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "docs", "img", "mandel_pdp11.png")

BG = (20, 20, 20)
PANEL = (9, 9, 9)
GREEN = (70, 198, 70)
LABEL = (186, 186, 186)

FONT_CANDIDATES = [
    ("/System/Library/Fonts/Menlo.ttc", 0),
    ("/System/Library/Fonts/SFNSMono.ttf", 0),
    ("/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf", 0),
]


def load_font(size):
    for path, index in FONT_CANDIDATES:
        if os.path.exists(path):
            return ImageFont.truetype(path, size, index=index)
    return ImageFont.load_default()


def render_text():
    with tempfile.TemporaryDirectory() as td:
        img = os.path.join(td, "mandel.bin")
        runner = os.path.join(td, "pdp11_run")
        subprocess.check_call(["make", "-C", ROOT, "-s", "cfabric"])
        subprocess.check_call([os.path.join(ROOT, "cfabric"), "--arch=pdp11",
                               "-o", img, os.path.join(ROOT, "examples", "mandelbrot_pdp11.c")])
        subprocess.check_call(["cc", "-O2", "-std=c99",
                               os.path.join(ROOT, "tests", "pdp11_run.c"), "-o", runner])
        r = subprocess.run([runner, img], capture_output=True, text=True, check=True)
        return r.stdout.replace("\r\n", "\n").rstrip("\n")


def main():
    text = render_text()
    lines = text.split("\n")
    cols = max(len(l) for l in lines)

    size = 13
    font = load_font(size)
    label_font = load_font(14)
    adv = font.getlength("M")
    line_h = size + 4

    margin, label_h = 10, 22
    panel_w = int(cols * adv) + 2 * margin
    panel_h = len(lines) * line_h + 2 * margin
    img_w = panel_w + 2 * margin
    img_h = label_h + panel_h + 2 * margin

    im = Image.new("RGB", (img_w, img_h), BG)
    d = ImageDraw.Draw(im)
    d.text((margin, 5), "PDP-11/70 ASCII (78x23 Menlo) - 16-bit fixed point, SIMH",
           font=label_font, fill=LABEL)
    d.rectangle([margin, label_h, margin + panel_w - 1, label_h + panel_h - 1], fill=PANEL)

    y = label_h + margin
    for line in lines:
        d.text((margin * 2, y), line, font=font, fill=GREEN)
        y += line_h

    im.save(OUT)
    print(f"wrote {OUT} ({img_w}x{img_h})")


if __name__ == "__main__":
    sys.exit(main())
