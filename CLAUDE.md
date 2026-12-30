# CLAUDE.md — gjelsoe/MeshCore, Dev-PS19-LOTA branch

Context for Claude Code. This file covers the **OTA-over-LoRa** work on this branch (merged from vk496's
`feature/ota-lora` into the fork, then extended). The rest of the fork (packet filter, report engine,
cron, region flags, …) follows the same conventions below.

## Working conventions (from the maintainer)

- Chat may be in Danish; **code comments, docs and commit messages in English**.
- Practical, incremental changes over large refactors. Say plainly when something is untested on hardware.
- **Never push.** The maintainer pushes to GitHub himself when a change is ready.
- Deliver changes as **changed files with their paths** (zip) plus a **git bundle** on top of the pushed branch, not
  whole-repo packages. No patch file unless asked.
- Version strings: test builds are named `...-DEV-...`; `pio_endf.py` takes the first `N.N(.N)` in the string
  as the firmware version, and a string without one = 0 = unknown (versions are then not compared).
- This branch is a merge of upstream OTA work into the fork: fork files that both sides touch
  (`src/Mesh.cpp`, `src/Mesh.h`, `src/helpers/CommonCLI.*`, `platformio.ini`) must be **edited in place**,
  never replaced by an upstream copy (that silently drops fork changes). Files under `src/helpers/ota/` and
  `tools/mota/` are OTA-only and can be changed freely.
