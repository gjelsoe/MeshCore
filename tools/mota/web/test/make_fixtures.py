#!/usr/bin/env python3
"""Fixtures for core.test.js and page.test.js: small synthetic firmwares with an EndF trailer and the reference
containers, built with motalib.py + detools (not with the page's own code).

    python3 tools/mota/web/test/make_fixtures.py <dir>      # needs: pip install detools==0.53.0 cryptography intelhex
"""
import io
import os
import random
import struct
import sys

import detools
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from intelhex import IntelHex

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
import motalib as ml  # noqa: E402

ESP, NRF = (0x1111, "Heltec_v3"), (0x2222, "RAK4631")
ROLE = (0x3333, "RAK4631")                       # same board, another build target
NRF_BASE = 0x26000


def body(rng, n):
    """Half random, half repeated bytes, so deltas and LZMA have something to work with."""
    out = bytearray()
    while len(out) < n:
        if len(out) < 500 or rng.random() < 0.5:
            out += rng.randbytes(rng.randint(4, 40))
        else:
            p = rng.randint(0, len(out) - 60)
            out += out[p:p + rng.randint(4, 60)]
    return out[:n]


def firmware(raw, ident, version):
    return ml.ensure_endf(bytes(raw), ml.FwIdent(fw_version=ml.pack_version(version), target_id=ident[0], hw_id=ident[1]))[0]


def pair(rng, head, ident):
    old = body(rng, 60000)
    old[:len(head)] = head
    new = bytearray(old)
    for i in range(701, len(new), 701):
        new[i] ^= 0x55
    new[5000:5000] = body(rng, 300)
    return firmware(old, ident, "1.0.0"), firmware(new, ident, "1.1.0")


def container(image, base, ident, codec, key, **patch):
    payload = image
    if base is not None:
        out = io.BytesIO()
        detools.create_patch(io.BytesIO(base), io.BytesIO(image), out, compression="crle", **patch)
        payload = out.getvalue()
    m = ml.build_manifest(target_id=ident[0], fw_version=ml.pack_version("1.1.0"), image_size=len(image), payload=payload,
                          block_size=1024, image_hash=ml.mh32(image), codec_id=codec, is_full=base is None,
                          base_hash=None if base is None else ml.parse_endf(base)[1], sign_priv=key, hw_id=ident[1])
    return ml.build_container(m, payload)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    d = sys.argv[1]
    os.makedirs(d, exist_ok=True)

    def write(name, data):
        with open(os.path.join(d, name), "wb") as f:
            f.write(data)

    rng = random.Random(3)
    seed = bytes([0x11]) * 32
    key = Ed25519PrivateKey.from_private_bytes(seed)
    write("key.hex", seed.hex().encode())
    esp_old, esp_new = pair(rng, b"\xe9", ESP)
    nrf_old, nrf_new = pair(rng, struct.pack("<II", 0x20040000, NRF_BASE + 0x101), NRF)
    write("esp_old.bin", esp_old)
    write("esp_new.bin", esp_new)
    write("esp_big.bin", firmware(b"\xe9" + rng.randbytes(600000), ESP, "1.1.0"))     # > 512 blocks
    write("nrf_old.bin", nrf_old)
    write("nrf_new.bin", nrf_new)
    raw = nrf_old[:len(nrf_old) - 56]
    write("nrf_role.bin", firmware(raw[:-4] + b"role", ROLE, "1.0.0"))
    for name, img in (("nrf_old.hex", nrf_old), ("nrf_new.hex", nrf_new)):
        h = IntelHex()
        h.frombytes(img, NRF_BASE)
        h.write_hex_file(os.path.join(d, name))
    write("mt_full.mota", container(esp_new, None, ESP, 0, key))
    write("mt_nrf_full.mota", container(nrf_new, None, NRF, 0, key))                  # no node can install this
    write("mt_seq.mota", container(esp_new, esp_old, ESP, 1, key, patch_type="sequential"))
    write("mt_ip.mota", container(nrf_new, nrf_old, NRF, 2, key, patch_type="in-place", memory_size=0xA0000, segment_size=4096))


if __name__ == "__main__":
    main()
