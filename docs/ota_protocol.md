# MeshCore OTA — `.mota` container & LoRa protocol

This is the **single source of truth** for MeshCore's over-the-air firmware update system ("mOTA"). It is
written for developers who want to implement an interoperable peer (server, fetcher, relay, or host tool)
in another codebase or project. Everything below is implemented and hardware-verified in this repository;
where a section names a source file, that file is the authoritative reference for byte-level details.

> **Credit.** The OTA system described here is vk496's work (Valentin Kivachuk Burda): the `.mota` container,
> the LoRa protocol, the firmware side and the original host tool `motatool` come from his MeshCore branch
> [`feature/ota-lora`](https://github.com/vk496/MeshCore/tree/feature/ota-lora) and his pull request to
> MeshCore; the nRF52 in-place apply comes from his `feature/ota-delta-apply` bootloader branch. Format 3, the
> browser push page and the later fixes in this fork are built on that work.
>
> mikecarper has developed vk496's bootloader branch much further in parallel ([`mikecarper/Adafruit_nRF52_Bootloader_OTAFIX` `feature/ota-delta-apply`](https://github.com/mikecarper/Adafruit_nRF52_Bootloader_OTAFIX/tree/feature/ota-delta-apply): QSPI, SD and hybrid
> staging, bootloader updates, Bluetooth DFU recovery, many boards). That bootloader and the OTAFIX bootloader
> this fork uses are separate developments and **not compatible**: both use the `MOTABLDR` magic, but byte 12
> (storage flags there, features here), GPREGRET `0x6B` (install a bootloader there, high staging here),
> GPREGRET2 and the bootloader-update package differ. This firmware treats a marker without codec bit 4 (which
> that fork never sets) as foreign: features ignored, low staging, plain in-place deltas only (`ota self`:
> "other OTAFIX fork").

> **Just want to update your node?** See the plain-language [OTA user guide](ota_user_guide.md) — this
> document is the technical/wire specification.

**Design goals**

- Distribute firmware over LoRa as a **self-verifying, resumable, BitTorrent-style block transfer** that
  survives reboots and never auto-applies without explicit consent.
- **Trustless transport / relay:** any node may carry or relay any block; integrity is content-addressed
  against a signed merkle root, so a relay need not be trusted and never needs the signing keys.
- **Lowest priority, always:** OTA traffic is enqueued behind all mesh traffic — "eventually upgradable".
  A busy node delays OTA indefinitely rather than competing with real traffic.
- **Portable:** the engine (`src/helpers/ota/OtaManager`) is Arduino/radio/crypto-free and host-testable,
  so the same logic drives a device, a simulation, or a third-party implementation.

**Source map** (all under `src/helpers/ota/` unless noted)

