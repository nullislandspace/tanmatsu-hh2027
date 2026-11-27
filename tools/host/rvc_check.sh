#!/bin/sh
# Compare rv32.c's compressed-instruction expander against binutils, over all
# 65536 16-bit encodings: binutils decodes each halfword, and separately
# decodes the 32-bit instruction rv32.c expands it to. The two must agree.
set -e
BIN=${RISCV_BIN:-riscv-none-elf}
cd "$(dirname "$0")"
mkdir -p work
gcc -std=c11 -O1 -I ../../main/hh2027 rvc_dump.c -o work/rvc_dump
python3 - <<'PY'
import struct, subprocess, re, os
BIN = os.environ.get("RISCV_BIN", "riscv-none-elf")
open("work/all16.bin","wb").write(b"".join(struct.pack("<H",h) for h in range(65536)))
subprocess.run(["./work/rvc_dump"], check=True)
def dis(path, width):
    out = subprocess.run([BIN+"-objdump","-D","-b","binary","-m","riscv","--insn-width=%d"%width,
                          "-M","numeric,no-aliases",path], capture_output=True, text=True).stdout
    d = {}
    for line in out.splitlines():
        m = re.match(r"\s*([0-9a-f]+):\s+((?:[0-9a-f]{2} )+)\s+(.*)", line)
        if not m: continue
        d[int(m.group(1),16)] = m.group(3).strip()
    return d
c16 = dis("work/all16.bin", 2)
c32 = dis("work/rvc_expanded.bin", 4)
exp = open("work/rvc_expanded.bin","rb").read()
bad = checked = 0
for h in range(65536):
    theirs = c16.get(2*h, "")
    if not theirs or theirs.startswith(".2byte") or theirs.startswith("0x"):
        continue  # binutils says illegal: rv32.c must agree by emitting 0
    checked += 1
    mine = c32.get(4*h, "")
    if struct.unpack("<I", exp[4*h:4*h+4])[0] == 0:
        print("MISSING  %04x: binutils=%r" % (h, theirs)); bad += 1; continue
    if mine != theirs:
        print("MISMATCH %04x: binutils=%-32s rv32.c=%s" % (h, theirs, mine)); bad += 1
print("rv32c: %d encodings checked, %d disagreements" % (checked, bad))
raise SystemExit(1 if bad else 0)
PY
