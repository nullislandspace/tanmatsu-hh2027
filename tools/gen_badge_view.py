#!/usr/bin/env python3
"""Generate main/hh2027/badge_layout.h -- what the emulator draws the badge as.

The emulator sees the badge the way its own row scan does: the 8 DMA words
LEDPWM auto-loads for each row, i.e. PWM duties. To put those on a screen it needs

  XY           every matrix slot's place relative to the grid's centre, so a
               frame looks on screen like the badge looks on the desk
  BOARD        the same origin for the outline and the buttons
  RGB_SLOTS    the three slots of each RGB LED, which share one place
  INV_GAMMA    PWM duty back to the value a screen shows (the firmware applies
               layout_gamma on the way out; see that repo's tools/gen_layout.py)
  GAIN_Q8      the global brightness -> an 8.8 gain, as the web UI dims it
  OUTLINE      the board outline, thinned down, as the starfish's edge
  BUTTONS      the four buttons' places, so the screen can show them

Source: the firmware checkout's webui/board_data.js, the same file
tools/gen_layout.py in that repo generates the firmware's tables from.

  python3 tools/gen_badge_view.py [path/to/hackerhotel2027-firmware]
"""
import json
import math
import os
import shutil
import subprocess
import sys
from collections import Counter

HERE = os.path.dirname(os.path.abspath(__file__))
COLS, ROWS = 24, 16
SLOTS = COLS * ROWS
GRID_W, GRID_H, PITCH = 17, 16, 2.0
DEFAULT_FIRMWARE = "/home/cavac/src/hh2027/hackerhotel2027-firmware"
OUT = os.path.join(HERE, "..", "main", "hh2027", "badge_layout.h")


def load(firmware):
    s = open(os.path.join(firmware, "webui", "board_data.js")).read()
    return json.loads(s[s.index("{"):s.rindex("}") + 1])


def thin(points, tol):
    """Drop the points that add nothing at this resolution."""
    out = []
    for p in points:
        if out and math.hypot(p[0] - out[-1][0], p[1] - out[-1][1]) < tol:
            continue
        out.append(p)
    while len(out) > 2 and math.hypot(out[0][0] - out[-1][0], out[0][1] - out[-1][1]) < tol:
        out.pop()
    return out


def grid_origin(leds, rgbs):
    """The grid's first column/row: the x / y that at least 5 LEDs share."""
    def lines(values, n):
        count = Counter(round(v, 2) for v in values)
        on = sorted(v for v, c in count.items() if c >= 5)
        assert len(on) == n, on
        return on[0]

    return (lines([l["x"] for l in leds + rgbs], GRID_W), lines([l["y"] for l in leds + rgbs], GRID_H))


def table(name, ctype, rows, per_line):
    out = ["static const %s %s[%d] = {" % (ctype, name, len(rows))]
    for i in range(0, len(rows), per_line):
        out.append("    " + ", ".join(str(v) for v in rows[i:i + per_line]) + ",")
    out.append("};")
    return "\n".join(out)


# board_data.js labels the silkscreen (SW1..SW4); buttons.c's index is what
# ch643_set_button() takes. The two do not agree with each other, and the
# firmware's own names (docs/OLD_FIRMWARE.md, apps/hhapp.h) settle it:
#   bit0 BTN1 = PB20 = SW1 = HH_BTN_A   bit1 BTN2 = PC4 = SW3 = HH_BTN_C
#   bit2 BTN3 = PC5  = SW2 = HH_BTN_B   bit3 BTN4 = PB18 = SW4 = HH_BTN_D
BUTTON_REF_ORDER = {"SW1": 0, "SW3": 1, "SW2": 2, "SW4": 3}


def q100(v):
    return int(round(v * 100))


