#!/usr/bin/env python3
"""Annotate hh_trace output with the firmware's own disassembly.

  work/hh_trace --n 3000 | python3 tools/host/hh_dis.py [ledmatrix.lst]
"""
import re
import sys

LST = "/home/cavac/src/hh2027/hackerhotel2027-firmware/ledmatrix.lst"

def load(path):
    insn = {}
    labels = {}
    cur = None
    pat_insn = re.compile(r"^\s*([0-9a-f]+):\t([0-9a-f]+)\s*\t(.*)$")
    pat_sym = re.compile(r"^([0-9a-f]+) <(.+)>:")
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = pat_insn.match(line.rstrip("\n"))
            if m:
                insn[int(m.group(1), 16)] = m.group(3).strip()
                continue
            m = pat_sym.match(line.rstrip("\n"))
            if m:
                labels[int(m.group(1), 16)] = m.group(2)
                cur = m.group(2)
            elif cur and line.startswith("0000"):
                cur = None
    return insn, labels

def nearest(addr, labels):
    best = None
    for a, name in labels.items():
        if a <= addr and (best is None or a > best[0]):
            best = (a, name)
    if best is None:
        return "?"
    off = addr - best[0]
    return best[1] if off == 0 else f"{best[1]}+0x{off:x}"

def main():
    path = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else LST
    insn, labels = load(path)
    line_re = re.compile(r"^([0-9a-f]{8}) (c|w):([0-9a-f]+)?(.*)$")
    for raw in sys.stdin:
        raw = raw.rstrip("\n")
        m = line_re.match(raw)
        if not m:
            print(raw)
            continue
        addr = int(m.group(1), 16)
        text = insn.get(addr, "<not in listing>")
        print(f"{m.group(1)}  {text:<44} {nearest(addr, labels)}{m.group(4)}")

main()
