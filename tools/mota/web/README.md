# MeshCore OTA Push (browser)

`mota_push.html` is a single, self-contained page: open it from disk in desktop **Chrome or Edge** (Web
Serial). No server, no network, no account — the firmware files and your signing key never leave the computer.

It does what vk496's `motatool build` + `motatool serve --nudge` do for format 2, but for this firmware's format 3 ("method A", docs/ota_protocol.md §8.7):

1. **Package** — pick the new firmware (ESP32 `firmware.bin`, nRF52 `firmware.hex`, the build's `.uf2` or DFU
   `.zip` — same image, EndF included — or a ready `.mota`) and the
   firmware currently installed on the node, to get a small delta (`.hex`/`.uf2`/`.zip` or a `.bin` with a Cortex-M
   vector table → nRF52 in-place, other `.bin` → ESP32 sequential). An nRF52 node installs only deltas, so the page
   refuses a full nRF52 image. A full ESP32 image can be built and downloaded, but not served: a node offers a folder
   or hosted package of at most 512 blocks (`OTA_PROOFGEN_SCRATCH`). *Compression: Automatic* wraps the delta in LZMA when that is smaller (codec 3 for
   ESP32, codec 4 for nRF52, about half the size); *Off* keeps the plain patch for older ESP32 firmware and for
   nRF52 bootloaders without codec 4 (`ota self` shows neither `codecs=0x14` nor `0x34`). The page builds a format-v3 `.mota` and signs it with your Ed25519 key
   (`motatool keygen` format: 64 hex chars; the page can also create one). The standalone motatool still builds
   format 2, which this firmware refuses, so use the page.
   A bootloader `.hex` / `update-*.uf2` (data at `0xF4000`) becomes a signed **bootloader update** (codec 5) for
   nRF52 repeaters and sensors whose bootloader shows `codecs=0x34`; the node only installs it on `ota install`.
2. **Repeater on USB** — connect any node running OTA firmware; *Start serving* sends `ota folder on` and the
   page answers its `mota-seeder` requests, so the node relays the package to the mesh. A package built while serving is offered with *Serve the new
   package*; until then requests, hand-over and progress stay on the served one. *Stop serving* ends
   the requests and the transfer (`ota folder off`, checked) and keeps the connection; *Start serving* goes on.
3. **Nodes to update** — paste public keys (full or ≥ 12 hex chars). The page sends `ota nudge <key> <mid>` on the
   node's console, re-sends until the node confirms (`OK nudged`) and repeats it (5 times, 2 minutes apart). With one
   target it stops when the mesh starts fetching blocks; with several it cannot see which node fetches, so all get
   every request. *Stop requests* only ends the repeats, not a transfer.

Arrow up / down in the console field brings back earlier commands (kept in memory until the page closes).

Each target acts only if it was set up once with `ota key add <your signer public key>` and
`ota config push trusted` (and installs by itself only with `ota config autoinstall trusted`; with `off` it
downloads and waits for `ota install`) — it checks the signature before it downloads anything, so no password is involved.
Keep the page open until the nodes have the update; *Disconnect* sends `ota folder off`, and so does closing the page
(best effort; the node also notices within about 45 s that nobody answers). After the computer slept the page sends
`ota folder on` again.

Or click **Hand over to the USB node**: the page sends `ota host <mid>`, the node copies the package into its
own flash (the page shows the copy from the READs it answers), verifies it and serves it itself; the page then
sends `ota host nudge <key>` for each target, and the computer can be disconnected (docs/ota_protocol.md §8.8).
The USB node needs firmware with `ota host` and must trust the signing key too.

Step-by-step guide for operators: [`docs/MeshCore_OTA_Push_Guide.pdf`](../../../docs/MeshCore_OTA_Push_Guide.pdf)
(source `docs/ota_push_guide/guide.html`, rebuilt with `python3 docs/ota_push_guide/build_pdf.py`).

## Build and test

```sh
python3 tools/mota/web/build.py                   # src/ + vendor/ -> mota_push.html (+ dist/ for tests)
python3 tools/mota/web/test/make_fixtures.py <fixtures>   # pip install detools==0.53.0 cryptography intelhex
node tools/mota/web/test/core.test.js <fixtures>  # .mota bytes vs motatool, seeder, wire parser, nudger
node tools/mota/web/test/page.test.js <fixtures>  # Playwright: whole page against a simulated node
```

`make_fixtures.py` writes small synthetic firmwares with an EndF trailer and the reference containers (`mt_*.mota`),
built with `motalib.py` + detools, not with the page's code.

## Third-party code (vendor/)

- `detools-js/` — bsdiff / CRLE / pack-size from detools-js 0.1.0 (MIT, Ahmet Ucar; bsdiff BSD-2 Colin Percival),
  in the browser adaptation from github.com/mikecarper/MeshCore. See `vendor/detools-js/LICENSE`, `NOTICE.md`.
- `lzma-js/` — LZMA-JS 2.3.2 compress build (MIT, Nathan Rugg; port of Igor Pavlov's public-domain LZMA SDK),
  with small marked changes for a 4 KB dictionary and lc/lp/pb 0 — see `vendor/lzma-js/NOTICE.md`.
- `noble-ed25519/` — @noble/ed25519 2.3.0 (MIT, Paul Miller), npm tarball SHA-256
  `92ef39271cdf5879b04654907d02697d034f92a52ec9aebc1b36d3cdb634154b`.
