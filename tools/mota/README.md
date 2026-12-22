# `tools/mota/` — OTA Python reference library & build/test tooling

The Python side of MeshCore's `.mota` OTA system. It is the **reference implementation** of the wire
spec ([`docs/ota_protocol.md`](../../docs/ota_protocol.md)) and the **build + test infrastructure** — it is
no longer a user-facing CLI.

> **Credit.** The OTA system is vk496's work (Valentin Kivachuk Burda), from his MeshCore branch
> [`feature/ota-lora`](https://github.com/vk496/MeshCore/tree/feature/ota-lora) and his pull request to
> MeshCore. This fork's format 3 and tooling are built on it. mikecarper's bootloader branch
> ([feature/ota-delta-apply](https://github.com/mikecarper/Adafruit_nRF52_Bootloader_OTAFIX/tree/feature/ota-delta-apply))
> is a parallel development with its own marker meanings and bootloader-update package; the page cannot
> package his bootloaders.

> **Want to build / sign / serve `.mota`?** Use the browser push page [`web/mota_push.html`](web/README.md).
> The standalone [`motatool`](https://github.com/vk496/motatool) Rust CLI (vk496) is still **format 2**
> (197 B manifest, 4 B digests); this firmware uses format 3 and refuses its containers. The files here are
> the spec oracle and the firmware build/test glue.

## Setup

Uses the repo's Python venv (`meshcore/`). Dependencies: `detools` (delta), `cryptography` (Ed25519),
`intelhex` (nRF52 `.hex` handling).

```bash
./meshcore/bin/pip install detools cryptography intelhex
```

## Files

| File | What |
|---|---|
| `motalib.py` | Core logic: multihash, EndF, merkle tree+proofs, manifest/container build/parse/verify. The **reference implementation** of the spec and the unit-test oracle. Imported by everything below. |
| `pio_endf.py` | **PlatformIO post-build hook** (wired in `platformio.ini`) that injects the `EndF` self-identity trailer into the flashed firmware (`-D ENABLE_OTA`). |
| `gen_vectors.py` | Generates `test/test_ota/mota_vectors.h` — the cross-check vectors the native C++ tests run against. |
| `gen_targets.py` | Names OTA target ids on the host (`target_id → env name` for every `ENABLE_OTA` env, resolved from `pio project config`). The firmware only knows its own env name (`MOTA_ENV_NAME` from `pio_endf.py`) and shows other targets as `hw <id>`. |
| `test_mota.py` | Unit tests for `motalib` (run directly or via pytest). |

## Tests

```bash
./meshcore/bin/python tools/mota/test_mota.py      # EndF, merkle+proofs, full/delta, signing,
                                                   # tamper detection, approval enforcement
./meshcore/bin/python tools/mota/gen_vectors.py    # regenerate the native-test cross-check vectors
./meshcore/bin/python tools/mota/gen_targets.py [id]   # list OTA envs with their ids, or name one id (needs `pio`)
```

## `EndF` build integration

`EndF` must live in the **flashed** firmware (not just inside the `.mota`), because a node serves its own
firmware and matches a delta's `base_hash` against its own `EndF`. Wiring (handled by `pio_endf.py`):

- **ESP32 / RP2040** (emit `firmware.bin`): `post:tools/mota/pio_endf.py` in the env's `extra_scripts` plus
  `-D ENABLE_OTA=1`. The hook appends the 56-byte `EndF` (with `target_id`/`fw_version`/`hw_id`) to the app
  `.bin` before merge.
- **nRF52 / STM32** (emit `.hex` → `.uf2`): the same hook rewrites the `.hex` with the trailer at the image
  end. The byte logic is `motalib.ensure_endf`, used everywhere.

`target_id` = `sha2-256:4(pio_env_name)`, `hw_id` = `-D MOTA_HW_ID`, `fw_version` = parsed from
`FIRMWARE_VERSION` — so a node (and the push page, reading the firmware's `EndF`) auto-discovers identity
without relying on filenames.