| Concern | File |
|---|---|
| Constants, enums, flags | `OtaFormat.h` |
| Container/manifest parse | `MotaContainer.{h,cpp}` |
| Merkle tree + proofs | `MerkleTree.{h,cpp}` |
| EndF self-identity | `FirmwareInfo.{h,cpp}` |
| Wire message codec | `OtaProtocol.{h,cpp}` |
| Session engine (serve+fetch+discovery) | `OtaManager.{h,cpp}` |
| Multi-mota / folder relay | `OtaSource.h`, `MotaSourceSerial.{h,cpp}`, `MotaSeederProto.h` |
| Staging stores | `OtaStore.h`, `OtaStoreFlashNrf52.*`, `OtaStoreFlashEsp32.*` |
| Apply | `OtaApply.*`, bootloader `Adafruit_nRF52_Bootloader_OTAFIX` |
| Device glue (CLI/context) | `OtaCli.cpp`, `OtaContext.h` |
| Host tooling | `tools/mota/web/mota_push.html` (browser: build/sign format 3, serve over USB serial, nudge, hand over); `tools/mota/` (Python reference lib `motalib.py` + build/test glue). The standalone [`motatool`](https://github.com/vk496/motatool) is still format 2 and does not interoperate with this firmware. |

---

## 1. Conventions

- **Endianness:** all multi-byte integers are little-endian unless stated.
- **Hashes (multihash):** the hash family is declared once per manifest via `hash_algo` =
  `0x12` = **SHA-256** (the [multihash](https://github.com/multiformats/multihash) code for sha2-256).
  Truncations used:
  - `sha2-256:4` — first 4 bytes of the SHA-256 digest. Only as short *identifiers*: `manifest_id` (= the
    first 4 bytes of `merkle_root`), the discovery `set_digest`, `target_id`. Never as a security check.
  - `sha2-256:8` — first 8 bytes. Merkle leaves, internal nodes, root and proofs (`OTA_HASH_LEN`), and the
    base-firmware identity (`base_hash`, `EndF.body_hash`). (v2 used `:4` for the merkle tree: a block whose
    4-byte leaf matched could be forged with ~2^32 hashes, passed its proof, and was re-seeded swarm-wide.)
  - `sha2-256:32` — full digest. The image security anchor (`image_hash`) and `payload_hash`.
  Digests are stored **bare** (just the truncated bytes); the family is implied by `hash_algo`.
- **Signatures:** Ed25519 (RFC 8032), 64-byte detached signature, 32-byte public key.

**Reference constants** (`OtaFormat.h`):

| Name | Value | ASCII / note |
|---|---|---|
| Container `MAGIC` | `6D 4F 54 41` | `mOTA` |
| Container `TRAILER` | `76 6B 34 39 36` | `vk496` |
| `EndF` marker | `45 6E 64 46` | `EndF` |
| `hash_algo` (sha2-256) | `0x12` | multihash code |
| `format_ver` | `0x03` | this spec |
| `OTA_PROTO_VER` | `0x03` | LoRa protocol version in `OTA_ADV` / `OTA_HAVE` (§8.1) |
| `OTA_HASH_LEN` | `8` | merkle digest length (sha2-256:8) |
| `approval` = not approved | `FF FF FF FF` | erased NOR word |
| `approval` = approved | `41 50 52 56` | `APRV` |
| `approval` = not approved, started by an operator | `4F 50 45 52` | `OPER`: only in the local copy of an unfinished download (§8.12) |
| `MFLAG_FULL` | `0x01` | flags bit0 |
| `MFLAG_SIGNED` | `0x02` | flags bit1 |
| `CODEC_FULL` / `_SEQUENTIAL` / `_INPLACE` | `0` / `1` / `2` | §5 |
| `PAYLOAD_TYPE_OTA` | `0x0C` | MeshCore packet type (`src/Packet.h`) |
| `MAX_PACKET_PAYLOAD` | `184` | usable bytes per packet (`src/MeshCore.h`) |
| Default block size | `1024` | `block_size_log2 = 0x0A` |
| OTA TX priority | `250` | lowest (`OTA_TX_PRIORITY`, `src/Mesh.h`) |

---

## 2. Firmware image & the `EndF` trailer

Every OTA-capable build appends a fixed **56-byte** `EndF` trailer to its flashed image so a running node
can discover its own size **and self-describing identity** on any MCU (no linker symbols needed). Every
field is always present at a constant offset. Implemented by `FirmwareInfo.cpp`; appended at build time by
`tools/mota/pio_endf.py` (post-build hook).

```
flashed image = BODY (image bytes) || EndF trailer
EndF trailer (fixed 56 bytes):
  off 0   4   "EndF"        45 6E 64 46
  off 4   4   body_len      uint32 LE — length of BODY (excludes the whole trailer)
  off 8   8   body_hash     sha2-256:8 of BODY
  off 16  4   fw_version    uint32 LE, packed MAJOR<<24|MINOR<<16|PATCH<<8|pre  (0 = unknown)
  off 20  4   target_id     uint32 LE — sha2-256:4(pio_env): hardware + role + partition (fetch routing)
  off 24  32  hw_id         NUL-padded ASCII hardware tag (brick-safety), e.g. "RAK4631" ("" = unknown)
```

- **Self-describing identity.** `pio_endf.py` computes `target_id` from the PlatformIO env name itself (so
  it's correct even without `build.sh`'s `-D MOTA_TARGET_ID`), `hw_id` from `MOTA_HW_ID`, and `fw_version`
  from `FIRMWARE_VERSION`. The device reads them back (`ota_self_firmware()`), so a node's advertised
  identity is correct regardless of how it was built — and the packaging tool reads them straight from a raw
  `.bin` (no `--target-env`/`--fw-version` flags, no reliance on filenames; §9, §13). A dev build with no
  dotted version simply carries `fw_version = 0` / empty `hw_id` (= unknown) — still a full 56-byte trailer.
- **Size discovery:** scan flash from the partition top downward for the `EndF` marker; the byte before it
  is the last BODY byte (the trailer is always 56 bytes). See `ota_self_firmware()`.
- **Delta base matching:** a node's `body_hash` is read directly from its own `EndF`; a delta's `base_hash`
  (§5) must equal it. `body_hash` is over BODY only.
- **No circularity:** `EndF` hashes only the BODY, never itself.

The "reconstructed image" referenced by the manifest is the full `BODY || EndF` (what gets flashed).

> **Implementer note:** the bootloader (and any non-Arduino consumer) MUST locate the body extent by
> scanning for `EndF`, never by trusting a stored size — see the bootloader contract in §12.

---

## 3. The `.mota` container

The distributed form (host-built, wire-transferred). Parsed by `mota_parse()` in `MotaContainer.cpp`.

```
off            size   field
0              4      MAGIC = 6D 4F 54 41
4              4      MOTA_TOTAL_SIZE  uint32 LE — total container bytes (incl. manifest, leaves[],
                                       payload, trailer). Lets a node pre-reserve staging and compute
                                       write_start = staging_region_end − MOTA_TOTAL_SIZE.
8              M      MANIFEST         (§4; M = 233 fixed + leaves[], 8*BC; no length field — BC from payload_size)
8 + M          P      PAYLOAD          (payload_size bytes; delta or full image)
8 + M + P      5      TRAILER = 76 6B 34 39 36
```

`MOTA_TOTAL_SIZE = 4 + 4 + M + P + 5`. The manifest `M` **includes** `leaves[]`; the manifest-minus-leaves
prefix (`mfl`, sent over the wire as `OTA_MANIFEST`) is `[8, leaves_off)`.

**Staged (in-flash) form.** Written bottom-aligned so `TRAILER` ends at `staging_region_end`. Identical
bytes, except the device mutates two regions in place (both NOR-safe, no re-erase): the `leaves[]` slots
(filled as blocks arrive — §7) and the 4-byte `approval` field (on owner consent — §4.2). Everything else
is immutable.

---

## 4. The manifest

**Fixed layout.** Every field sits at a constant offset and is always present — `base_hash`,
`signer_pubkey` and `signature` are zero-filled when not applicable (a full image / an unsigned container).
Only `leaves[]` is variable (one 8-byte hash per block). So the manifest-minus-leaves (`mfl`) is **always
233 bytes** and the parser is plain offset reads — no conditionals. Parsed by `mota_parse_manifest()`.

```
off  size   field            notes
0    1      format_ver       = 0x03
1    1      flags            bit0 FULL (0=delta/partial, 1=full image); bit1 SIGNED; bits2-7 reserved 0
2    1      hash_algo        0x12 = sha2-256
3    4      target_id        device/arch/role discriminator (§9)
7    4      fw_version       MAJOR<<24 | MINOR<<16 | PATCH<<8 | pre   (comparable uint32)
11   4      image_size       size of the reconstructed image (BODY||EndF)
15   4      payload_size     PAYLOAD bytes in this container
19   1      block_size_log2  e.g. 0x0A = 1024
20   8      merkle_root      sha2-256:8 over PAYLOAD blocks (§6); its first 4 bytes are the manifest_id
28   32     image_hash       sha2-256:32 of the reconstructed image — SECURITY anchor
60   32     payload_hash     sha2-256:32 of PAYLOAD — checked before a download is COMPLETE / re-seeded
92   1      codec_id         0=full/raw, 1=detools-sequential, 2=detools-in-place, 3=detools-sequential+LZMA, 4=detools-in-place+LZMA
93   32     hw_id            NUL-padded ASCII hardware tag (e.g. "RAK4631"); same tag => bootable-compatible.
                             SIGNED. Applier refuses a mismatch (brick-safety); empty on either side = skip.
125  8      base_hash        sha2-256:8 of the BASE image's BODY (== that build's EndF.body_hash). 0 if FULL.
133  32     signer_pubkey    Ed25519 public key. 0 if not SIGNED.
165  64     signature        Ed25519 over manifest[0, 165). 0 if not SIGNED.
229  4      approval         FF FF FF FF = not approved; 41 50 52 56 ("APRV") = approved
--- end of manifest-minus-leaves: mfl = 233 (constant); leaves_off = 8 + 233 = 241 in the container ---
233  8*BC   leaves[]         BC = ceil(payload_size / 2^block_size_log2). sha2-256:8 each (the only variable field)
```

The signature always covers `manifest[0, 165)` (the head + `base_hash` + `signer_pubkey`). `approval` is
outside the signed region so it can be flipped in place on consent without breaking the signature.

Manifest-minus-leaves size (`mfl`) is a constant **233 bytes** for every container (full or delta, signed
or unsigned). At 233 bytes the manifest exceeds one packet, so `OTA_MANIFEST` is always sent multi-fragment
(§8.4, 2 fragments) and reassembled by the fetcher.

### 4.1 Signed region

`signature` covers manifest bytes `[0, 165)` — the head + `base_hash` + `signer_pubkey`. It does **not**
cover `approval` or `leaves[]`:

- `leaves[]` are verified against the signed `merkle_root` (§6), so they need no separate signature.
- `approval` is device-local consent (§4.2), deliberately outside the signature.

### 4.2 The `approval` field

- Distributed and **forced on ingest** to `FF FF FF FF` (a peer can never pre-approve).
- The local owner's `ota applydelta` writes `41 50 52 56` (`"APRV"`) — a single NOR-safe write (only clears
  bits from the erased word). Any partial/other value reads as not-approved (fail-safe).
- Bound to this image (lives in this `.mota`'s manifest, re-erased when a new `.mota` is staged).
- A **consent** marker, not a security primitive. Authenticity = `signature` + `image_hash` + `hw_id`.

---

## 5. Payload, codecs & delta base

`PAYLOAD` is either the full reconstructed image (`FULL`) or a delta (`!FULL`).

| `codec_id` | Meaning | Used by |
|---|---|---|
| 0 | full / raw | PAYLOAD = reconstructed image (`BODY‖EndF`). ESP32 A/B (and any board for a full image). |
| 1 | detools **sequential** | random read of base + sequential write of result → ESP32 A→B inactive slot. |
| 2 | detools **in-place** | bounded scratch; rewrites the app region in place → nRF52 single-slot. |
| 3 | detools **sequential + LZMA** | codec 1's CRLE patch wrapped in an "LZMA alone" stream → ESP32 A/B. |
| 4 | detools **in-place + LZMA** | codec 2's CRLE patch wrapped the same way → nRF52, bootloader with codec 4. |
| 5 | **bootloader image** | full only: 3 zero bytes + the nRF52 bootloader region (40 KB) → repeater/sensor, bootloader with codec 5. |

For deltas, `base_hash` = the base build's `EndF.body_hash` (sha2-256:8 of its BODY). A node applies a
delta only if `base_hash` matches its own `EndF.body_hash`. After applying, the result MUST hash
(sha2-256:32) to `image_hash` before it is booted — the hard security gate.

**A fetcher only requests firmware it can apply.** Each node declares the codec(s) it can apply
(`set_apply_codec`/`_codec2`/`_codec3`): ESP32 accepts `full` + `sequential` + `sequential+LZMA`, nRF52 accepts
`full` + `in-place` (+ `in-place+LZMA` when its bootloader's `codec_mask` has bit 4). `CODEC_FULL` is always acceptable. A `.mota` with an unsupported codec is rejected at
discovery time, before any blocks are requested.

**Codec 3 (LZMA wrapper).** When code moves (almost every real change), bsdiff's diff stream is full of small
"address" differences that CRLE cannot shrink; LZMA can — a measured Heltec V4 update that added a driver went
from 225 to 49 blocks (229,567 → 49,988 B). The payload is an *LZMA alone* stream: byte 0 = props
(`lc=0 lp=0 pb=0` → 0x00), bytes 1–4 = dictionary size (4096), bytes 5–12 = the **real** uncompressed size
(uint64 LE; an end marker after the data is allowed), then LZMA1 data. Unwrapped, it is exactly the codec-1
CRLE patch, so the apply path (detools, base check, `image_hash`) is unchanged; the node unwraps on the fly
(`OtaLzma.h`, LzmaDec from the 7-Zip/LZMA SDK, ~9 KB heap) and refuses a dictionary above 64 KB. `merkle_root`
and `payload_hash` cover the wrapped bytes (what travels). Packagers choose per package (the browser
page's "Compression: Automatic"): the smaller of codec 1 and codec 3 — CRLE wins
when almost nothing changed (a version-string-only delta: 132 B CRLE vs 151 B LZMA). A node that doesn't accept
codec 3 never fetches it.

**Codec 4 (LZMA wrapper, nRF52).** The same wrapper around codec 2's CRLE in-place patch, with the same fixed
settings (props 0x00, 4 KB dictionary, real size in the header). The OTAFIX bootloader unpacks it while it
applies, with a small decoder fixed to those settings (`ota_lzma.c`, ~1.2 KB of code, ~8.6 KB of RAM; the same
file is `src/helpers/ota/lzma/ota_lzma.c` here): the payload is read straight from the staged container and
detools pulls the decoded patch through it, also when an interrupted apply resumes (decoded again from the start).
The bootloader announces it with bit 4 in `codec_mask` (`ota self`: `codecs=0x14`, or `0x34` with codec 5); only then does the node
accept codec 4. Before it approves, the app decodes the whole stream once with that decoder
(`OtaInplaceLzma.h`): the bootloader can only notice a broken stream after its commit point. A header the decoder
cannot use is refused by the bootloader before any write (`blrc` `0xBD`). Staging limits (§12) apply to the
staged, compressed container. Measured on a T096: 18.13.16 → 19.0.1 drops from 157,038 B (codec 2) to 81,589 B,
which fits the normal staging area. The page's "Compression: Automatic" picks the smaller of codec 2 and 4;
"Off" keeps codec 2 for nodes whose bootloader predates codec 4.

**Codec 5 (bootloader image, nRF52).** A new OTAFIX bootloader, always whole: `FULL`, `image_size` = 40,960
(the region `0xF4000..0xFE000`), `payload` = 3 zero bytes + that region (40,963 B). The pad puts the image on a
word boundary in the staged container (a container starts on a flash page; its payload starts at
8 + 233 + 8 × leaves, which is 1 mod 4), so the MBR can copy it from there. `image_hash` = sha2-256:32 of the
region without the pad. `hw_id` is empty, `base_hash` zero. `target_id` = sha2-256:4 of `"bl:" + board` (LE),
where `board` is the bootloader's `BOARD` (`make BOARD=heltec_t096`), so autofetch (own target only) never takes
one. `fw_version` = the bootloader version packed like a firmware version (0.9.2 → `0x00090200`).

The bootloader's `MOTABLDR` marker grows to 48 bytes with feature bit `0x04` (EXT): `sd_version` (u16, 0x0611 =
S140 6.1.1), `release` (u16, `X << 8 | Y << 4 | Z` of the OTAFIX tag `...-motaX.Y.Z`, 0 = unknown: every bootloader
before mota3.2.4), `bl_version` (u32, major << 16 | minor << 8 | patch) and `board` (24 bytes, zero padded). The USB VID/PID is not used to identify the board: boards share them (T096, T1 and T114 are all
239A:0071). A bootloader with codec 5 sets bit 5 in `codec_mask` (`codecs=0x34`).

A node accepts codec 5 only if it is a repeater or sensor build (`mota_nrf52_role_keeps_extrafs_free()`) and its
bootloader has bit 5 and EXT. It fetches one only on request (`ota get`, `ota update`, a nudge) and installs it
only on `ota install` or `ota update`: auto-install and an install nudge leave it staged (`ota status`:
"bootloader update fetched: install it with `ota install`"). Before approving, the app requires a signature
by a key in `ota key`, and checks what the bootloader checks again (`OtaBlImage.h`): the vector table (stack in
RAM, reset handler in the region), the new image's marker (EXT, same board and SoftDevice as the running
bootloader, `apply_abi` ≥ 3, codecs 2, 4 and 5, journal) and that it differs from the running bootloader. There is no base
or workspace check. The app also refuses a bootloader with a lower `bl_version` than the running one, unless the
operator types `ota install force` (skipped when either version is 0 = unknown); force skips no other check.
Bootloaders with the same `bl_version` are compared by `release`, again only when both are known. The bootloader
itself does not compare versions.

The bootloader repeats those checks (and `image_hash`) before it writes anything, clears the approval, and calls
`SD_MBR_COMMAND_COPY_BL` with the staged image. The MBR finishes the copy across a power cut (its parameter page)
and starts the new bootloader, which boots the unchanged app. `blrc` (`GPREGRET2`): `0xC0` handed to the MBR,
`0xC1` image unusable (size, pad, hash, vectors, not `FULL`), `0xC2` other board or SoftDevice, or not OTA
capable, `0xC3` the MBR refused, `0xC4` same bootloader as running. On any refusal the app boots unchanged.

A bootloader .hex and the update .uf2 of the same build can give different images (and update ids): `uf2conv`
fills an unused gap before the bootloader settings with zeros instead of 0xFF. Both install the same code.

Compression is internal to the detools patch and must be supported by the applier. Patches are produced by
**detools 0.53.0** (`tools/mota` → `detools.create_patch`) and decoded on-device by detools' embeddable C
decoder, vendored verbatim at `src/helpers/ota/detools/` (see its `README.meshcore.txt`). That build
enables only the self-contained `NONE` + `CRLE` compressions (no malloc/liblzma/heatshrink), so MeshCore
deltas use `--compression crle`. **Do not reimplement the codec** — use the vendored decoder.

---

## 6. Merkle tree (sha2-256:8)

Verifies each PAYLOAD block against the signed `merkle_root` **before** the whole payload exists, so
corruption/forgery is localized to a block. Implemented in `MerkleTree.cpp`.

- **Blocks:** PAYLOAD splits into `BC = ceil(payload_size / B)` blocks, `B = 2^block_size_log2` (default
  1024). The last block is its real length (**no zero padding**).
- **Leaf:** `leaves[i] = sha2-256:8( block_i_bytes )`.
- **Internal node:** `node = sha2-256:8( left ‖ right )` (8+8 input bytes).
- **Odd level:** an odd count promotes the **last node unchanged** to the next level (no duplication).
- **Root:** reduce until one node remains. `BC == 1` → root = `leaves[0]`. `BC == 0` is invalid.

### 6.1 Proofs

A proof for block `i` is the ordered list of sibling digests from leaf to root. Promoted levels contribute
**no** element. Verification (needs `BC` to know the tree shape):

```
h = leaf_i ; idx = i ; n = BC ; p = 0
while n > 1:
    if (n is odd) and (idx == n-1):        # this node was promoted
        pass
    else:
        sib, side = proof[p] ; p += 1
        h = sha2-256:8( sib ‖ h ) if side==left else sha2-256:8( h ‖ sib )
    idx //= 2 ; n = (n + 1) // 2
accept iff h == merkle_root and p == len(proof)
```

Over LoRa, `leaves[]` are **omitted** from the manifest transfer; a serving node computes a block's proof
on demand from its stored `leaves[]` (`OTA_REQ_PROOF`/`OTA_PROOF`, §8.5), and the fetcher fills its own
`leaves[i]` as each verified block lands.

---

## 7. Block availability, staging & resume

There is no separate availability structure. **Block `i` is present ⟺ `leaves[i]` is non-erased**
(not all `FF`). Because `leaves[]` live in the staged flash region, availability **survives reboot**.

**Commit order per block (crash-safe):** (1) verify proof, (2) write block payload to its offset, (3) write
`leaves[i]` **last**. A power loss before step 3 leaves the slot erased → the block is simply re-fetched
(idempotent). On boot a node rebuilds an in-RAM present-bitmap by scanning `leaves[]`.

**Resume (`OtaManager::resumeStaged` + `OtaStore::checkpoint`/`reopen`):** an interrupted fetch resumes from
the staged container after a reboot — re-parse the stored manifest, recompute geometry, count present
blocks, continue fetching the holes (or jump straight to COMPLETE). The checkpoint cadence (persist progress
every N committed blocks) is runtime-tunable (`ota config checkpoint <N>`, 0 = only finalized containers
resume). Stores keep `leaves[]` in RAM until flush and never auto-GC, preserving resumable progress.

**Flash-store note (RX-safe writes):** a flash page-erase halts the CPU (~85 ms on nRF52) and starves LoRa
RX, so the flash stores (`OtaStoreFlashNrf52`/`OtaStoreFlashEsp32`) **coalesce writes to the erase unit**
(4 KB page / sector) and commit each once off the per-packet path — RAM stays O(one page), not O(image). A
small delta that fits page 0 does zero flash I/O until COMPLETE. Blocks may arrive in any order (overheard ones
do): a page that is opened again is read back first.

---

## 8. LoRa OTA protocol

Carried in MeshCore packets with **`PAYLOAD_TYPE_OTA = 0x0C`**. Every OTA packet payload is:

```
[0]    ota_msg_type      (OtaMsgType, OtaFormat.h)
[1..]  body              (fixed per type; encode/decode in OtaProtocol.cpp)
```

Message types:

| `ota_msg_type` | val | routing | purpose |
|---|---|---|---|
| `OTA_ADV`          | 0x01 | flood  | tiny per-node beacon (discovery tier 1) |
| `OTA_QUERY`        | 0x02 | flood  | ask a source for its catalog (discovery tier 2) |
| `OTA_HAVE`         | 0x03 | flood  | the catalog reply (fragmented, digest-tagged) |
| `OTA_GET_MANIFEST` | 0x04 | flood  | request a manifest's fragments (`want_mask`) by `manifest_id` |
| `OTA_MANIFEST`     | 0x05 | flood  | the manifest-minus-leaves, fragmented |
| `OTA_REQ`          | 0x06 | flood  | request specific DATA fragments of one block (`want_mask`) |
| `OTA_DATA`         | 0x07 | flood  | one self-describing fragment of a block's data |
| `OTA_REQ_PROOF`    | 0x08 | flood  | request the merkle proof for one block |
| `OTA_PROOF`        | 0x09 | flood  | the merkle proof for one block |
| `OTA_GET_LEAVES`   | 0x0A | flood  | request the target's `leaves[]` fragments (`want_mask`) — warm-start only (`OTA_FOLDER_PULL`) |
| `OTA_LEAVES`       | 0x0B | flood  | a fragment of the `leaves[]` array (for host-side seed leaf-diff) |
| `OTA_NUDGE`        | 0x0C | flood  | ask ONE node (by pubkey prefix) to fetch [+ install] one `manifest_id` (§8.7) |

- **Routing:** every OTA message is sent as a hop-limited **flood** (`Mesh::sendOtaFlood`); there is no
  direct (path) routing. Requests and replies alike reach everyone within the hop limit, which is what lets
  any holder answer and every fetcher overhear (§8.6).
- **`manifest_id`** = the first 4 bytes of the manifest's `merkle_root` — a compact content id present in
  every transfer message, so a multi-mota server dispatches each request to the right image. A fetcher only
  accepts an `OTA_MANIFEST` whose `merkle_root` starts with the `manifest_id` it asked for.
- **Priority:** all OTA packets enqueue at `OTA_TX_PRIORITY = 250` (lowest). OTA never competes with mesh
  traffic; on a busy node it is delayed indefinitely.
- **Reliability is *eventual*:** the fetcher re-requests missing fragments/blocks after a timeout, possibly
  from a different peer. No hard ACKs, no global ordering.
- **Relay:** replies are flooded, so transparent relay needs no per-requester addressing, and the transfer
  is trustless (the fetcher verifies every block against the signed root). Any neighbor may serve any
  fragment it has.
- **Hop limit + duty cycle:** OTA floods accumulate one path-hash per relay (the mesh's flood routing). A
  node *accepts* a packet only if it arrived within `ota config hops` hops (default 3; `0` = direct only)
  and *relays* it only while still under that limit, appending its own hash. The limit is not in the packet: each
  relay uses its own. A node with `hops 0` therefore sends its own OTA packets zero-hop (`ROUTE_TYPE_DIRECT`, empty
  path, no region code), which no node relays. Relays are lowest-priority and
  are skipped when the packet pool runs low (the source retries), so heavy OTA can never monopolise a
  repeater's RAM or starve real traffic.

### 8.1 Two-tier discovery

Because a node may serve **many** mOTAs (its own firmware plus an external folder — §10), discovery is split
so the periodic beacon stays tiny regardless of catalog size:

**Tier 1 — `OTA_ADV` beacon** (11 bytes, constant). Flooded as a short burst at boot, then every
`advert_mins` minutes (default 24h; runtime-tunable via `ota config advert`, `0` disables the periodic
re-advertise). It is also emitted immediately whenever the served set changes (e.g. a host folder is
attached/detached), so peers learn about newly-available firmware without waiting for the next interval:

The same burst follows when a node starts to offer its previous delta (§8.9).

A beacon with `n_motas` 0 says that the node offers nothing (any more). A node that offers nothing does not answer
queries, so the others drop a pending query to it and stop their automatic retries until it beacons an offer again. Only
an operator's command (`ota ls`, ...) and a parked transfer still ask it, in case that later beacon was lost.

A node that boots later would otherwise not hear of an update until the holders' next beacon. So a holder that hears
two beacons of one node 10 to 45 s apart (the boot burst; a periodic beacon is never that close) answers with its own
beacon after a random 0.5 to 8.5 s, at most once a minute. It does not answer a node that offers the same set, and
drops the answer when another node with the same set beacons first.

A node that boots in the middle of someone else's transfer may hear none of this: beacons collide with the transfer.
But every `OTA_DATA` names its mota. An idle node with autofetch on that hears a block of a mota it does not know waits
a random 0.5 to 8.5 s, then until the fragment train is over, and asks for that manifest. It joins in if the mota is for
its target, is signed (`autofetch signed`) and fits; otherwise it leaves that mota alone from then on.

```
proto_ver       uint8 — OTA_PROTO_VER; a node ignores beacons of another version (never fetches from it)
seeder_id[4]    advertiser node id = pubkey[0:4]; the QUERY address + distinct-source id
n_motas         uint8 — count of complete servable mOTAs (saturates at 255)
set_digest[4]   sha2-256:4 over the SORTED set of served manifest_ids (see below)
```

`set_digest` is a **content hash of the offering**, not a counter: canonical across nodes, and it changes
iff the set of served mids changes. A peer that has already catalogued this `{seeder, set_digest}` ignores
the beacon (steady state is query-free). For a single served mota, `set_digest = sha2-256:4(mid)`.

**Tier 2 — `OTA_QUERY` → `OTA_HAVE`** (on interest only):

```
OTA_QUERY  (flood):  seeder_id[4]  set_digest[4]  filter_target(uint32)   # filter_target 0 = everything
OTA_HAVE   (flood):  proto_ver(1)  seeder_id[4]  set_digest[4]  frag_idx(1) frag_total(1) n_rows(1)  rows[]
  HaveRow (16 bytes, OTA_HAVE_ROW_BYTES): mid[4] target_id(4) fw_version(4) codec_id(1) flags(1) have_count(2)
```

`have_count` is how many blocks the advertiser currently holds (`== block_count` for a full copy, less for a
partial/in-progress source). It lets a fetcher see, per mid, **how many peers have it and at what progress**
— so it knows the firmware is on multiple peers and can trust the swarm (§8.6) rather than depend on one.

A node interested in a source's offering schedules a QUERY; the source replies with its full catalog as
`OTA_HAVE` rows (fragmented if they exceed one packet — up to 10 rows per fragment). The heavy manifest is
fetched per-mid only on commit (§8.3).

### 8.2 Anti-storm (mandatory at mesh scale)

If 50 neighbours all queried a new beacon at once, the mesh would collapse. Mitigations (gossip/mDNS
pattern), all in `OtaManager`:

- **`OTA_HAVE` is flooded and digest-tagged.** EVERY node that overhears it caches the rows **passively**
  (keyed by `{seeder, set_digest}`) — no query of its own needed.
- **Jittered query:** a peer needing a catalog schedules its `OTA_QUERY` after a random delay
  `OTA_QUERY_MIN_MS (300) + rand(OTA_QUERY_SPREAD_MS (4000))`, derived from `id ⊕ digest ⊕ self`.
- **Overhear suppression:** during the jitter window, overhearing *another* QUERY **or** a HAVE for the same
  `{seeder, set_digest}` CANCELS the pending query.

Net effect: a digest change costs ~1 query + ~1 HAVE flood mesh-wide; a stable mesh is query-free.

### 8.3 Fetch handshake

```
fetcher                                   server (any node that has the mid)
  OTA_GET_MANIFEST(mid, want_mask)  ►     (want_mask=0xFFFF first; only missing fragments on retry)
                               ◄───────   OTA_MANIFEST(mid, frag_idx, frag_total, bytes)   × requested frags
  (reassemble manifest, verify, compute geometry: BC, block_size, payload_size)
  for each missing block:
    OTA_REQ(mid, block_idx, want_mask) ►  (want_mask=all fragments first; only the holes on retry)
                               ◄───────   OTA_DATA(mid, block_idx, frag_off, data) × requested frags
    (reassemble block from frag_off slices)
    OTA_REQ_PROOF(mid, block_idx) ────►
                               ◄───────   OTA_PROOF(mid, block_idx, n_proof, proof)
    (verify proof vs merkle_root → write block → write leaves[i])
  when all blocks present: verify merkle_root (from all leaves) + payload_hash → COMPLETE (else FAILED)
```

### 8.4 Message bodies (transfer)

All offsets after the 1-byte type. Encoders/decoders in `OtaProtocol.cpp`; constants in `OtaManager.h`.

```
OTA_GET_MANIFEST:  manifest_id[4]  want_mask(uint16)   # bit k = send manifest fragment k; 0xFFFF = all
OTA_MANIFEST:      manifest_id[4]  frag_idx(1)  frag_total(1)  bytes[]     # up to OTA_MF_FRAG=176 B/frag
OTA_REQ:           manifest_id[4]  block_idx(uint16)  want_mask(uint16)    # bit k = send fragment k of block
OTA_DATA:          manifest_id[4]  block_idx(uint16)  frag_off(uint16)  data[]   # up to OTA_FRAG_DATA=171 B
OTA_REQ_PROOF:     manifest_id[4]  block_idx(uint16)
OTA_PROOF:         manifest_id[4]  block_idx(uint16)  n_proof(1)  proof[]   # n_proof × 8 bytes
OTA_GET_LEAVES:    manifest_id[4]  want_mask(uint16)   # bit k = send leaves fragment k; 0xFFFF = all
OTA_LEAVES:        manifest_id[4]  frag_idx(1)  frag_total(1)  bytes[]      # up to OTA_LEAVES_FRAG=176 leaf bytes
```

- **Warm-start / leaf-diff (`OTA_GET_LEAVES`/`OTA_LEAVES`) — host folder-capture only, builds with `-D OTA_FOLDER_PULL`.** Capturing a
  device's firmware into a host folder is slow (a full image is hundreds of blocks). Because
  builds here are non-deterministic, you cannot reproduce the exact target on the host — but a *similar*
  build (e.g. a fresh recompile) is ~99% identical. So the host, given a seed `<similar.mota>`, stages that
  build's payload into the destination `.part`, and `ota pull <#> folder validate` makes the fetcher (1) bulk-
  fetch the target's `leaves[]` via `OTA_GET_LEAVES`/`OTA_LEAVES` (bitmap-fragmented with a `want_mask`, same
  anti-burst rule as `OTA_MANIFEST`), (2) recompute the merkle root from them and check it equals the
  manifest root (authenticate), then (3) keep every seeded block whose leaf matches and pull full `OTA_DATA`
  only for the blocks that differ. The `want_mask` is a fixed **uint16**, so `leaves[]` is capped at
  `OTA_LEAVES_MAXFRAG=16` fragments of 22 leaves (`OTA_DIFF_MAX_BLOCKS=352` blocks); larger images just fall back to a full
  fetch. Off by default: a normal build neither sends nor answers `OTA_GET_LEAVES` (it still relays both messages), so
  the node that is copied needs the flag too. Without an answer the `validate` pull ends as FAILED; a plain `folder`
  pull needs nothing special from the other node.

- **Block ⇆ fragments:** a 1 KB block is split into self-describing `OTA_DATA` fragments. `frag_off` is the
  byte offset of `data` within the block, so the global position is `block_idx*block_size + frag_off` —
  a fragment is self-placing and may be requested from **any** peer (BitTorrent-style). The fetcher tracks a
  per-block slice bitmap and reassembles before requesting the proof.
- **Fragment-level requests (anti-deadlock + anti-congestion):** both `OTA_REQ` and `OTA_GET_MANIFEST` carry
  a `want_mask` — bit *k* asks for fragment *k*. A fetcher requests the **full** mask on the first ask
  (`(1<<nf)-1`, or `0xFFFF` before `frag_total` is known) and **only the still-missing bits** on any retry,
  so recovering one lost fragment re-sends *one* fragment, not the whole block/manifest. This is essential on
  half-duplex radios: re-requesting a whole multi-fragment burst let the periodic retry (a transmit) collide
  with the tail of the in-flight burst and drop the same fragment forever — a hang. Requesting only the hole
  removes the burst, so there is nothing to collide with. The mask is 16 bits, matching the reassembly bitmap
  (≤16 fragments/block; 1 KB blocks = 6). `OTA_HAVE` (broadcast catalog gossip that self-heals via re-query)
  and `OTA_PROOF` (a single packet) have no such burst and need no mask.
- **Data and proof are separate packets, normally without an extra round trip.** `OTA_DATA` carries no proof.
  A seeder answering a whole-block `OTA_REQ` queues the block's `OTA_PROOF` right behind its DATA (a request
  for a few missing fragments gets no proof: it went out with the first burst). The fetcher keeps a proof
  that arrives before its block's data is complete and uses it once the missing fragments land.
  `OTA_REQ_PROOF` remains the fallback (an older seeder, a lost proof): the fetcher sends it only after a
  grace of about one packet (airtime + 200 ms, min 500 ms) without the proof. A seeder ignores a
  `OTA_REQ_PROOF` that crossed its own proactive proof (while that burst is still going out) and answers a
  later one. Older fetchers simply use the proactive proof when it arrives before their own request. Every node that overheard the block completes it at the
  same moment, so off the fastlane the fallback request is held a further random 0..2 x airtime (min 1 s; a
  peer's request heard meanwhile serves it too). The hold is checked on every main-loop pass, not on the 3 s
  OTA tick (it was: ~3 s per block on a fast channel, seen on the fastlane).

```
OTA_NUDGE:         proto_ver(1)  target[6]  manifest_id[4]  flags(1)   # flags bit0 = INSTALL (else fetch only)
```

`target` is the first `OTA_NUDGE_PREFIX = 6` bytes of the addressed node's Ed25519 public key. The decoder
requires `proto_ver == OTA_PROTO_VER` and the exact 12-byte body (no trailing bytes).

### 8.5 Sizing against `MAX_PACKET_PAYLOAD = 184`

| message | fixed overhead | payload/packet |
|---|---|---|
| `OTA_DATA` | 9 B (type+mid4+idx2+off2) | `OTA_FRAG_DATA = 171` → 6 frags per 1 KB block |
| `OTA_MANIFEST` | 7 B | `OTA_MF_FRAG = 176` → signed manifest ≈ 2 frags |
| `OTA_HAVE` | 13 B | 10 rows × 16 B per fragment |
| `OTA_PROOF` | 8 B | up to 22 sibling digests of 8 B (a 2^22-block tree; any real image needs ≤ 11) |

A served mota supports up to 512 leaves in the default 4 KB proof scratch (≤512 blocks ≈ 512 KB payload);
our own (larger) firmware image is served with a scratch buffer sized to it.

### 8.6 Swarm load distribution (don't hammer one seeder)

The discovery anti-storm (§8.2) stops 50 neighbours all *querying* one node. The same hazard exists for the
*transfer*: if one node has new firmware and 50 want it, naïve fetchers would all REQ the same blocks from
the same seeder. Because OTA is always lowest-priority (§8) the mesh won't collapse, but the transfer would
be needlessly slow and centralized. Mitigations (all in `OtaManager`, reusing the §8.2 jitter/suppress idea):

- **Overhearing fills holes for free.** Every fetcher accepts any *broadcast* `OTA_DATA` for its mid, not
  just data it requested. So within a broadcast neighbourhood, one peer's request serves everyone who hears it.
  Any missing block is kept, also one outside the flash page the node's own requests are filling (its own requests
  still go page by page). Before, a node that fell behind dropped everything the others fetched.
- **De-correlated requests.** A fetcher picks a **random** missing block (not lowest-first), so N fetchers
  don't lockstep on the same block; collectively they pull different blocks and everyone overhears them all.
  Each fetch also holds its first REQ a random `OTA_REQ_SPREAD_MS` so simultaneous starters don't burst together.
- **Request suppression.** Overhearing a peer's `OTA_REQ` for a block makes a fetcher spend its next REQ on a
  *different* block (`OTA_REQ_SUPPRESS_MS`) — the broadcast DATA will fill the overheard one anyway.
- **Sources multiply (the key to "don't pull one node"):**
  - **Re-seed after COMPLETE (epidemic).** A node that finishes a download advertises + serves it (it now has
    all blocks *and* leaves, so it serves DATA and proofs). The origin seeds a few peers, they seed the next
    ring, etc. — load on the origin drops from O(N) to ~O(log N). (Default `autoinstall=off` means a completed
    node lingers as a seeder until the operator applies.)
  - **Partial re-serve during the transfer.** A still-fetching node serves the **DATA** of blocks it already
    holds (not proofs — it may lack sibling leaves), so peers can source bytes from it, not only the origin.
- **Fragment-train wait.** A holder answers a REQ with a train of packets (up to 6 `OTA_DATA`, then the
  `OTA_PROOF`). Two fetchers of one holder do not always hear each other, and listen-before-talk does not see the
  gap between two fragments, so a REQ sent into that gap collides with the next fragment. A fetcher on the main
  channel therefore works out how long the train it hears still lasts and holds its next REQ and `OTA_REQ_PROOF`
  until it is over: the packets left come from the REQ's want mask (whole block if the REQ was not heard) and
  `frag_off`, each counted as one full packet's raw airtime + `OTA_TRAIN_GAP_MS` (50). The proof ends the wait.
  A REQ heard on its own holds the channel for two packets. After a train, or while another fetcher was active
  in the last 5 minutes (`OTA_PEER_ACTIVE_MS`), a random spread (2 packets, at least 500 ms) follows: two fetchers
  complete a block on the same packet and would otherwise ask at the same instant. A request that is still in the
  TX queue when a train starts is taken back and held too (`set_recall_fn`): behind a train the radio's busy-channel
  timeout forces a queued packet out after 4 s, into the middle of it. A REQ is held for at most `OTA_TRAIN_MAX_PKTS` (16) packets, so a busy channel
  slows a fetcher but cannot starve it. A lone fetcher hears no trains but its own answers (one ends when its
  block is complete) and is not slowed down. Not used on the fastlane (one fetcher only).
  `ota status` counts the blocks that came with someone else's request: `shared:n`.
- **Retries are not in step.** Fetchers that heard the same packets lose the same ones, stall at the same moment and
  have the same timeout. Every retry of a REQ, `OTA_REQ_PROOF` or `OTA_GET_MANIFEST` therefore waits a random extra
  time, up to 2 packets, doubled per stalled retry (at most 16 packets). A node that hears a peer ask for what it was
  about to ask for lets the peer's broadcast answer serve it too. An autofetch that never got the manifest asks the
  sources again later, within the normal query retry limit.
- **Holders take turns.** After an update every node offers the same delta, so one request reaches several holders.
  Answering at once, they all transmit at the same instant, and the fetcher hears none of them. A holder waits one slot
  (1.5 packets + 500 ms) for each other holder it knows of (from `OTA_HAVE`) with a lower seeder id, at most
  `OTA_ANSWER_SLOTS` (3), and drops its answer (manifest, leaves, block or proof) when it hears someone else give it.
  A request repeated within 5 minutes of our answer (`OTA_ANSWER_REPEAT_MS`) means the answer was lost, perhaps to a
  holder we do not know of: then the slot is random. The holder with the lowest id, and a holder that knows of no
  other, answer a new request at once. Nothing changes on the wire. Not used on the fastlane.
- **A source that disappears.** After `OTA_PARK_RETRIES` (30, about an hour) block requests in a row without any answer
  the fetcher parks the transfer: progress is written to flash and the requests stop (state PAUSED, `parked()`). It goes
  on when an `OTA_HAVE` lists the mota again or its `OTA_DATA` is heard; besides beacons, the node asks its known sources
  after 1, 2, 4 ... 24 h. Waiting for its own airtime share does not count. While parked, the normal policy applies to
  everything else (an operator's request is set aside and restored on resume); autofetch replaces the parked transfer
  only with the same or a higher version, or with one signed by a trusted key if the parked one is not (an operator's
  parked transfer never with a lower version). Autofetch does not use a host folder as its store.
- **Refused or superseded.** When autofetch refuses a manifest it looks through the catalog for another row that fits. A
  completed automatic download is only replaced by a higher version or, first of all, by a mota whose signer is trusted
  if its own is not. A request (`ota get`, `ota update`, nudge) whose manifest never arrives ends after 1 h
  (`OTA_REQUEST_TTL_MS`), for a nudge after 10 min (`OTA_NUDGE_TTL_MS`).
- **Serve de-dup.** A holder about to serve a block it just overheard *another* holder broadcast suppresses
  its own send (`OTA_SERVE_SUPPRESS_MS`), so multiple sources of one mota don't duplicate-broadcast it.

All serving stays reactive and lowest-priority, so seeding never competes with real traffic — the system is
"eventually upgradable": a busy node simply delays OTA until it has spare airtime.

---

### 8.7 Targeted update (`OTA_NUDGE`, "method A")

Updating *one* chosen node (or a short list) without an admin login: the operator's node — typically a
repeater on USB driven by the browser push page (`tools/mota/web/mota_push.html`) — seeds the `.mota` and floods an
`OTA_NUDGE`. The packet carries no credential; it is only a hint. Authorisation is the `.mota`'s signature:

1. A node ignores every nudge unless it opted in with **`ota config push trusted`** (persisted; default
   `off`). Nudges whose `target` doesn't match its own pubkey prefix are ignored (and only counted).
2. On a match it starts a **trusted one-shot** for that `manifest_id`: it fetches from the catalog row if it
   has one, else queries for it. Only a catalog row with `MFLAG_SIGNED` is eligible.
3. When the manifest arrives — **before any block is requested** — the node checks that it is signed, that
   the signer is in its `ota key` allowlist, and that the Ed25519 signature over `manifest[0,165)` verifies
   (`ota_manifest_gate`). Any failure ends the one-shot (state FAILED): an untrusted or forged nudge costs
   the target one manifest fetch, never a firmware download.
4. The transfer is then an ordinary swarm fetch (resumable, root + `payload_hash` verified). With `INSTALL`
   set, the node installs once COMPLETE only if `autoinstall` is `trusted` (with `off` it holds the
   download for `ota install`), subject to the normal gates (boot guard not pending, codec/base
   checks, not previously rejected).

A node busy with a *different* transfer that an operator or a nudge asked for, or still looking for one, refuses a nudge
unless that has gained nothing for 10 minutes (an admin `ota update` instead resets the session). A nudge does replace
an automatic transfer. The one-shot is only for the node's own target or its board's bootloader image.
A nudge for the `manifest_id` already in progress just refreshes it. The nudge is not acknowledged, so the
sender re-sends it until it sees the target fetching (the push page does this). A spoofed nudge
can only make a node fetch an update its own allowlist already trusts; one for a `manifest_id` that nobody has holds up
autofetch for up to 10 minutes each time.

### 8.8 Hosting (`ota host`): the USB node takes over

With 8.7 the computer must stay connected until the targets have the update, because the `.mota` is read
from it block by block. `ota host <mid8>` makes the USB node keep it instead:

1. The `.mota` must be in the attached folder (`ota folder on`) and **signed by a key in this node's own
   allowlist** (`ota_trust_gate`: signature + allowlist; unlike the nudge gate there is no base check). Its
   codec, target and base do not matter: it is not installed here, so an ESP32 can host an nRF52 delta and the other way round. It must be servable
   (≤ 512 blocks, the proof scratch) and fit the staging store (ESP32: the inactive slot; nRF52: the free
   flash between the running image and the apply journal, ~170 KB with a ~520 KB image).
2. The node copies the container into its fetch store a few hundred bytes per main-loop pass
   (`OTA_HOST_STEP_BYTES`), so the radio keeps being serviced, then verifies it exactly like a finished
   download (merkle root over the leaves + `payload_hash`) and serves it **as its origin** — also after the
   folder is detached. A failed copy or verification serves nothing (`ota host` shows why).
3. `ota host nudge <pubkey> [fetch]` adds a target the host nudges itself: at once, then every
   `OTA_HOST_NUDGE_INTERVAL_MS` (120 s) up to `OTA_HOST_NUDGE_TRIES` (5) times; a re-send waits while the hosted
   mota was fetched in the last `OTA_HOST_BUSY_MS` (60 s). This list is RAM only.
4. The hosted `mid` is persisted; after a reboot the node re-adopts the staged container only if it is
   still complete, verifies (root + `payload_hash`) and its signer is still trusted.
5. The host's **own** update wins: a download for this node reuses the store and ends hosting (`ota host`:
   "store reused"); so does `ota drop`. `ota install` refuses a hosted container, and auto-install skips it.

The browser page's *Hand over to the USB node* sends `ota host <mid>` and the `ota host nudge` lines.

**A folder host that goes away** without `ota folder off` (browser tab closed, cable pulled): after
`MOTA_SEEDER_DEAD_FAILS` (4) unanswered seeder transactions and `MOTA_SEEDER_DEAD_MS` (5 s) without any answer,
the serial source fails at once instead of waiting out its timeout (one probe every `MOTA_SEEDER_PROBE_MS`,
15 s); the node then detaches the folder, re-announces, and prints `OTA folder detached: ...` on the console.
The push page attaches again when it sees that line. A reply with an error status counts as an answer.
A folder nobody asks for is noticed too: after `MOTA_SEEDER_IDLE_MS` (30 s) without a transaction the node sends
one small `COUNT` request itself, and while that stays unanswered the next every `MOTA_SEEDER_RETRY_MS` (2 s), so
the folder is gone about 45 s after its host. The push page also sends `ota folder off` when it is closed (best
effort: the browser may drop it), and attaches again after the computer slept.

### 8.9 Re-serving the delta that produced the running firmware (ESP32)

A node re-seeds a completed download only until it installs it; after the reboot the fetch store is the
other (now inactive) slot, and the delta would be gone — so the updated node could only offer its full image
to neighbours still on the old base. On ESP32 A/B a sequential delta (codec 1 / 3) is staged bottom-aligned
in the inactive slot and decoded into `[0, image_size)` of that same slot (`esp_ota_begin` erases only that
range); that slot then runs, and nothing writes the running slot. So the delta is still in its tail.

Once the boot guard has confirmed the image, `ota_open_tail` (`TailMotaSource`) looks for that container
and serves it read-only as a static source (kept across `ota folder on/off`), then sends a beacon. It is
accepted only if it is exactly the update this node runs: a sequential delta whose `image_size` and
`image_hash` equal the running image (BODY‖EndF), whose leaves reproduce the root, every block matches its
leaf and the payload hashes to `payload_hash`; ≤ 512 blocks. `ota status` shows `prev-delta:<mid>`.
`ota prev` shows it, and `ota prev off` stops offering it until the next reboot (RAM only; nothing is erased).
Costs no flash; one hash of the running image at boot.

**nRF52** (single slot, in-place delta, codec 2): the `.mota` is staged bottom-aligned below the bootloader's
journal page (low or high layout, §12), above the in-place apply workspace (`APP_BASE + INPLACE_MEMORY`), and after applying the
bootloader only clears its approval (bit-clear, no erase). So the container usually survives the update.
`ota_open_tail` checks `[APP_BASE, STAGE_TOP)` the same way (in-place accepted here), on the first OTA tick when
no download owns the staging area. It stops being offered as soon as the staging area is reused: a new
download or `ota host` import (`OtaStoreFlashNrf52::begin`) or `ota cancel` (`discard`). A container that was
overwritten or belongs to another update fails the checks and is simply not served.

On both platforms the 4-byte local approval marker is served as `FF FF FF FF` ("not approved"), whatever the
node itself left there.

`ota config serve delta` (persisted; the default, `all` turns it off) stops a node from offering FULL images on its own: its
running firmware is not advertised/served and a completed full download is not re-seeded. Deltas are still
offered (the previous delta above, re-seeded delta downloads, `ota host`), and so is anything the operator
attaches (`ota folder`). Note: `ota pull <#> folder` (capture a remote node's exact firmware) needs that node
to serve its own image: set `ota config serve all` on it first. Prefs saved by firmware that had `all` as its
default keep `all` until changed. An nRF52 node has no `serve all`: no nRF52 node can install a full image. A saved
`all` is read as `delta` there. On ESP32 only sequential deltas (codec 1 / 3).

### 8.10 Region scope (`ota config region`)

OTA packets are plain floods by default (`ROUTE_TYPE_FLOOD`, no transport code). A repeater that denies the
wildcard (`region deny *`) does not relay them at all, and `flood.max.unscoped` caps them. With
`ota config region <name>` (persisted; `*` = unscoped, the default) every OTA flood a node **originates** is sent
as `ROUTE_TYPE_TRANSPORT_FLOOD` with `transport_codes[0]` = the region's code — the same code a region flood
from any other role gets: key = SHA-256(`"#" + name`)[0..16) (public hashtag region, as
`RegionMap::getTransportKeysFor`), code = `TransportKey::calcTransportCode` (HMAC over payload type + payload).
`transport_codes[1]` = 0. Private `$` regions are refused.

Relays do not change a received packet's codes, so a relay needs no OTA setting — only the normal region
rules: a repeater relays the scoped OTA flood when that region is in its `region` list and allows flood.
Receiving is not filtered by region; any accepted OTA packet is processed. But every node that **answers**
or **requests** over the scoped path (the seeder and the fetcher alike: beacons, QUERY/HAVE, REQ/DATA/PROOF,
nudges) must have the same region set — a node left unscoped replies unscoped, and the strict repeater drops
that reply. The OTA hop limit (`ota config hops`) still applies on top of the region's flood limits.
On roles with a region list (repeater, room server) `ota config region` warns when this node's own list lacks
the region or denies flood for it (then it sends scoped but does not relay other nodes' OTA in it).

### 8.11 Airtime share (`ota config airtime`)

Every node already has a TX duty budget in the Dispatcher: duty = 1 / (1 + airtime_factor) (`set af`) over a
one-hour token bucket. OTA has the lowest TX priority, but on its own that does not stop a long transfer from
emptying that bucket, after which normal traffic has to wait for it to refill. `ota config airtime <pct>`
(persisted, default 10) gives OTA its own bucket of `pct` % of the node's budget: every OTA packet the node
transmits — its own beacons, requests and answers **and** relays of other nodes' OTA — is charged with its
estimated airtime (`getEstAirtimeFor`). With af 9 (duty 10 %) the default is 1 % = 36 s per hour; with the
default af 1 (duty 50 %) it is 5 % = 180 s per hour.

When the bucket cannot pay for a packet: a relay is not sent; an own packet is dropped unsent; the serving
side defers (the bucket counts as backlog, like a long TX queue) and the fetcher retries; a fetch in
progress neither retries nor counts stalled retries toward the manifest/leaves give-up caps until airtime is
back. A transfer therefore slows down instead of failing. `off` (0) removes the OTA-specific limit, e.g. for
an operator who updates on a separate frequency; the node's own duty budget still applies.
Packets an `ota ...` CLI command sends itself (a nudge, an announce, the first request of `ota get`) always
go out and are charged, so an operator never gets "OK" for a dropped packet.
Cost of the default: one 1 KB block is about 7 packets (~7 s on air at SF8 / 62.5 kHz / CR 4/5), so 36 s/h
moves ~5 blocks per hour and 180 s/h ~25. The bucket starts full but holds at most `OTA_AIRTIME_BURST_MS`
(60 s), so OTA never sends more than about a minute in one go, however large the hourly share is; the share itself
is unchanged. It fills at `pct` % of the duty, so a share above 60 s/h is only used in full by a transfer that keeps
running, not saved up.
`ota config airtime` shows share, the resulting seconds per hour, what is left and the OTA TX time since
boot; `ota status` says `air:used up` while the bucket is empty.

### 8.12 Fastlane (`ota config fastlane`)

An operator-started transfer between two **direct neighbours** can move to a separate, faster channel and come
back when it is done. Example for EU: `ota config fastlane 869.475 125 7 5` — 869.4125–869.5375 MHz, next to
the MeshCore EU narrow channel (869.618 MHz / 62.5 kHz, 869.587–869.649) without overlap, in the same
869.4–869.65 MHz sub-band (10 % duty, 500 mW). A full packet takes ~0.3 s at SF7 / 125 kHz against ~1.1 s at
SF8 / 62.5 kHz (calculated). No default: off until configured.

Handshake (`OtaFastLane.{h,cpp}`; message types 0x0D–0x13, all 18 bytes: type, proto_ver, mid[4],
fetcher[4], seeder[4], tag(2), arg(2); sent **zero-hop**, never relayed, not passed to the engine):

1. The fetcher's transfer is in FETCHING, was started by an operator (`ota update`, a nudge, `ota get` to
   flash — never autofetch) and has at least `FL_MIN_BLOCKS` (4) blocks left: it sends `FL_REQ` (once per
   transfer, repeated every 2.5 s up to 6 times until an offer arrives — the seeder may be transmitting a
   block when the first one arrives; seen on hardware). `tag` = first 2 bytes of SHA-256 over (freq kHz, bw Hz, sf, cr) — the settings themselves never
   go over the air.
2. Each direct neighbour that holds the whole mota answers `FL_OFFER` after a short jitter (again for a
   repeated REQ), `arg` = 0 ok,
   1 no fastlane, 2 settings differ (tag), 3 busy (it is arranging a fastlane itself: seeder for another node, or
   fetcher). Others stay quiet, and so does a node that is already on the lane: it is on another channel.
   A refusal speaks for that neighbour only: the fetcher keeps repeating the REQ, takes any ok offer that still
   comes, and shows the refusal only when none did.
3. The fetcher takes the first ok offer whose tag matches its own and sends `FL_GO(seeder)`, repeated every
   2.5 s (max 6) until the seeder answers `FL_ACK` — a seeder busy transmitting DATA does not hear a single GO
   (seen on hardware). From `FL_REQ` until the seeder's `FL_PONG` on the lane the fetcher holds its own block
   requests, so the seeder finishes its current DATA burst and listens, and on the lane no DATA train collides
   with PING/PONG (seen on hardware: requests before the PONG made the attempt fail). No ACK: nobody switches ("neighbour did not confirm the
   switch"). The other seeders' offers expire (20 s). Without an ok offer the transfer stays on the main
   channel and `ota config fastlane` shows why, plus `heard r o g a p q`: how many REQ/OFFER/GO/ACK/PING/PONG
   this node has received since boot (tells which side misses what). `ota config fastlane log [page]` shows
   the timeline of the last attempt on that node, in seconds from its start: `>` sent, `<` heard (`OFR<1.5:2`
   = an offer with code 2), `LANE` switched (`LANE*` with packets still queued, `LANE?` switch refused and
   retried), `BLK+n` blocks received on the lane, `BACK` back on the main channel (`BACK?`: the switch back
   was refused and is retried), then the result. Up to 40 events; handshake messages arriving up to 30 s
   after the attempt are logged too. Example (fetcher):
   `REQ>0.0 OFR<1.5 GO>1.5 ACK<2.0 LANE2.0 PNG>2.8 PON<3.5 BLK+17@5.0 DON>5.0 … BACK7.5 | done`.
4. The seeder sends `FL_ACK` twice, 600 ms apart, and switches once the second is out (TX queue empty, at the
   latest 2.5 s): a single lost ACK left the fetcher repeating GO on the main channel to a seeder that had
   already gone (seen on hardware, ~40 s until the retry). The fetcher switches after the first ACK it hears. On the fastlane the fetcher sends `FL_PING` every 2 s, the first one after `FL_FIRST_PING_MS` (800 ms: the seeder
   only follows after its second ACK, so an immediate PING was always lost); the seeder answers `FL_PONG`. No PONG within
   15 s (fetcher) / no PING within 20 s (seeder): back to the main channel — this also catches a lost ACK, a
   radio that cannot switch or a frequency offset.
5. The transfer continues as usual on the fastlane (the `ota config airtime` share does not apply there; the
   node's duty budget does, and `ota config fastlane airtime <pct>` below). When the fetch leaves FETCHING (COMPLETE, failed, cancelled) the fetcher sends
   `FL_DONE` and switches back; installing happens on the main channel. The seeder returns on `FL_DONE` or after
   30 s without OTA traffic; the fetcher after 30 s without a new block. Both return after 10 minutes in any case.

On the lane the fetcher re-requests a lost block at least every 6 s (the stalled-retry backoff is capped;
uncapped it doubled past the 30 s stall check after a few lost packets — seen on hardware). A stalled attempt,
lost contact, an unconfirmed switch or an attempt without an ok offer (nobody answered, or only refusals) is
retried after 20 s on the main channel, up to 3 attempts per transfer; a refused radio switch is not retried.
An attempt that brought at least `FL_MIN_BLOCKS` (4) blocks gives all attempts back, so only attempts in a row that move
little or nothing end the fastlane for a transfer. A download that an operator started also goes back to the lane when
the fetcher rebooted in between: the unfinished copy in flash carries a mark (`OPER` in the `approval` field, written with
each checkpoint, removed before the download is finalized, never sent). The consent to install is not kept.
"Settings differ" uses up no attempt, as it may be corrected on the other node: after 3 such refusals in a row the
fetcher asks every 5 min (`FL_DIFFERS_RETRY_MS`). Setting `ota config fastlane` on the fetcher, or starting the
download again after it ended, gives new attempts at once. While a download runs beside the lane, `ota config
fastlane` says why (`not used: ...`: too few blocks left, automatic download, no attempts left, ...). An
attempt that ends without an offer holds the block requests for about 15 s.
On the lane the proof comes with the data, and a missing one is asked for after the grace only (no random
spread: nobody else is on the channel), so blocks follow each other back to back.
Loss recovery on the lane uses the raw packet airtime (no duty-cycle stretch) and runs on every main-loop pass:
the fetcher re-requests once nothing has been heard for 3 packets + 500 ms (min 1 s, doubled per stalled retry
up to the 6 s cap), and the seeder's duplicate windows (re-served block, crossed `OTA_REQ_PROOF`) last only as
long as its burst is on the air (max 800 ms), so that re-request is answered. Seen on hardware before: one lost
packet cost ~8 s (the 6 s cap checked on the 3 s tick).

**Airtime on the lane.** `ota config fastlane airtime <pct>` (persisted, default 100) limits a node's OTA there to
`pct` % of its duty budget, with a token bucket of its own (no 60 s cap: a transfer on the lane should run through).
100 = no extra limit. When the bucket is empty the transfer pauses like on the main channel (§8.11), and after 30 s
without a new block both nodes go back to it. EU: the lane at 869.475 MHz and the mesh channel share one sub-band
and its 10 % duty.

**Timing and retries at a glance** (constants in `OtaFastLane.h` / `OtaManager.h`):

| Phase | Who | What | When it gives up |
|---|---|---|---|
| Ask | fetcher | `FL_REQ` every 2.5 s, max 6 (`FL_GO_EVERY_MS`, `FL_GO_TRIES`) | 3 s after the last REQ without an ok offer |
| Go | fetcher | `FL_GO` every 2.5 s, max 6, until `FL_ACK` | "neighbour did not confirm the switch" |
| Ack | seeder | `FL_ACK` 2 times, 600 ms apart (`FL_ACK_TRIES`, `FL_ACK_EVERY_MS`), then it switches | offer expires after 20 s without GO |
| Rendezvous | fetcher | `FL_PING` every 2 s (~7), the first after 0.8 s (`FL_FIRST_PING_MS`), block requests held until `FL_PONG` | no PONG within 15 s (`FL_RENDEZVOUS_MS`) |
| Rendezvous | seeder | answers each PING with `FL_PONG` | no PING within 20 s (`FL_SEEDER_WAIT_MS`) |
| Transfer | fetcher | re-request after 3 packets + 500 ms of silence (min 1 s), doubled per stalled retry: 1, 2, 4, 6, 6, 6 s — about 6 retries; any new fragment/proof resets the wait | 30 s without a new block (`FL_IDLE_MS`): "stalled" |
| Transfer | seeder | serves as usual | 30 s without OTA traffic |
| Done | fetcher | `FL_DONE` 3 times, 600 ms apart, then back | — |
| Anything | both | | 10 minutes on the lane (`FL_MAX_MS`) |
| Next attempt | fetcher | after 20 s on the main channel (`FL_RETRY_AFTER_MS`), max 3 attempts per transfer (`FL_ATTEMPTS`, given back by an attempt that brought 4 blocks); different settings: no limit, every 5 min after the third | then the rest of the transfer stays on the main channel |

Only one fetcher per seeder at a time, so the operator decides how many nodes leave the mesh at once. The radio
switch is done by the role (`Mesh::otaFastLaneRadio`): repeater and room server; it is refused while
`tempradio` is active, and a `tempradio` command ends a running fastlane. Not persisted: a reboot always
comes up on the normal radio settings.

## 9. Identity, trust & versioning

- **`target_id`** (4 B): `sha2-256:4(pio_env_name)` (little-endian uint32). The env name uniquely captures
  hardware **and** role/partition, so a node auto-fetches only matching firmware (a room server image is not
  fetched onto a repeater even though it shares `hw_id`). It is **self-described in the firmware's EndF**
  (§2, written by `pio_endf.py`) and read via `ota_self_firmware()`, so it is correct on any build;
  `-D MOTA_TARGET_ID` / `MainBoard::getOtaTargetId()` is the fallback when no EndF identity is present.
  `tools/mota` reads it from the firmware's EndF (or `--target-env`). A manual `ota pull`/`want` can override
  target (deliberate role switch); the `hw_id` brick-safety gate (§4) still applies at apply time.
- **`target_id` vs `hw_id`** — complementary, not redundant: `target_id` is the fetch-routing key
  (hw + role + partition); `hw_id` is the human-readable brick-safety key (hardware only). Same board, two
  roles ⇒ same `hw_id`, different `target_id`.
- **Naming a `target_id` locally:** only the 4-byte `target_id` ever travels on the wire. A build knows only
  its own env name (`MOTA_ENV_NAME`, defined by `tools/mota/pio_endf.py`), so `ota status` names this node's
  target and `ota ls` shows a neighbour's as `[hw <id>]` (or `yours`). On the host,
  `tools/mota/gen_targets.py <id>` names an id (every `ENABLE_OTA` env, resolved from `pio project config`).
  Companion envs (nRF52 and ESP32) are built without OTA (`tools/mota/pio_companion_no_ota.py`): they are updated over USB.
  (A table of every env in the firmware cost ~16 KB of flash and was dropped.)
- **`fw_version`:** packed comparable uint32 (`MAJOR<<24 | MINOR<<16 | PATCH<<8 | pre`); also self-described
  in EndF. `ota ls` decodes it for display and flags each update `[yours]` / `[other hw]` / `[?]` by
  comparing the advertised `target_id` to the node's own.
- **`hw_id`:** 32-byte NUL-padded ASCII hardware tag inside the signed head. The applier refuses a `.mota`
  whose `hw_id` differs from the device's own tag (empty on either side = permissive). Brick-safety
  independent of signature.
- **Signing & allowlist:** a node keeps a runtime allowlist of trusted Ed25519 signer pubkeys (none embedded
  in firmware; `ota key add/list/rm`). A `.mota` is eligible for **auto-install** only if signed by an
  allowlisted key, the signature verifies, and `image_hash` matches; otherwise it is manual-apply only with
  explicit confirmation. **Transfer needs no trust** — blocks are content-addressed against the signed root.
- **Policies (persisted):** `autofetch` ∈ {off, any, signed} (default off) gates automatic block fetching of
  own-target adverts; `autoinstall` ∈ {off, trusted} (default off) gates auto-apply of a COMPLETE signed +
  allowlisted fetch. Conservative defaults: a fresh node discovers + announces but never fetches/installs
  without operator intent.
- **Supersession:** a newer version announced mid-download does not abort the in-progress transfer
  (finish-current).

---

## 10. Multi-mota serve & the external "folder" relay

A node serves a **set** of mOTAs: its own firmware plus, optionally, an external folder of `.mota` files it
relays without holding them in flash. To peers it simply "has N mOTAs"; the relay is trustless (fetchers
verify everything). The serve side (`OtaManager`) keeps a lightweight registry of what it advertises and two
resident "views": `view0` (its own firmware) and one on-demand view loaded from a source when a request
targets an external mota. Every fetch message carries `manifest_id`, so dispatch is a registry lookup.

In a build with `-D OTA_FOLDER_PULL` (off by default, no host program supports it today) the same host-folder link is
also a **pull destination** (the reverse direction): `ota pull <#> folder`
fetches a `.mota` off the mesh and streams it onto the host as `<mid>.mota` via the seeder STORAGE ops
(`OP_STAT/BEGIN/WRITE/SREAD/FIN`, see `MotaSeederProto.h`), using a `FolderMotaStore` as the fetch's
`OtaStore` instead of RAM/flash. This captures an exact copy of a device's firmware — e.g. to build a delta
against firmware you don't have. Resume is bookkeeping-free: `BEGIN` 0xFF-fills the file and, on reconnect
after a link drop (the fetch PAUSES, holding progress on the host — no RAM/flash fallback), `STAT`+`SREAD`
let the fetcher recompute and refill only the missing blocks.

### 10.1 The `MotaSource` abstraction (`OtaSource.h`)

Transport-agnostic provider of one or more complete `.mota` as random-access bytes. The same serve code
drives USB-serial, BLE, a WiFi URL list, an NFS/samba mount, etc. — only `read()` differs.

```cpp
struct MotaDesc {                      // catalog metadata + region offsets (no whole image in RAM)
  uint8_t mid[4]; uint32_t target_id, fw_version; uint8_t codec_id, flags;
  uint32_t total_size, leaves_off, block_count, payload_off, payload_size;
};
class MotaSource {
  virtual uint8_t count();                                  // # mOTAs offered
  virtual bool    describe(uint8_t idx, MotaDesc& out);     // metadata + offsets
  virtual bool    read(uint8_t idx, uint32_t off, uint8_t* buf, uint32_t len);   // random-access bytes
};
```

To serve an external mota the node reads its manifest-minus-leaves + `leaves[]` into RAM (≤4 KB for ≤1024
blocks) and streams payload blocks from the source on demand; proofs are generated from the read leaves.

### 10.2 The `mota-seeder` transport (`MotaSeederProto.h`)

A `MotaSource` is fed by a host that serves a folder over the device's **USB serial** (the same console the
CLI uses — no extra hardware). The host in this
repository is the browser push page `tools/mota/web/mota_push.html` (Web Serial; it answers `COUNT` /
`DESCRIBE` / `READ` but not the capture ops). The standalone
[`motatool`](https://github.com/vk496/motatool) (`serve --serial` / `--tcp`, incl. capture) implements this
transport but still speaks format 2, so it does not work with this firmware. The device only emits request frames *while
actively serving a fetch*, and reads the reply synchronously, so over the shared USB console binary frames
coexist with the text CLI/logs (resync on magic + checksum). Little-endian, XOR-checksummed:

```
request  (device → host):  'M' 'S'  op(1)  args...                 xsum(1 = XOR of op+args)
response (host → device):  'm' 's'  op(1)  status(1)  payload...    xsum(1 = XOR of all prior)

OP_COUNT     0x01   args: -            → payload: count(1)
OP_DESCRIBE  0x02   args: idx(1)       → payload: MotaDesc wire (38 B)
OP_READ      0x03   args: idx(1) off(4) len(2)  → payload: len bytes
MotaDesc wire (38 B): mid[4] target_id(4) fw_version(4) codec(1) flags(1)
                      total_size(4) leaves_off(4) block_count(4) payload_off(4) payload_size(4)
status: 0 = OK, non-zero = error (out of range / past EOF).
```

Device CLI: `ota folder on` (attach + announce), `ota folder` (list), `ota folder off`. Build flag
`OTA_FOLDER_SERIAL` (default stream = console `Serial`; override `OTA_FOLDER_SERIAL_STREAM` + define
`OTA_FOLDER_SERIAL_BEGIN` for a dedicated UART). Verified on hardware: a RAK4631 relays a host folder to a
Heltec V3 over one USB cable, every block merkle-checked. (The WiFi companion's seeder port 5001 and its `ota` console
on port 5002 were removed: `motatool` was the only host for the first and the second had no password.)

**Transport-agnostic by design.** The request/response *semantics* (`COUNT` / `DESCRIBE(idx)` /
`READ(idx, off, len)` over a folder catalog) are independent of the link. The 2-byte magic + XOR checksum +
resync framing above exists for the shared USB-UART (an unframed byte stream); it is harmless over a
reliable stream, so `SerialMotaSource` also runs over any other Arduino `Stream`. A future framed link such as **BLE GATT** (an
Android phone relaying a folder) could carry the same ops with no magic/checksum at all — a request
characteristic write delivers `op + args`, the reply notifies `status + payload`. `motatool` reflects this
split (format 2 only, see above): a transport-free `SeederCore` (the catalog logic) under a swappable framing/transport layer.

---

## 11. CLI surface (`OtaCli.cpp`)

User-facing OTA data should travel via `CMD_OTA_*` companion binary frames; the text CLI below is
debug/operator oriented and replies are `snprintf`-bounded into a 160-byte buffer.

Commands take intuitive aliases (matched by the first word; see `is_cmd` in `OtaCli.cpp`) so they're easy
to type and read — `status`/`neighbors`/`pull`/`drop`/`applydelta` are the canonical names, the aliases are
the recommended user-facing forms. Output is plain-language (a user-facing guide lives at
[ota_user_guide.md](ota_user_guide.md)).

```
ota help | ?                       list the commands
ota status | st  (or bare `ota`)   plain-language: running fw, the one fetch session (state/%/id), serving, keys
ota ls | neighbors | nbrs | updates | n   discovered updates (queries sources; rows arrive async via OTA_HAVE)
ota get | pull | download <#|mid8> flash   fetch a chosen mOTA (manual; works regardless of autofetch)
                                   (folder [validate]: to the host folder instead, -D OTA_FOLDER_PULL builds, §10)
ota install | apply | applydelta   verify + approve + (ESP32) apply / (nRF52) reboot-to-bootloader
ota install force                  the same, and accept a bootloader image older than the running one (codec 5)
ota cancel | drop | stop           drop the current fetch session (frees the slot; stops re-seeding)
ota update | upd <mid8> [fetch]    targeted update of THIS node: fetch + install when verified (admin consent)
ota nudge <pubkey> <mid8> [fetch]  flood an OTA_NUDGE to a remote node (key: full or >= 12 hex chars) (§8.7)
ota host [<mid8> | drop]           keep a signed .mota from the folder here and serve it; bare = status (§8.8)
ota host nudge <pubkey> [fetch]    the hosting node nudges that node itself (repeats; `nudge clear` empties)
ota announce | adv                 serve self + send a beacon now
ota self | id                      print this firmware's EndF (body/image size, base_hash)
ota prev [off]                     the delta this node was updated with: show / stop offering it until reboot (§8.9)
ota folder | fold [on|off]         attach/detach an external .mota folder (host daemon) ; bare = list
ota config | cfg | set [autofetch|autoinstall|checkpoint|push|hops|advert|serve|airtime|region] ...   show/set persisted policy
                                   (serve all|delta: offer own full image + full re-seeds, or deltas only; all: ESP32 only)
                                   (region <name>|*: flood scope of the OTA packets this node sends, §8.10)
                                   (airtime <1..100>|off: OTA share of this node's duty budget, §8.11)
                                   (fastlane <MHz> <kHz> <sf> <cr>|off: side channel for operator transfers, §8.12)
                                   (fastlane airtime <1..100>: share of the duty budget on the lane, default 100)
ota key | keys [add|rm <hex>]      trusted signer allowlist ; bare = list
```

---

## 12. Apply & bootloader contract

- **ESP32 (A/B):** applied in-firmware via the detools decoder into the inactive OTA slot
  (`OtaApply.cpp::ota_apply_detools_mota` + `OtaStoreFlashEsp32`), then set-boot + reboot (power-safe,
  rollback-capable). No bootloader changes. Erase ranges must be sector-aligned (4096).
- **nRF52 (single-slot):** the running firmware **never** flashes the app. `ota applydelta` verifies fully
  (`image_hash`, `base_hash`, signature/allowlist, `hw_id`), writes `approval = "APRV"`, then reboots into
  the modified bootloader (`Adafruit_nRF52_Bootloader_OTAFIX`). The bootloader:
  1. **scans flash for `MAGIC`** to find the staged `.mota` (it must NOT trust any stored size),
  2. re-checks `TRAILER`, `image_hash`, `approval == "APRV"`, and that the delta's `base_hash` equals the
     running firmware's `EndF.body_hash` (recomputed by scanning for `EndF` — never trust `bank_0_size`),
  3. applies the in-place codec over the app region and boots only if the result hashes to `image_hash`.

  **Power-safe apply (bootloader feature `MOTA_BL_FEAT_JOURNAL`, marker byte 12).** The page just below
  `FS_START` (`MOTA_NRF52_JOURNAL` = 0xD3000) belongs to the bootloader; the app stages strictly below it
  (`MOTA_NRF52_STAGE_TOP`). At the commit point the bootloader, in this order: (1) erases the journal and
  writes the container address and `image_hash[0..8)`, and the magic `"MJN2"` last, so a power cut in between
  leaves no journal; (2) clears `approval` by bit-clearing in
  place (never an erase — an erase there could wipe the container header on a power cut); (3) marks the app
  invalid in the bootloader settings, so a half-patched image is never booted. Each completed detools
  in-place step sets its own journal word to 0 (no erase; the nRF52840 allows two writes to a word between erases),
  after the step's page writes are flushed. Up to mota3.2.3 the magic was `"MJNL"`, written first, with one *bit* per
  step; a newer bootloader ignores such a page. On every boot — *before* the DFU-mode decision, which would otherwise park in BLE DFU — an
  unfinished journal resumes the apply (detools skips completed steps), re-verifies `image_hash` and commits
  the settings; a journal that names no valid container is abandoned (→ DFU, code `0xBA`). Verified on the
  host by cutting power before every flash operation, and again at every operation of the resumed apply:
  every combination ends in the new image (or, before the commit point, the untouched old one).
  Compatibility: an older bootloader finds the new app's container (it just scans below `FS_START`); an
  older app's container overlaps the journal page, so a journalling bootloader refuses it (nothing applied).

  **High staging (bootloader feature `MOTA_BL_FEAT_HIGH_STAGE`, 0x02).** Repeater and sensor builds create
  no ExtraFS, so `0xD4000..0xED000` is free. There the app stages below `MOTA_NRF52_STAGE_TOP_HIGH` (0xEC000,
  the page under InternalFS, which is then the journal) and requests the apply with `GPREGRET = 0x6B` instead
  of `0x6A`. Room for a staged in-place delta: 155,648 B instead of 53,248 B (S140 v6; 4 KB less on v7), with
  the 640 KB workspace the push page uses (`MOTA_NRF52_INPLACE_MEMORY`, 0xA0000; it was 608 KB, which left 188,416 and 86,016 B).
  The app uses it only when all three agree (`mota_nrf52_stage_top`): the role overrides
  `mota_nrf52_role_keeps_extrafs_free()`, the link map's `__flash_arduino_end` reaches InternalFS (an
  `*_extrafs` ldscript ends at 0xD4000), and the bootloader announces the feature. The bootloader cannot see
  the role, so it uses the high layout only on a `0x6B` request or when a high journal is already active;
  a low request never scans, erases or writes above `0xD3000`, and a high journal that names no valid
  container is left untouched (on a companion that page is ExtraFS data) and does not hold back a new request. `ota` shows `bl:…+high`.

  **Workspace check.** The bootloader rebuilds the image in `[APP_BASE, APP_BASE + memory_size)` (the
  `--inplace-memory` in the detools header) while it reads the patch from the container, so the container
  must start at or above that end. A larger delta is staged lower; the app refuses to approve it ("update too
  large to install here") and the bootloader refuses it before the commit point (`blrc` `0xBC`).

The signature proves author authenticity; `approval` proves local owner consent — both required to apply.

> **Bootloader testing note:** always test apply with a *real different* image (base ≠ target). A same-image
> (X→X) "delta" trivially reproduces the target and gives a false positive.

---

## 13. Versioning of this spec

`format_ver = 3` (v3: sha2-256:8 merkle digests, `payload_hash`, 6×171 B DATA fragments, `OTA_PROTO_VER`
in discovery). A parser accepts exactly this value and rejects anything else — there is one container
format, fixed-layout, and no compatibility shims to carry. If the format ever needs to change, bump
`format_ver`; the multihash `hash_algo` separately allows swapping the digest family without a format
bump. Unknown `codec_id` / `ota_msg_type` values are ignored (a node simply won't fetch what it can't apply).
The LoRa protocol has its own `OTA_PROTO_VER` (in `OTA_ADV` / `OTA_HAVE`): nodes of different protocol
versions do not see each other's offerings, so mixed firmware never starts a transfer that would stall. The
nRF52 bootloader advertises the highest `format_ver` it can apply (`MOTABLDR.apply_abi`, now 3); the app
refuses to approve a `.mota` the bootloader can't parse.
