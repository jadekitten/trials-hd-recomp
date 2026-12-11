"""Minimal STFS (CON/LIVE/PIRS) package extractor.

Usage: python stfs_extract.py <package> <out_dir>
"""
import os
import struct
import sys


class Stfs:
    def __init__(self, path):
        self.f = open(path, "rb")
        hdr = self.f.read(0x1000)
        if hdr[:4] not in (b"CON ", b"LIVE", b"PIRS"):
            raise ValueError("not an STFS package")
        header_size = struct.unpack(">I", hdr[0x340:0x344])[0]
        vd = hdr[0x379:0x379 + 0x24]
        self.sex = (~vd[2]) & 1  # 0 = single hash tables, 1 = double
        self.ft_blocks = struct.unpack("<H", vd[3:5])[0]
        self.ft_start = int.from_bytes(vd[5:8], "little")
        self.first_table = (header_size + 0xFFF) & 0xFFFFF000
        self.step = (0xAB, 0x718F) if self.sex == 0 else (0xAC, 0x723A)

    def data_block_num(self, n):
        r = (((n + 0xAA) // 0xAA) << self.sex) + n
        if n < 0xAA:
            return r
        if n < 0x70E4:
            return r + (((n + 0x70E4) // 0x70E4) << self.sex)
        return (1 << self.sex) + r + (((n + 0x70E4) // 0x70E4) << self.sex)

    def block_addr(self, n):
        return (self.data_block_num(n) << 12) + self.first_table

    def l0_hash_addr(self, n):
        num = (n // 0xAA) * self.step[0]
        if n >= 0xAA:
            num += ((n // 0x70E4) + 1) << self.sex
            if n >= 0x70E4:
                num += 1 << self.sex
        # Double-table packages: pick the active copy is not handled here;
        # the first copy is used (fine for read-only packages).
        return (num << 12) + self.first_table

    def next_block(self, n):
        self.f.seek(self.l0_hash_addr(n) + (n % 0xAA) * 0x18 + 0x15)
        return int.from_bytes(self.f.read(3), "big")

    def read_block(self, n):
        self.f.seek(self.block_addr(n))
        return self.f.read(0x1000)

    def read_chain(self, start, count, consecutive):
        out, n = [], start
        for i in range(count):
            out.append(self.read_block(n))
            n = n + 1 if consecutive else self.next_block(n)
        return b"".join(out)

    def entries(self):
        ft = self.read_chain(self.ft_start, self.ft_blocks, False)
        ents = []
        for i in range(0, len(ft), 0x40):
            e = ft[i:i + 0x40]
            flags = e[0x28]
            if flags & 0x3F == 0:
                continue
            ents.append(dict(
                name=e[:flags & 0x3F].decode("ascii", "replace"),
                is_dir=bool(flags & 0x80),
                consecutive=bool(flags & 0x40),
                blocks=int.from_bytes(e[0x29:0x2C], "little"),
                start=int.from_bytes(e[0x2F:0x32], "little"),
                parent=struct.unpack(">h", e[0x32:0x34])[0],
                size=struct.unpack(">I", e[0x34:0x38])[0],
            ))
        return ents


def main():
    pkg, out = sys.argv[1], sys.argv[2]
    s = Stfs(pkg)
    ents = s.entries()

    def path_of(i):
        parts = []
        while i != -1 and i != 0xFFFF:
            parts.append(ents[i]["name"])
            i = ents[i]["parent"]
        return os.path.join(out, *reversed(parts))

    for i, e in enumerate(ents):
        p = path_of(i)
        if e["is_dir"]:
            os.makedirs(p, exist_ok=True)
            continue
        os.makedirs(os.path.dirname(p), exist_ok=True)
        data = s.read_chain(e["start"], e["blocks"], e["consecutive"])[:e["size"]]
        with open(p, "wb") as fh:
            fh.write(data)
        print(f"{e['size']:>12}  {os.path.relpath(p, out)}")


if __name__ == "__main__":
    main()
