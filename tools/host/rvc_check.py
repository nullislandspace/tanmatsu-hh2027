#!/usr/bin/env python3
"""Check rv32.c's RV32C expander against binutils' own decoder.

binutils decodes a halfword as a 16-bit instruction exactly when its low two
bits are not 11, so the blob handed to objdump holds every halfword that is
not a 32-bit start: the disassembly then advances two bytes every time and
each of those 49152 encodings is compared with rv32.c's expansion of it.

objdump here defaults to the RV64 ISA, so it prints the RV64 spelling of a
few encodings the CH643 (RV32IMAC) reads differently.  Those are translated
back: C.ADDIW is C.JAL on RV32, and the encodings that only exist on RV64,
with FP or with Zcb must come out illegal.
"""
import os
import re
import shutil
import struct
import subprocess
import sys

BIN = os.environ.get("RISCV_BIN", "riscv-none-elf")
TOOLCHAIN_BIN = "/home/cavac/src/tanmatsu/copro_compiler/bin"
if not shutil.which(BIN + "-objdump"):
    os.environ["PATH"] = TOOLCHAIN_BIN + os.pathsep + os.environ.get("PATH", "")
HERE = os.path.dirname(os.path.abspath(__file__))
WORK = os.path.join(HERE, "work")

LD, I, R, S, B, U, J, SYS = 0x03, 0x13, 0x33, 0x23, 0x63, 0x37, 0x6f, 0x73

# Encodings binutils will print that the CH643 has no instruction for.
NOT_RV32 = {
    "slli64", "srli64", "srai64", "addiw", "addw", "subw", "mulw", "ld", "sd",
    "fld", "fldsp", "flw", "flwsp", "fsd", "fsdsp", "fsw", "fswsp",
    "ldsp", "sdsp", "lbu", "lbu_sp", "lh", "lh_sp", "lhu", "lhu_sp", "lwu",
    "sb", "sb_sp",
    "sh", "sh_sp", "addi_w", "not", "neg", "zext", "sext", "mul", "andn",
    "orn", "xnor", "beq", "bne", "unimp",
}


def objdump(path):
    out = subprocess.run(
        [BIN + "-objdump", "-D", "-b", "binary", "-m", "riscv:rv32",
         "--insn-width=2", "-M", "numeric,no-aliases", path],
        capture_output=True, text=True).stdout
    items = {}
    for line in out.splitlines():
        m = re.match(r"\s*([0-9a-f]+):\s+(.+)", line)
        if not m:
            continue
        tokens = m.group(2).split()
        raw = ""
        while tokens and re.fullmatch(r"[0-9a-f]+", tokens[0]):
            raw += tokens.pop(0)
        items[int(m.group(1), 16)] = (raw, " ".join(tokens).strip())
    return items


def reg(op):
    m = re.fullmatch(r"x(\d+)", op)
    return int(m.group(1)) if m else None


def num(op):
    return int(op, 0)


def mem(op):
    """'12(x10)' or '12' -> (displacement, base register or None)."""
    m = re.fullmatch(r"(-?[0-9a-fA-F]+)\((x\d+)\)", op)
    if m:
        return int(m.group(1), 0), int(m.group(2)[1:])
    return int(op, 0), None


def fields(text, addr):
    """objdump's compressed text -> the RV32 instruction it means."""
    m = re.match(r"^(c\.[a-z0-9_]+|\.insn|\.short)\s*(.*)$", text)
    if not m:
        return "skip"
    name, rest = m.group(1), m.group(2).split("#")[0].strip()
    if name in (".insn", ".short"):
        return "illegal"  # binutils found no instruction here either
    name = name[2:]
    ops = [o.strip() for o in rest.split(",")] if rest else []
    if name in NOT_RV32:
        return "illegal"

    def off(op):
        return num(op) - addr  # signed; masked to the field width by each caller

    def opimm(op, rd, rs1, imm, f3=0):
        return (op, rd, rs1, 0, imm & 0xfff, f3)

    def opreg(op, rd, rs1, rs2, f7=0, f3=0):
        return (op, rd, rs1, rs2, f7 << 20, f3)

    if name == "nop":
        return opimm(I, 0, 0, 0)
    if name == "ebreak":
        return (SYS, 0, 0, 0, 1, 0)  # EBREAK: csr field is 1
    if name == "addi4spn":
        return opimm(I, reg(ops[0]), 2, num(ops[2]))
    if name == "addi":
        return opimm(I, reg(ops[0]), reg(ops[0]), num(ops[1]))
    if name == "li":
        return opimm(I, reg(ops[0]), 0, num(ops[1]))
    if name == "addi16sp":
        return opimm(I, 2, 2, num(ops[1]))
    if name == "lui":
        return (U, reg(ops[0]), 0, 0, num(ops[1]) & 0xfffff, 0)
    if name in ("slli", "srli", "srai"):
        if num(ops[1]) > 31:
            return "illegal"  # shamt[5] does not exist on RV32
        f7 = 0x20 if name == "srai" else 0
        f3 = 1 if name == "slli" else 5
        return (I, reg(ops[0]), reg(ops[0]), 0, (f7 << 5) | num(ops[1]), f3)
    if name == "andi":
        return opimm(I, reg(ops[0]), reg(ops[0]), num(ops[1]), 7)
    if name in ("add", "sub", "xor", "and", "or"):
        f3 = {"add": 0, "sub": 0, "xor": 4, "and": 7, "or": 6}[name]
        f7 = 0x20 if name == "sub" else 0
        return opreg(R, reg(ops[0]), reg(ops[0]), reg(ops[1]), f7, f3)
    if name == "mv":
        return opreg(R, reg(ops[0]), 0, reg(ops[1]))
    if name == "lw":
        disp, base = mem(ops[1])
        return (LD, reg(ops[0]), base if base is not None else 2, 0, disp & 0xfff, 2)
    if name == "lwsp":
        return (LD, reg(ops[0]), 2, 0, mem(ops[1])[0] & 0xfff, 2)
    if name == "sw":
        disp, base = mem(ops[1])
        return (S, 0, base if base is not None else 2, reg(ops[0]), disp & 0x1fff, 2)
    if name == "swsp":
        return (S, 0, 2, reg(ops[0]), mem(ops[1])[0] & 0x1fff, 2)
    if name == "j":
        return (J, 0, 0, 0, 0, off(ops[0]) & 0x1fffff)
    if name == "jr":
        return (0x67, 0, reg(ops[0]), 0, 0, 0)
    if name == "jalr":
        return (0x67, 1, reg(ops[0]), 0, 0, 0)
    if name in ("beqz", "bnez"):
        target = ops[1] if len(ops) > 1 else ops[0]
        f3 = 0 if name == "beqz" else 1
        return (B, 0, reg(ops[0]), 0, off(target) & 0x1fff, f3)
    return "skip"