def main():
    firmware = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_FIRMWARE
    board = load(firmware)
    leds, rgbs = board["leds"], board["rgb_leds"]

    x0, y0 = grid_origin(leds, rgbs)
    cx, cy = x0 + PITCH * (GRID_W - 1) / 2, y0 + PITCH * (GRID_H - 1) / 2

    def rel(x, y):
        return (q100(x - cx), q100(y - cy))

    xy = [None] * SLOTS
    for l in leds + rgbs:
        place = rel(l["x"], l["y"])
        rows = [l["row"]] + [r for r in (l.get("green_row"), l.get("blue_row")) if r is not None]
        for row in rows:
            xy[row * COLS + l["col"]] = place
    assert all(p is not None for p in xy), "a slot has no place"

    slots = set(s for s in range(SLOTS) if xy[s] is not None)
    triples = [[r["row"] * COLS + r["col"], r["green_row"] * COLS + r["col"], r["blue_row"] * COLS + r["col"]]
               for r in rgbs]
    assert len(triples) == 35 and len(set(s for t in triples for s in t)) == 105
    assert slots == set(l["row"] * COLS + l["col"] for l in leds) | set(s for t in triples for s in t)
    for t in triples:
        assert xy[t[0]] == xy[t[1]] == xy[t[2]], "an RGB LED's slots are not one place"

    # duty -> the value a screen shows: the middle of the values that duty came
    # from (layout_gamma is not one-to-one at the bottom end).
    gamma = [max(1 if i else 0, round(255 * (i / 255) ** 2.2)) for i in range(256)]
    buckets = {}
    for value, duty in enumerate(gamma):
        buckets.setdefault(duty, []).append(value)
    inv = []
    for duty in range(256):
        inv.append(sum(buckets[duty]) // len(buckets[duty]) if duty in buckets else (inv[-1] if duty else 0))
    gain = [int(round(256 * (b / 255.0) ** (1 / 2.2))) for b in range(256)]

    poly = [rel(x, y) for x, y in thin(board["outline"], 0.8)]
    all_x = [p[0] for p in poly] + [p[0] for t in xy if t for p in [t]]
    all_y = [p[1] for p in poly] + [p[1] for t in xy if t for p in [t]]

    buttons = [None] * len(board["buttons"])
    for b in board["buttons"]:
        buttons[BUTTON_REF_ORDER[b["ref"]]] = rel(b["x"], b["y"])
    assert all(b is not None for b in buttons), "a button has no silkscreen ref"

    h = """// Generated by tools/gen_badge_view.py from the firmware checkout's
// webui/board_data.js -- do not edit. See that script for what is in here.
#pragma once
#include <stdint.h>

#define HH_COLS %d
#define HH_ROWS %d
#define HH_SLOTS %d
#define HH_RGB_LEDS %d
#define HH_OUTLINE_POINTS %d
#define HH_BUTTONS %d

// Everything below is in 1/100 mm, with the grid's centre as the origin and y
// growing downwards, so the screen only has to scale and offset it. The grid is
// %d columns by %d rows at %d mm pitch; HH_PITCH_Q100 is that pitch.
#define HH_PITCH_Q100 %d
#define HH_BOARD_MIN_X %d
#define HH_BOARD_MAX_X %d
#define HH_BOARD_MIN_Y %d
#define HH_BOARD_MAX_Y %d

// Every slot's centre (row * HH_COLS + column, twice: x then y). An RGB LED's
// three slots share one centre. Slots the matrix cannot drive are 0, 0.
%s

// The three slots (red, green, blue) of each RGB LED
%s

// PWM duty -> the value a screen shows (the inverse of the firmware's
// layout_gamma), and the global brightness -> an 8.8 gain
%s
%s

// The board outline, clockwise from the top; closed by the caller
%s

// The four buttons, in ch643_set_button()'s order (see tools/gen_badge_view.py)
%s
""" % (COLS, ROWS, SLOTS, len(triples), len(poly), len(buttons),
       GRID_W, GRID_H, PITCH, int(round(PITCH * 100)),
       min(all_x), max(all_x), min(all_y), max(all_y),
       table("hh_xy", "int16_t", [v for p in xy for v in p], 12),
       table("hh_rgb_slots", "uint16_t", [v for t in triples for v in t], 8),
       table("hh_inv_gamma", "uint8_t", inv, 16),
       table("hh_gain_q8", "uint16_t", gain, 16),
       table("hh_outline", "int16_t", [v for p in poly for v in p], 12),
       table("hh_button_xy", "int16_t", [v for p in buttons for v in p], 8))

    formatter = shutil.which("clang-format")
    if formatter:
        h = subprocess.run([formatter, "-assume-filename", OUT], input=h,
                           stdout=subprocess.PIPE, text=True, check=True).stdout
    with open(OUT, "w") as f:
        f.write(h)
    print("%s: %d slots, %d RGB LEDs, %d outline points, buttons %s"
          % (OUT, SLOTS, len(triples), len(poly), buttons))


if __name__ == "__main__":
    main()
