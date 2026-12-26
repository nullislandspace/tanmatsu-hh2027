#!/usr/bin/env python3
"""Generate metadata/icon16.png, icon32.png and icon64.png from the
starfish board outline and LED positions in main/hh2027/badge_layout.h
(HH_BOARD_* bounds, hh_outline, hh_xy). The outline is filled dark
panel colour, stroked light, with amber dots at every distinct LED
centre (RGB LEDs share one centre). Rendered supersampled and
downscaled, so the small sizes stay clean.

  python3 tools/gen_icons.py
"""
import os
import re

from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
HEADER = os.path.join(HERE, "..", "main", "hh2027", "badge_layout.h")
OUT_DIR = os.path.join(HERE, "..", "metadata")

PANEL = (17, 20, 25, 255)      # COL_PANEL in badge_view.c
INK = (196, 206, 216, 255)     # COL_TEXT
LED = (255, 179, 64, 255)      # COL_ACCENT


def parse_header():
    text = open(HEADER).read()
    bounds = {name: int(re.search(rf"#define {name}\s+(-?\d+)", text).group(1))
              for name in ("HH_BOARD_MIN_X", "HH_BOARD_MAX_X",
                           "HH_BOARD_MIN_Y", "HH_BOARD_MAX_Y")}
    def array(name):
        start = text.index("{", text.index(f"{name}["))
        end = text.index("};", start)
        return [int(v) for v in re.findall(r"-?\d+", text[start:end])]
    outline = array("hh_outline")
    xy = array("hh_xy")
    centres = sorted({(xy[i], xy[i + 1]) for i in range(0, len(xy), 2) if xy[i] or xy[i + 1]})
    return bounds, [(outline[i], outline[i + 1]) for i in range(0, len(outline), 2)], centres


def render(size, bounds, outline, centres):
    ss = 4
    canvas = size * ss
    margin = ss  # 1 final pixel
    bw = bounds["HH_BOARD_MAX_X"] - bounds["HH_BOARD_MIN_X"]
    bh = bounds["HH_BOARD_MAX_Y"] - bounds["HH_BOARD_MIN_Y"]
    scale = min((canvas - 2 * margin) / bw, (canvas - 2 * margin) / bh)
    cx = canvas / 2 - scale * (bounds["HH_BOARD_MIN_X"] + bounds["HH_BOARD_MAX_X"]) / 2
    cy = canvas / 2 - scale * (bounds["HH_BOARD_MIN_Y"] + bounds["HH_BOARD_MAX_Y"]) / 2
    def px(p):
        return (cx + p[0] * scale, cy + p[1] * scale)
    img = Image.new("RGBA", (canvas, canvas), (0, 0, 0, 0))
    draw = ImageDraw.Draw(img)
    pts = [px(p) for p in outline]
    draw.polygon(pts, fill=PANEL)
    draw.line(pts + [pts[0]], fill=INK, width=ss if size >= 32 else 2, joint="curve")
    return img.resize((size, size), Image.LANCZOS)


def main():
    bounds, outline, centres = parse_header()
    for size in (16, 32, 64):
        render(size, bounds, outline, centres).save(os.path.join(OUT_DIR, f"icon{size}.png"))
        print(f"icon{size}.png: {len(outline)} outline points, {len(centres)} LED centres")


if __name__ == "__main__":
    main()
