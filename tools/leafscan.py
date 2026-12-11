#!/usr/bin/env python3
"""Find functions that are only reachable through data pointers (vtables,
callback tables) and have no .pdata entry, typically tiny leaf getters like
`lbz r3,32(r3); blr`. XenonRecomp's gap analysis folds them into the tail of
the preceding function, so they never get an entry point of their own.

A candidate is a big-endian word in a data section that points into .text, is
not already a function start, and sits on a function boundary: the previous
instruction is blr, bctr, an unconditional b, or zero padding.

Code-built pointers (lis+addi/ori) are scanned too. Switch case labels and the
base label of computed (relative) jump tables also look like this, so every
address named in the switch-table file, and each switch's bctr + 4, is excluded.

Usage: leafscan.py image.bin ppc_func_mapping.cpp switch_tables.toml > functions (toml lines)
"""
import re
import struct
import sys

IMAGE_BASE = 0x82000000
TEXT = (0x820F0000, 0x8269ED74)
DATA_SECTIONS = [(0x82000600, 0x820CED8C), (0x82700000, 0x827D025C)]

BLR, BCTR = 0x4E800020, 0x4E800420


def word(img, addr):
    o = addr - IMAGE_BASE
    return struct.unpack_from(">I", img, o)[0]


def is_boundary(img, addr):
    prev = word(img, addr - 4)
    if prev in (BLR, BCTR, 0):
        return True
    return (prev >> 26) == 18 and (prev & 3) == 0  # b (no link, relative)


def main():
    img = open(sys.argv[1], "rb").read()
    known = {int(m, 16) for m in re.findall(r"\{ 0x([0-9A-F]+),", open(sys.argv[2]).read())}
    sw = open(sys.argv[3]).read()
    excluded = {int(m, 16) for m in re.findall(r"0x([0-9A-Fa-f]{8})", sw)}
    excluded |= {int(m, 16) + 4 for m in re.findall(r"base = 0x([0-9A-Fa-f]+)", sw)}

    cands = set()
    for lo, hi in DATA_SECTIONS:
        for a in range(lo & ~3, hi - 3, 4):
            v = word(img, a)
            if TEXT[0] < v < TEXT[1] and v % 4 == 0 and v not in known and is_boundary(img, v):
                if word(img, v) != 0:
                    cands.add(v)

    # Function pointers built in code: lis rX,hi followed by addi/ori rY,rX,lo.
    for a in range(TEXT[0], TEXT[1] - 4, 4):
        ins = word(img, a)
        if ins >> 26 != 15 or (ins >> 16) & 31 != 0:  # lis = addis rD,0,imm
            continue
        rd, hi = (ins >> 21) & 31, ins & 0xFFFF
        for b in range(a + 4, min(a + 40, TEXT[1]), 4):
            nxt = word(img, b)
            op, ra = nxt >> 26, (nxt >> 16) & 31
            if op == 14 and ra == rd:      # addi
                v = ((hi << 16) + (nxt & 0xFFFF if nxt & 0x8000 == 0 else (nxt & 0xFFFF) - 0x10000)) & 0xFFFFFFFF
            elif op == 24 and (nxt >> 21) & 31 == rd:  # ori rA,rS,imm (rS is bits 21-25)
                v = (hi << 16) | (nxt & 0xFFFF)
            else:
                continue
            if TEXT[0] < v < TEXT[1] and v % 4 == 0 and v not in known and is_boundary(img, v) and word(img, v):
                cands.add(v)
            break

    cands -= excluded
    starts = sorted(known | cands)
    import bisect
    for c in sorted(cands):
        nxt = starts[bisect.bisect_right(starts, c)] if bisect.bisect_right(starts, c) < len(starts) else TEXT[1]
        end = c
        while end < nxt and word(img, end) != 0:
            end += 4
        # The function must end in a control transfer; otherwise it's not a leaf we understand.
        last = word(img, end - 4)
        if not (last in (BLR, BCTR) or ((last >> 26) == 18 and (last & 1) == 0)):
            continue
        print(f"    {{ address = 0x{c:08X}, size = 0x{end - c:X} }},")


if __name__ == "__main__":
    main()
