#!/usr/bin/env python3
"""Name OTA target ids on the host: target_id -> PlatformIO env name for the OTA-capable envs.

A target_id is sha2-256:4(pio_env_name); it travels in beacons / the .mota manifest as 4 bytes, never the
name. The firmware only knows its own env name (MOTA_ENV_NAME), so `ota ls` shows any other target as
`hw <id>`; this script names such an id. The set of envs is resolved from PlatformIO (every env whose
build_flags include ENABLE_OTA, except nRF52 companions: see pio_companion_no_ota.py).

Run:  ./meshcore/bin/python tools/mota/gen_targets.py                 # list every OTA env with its id
      ./meshcore/bin/python tools/mota/gen_targets.py 5D3180AE        # name one id
      ./meshcore/bin/python tools/mota/gen_targets.py cfg.json [id]   # reuse a cached `pio project config` dump
"""
from __future__ import annotations

import json
import os
import subprocess
import sys
from pathlib import Path

import motalib as ml

ROOT = Path(__file__).resolve().parents[2]


def resolved_config(args):
    if args and os.path.isfile(args[0]):
        return json.load(open(args.pop(0)))
    pio = os.environ.get("PIO", "pio")
    out = subprocess.run([pio, "project", "config", "--json-output"],
                         cwd=ROOT, capture_output=True, text=True, check=True).stdout
    return json.loads(out)


def ota_envs(cfg):
    envs = []
    for section, opts in cfg:
        if not section.startswith("env:"):
            continue
        opt = {k: " ".join(v) if isinstance(v, list) else str(v) for k, v in opts}
        flags = opt.get("build_flags", "")
        if "ENABLE_OTA" not in flags:
            continue
        # pio_companion_no_ota.py takes OTA out of these at build time, which the config does not show
        if "NRF52_PLATFORM" in flags and "examples/companion_radio" in opt.get("build_src_filter", ""):
            continue
        envs.append(section[4:])
    return sorted(set(envs))


def main():
    args = sys.argv[1:]
    envs = ota_envs(resolved_config(args))
    rows = [(ml.target_id_for_env(e), e) for e in envs]

    seen = {}
    for tid, e in rows:                       # sha2-256:4 over ~500 names: verify no collisions
        if tid in seen and seen[tid] != e:
            print(f"WARNING: target_id collision 0x{tid:08x}: {seen[tid]!r} vs {e!r}", file=sys.stderr)
        seen[tid] = e

    if args:                                  # name the given id(s)
        for a in args:
            tid = int(a, 16)
            print(f"{tid:08X}  {seen.get(tid, '(not an OTA env of this tree)')}")
        return
    for tid, e in sorted(rows, key=lambda r: r[1].lower()):
        print(f"{tid:08X}  {e}")
    print(f"({len(rows)} OTA envs)", file=sys.stderr)


if __name__ == "__main__":
    main()
