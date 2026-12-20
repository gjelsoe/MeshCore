#!/usr/bin/env python3
"""Check whether an nRF52 firmware file carries a valid EndF trailer (what `ota self` looks for).

Usage: python3 check_endf.py <firmware.hex | firmware.zip | firmware.uf2 | firmware.bin>

  .hex  the app hex from .pio/build/<env>/ (needs: pip install intelhex)
  .zip  the DFU package `pio run -t upload` sends (.pio/build/<env>/firmware.zip)
  .uf2  the file you copy onto the node's USB drive (decoded block by block)
  .bin  a flat app image starting at the app base

Prints the hex segments (a gap splits the app), every "EndF" marker found and whether one of them is the
running image's own trailer: body_len == its offset and sha256(body)[:8] == the stored body_hash.
"""
import hashlib
import struct
import sys
import zipfile


def load(path):
    if path.endswith(".hex"):
        from intelhex import IntelHex
        ih = IntelHex(path)
        segs = ih.segments()
        print("hex segments:", ", ".join(f"0x{a:X}-0x{b:X} ({b - a} B)" for a, b in segs))
        a0, b_last = segs[0][0], segs[-1][1]
        return bytes(ih.tobinarray(start=a0, size=b_last - a0)), a0
    if path.endswith(".uf2"):
        raw = open(path, "rb").read()
        mem = {}
        for i in range(0, len(raw) - 511, 512):
            b = raw[i:i + 512]
            m0, m1, flags, addr, size = struct.unpack_from("<IIIII", b, 0)
            if m0 != 0x0A324655 or m1 != 0x9E5D5157 or (flags & 1):   # not a UF2 block / "not main flash"
                continue
            mem[addr] = b[32:32 + size]
        a0 = min(mem); end = max(a + len(d) for a, d in mem.items())
        img = bytearray(b"\xff" * (end - a0))
        for a, d in mem.items():
            img[a - a0:a - a0 + len(d)] = d
        print(f"uf2: {len(mem)} blocks, 0x{a0:X}-0x{end:X}")
        return bytes(img), a0
    if path.endswith(".zip"):
        with zipfile.ZipFile(path) as z:
            names = [n for n in z.namelist() if n.endswith(".bin")]
            print("zip contents:", ", ".join(z.namelist()))
            return z.read(names[0]), None
    return open(path, "rb").read(), None


def main():
    img, base = load(sys.argv[1])
    print(f"image: {len(img)} B" + (f" from 0x{base:X}" if base is not None else ""))
    found = False
    pos = img.find(b"EndF")
    while pos >= 0:
        body_len = struct.unpack_from("<I", img, pos + 4)[0] if pos + 8 <= len(img) else -1
        stored = img[pos + 8:pos + 16]
        ok_len = body_len == pos
        ok_hash = ok_len and hashlib.sha256(img[:pos]).digest()[:8] == stored
        tail = len(img) - pos
        print(f"  'EndF' at offset {pos} (0x{pos:X}), {tail} B before the end: body_len={body_len} "
              f"{'= offset' if ok_len else '!= offset'}, hash {'OK' if ok_hash else 'no match'}")
        if ok_hash:
            fw, tid = struct.unpack_from("<II", img, pos + 16)
            hw = img[pos + 24:pos + 56].split(b"\0")[0].decode(errors="replace")
            print(f"  -> valid trailer: body_hash={stored.hex()} fw=0x{fw:08X} target=0x{tid:08X} hw='{hw}'")
            found = True
        pos = img.find(b"EndF", pos + 1)
    print("RESULT:", "EndF OK" if found else "NO valid EndF (ota self would say 'no EndF')")
    return 0 if found else 1


if __name__ == "__main__":
    sys.exit(main())