def decode32(e):
    """32-bit encoding -> the same tuple shape fields() returns."""
    op = e & 0x7F
    rd, f3, rs1, rs2, f7 = (e >> 7) & 0x1F, (e >> 12) & 7, (e >> 15) & 0x1F, (e >> 20) & 0x1F, (e >> 25) & 0x7F
    imm_i = (e >> 20) & 0xFFF
    if op == S:
        return (op, 0, rs1, rs2, (f7 << 5) | rd, f3)
    if op == B:
        imm = (((e >> 31) & 1) << 12) | (((e >> 25) & 0x3F) << 5) | \
              (((e >> 8) & 0xF) << 1) | (((e >> 7) & 1) << 11)
        return (op, 0, rs1, 0, imm, f3)  # bits[24:20] are part of the offset here
    if op == J:
        imm = (((e >> 31) & 1) << 20) | (((e >> 21) & 0x3FF) << 1) | (((e >> 20) & 1) << 11) | (((e >> 12) & 0xFF) << 12)
        return (op, rd, 0, 0, 0, imm)
    if op == 0x67:
        return (op, rd, rs1, 0, imm_i, 0)
    if op == LD:
        return (op, rd, rs1, 0, imm_i, f3)
    if op == U:
        return (op, rd, 0, 0, (e >> 12) & 0xFFFFF, 0)  # LUI: 20-bit imm
    if op == R:
        return (op, rd, rs1, rs2, f7 << 20, f3)
    if op in (I, SYS):
        return (op, rd, rs1, 0, imm_i, f3)
    return (op, rd, rs1, rs2, imm_i, f3)


def reference():
    """halfword -> the RV32 instruction binutils says it is (None: unchecked)."""
    hs = [h for h in range(65536) if (h & 3) != 3]
    os.makedirs(WORK, exist_ok=True)
    path = os.path.join(WORK, "blob.bin")
    with open(path, "wb") as f:
        f.write(b"".join(struct.pack("<H", h) for h in hs))
    items = objdump(path)
    want, text, jal = {}, {}, []
    for idx, h in enumerate(hs):
        got = items.get(2 * idx)
        if got is None:
            continue
        raw, txt = got
        if len(raw) != 4:
            print("ALIGN %04x: objdump read %d bytes for %s" % (h, len(raw) // 2, txt))
            continue
        text[h] = txt
        if (h & 0xE003) == 0x2001:
            # funct3 001 in quadrant 1: binutils calls it C.ADDIW (rd != 0) or
            # reserved, but RV32 reads every one of these as C.JAL.
            jal.append(h)
            continue
        w = fields(txt, 2 * idx)
        if w == "skip":
            continue
        want[h] = w
    # C.JAL and C.J share an offset field, so binutils' C.J says what the
    # immediate of the C.JAL halfword (same bits, funct3 001) must be.
    for h in jal:
        sibling = want.get(h | 0x8000)
        if not isinstance(sibling, tuple) or sibling[0] != J:
            continue
        want[h] = (J, 1, 0, 0, 0, sibling[5])
    return want, text, len(hs), len(jal)


def main():
    build = subprocess.run(
        ["gcc", "-std=c11", "-O1", "-I", os.path.join(HERE, "..", "..", "main", "hh2027"),
         os.path.join(HERE, "rvc_dump.c"), "-o", os.path.join(WORK, "rvc_dump")],
        capture_output=True, text=True)
    if build.returncode:
        print(build.stdout, build.stderr)
        return 1
    os.makedirs(WORK, exist_ok=True)
    if subprocess.run([os.path.join(WORK, "rvc_dump")], cwd=HERE,
                      capture_output=True, text=True).returncode:
        return 1
    exp = open(os.path.join(WORK, "rvc_expanded.bin"), "rb").read()

    want, text, total, jal = reference()
    checked = bad = 0
    for h, expect in sorted(want.items()):
        checked += 1
        mine = struct.unpack("<I", exp[4 * h:4 * h + 4])[0]
        if expect == "illegal":
            if mine != 0:
                print("EXTRA    %04x %-24s rv32.c=%08x" % (h, text[h], mine))
                bad += 1
            continue
        if mine == 0:
            print("MISSING  %04x %-24s want=%s" % (h, text[h], expect))
            bad += 1
            continue
        got = decode32(mine)
        if got != expect:
            print("MISMATCH %04x %-22s want=%s got=%s" % (h, text[h], expect, got))
            bad += 1
    print("rv32c: %d of %d compressed encodings checked (%d C.JAL), %d disagreements"
          % (checked, total, jal, bad))
    return 1 if bad else 0


sys.exit(main())
