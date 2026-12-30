#pragma once

#include <stdint.h>
#include <stddef.h>

// On-the-wire constants for the MeshCore OTA `.mota` container and protocol.
// Normative definition: docs/ota_protocol.md (v1). Mirrors tools/mota/motalib.py.
//
// Portable: no Arduino / RadioLib includes. Compiles on the native host (unit tests) and on device.

namespace mesh {
namespace ota {

// ---- container framing ----------------------------------------------------
static const uint8_t  MOTA_MAGIC[4]    = { 'm', 'O', 'T', 'A' };   // 6D 4F 54 41
static const uint8_t  MOTA_TRAILER[5]  = { 'v', 'k', '4', '9', '6' }; // 76 6B 34 39 36
static const uint8_t  ENDF_MAGIC[4]    = { 'E', 'n', 'd', 'F' };   // 45 6E 64 46
// Fixed 56-byte trailer (docs/ota_protocol.md §2): marker(4) body_len(4) body_hash8(8) + a self-describing
// identity block fw_version(4) target_id(4) hw_id(32). No optional/variable parts.
static const uint32_t ENDF_LEN         = 56;

// ---- manifest -------------------------------------------------------------
static const uint8_t  MOTA_FORMAT_VER  = 3;      // fixed-layout manifest (see offsets below)
// v3 vs v2: merkle leaves/nodes/root are sha2-256:8 (was :4 — a 2^32 second preimage forged a block that
// passed its proof and was re-seeded swarm-wide), plus a signed payload_hash (sha2-256:32 of the PAYLOAD)
// checked before a download is COMPLETE / re-seeded. Also the LoRa protocol version below.
static const uint8_t  HASH_ALGO_SHA256 = 0x12;   // multihash code

// Fixed manifest layout (manifest-minus-leaves) — every field is present at a constant offset, so the
// parser is plain offset reads (docs/ota_protocol.md §4). base_hash/signer_pubkey/signature are always
// present (zero-filled when not applicable); only leaves[] (after `approval`) is variable.
static const uint32_t MOTA_OFF_FLAGS        = 1;    // 1
static const uint32_t MOTA_OFF_TARGET       = 3;    // 4  target_id
static const uint32_t MOTA_OFF_FWVER        = 7;    // 4  fw_version
static const uint32_t MOTA_OFF_IMAGE_SIZE   = 11;   // 4
static const uint32_t MOTA_OFF_PAYLOAD_SIZE = 15;   // 4
static const uint32_t MOTA_OFF_BSL          = 19;   // 1  block_size_log2
static const uint32_t MOTA_OFF_ROOT         = 20;   // 8  merkle_root (sha2-256:8)
static const uint32_t MOTA_OFF_IMAGE_HASH   = 28;   // 32
static const uint32_t MOTA_OFF_PAYLOAD_HASH = 60;   // 32 sha2-256:32 of PAYLOAD
static const uint32_t MOTA_OFF_CODEC        = 92;   // 1
static const uint32_t MOTA_OFF_HW_ID        = 93;   // 32
static const uint32_t MOTA_OFF_BASE_HASH = 125;  // 8  (zero for a full image)
static const uint32_t MOTA_OFF_SIGNER    = 133;  // 32 (zero when unsigned)
static const uint32_t MOTA_OFF_SIGNATURE = 165;  // 64 (zero when unsigned) — covers manifest[0,165)
static const uint32_t MOTA_OFF_APPROVAL  = 229;  // 4
static const uint32_t MOTA_MFL           = 233;  // manifest-minus-leaves length (constant)
static const uint32_t MOTA_SIGNED_LEN    = 165;  // bytes the signature covers (manifest[0, signer_end))

// hw_id: a fixed 32-byte, NUL-padded ASCII string naming the hardware a firmware can boot on (e.g.
// "RAK4631", "Heltec_v3"). Same hw_id == bootable-compatible (a role switch on the same board keeps it;
// different MCU/board differs). It sits in the SIGNED region of the manifest, so it can't be tampered.
// The applier refuses a `.mota` whose hw_id differs from the device's own (brick-safety, esp. for a manual
// cross-target `ota get`). An empty hw_id on either side = "unknown", and the check is skipped.
static const uint8_t  MOTA_HW_ID_LEN   = 32;

static const uint8_t  MFLAG_FULL       = 0x01;   // 0 = delta/partial, 1 = full image
static const uint8_t  MFLAG_SIGNED     = 0x02;

static const uint8_t  CODEC_FULL                 = 0;
static const uint8_t  CODEC_DETOOLS_SEQUENTIAL   = 1;
static const uint8_t  CODEC_DETOOLS_INPLACE      = 2;
// A detools SEQUENTIAL (CRLE) patch wrapped in an "LZMA alone" stream (lc0 lp0 pb0, 4 KB dict, real size in
// the header). Several times smaller on the air when code moved; the node unwraps it while applying, so the
// detools apply path is unchanged (OtaLzma.h). Nodes that don't list it in codecOk() never fetch it.
static const uint8_t  CODEC_DETOOLS_SEQUENTIAL_LZMA = 3;
// A detools IN-PLACE patch (nRF52) wrapped the same way. The OTAFIX bootloader unpacks it while applying, with a
// small decoder fixed to these settings (ota_lzma.h); the app decodes it once before approving
// (OtaInplaceLzma.h). Only fetched by nodes whose bootloader lists codec 4 in its codec mask.
static const uint8_t  CODEC_DETOOLS_INPLACE_LZMA = 4;
// A new BOOTLOADER for an nRF52 (full image, never a delta): the payload is MOTA_BL_IMAGE_PAD zero bytes and
// then the whole bootloader region (MOTA_BL_IMAGE_SIZE bytes from 0xF4000). The pad puts the image on a word
// boundary in the staged container, so the OTAFIX bootloader lets the MBR copy it from there. image_hash is
// over the image (without the pad). Target id: ota_bl_target_id(board name), see OtaBlImage.h. Only fetched by
// nodes whose bootloader lists codec 5, and only installed on an explicit `ota install` / `ota update`.
static const uint8_t  CODEC_BOOTLOADER = 5;
static const uint32_t MOTA_BL_IMAGE_PAD  = 3;
static const uint32_t MOTA_BL_IMAGE_SIZE = 0xFE000 - 0xF4000;   // 40 KB: the nRF52840 bootloader region

// ---- firmware version ------------------------------------------------------
// The comparable uint32 carried in the manifest + EndF identity: MAJOR<<24 | MINOR<<16 | PATCH<<8 | PRE.
// 0 == "unknown" (e.g. a dev build with no dotted version). Defined once here so the pack/unpack layout
// isn't re-derived with raw shifts at each call site (OtaSelf builds it, OtaCli renders it).
struct FwVersion {
  uint8_t major, minor, patch, prerelease;
  static FwVersion unpack(uint32_t v) {
    return { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
  }
  uint32_t pack() const {
    return ((uint32_t)major << 24) | ((uint32_t)minor << 16) | ((uint32_t)patch << 8) | prerelease;
  }
};

// ---- hash truncations -----------------------------------------------------
static const uint8_t  MH4  = 4;    // sha2-256:4  (manifest_id on the wire, set_digest)
// Merkle digest length (leaves, internal nodes, root, proof siblings). sha2-256:8 => forging a block whose
// leaf matches costs ~2^64 hashes. 16 would not fit: an 11-level proof (2048 blocks) would be 184 bytes.
static const uint8_t  OTA_HASH_LEN = 8;
static const uint8_t  MH8  = 8;    // sha2-256:8  (base/EndF body hash)
static const uint8_t  MH32 = 32;   // sha2-256:32 (image security anchor)

// ---- approval marker (manifest field, after the signature) ----------------
static const uint8_t  APPROVAL_NOT[4] = { 0xFF, 0xFF, 0xFF, 0xFF };
static const uint8_t  APPROVAL_YES[4] = { 'A', 'P', 'R', 'V' };   // 41 50 52 56
// Only in the local copy of an unfinished download: an operator started it. A reboot-resume reads it back (fastlane);
// it is set back to APPROVAL_NOT before the download is finalized and is never sent. Not an approval.
static const uint8_t  APPROVAL_OPERATOR[4] = { 'O', 'P', 'E', 'R' };

// ---- LoRa protocol --------------------------------------------------------
// The packet payload type is PAYLOAD_TYPE_OTA (0x0C), defined in src/Packet.h for the core dispatch.

enum OtaMsgType : uint8_t {
  OTA_ADV          = 0x01,
  OTA_QUERY        = 0x02,
  OTA_HAVE         = 0x03,
  OTA_GET_MANIFEST = 0x04,
  OTA_MANIFEST     = 0x05,
  OTA_REQ          = 0x06,   // request a window of blocks' DATA fragments
  OTA_DATA         = 0x07,   // one fragment of a block's data (self-describing by frag_off; no proof)
  OTA_REQ_PROOF    = 0x08,   // request the merkle proof for one block (data + proof are fetched separately)
  OTA_PROOF        = 0x09,   // the merkle proof for one block
  OTA_GET_LEAVES   = 0x0A,   // request the target's merkle leaves[] (motatool warm-start; bitmap-fragmented)
  OTA_LEAVES       = 0x0B,   // a fragment of the leaves[] array (for host-side seed leaf-diff)
  OTA_NUDGE        = 0x0C,   // "node <pubkey prefix>: fetch (+install) mid X" — acted on only if the target
                             // opted in (`ota config push trusted`) AND the mota is signed by a key it trusts
  // fastlane (`ota config fastlane`, OtaFastLane.h): zero-hop only, never relayed
  OTA_FL_REQ       = 0x0D,   // fetcher -> direct neighbours: "move this transfer to our fastlane channel?"
  OTA_FL_OFFER     = 0x0E,   // a neighbour holding the mota: yes (code 0) or why not
  OTA_FL_GO        = 0x0F,   // fetcher picks one offer: both switch
  OTA_FL_PING      = 0x10,   // on the fastlane: fetcher -> seeder, "can you hear me?"
  OTA_FL_PONG      = 0x11,   // on the fastlane: seeder -> fetcher
  OTA_FL_DONE      = 0x12,   // on the fastlane: fetcher is finished, both switch back
  OTA_FL_ACK       = 0x13,   // seeder -> fetcher on the main channel: "GO received, switching now"
};
static const uint8_t  OTA_NUDGE_PREFIX = 6;   // bytes of the target node's public key a nudge addresses
static const uint8_t  NUDGE_FLAG_INSTALL = 0x01;  // install once fetched + verified (else download only)

static const uint16_t OTA_DEFAULT_BLOCK_SIZE = 1024;
// LoRa protocol version, carried in OTA_ADV and OTA_HAVE. Nodes only discover / fetch from peers with the
// SAME version, so mixed firmware never starts a transfer that would silently stall (v3 also changed the
// DATA fragment size and the proof/leaves digest length). Bump on any incompatible wire change.
static const uint8_t  OTA_PROTO_VER = 3;
static const uint8_t  OTA_DEFAULT_HOP_LIMIT  = 3;

} // namespace ota
} // namespace mesh