- OTA prefs persist through the fork's `ConfigSerializer` (`OtaPrefs` section in `CommonCLI.h`, keys
  `fetch install ckpt adv hops push host serve region air flf flb fls flc fla keys k0..k3`). A 32-byte key is
  stored as one hex entry per key
  (the serializer's token limit is 128 chars).

## Merged from MeshCore-Dev-PS18 (2026-11-14)

Dev-PS18 is a sibling branch (no filter/cron/report). Taken from it: Heltec RC52 variant
(`variants/heltec_rc52`, `boards/heltec-rc52.json`, no OTA enabled), INA228 sensor, companion `gps` /
`gps on|off|sync` commands + GPS power-saving profile, LocationProvider wake/sleep clamp, NV3001B display on
nRF52 (shared SPI), `PIN_GPS_EN` for the UART GPS reset pin, `Xiao_S3_WIO_NoGPS_repeater` env,
`ENABLE_USB_INTERFACE` on wio-tracker-l1, repeater: accept `TXT_TYPE_CLI_COMMAND`, `loop_detect` default
MINIMAL, FEM rx/tx gain defaults from `RADIO_FEM_RXGAIN`/`RADIO_FEM_TXGAIN`.
Kept the fork's version where Dev-PS18 has an older/simpler one: build.sh (newer rewrite + OTA target id),
`isTimeValid`/`_synced` clocks, `REGION_HIDDEN`, battery forwarding (`isForwardDisabled`), the repeater's line
editor, `SensorManager::powersaving_enabled`, FUNDING.yml (IoTThinks).

## Where things are

| What | Where |
|---|---|
| Spec (format v3, LoRa protocol, nudge §8.7, host §8.8, prev-delta + `serve delta` §8.9, region §8.10, airtime §8.11, fastlane §8.12, bootloader §12) | `docs/ota_protocol.md` |
| User guide (CLI) | `docs/ota_user_guide.md` |
| Command look-up page: update it with every change to `OtaCli.cpp` | `docs/ota_commands.md` |
| Engine (discovery, fetch, serve, swarm, one-shot/nudge, hosting, sources) — portable, no crypto | `src/helpers/ota/OtaManager.{h,cpp}` |
| Device glue: stores, gates (trust / nudge / fit / base), apply, self-serve | `OtaContext.{h,cpp}`, `OtaSelf.cpp`, `OtaApply.cpp`, `OtaStoreFlash{Esp32,Nrf52}.cpp` |
| Fastlane handshake (portable) / OTA airtime bucket / OTA region scope | `OtaFastLane.{h,cpp}` / `OtaAirtime.h` / `OtaRegion.h` |
| Autofetch fit verdict | `OtaFit.h` |
| Bootloader marker / bootloader image checks (codec 5) | `OtaBlInfo.h` / `OtaBlImage.h` |
| CLI (`ota …`) | `src/helpers/ota/OtaCli.cpp` |
| LZMA unwrap (codec 3), LzmaDec from 7-Zip 26.06 (public domain) | `OtaLzma.{h,cpp}`, `src/helpers/ota/lzma/` |
| LZMA check for codec 4; `lzma/ota_lzma.{c,h}` is byte-identical with the bootloader's copy | `OtaInplaceLzma.{h,cpp}` |
| Previous delta re-served (ESP32: running slot; nRF52: staging area) | `OtaTailSource.{h,cpp}` |
| USB folder seeder protocol (`FolderMotaStore`: only with `OTA_FOLDER_PULL`) | `MotaSeederProto.h`, `MotaSourceSerial.cpp`, `FolderMotaStore.cpp` |
| nRF52 flash layout (must match the bootloader byte for byte) | `OtaFlashLayout_nrf52.h`, `OtaBlInfo.h` |
| Mesh integration (loop: boot resume, host adopt, `host_step`, tail open, auto-install) | `src/Mesh.cpp` |
| Python reference (`.mota` build/verify, LZMA wrap) | `tools/mota/motalib.py` |
| EndF trailer post-build script (ESP32 `.bin`, nRF52 `.hex`; installs `intelhex` if missing) | `tools/mota/pio_endf.py` |
| Browser push page (single file, built from `src/` + `vendor/`) | `tools/mota/web/` → `mota_push.html` |
| Rust packager/seeder by vk496: **format 2 only**, refused by this firmware (use the push page) | github.com/vk496/motatool |

## Key design points

- **Format v3**: fixed 233-byte manifest, 8-byte merkle digests, signed `payload_hash`. Codecs:
  0 full, 1 detools sequential (CRLE), 2 detools in-place (nRF52), 3 = codec 1's patch wrapped in
  "LZMA alone" (lc0 lp0 pb0, 4 KB dict, real size in header bytes 5..12), 4 = codec 2's patch wrapped the same way,
  5 = nRF52 bootloader image. ESP32 installs 0/1/3. nRF52 installs 2, plus 4 and 5 when its bootloader's `MOTABLDR`
  marker says so (`ota self`: `codecs=0x34`); 5 only on repeater/sensor builds, only signed, and only installed by
  `ota install` / `ota update`. An older bootloader needs `ota install force`. Packagers pick the smaller of CRLE
  and LZMA.
- **Gates** (`OtaContext.cpp`): `ota_trust_gate` = signed + signer in `ota key` + signature verifies.
  `ota_manifest_gate` (nudge) = trust **plus** "a delta must be for this node's firmware". `ota_fit_check`
  (autofetch) = right base, not the image we run, not older. `ota host` uses the **trust gate only** —
  a hosted mota is for other nodes, so it must not require our base (bug found on hardware, fixed in 7f38ef9d).
- **`ota host <mid>`**: copies a signed mota from the attached folder into the fetch store
  (`OTA_HOST_STEP_BYTES` per main-loop pass), verifies like a download, serves it as origin; re-adopted at
  boot (re-verified + signer re-checked); the host's own update ends hosting; ≤ 512 blocks (proof scratch).
  `ota host nudge <pub>`: the host re-sends nudges (5 × 120 s, held while being fetched). RAM only.
- **Previous delta (ESP32)**: after a sequential/LZMA delta install, the container is still in the tail of
  the now-running slot; `TailMotaSource` serves it only if its `image_hash` equals the running image.
  Opened once the boot guard has confirmed the image. `ota status` shows `prev-delta:<mid>`.
- **`ota config serve delta`**: hide the node's own full image (not even its manifest) and don't re-seed full
  downloads; deltas, hosted motas and an attached folder are still offered. Default
  since 2026-12-23, set in `NodePrefs` **and** the `OtaContext` constructor (a node without a prefs file never syncs
  prefs). Saved prefs always contain `serve`, so nodes that saved any setting before keep `all`
  (nRF52: read as `delta`, it has no `serve all`).
  On nRF52 the container survives in the staging area until something new is staged. `ota prev off` stops serving it
  until reboot.
- **Swarm on the main channel**: fetchers keep blocks others asked for (`shared:n` in `ota status`), and hold their
  next request while a holder's fragment train is on the air (`OtaManager`, "fragment-train wait", §8.6). Active only
  once `set_packet_ms` was called, so tests that don't set it behave as before.
- **Fastlane**: operator-started transfers between two direct neighbours move to a side channel. Never autofetch.
- **Airtime**: `air` (main channel, 60 s burst cap) and `lane_air` (fastlane, default 100 % = no limit).
- **Serial seeder on the console port**: the page only writes console lines after an 800 ms quiet gap
  (the node drops console bytes while waiting for a seeder reply); replies are paced in 128 B slices and the
  node reads in 192 B chunks (`MOTA_SEEDER_READ_CHUNK`) because ESP32-S3 HWCDC has a 256 B RX buffer.
- **nRF52 apply** needs the patched OTAFIX bootloader (`apply_abi 3`, journal feature). `ota status` shows
  `bl:NONE | apply | apply+resume`. Stock OTAFIX = `bl:NONE` (relay/serve/host only, install refused before
  reboot). The `mota`/`feature-ota-delta-apply` bootloader branches have `apply_abi 2` → refused for v3.
- **Firmware inputs** for deltas must be OTA builds with an EndF trailer: ESP32 `firmware.bin`; nRF52
  `firmware.hex`, the build's `.uf2`, or the DFU `.zip` (same image; the page reads all three). Official
  release files have no EndF and cannot be a delta base.

## Build and test

Native OTA tests (no hardware). With PlatformIO and network: `pio test -e native -f test_ota`.
Offline, the same sources build with g++ + googletest (see `[env:native]` `build_src_filter` in
`platformio.ini` for the list; compile `detools.c` and `lzma/LzmaDec.c` as C). Suites:
`test_ota_core` (transfer, swarm, fragment trains, nudge, host, tail, serve modes, airtime, folder link, fastlane),
`test_ota_store_esp32` (the ESP32 slot store on a RAM partition, `test/mocks/esp_partition.h`),
`test_ota_store_nrf52` (the nRF52 staging store on RAM mapped at the flash addresses, Linux only),
`test_ota_bootguard` (the ESP32 rollback of an update on trial),
`test_ota_blimage` (bootloader images), `test_ota_flashplan` (nRF52 layout),
`test_ota_lzma` (unwrap vectors from `tools/mota/gen_lzma_vectors.py`).

Web page:
```sh
python3 tools/mota/web/build.py                                # -> mota_push.html
node tools/mota/web/test/core.test.js <fixtures>              # .mota bytes vs motatool, parsers, nudger, handover
node tools/mota/web/test/page.test.js <fixtures>              # Playwright E2E against a simulated node
```
Make the fixtures dir with `python3 tools/mota/web/test/make_fixtures.py <fixtures>` (motalib.py + detools 0.53: motatool
writes format 2). The tests write `js_*.mota` / `page_lzma.mota` there for cross-checks with `motalib.py verify`.

Practice used on this branch: for each fix, add a test that fails on the old code (mutation check),
and say which parts were only syntax-checked (ESP32/nRF52 glue can't be compiled without the platforms).

## Status

Verified on hardware: page → nudge → delta → install on Heltec V4 (codec 3) and T096 (codec 4); bootloader update
over OTA on T096 (0.9.2 → 0.9.3); a delta over several hops; fastlane between two Heltec V4 (55 blocks in ~2 min at
SF7); power loss during an nRF52 delta install (older journal bootloader); autofetch of the prev-delta from a
confirmed ESP32 node; an interrupted download continued later.

Also verified: two nodes of the same board type fetching the same delta at the same time keep up with each other
(maintainer, 2026-12-23).

Not yet verified on hardware: more than two fetchers, and several holders of the same delta within range of each other
(see "Changes 2026-12-23"); bootloader refusals (same again, other board, older / `install force`); power loss during a
codec 4 install with the new bootloader; high staging with a delta > 86 KB on nRF52; everything in "Changes
2026-12-23" below.

## Fastlane: stays in use after interruptions 2026-12-30 (host-tested only)

- A tester's transfer went back to the main channel halfway. An attempt that brought >= 4 blocks now gives the 3 attempts back.
- After a reboot the resumed download counted as automatic, so never on the lane. `markOrigin()` keeps `OPER` in the
  manifest's `approval` field of the unfinished copy (set at the start and at checkpoints, `FF` again before `finalize()`).
  `operator_started()` is for the lane only; `operator_fetch()` and the install consent stay RAM only, as before.
- Both are decided by the fetcher: it needs this firmware, the seeder does not.

## `ota config hops 0` also covers own packets 2026-12-30 (host-tested only)

- Each relay goes by its own `hops`, so a node with 0 still had its OTA relayed by neighbours with the default 3.
  `sendOtaFlood()` now sends zero-hop (direct, empty path) when the limit is 0. Older OTA firmware receives this
  as usual and does not relay it, so only the node with `hops 0` needs the fix.
- Answers from a neighbour with `hops` > 0 are still floods. With `hops` >= 1 each relay's own limit still decides.

## Push page: Stop serving, command history 2026-12-30 (browser-tested against a simulated node only)

- *Stop serving* sends `ota folder off` as a `CheckedCommand` and answers reads until it is confirmed; after 3 s it stops
  answering, so a link that is never quiet cannot block it. A typed `ota folder off` has the same effect on the page.
- A hand-over in progress ends too: the node's copy fails because its reads fail. A finished one is left alone (`ota host drop`).
- The command history is not stored (a command can hold a password).

## Fastlane: new attempts after a corrected setting 2026-12-29 (host-tested only)

- Seen on hardware: SF5 on the fetcher, SF7 on the seeder. The 3 attempts went to "settings differ" and correcting the
  preset did not help before a reboot. Now `set_preset()` and a new download give new attempts, and that refusal uses
  none (asked every 5 min after the third). `ota config fastlane` shows `not used: <why>` (`why_not()`).

## nRF52 repeaters use -Os 2026-12-29

- `arch/nrf52/pio_repeater_os.py`, a `pre:` script in `[nrf52_base]`, swaps the platform's `-Ofast` for `-Os` in every env
  that builds `examples/simple_repeater` (bridges included). The other roles stay on `-Ofast` for now (maintainer's choice).
  `pio project config` does not show it; the build prints a line. An env with its own `extra_scripts` must include
  `${nrf52_base.extra_scripts}`.
- Real builds by the maintainer, T096 repeater, GCC 14.2: 581,232 -> 429,324 B. `-Oz` gives the same code. GCC 15.2 gains
  nothing at `-Os` (429,328 B) and is 7.7 KB larger at `-Ofast`.
  So the toolchain is pinned to exactly 14.2 (`1.140201.0`, no `^`).
- `-Ofast` also turned on `-ffast-math`, where the compiler may assume there are no NaNs. `-Os` has normal float rules.
- A delta from an `-Ofast` build to an `-Os` build is ~196 KB, over the 155,648 B of room: USB/Bluetooth once per repeater.
- The env names are unchanged, so the OTA target ids are too.
- The T096 test build boots; radio, display and an OTA install at `-Os`, and the other boards' repeaters, are not tested yet.

## Clean-up 2026-12-29 (host-tested only)

The maintainer's choices from the feature inventory; tag `lota-backup-2026-12-29` is the state before it.

- Behind a define, off by default: `OTA_FOLDER_PULL` (`ota get <#> folder [validate]`, also the answers to
  `OTA_GET_LEAVES`) and `RADIO_MODE_TEST` (`fltest`, repeater). `[env:native]` sets the first so the tests cover it.
- Removed: `ota dev`, codec 2 installs on ESP32, the RAM-staged ESP32 install (`ENABLE_OTA` now needs `OTA_FLASH_STORE`),
  `OtaTrace`, `BlockBitmap.h`, the WiFi companion's ports 5001 (motatool folder) and 5002 (`ota` console).
- nRF52 has no `serve all` (`OTA_SELF_IMAGE` 0): `ota_serve_self()` only checks the EndF there, no leaves in RAM.
- With `OTA_FOLDER_PULL` the folder destination comes with `ota folder on` (it came with port 5001). No host answers the
  capture requests today.
- ESP32 companions have no OTA any more: port 5002 was their only `ota` command line. Same `pre:` script as nRF52, now also
  in `[esp32_base]`. Own commit: revert it to get OTA back there (it then needs a new command line).

## A source that offers nothing any more 2026-12-29 (host-tested only)

- Seen in a tester's log: `OTA_QUERY` repeated without an answer. A beacon with `n_motas` 0 was ignored, so a node went on
  asking for the old offer (up to 6 queries in ~16 min). `sourceIsEmpty()` drops the pending query and
  `retryDiscovery()` skips the source. It stays in the list on purpose: `queryAll()` (operator commands, a parked
  transfer) still asks it, its next beacon with an offer may get lost. `ota ls` keeps listing its old motas (with their age).

## nRF52: no OTA in companions, 640 KB workspace 2026-12-28 (host-tested only)

- nRF52 companion builds have no OTA (updated over USB). `tools/mota/pio_companion_no_ota.py`, a `pre:` script in
  `[rak4631_hw]` and `[rak4631]`, takes the defines, `helpers/ota` and the EndF trailer out of every env that builds
  `examples/companion_radio`. `pio project config` still lists `ENABLE_OTA` for them; `gen_targets.py` skips them.
  ESP32 companions followed on 2026-12-29. The low staging layout stays: room server, kiss modem, terminal chat and nodes with an
  older bootloader or firmware use it.
- The push page builds in-place deltas with a 640 KB workspace (`NRF52_INPLACE_MEMORY` / `MOTA_NRF52_INPLACE_MEMORY`,
  0xA0000; was 0x98000). Near the workspace size the old code is overwritten before it is read, and the delta grows: a real
  T096 update (614,148 -> 619,364 B) went from 24 to 12 blocks. App and bootloader read the size from the patch, so
  fielded nodes take it. Price: room for the delta is 155,648 B high / 53,248 B low (4 KB less on S140 v7).

## Code review 2026-12-27 (host-tested only)

- `msg` buffers for `apply_fetched()` / `ota_apply_*` are `OTA_APPLY_MSG_MAX` (160). They were 100 in `Mesh.cpp`; the
  success message of a bootloader update is 120.
- `endRequest()` ends an operator request or nudge completely (target, mid, install intent). A refused `ota get` used to
  leave the target set: any image for it was then fetched, with autofetch off and without the fit check.
- A nudge does not interrupt a live `ota get` / `ota update`; a request whose manifest never comes expires (nudge 10 min,
  operator 1 h).
- Flash stores: `begin()` wipes the header of every older container. A smaller one lies higher, `reopen()` found it first,
  and an interrupted larger download started over after a reboot.
- ESP32 store: a refused `plan_layout()` changes nothing. `set_locked_store()`: no fetch into the rollback slot while the
  boot guard's trial runs; boot resume and `host_adopt` wait for its end.
- `rescanStep()`: after a refused manifest the rest of the catalog is tried (the unfit list is as long as the catalog).
- `park()`: a transfer without a source stops after 30 unanswered requests, keeps its blocks, goes on when offered again.
  It resumes from RAM, not through `reopen()` (that only knows the last checkpoint).
- `ota update <mid>` / a nudge takes this board's bootloader image at the first try and nothing for another target.
- nRF52 autofetch skips full images. A waiting automatic download is only replaced by a better one (`betterThanStaged()`:
  trusted signer first, then version).
- Second check of the two above: a request for another mota never passes to the parked one, nor its install consent;
  a nudge neither weakens an operator request nor adds install to one, `ota update` takes over a nudge for the same mota;
  in a catalog reply the newest mota goes first, in any row order, then the parked one (at once if the newer is refused,
  `_park_offered`), then the same version. Autofetch never writes into a folder store (`can_hash_payload()`). Trust of what the store holds
  is judged again after a resume and after `ota key add|rm` (`refreshTrust()`, at the tick: needs stack).
  `set_meta_size()` is asked before `begin()`. While an approved install waits for its reboot the store is locked.
- `ota update <mid> fetch` (do not install) is kept per mota (`holdBack()`, the last 4): a nudge for another mid overwrote
  the request, and `autoinstall` then installed it. Only the operator lifts it: `ota update <mid>`, or `ota cancel`
  (forgets all of them); `ota install` installs in spite of it.
- Train and serve windows are start + duration (a signed deadline looked valid again after 25 to 50 quiet days).

## Push page + bootloader review 2026-12-27 (host-tested only)

- Page: `pkg` (built from the form) and `live` (what the USB node serves) are separate; requests, hand-over and progress
  use `live`. A changed input or key drops `pkg`; inputs are locked during a build.
- `SeederCore` refuses a READ until its list was DESCRIBEd: after a switch the node may still ask for the old package.
- `Nudger`: a payload READ only says that some node fetches, so it stops early only with one target. It finishes when
  the last request had its `retryMs`.
- A node serves folder / hosted motas of at most 512 blocks (`OTA_PROOFGEN_SCRATCH`), so no full ESP32 image from the page.
  nRF52 has no full installs at all. The page says so instead of building or serving them.
- `WireParser`: "MS" in console text is only a request when a valid op follows; lines are decoded as UTF-8.
- Bootloader marker: `release` (offset 18, was reserved) = `-motaX.Y.Z` of the tag as `X<<8|Y<<4|Z`, 0 = unknown (all
  before mota3.2.4). `ota_bl_older()` compares it when `bl_version` is the same.
- Bootloader journal from mota3.2.4: magic `MJN2`, written last, one word per step (nRF52840 nWRITE = 2). `MJNL` is ignored.
- ESP32 boot guard: an update that reset before the core marked it valid (slot state ABORTED) counts as failed. It looked
  like a USB flash, so a repeated nudge or autofetch could install it again.
- ESP32 boot guard: firmware flashed over USB into the trial slot (app0) is recognised by the SHA-256 at the end of the
  ESP image and ends the trial; it could be rolled back. The digest has its own NVS key: `st` must keep its size, older
  firmware drops a longer one (and with it the rollback mark).

## Changes 2026-12-23 (host-tested only)

- Main channel: fragment-train wait; `shared:n`; at most 60 s of saved-up OTA airtime in one go.
- Two fetchers at once (seen on hardware: one progressed, the other stayed on "downloading"; reproduced in a 3-node
  simulation): overheard blocks are kept wherever they lie in the image; a queued request is recalled when a train
  starts; the random spread lasts 5 min after a peer was heard. Flash stores: blocks in any order (ESP32 blanked a
  page it returned to; nRF52 blanked a partly filled page after a reboot-resume), checked on the host with RAM flash.
- More than two nodes (seen only in a simulation where any overlap loses the packet, 1 to 10 fetchers): retries of
  REQ / REQ_PROOF / GET_MANIFEST are randomly spread, else nodes that lost the same packet retried in step for good;
  holders of the same mota take turns (`answerDelay()`, §8.6), else two or more nodes offering the same prev-delta
  answered on the same instant and a third node never got it.
- A node put back to the old version did not autofetch (seen on hardware; `ota pull` worked): it had marked the update
  as failed (`[skipped: failed here]`). `ota boot clear` forgets the mark; an ESP32 flashed over USB during the trial
  no longer sets it (the boot partition tells a USB flash from a bootloader fallback). On nRF52 the mark is the staged
  copy with its approval used up and our firmware as base, which a USB flash back to the base also looks like.
- Such a node could also miss the update because holders beacon once a day. Holders now answer the boot burst of another node (`noteBeacon()`, §8.1), and a node
  that starts to offer its prev-delta sends a burst instead of one beacon. A confirmed trial clears an earlier
  rollback mark of the same update (`accept_mid()`; a rolled back update is never autofetched, by design).
- A node switched on in the middle of another node's transfer (simulated): in about half the runs it never heard of the
  update. It now joins a transfer it hears (`noteHeardMota()`, §8.1): `OTA_DATA` names the mota, the manifest decides.
  GET_MANIFEST retries wait for the end of a fragment train.
- B takes over from A for C (A switched off mid-transfer): verified on hardware by the maintainer, 2026-12-23.
- Autofetch: switching it on asks all known sources again; `ota ls` shows `[skipped: <why>]`.
- Fastlane: first PING after 0.8 s (the seeder follows 600 ms after the fetcher); `BACK?`; one neighbour's refusal
  neither stops the REQ repeats nor blocks the next attempts; a busy seeder answers "busy" (it was silent);
  `ota config fastlane airtime <pct>` (pref `fla`).
- `ota prev [off]`; `ota install force`; an older bootloader is refused by the app (the bootloader does not check).
- Folder link: an idle folder is probed every 30 s (`SerialMotaSource::keepalive`), so a closed page or pulled cable
  detaches it within ~45 s; the page sends `ota folder off` on close and re-attaches after the computer slept.

## Review 2026-11-14 (fixed)

- **Trailer lost on a reboot-resume**: the flash stores keep the 5-byte trailer in RAM until `finalize()`;
  `resumeStaged()` now puts it back, else a resumed download ended without a trailer in flash (nRF52
  `mota_parse` in apply and the bootloader refuse that). A complete container that still has its trailer is
  adopted **without** re-flashing (was: meta + last sector rewritten on every adopt, e.g. a hosted mota at
  each boot). ESP32 `reopen()` loads the delta trailer from flash so this can be detected.
- **A refused probe forgot the staged download**: a fetch that ends at its manifest (gate / fit / codec /
  never arrived) left `IDLE`/`FAILED` with a clobbered fetch id even though the store still held a completed
  download (waiting for `ota install`) or a hosted mota. `endManifestPhase()` restores it
  (`probe_refused()`/`probe_mid()` name the refused one; `ota status` shows both).
- `ota pull` refuses while hosting/importing (it used to clear the store first and end hosting silently, or
  break a running import while replying "OK pulling"); `ota update` refuses during an import.
- LZMA reader: any no-progress decode step fails instead of possibly spinning inside `ota install`.
- `ota_self_firmware()` is cached (ESP32 scanned the whole app partition, nRF52 re-hashed the body, on every
  `ota status` / gate / fit check).

- **Autofetch skips a FULL image of the node's own version** (`OtaFit.h`, `FIT_SAME_VERSION_FULL`): with
  `autofetch any`, two same-version nodes with different builds each downloaded the other's ~1 MB self image.
  A same-version delta with our base still fits; `ota get` / `ota update` / a nudge are not affected. Side
  effect: a same-version full download interrupted by a reboot is not resumed at boot (`ota get` again resumes).
- **Dead folder link** (`SerialMotaSource::dead()`): after 4 unanswered transactions and 5 s without any
  answer the source fails fast (one probe per 15 s) and the mesh loop detaches the folder, re-announces and
  prints `OTA folder detached: ...` on the console. The push page re-sends `ota folder on` when it sees that
  line (max 3 times). Before, every peer request blocked the loop up to 600 ms per serial transaction, forever.
- Push page: replies up to 240 bytes go out in one write (no timer between slices), so serving does not
  stall when the browser tab is hidden (timers are throttled to ~1/s there). Not verified on hardware.

- **Garbled console commands** (seen on hardware: `ota folder on` -> `Unknown command`): stray bytes in the
  node's line buffer (e.g. a seeder reply that arrived after the node stopped waiting) end up in front of the
  next command. The page checks `ota folder on` (`CheckedCommand`): re-sent when the reply right after its echo
  is `Unknown command` or no `OK folder attached` comes within 5 s, max 3 tries; a re-send starts with a lone
  `\r` so the junk becomes its own line. `Handover` does the same for `ota host <mid>` (twice
  `Unknown OTA command` = no `ota host`). Consoles (repeater/room server/sensor) ignore an empty line; room
  server and sensor now stop reading at `\r` (one line per pass) like the repeater.

## Open items

- Autofetch looks at the catalog again only when a beacon digest changes or after a refusal, not after a finished
  download: a newer mota listed behind the one it took waits until then.
- A waiting download whose install was refused still keeps out another build of the same version (`ota cancel` helps).
  Without a version (0) nothing replaces it automatically either.
- What `ota update <mid> fetch` said (`fetch_only()`) is RAM only: after a reboot, autofetch + `autoinstall` may adopt and
  install the same mota.
- A host cannot install the mota it hosts (`ota install` refuses; `ota host drop` clears it).
- `host_mid` stays in prefs after hosting ends on its own (harmless: adopt re-verifies; cleared by
  `ota drop` / `ota host drop`).
- ESP32: `serve delta` still computes and keeps the self-serve leaves/proof buffers (~2 x 8 B per KB of image).
- `finishTransfer()` skips the merkle-root check above 512 blocks (payload_hash still checked; per-block
  proofs were checked during the download).

- Sender crash seen once (`assert spinlock_acquire`, Guru Meditation) — waiting for a backtrace decoded
  with `monitor_filters = esp32_exception_decoder` and the matching `firmware.elf`.
- Hosted mota is not dropped automatically when the host itself is reflashed over USB (idea: remember the
  host's body hash when hosting starts; don't re-adopt after a different firmware boots).
- Possible: install/download time window for automatic updates (operators always bypass it).
- Possible: small random TX delay for origin OTA answers on multi-hop links (hidden-node collisions).
- With only refusing (or no) fastlane neighbours an attempt holds the block requests ~15 s, up to 3 times.
- Every repeater in range relays every OTA packet (up to `hops`) and pays for it from its own airtime share, also
  when all nodes hear each other. In a 3-node simulation that about doubles the time. Idea: don't relay a packet
  whose relayed copy was already heard, or DATA for a fetch where every known fetcher is direct.
