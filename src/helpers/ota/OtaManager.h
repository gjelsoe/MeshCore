#pragma once

#include <stdint.h>
#include <stddef.h>
#include "OtaFormat.h"
#include <MeshCore.h>                 // MAX_PACKET_PAYLOAD (fragment-size compile check)
#include "OtaByteIO.h"
#include "OtaStore.h"
#include "MotaContainer.h"
#include "OtaSource.h"

// Transport-agnostic OTA session engine (docs/ota_protocol.md §5/§8). It SERVES a complete `.mota`
// (answering GET_MANIFEST / REQ) and/or FETCHES one into an OtaStore (verifying every block against
// the signed merkle root via proofs). It is portable (no Arduino / radio / Ed25519) so it can be
// driven by a host simulation; a thin Mesh adapter wires it to PAYLOAD_TYPE_OTA on device.
//
// Transfer is per-block and 2-phase: a 1 KB logical block is fetched as self-describing DATA fragments
// (frag_off, so any peer can serve any fragment — BitTorrent-style), reassembled, then its merkle PROOF
// is requested separately and verified against the signed root before the block is committed.

namespace mesh {
namespace ota {

// Emit an OTA message (one packet payload). `flood`=true for announce/query, false for direct replies.
typedef void (*OtaSend)(void* ctx, const uint8_t* msg, uint16_t len, bool flood);

// Read `len` payload bytes at offset `off` from the serve source (flash-backed self-serve); false on
// error. nullptr means the payload is a contiguous RAM buffer (the staged `.mota`).
typedef bool (*ServeReadFn)(void* ctx, uint32_t off, uint8_t* buf, uint32_t len);

#ifndef OTA_PROOFGEN_SCRATCH
#define OTA_PROOFGEN_SCRATCH 4096   // server proof-gen working buffer: 4096/OTA_HASH_LEN = 512 blocks (512 KB)
#endif

#ifndef OTA_MAX_BLOCK
#define OTA_MAX_BLOCK 1024          // largest logical block (merkle leaf unit) = reassembly buffer size
#endif
#ifndef OTA_CHECKPOINT_BLOCKS
#define OTA_CHECKPOINT_BLOCKS 4     // persist progress (store.checkpoint) every N committed blocks (resume)
#endif
#ifndef OTA_ADVERT_INTERVAL_MINS
#define OTA_ADVERT_INTERVAL_MINS 1440   // re-advertise our served set every N minutes after the boot burst (24h)
#endif
#ifndef OTA_HOP_LIMIT_DEFAULT
#define OTA_HOP_LIMIT_DEFAULT 3         // default OTA flood reach in hops: accept <= N, relay while < N (0=direct)
#endif
#ifndef OTA_MF_FRAG
#define OTA_MF_FRAG 176             // manifest bytes per OTA_MANIFEST fragment (<= MAX_PACKET_PAYLOAD - header)
#endif
#ifndef OTA_MF_MAXFRAG
#define OTA_MF_MAXFRAG 4            // max manifest fragments (the fixed 197 B manifest is always 2)
#endif
#ifndef OTA_MANIFEST_MAX_RETRY
#define OTA_MANIFEST_MAX_RETRY 20   // give up (FAILED) after this many GET_MANIFEST retries — frees the slot
#endif
// OTA_FOLDER_PULL (off by default): `ota get <#> folder [validate]`, capture another node's .mota onto a host
// folder. Both ends need it for `validate`: a node without it does not answer OTA_GET_LEAVES.
// Leaf-diff warm-start (`validate`): bulk-fetch the target's leaves[], diff a seed build
// locally, pull DATA only for mismatches. OTA_LEAVES is bitmap-fragmented like OTA_MANIFEST so a want_mask
// retry never re-bursts (anti-deadlock). The mask is a fixed uint16, so leaves are capped at MAXFRAG frags.
#ifndef OTA_LEAVES_FRAG
#define OTA_LEAVES_FRAG 176         // leaf bytes per OTA_LEAVES fragment (<= MAX_PACKET_PAYLOAD - 7 header) = 22 leaves
#endif
#ifndef OTA_LEAVES_MAXFRAG
#define OTA_LEAVES_MAXFRAG 16       // fixed want_mask width (uint16) -> at most 16 leaf fragments
#endif
#ifndef OTA_DIFF_MAX_BLOCKS
#define OTA_DIFF_MAX_BLOCKS 352     // = MAXFRAG*(OTA_LEAVES_FRAG/OTA_HASH_LEN); warm-start unavailable above (full fetch)
#endif
#ifndef OTA_LEAVES_MAX_RETRY
#define OTA_LEAVES_MAX_RETRY 20     // give up (FAILED) after this many GET_LEAVES retries
#endif
#ifndef OTA_DIFF_BATCH
#define OTA_DIFF_BATCH 48           // seed blocks diffed per loop tick (bounded so the diff never blocks the
#endif                              // main loop long enough to starve the radio / trip the watchdog)
#ifndef OTA_MAX_SOURCES
#define OTA_MAX_SOURCES 12          // heard OTA sources (beacon senders) tracked (LRU); ~12 B each
#endif
#ifndef OTA_MAX_SERVE
#define OTA_MAX_SERVE 12            // mOTAs THIS node offers (own fw + external folder); == one HAVE fragment
#endif
#ifndef OTA_MAX_SOURCE_OBJ
#define OTA_MAX_SOURCE_OBJ 4        // external MotaSource objects (folders/transports) attached at once
#endif
#ifndef OTA_SRC_MANIFEST_MAX
#define OTA_SRC_MANIFEST_MAX 256    // manifest-minus-leaves buffer for the loaded source mota (head+sig+approval)
#endif
#ifndef OTA_MAX_CATALOG
#define OTA_MAX_CATALOG 12          // distinct mOTAs catalogued from OTA_HAVE replies (LRU)
#endif
#ifndef OTA_QUERY_MIN_MS
#define OTA_QUERY_MIN_MS 300        // min delay before sending a catalog query (overhear-suppression window)
#endif
#ifndef OTA_QUERY_SPREAD_MS
#define OTA_QUERY_SPREAD_MS 4000    // random jitter span so 50 neighbours don't all query at once (storm)
#endif
// A node that just booted beacons a few times ~20 s apart. Our own next beacon may be a day away, so a holder
// answers with one now, or the new node would not hear of the update until then.
#ifndef OTA_BURST_GAP_MIN_MS
#define OTA_BURST_GAP_MIN_MS 10000  // two beacons of one node this far apart (not a relayed copy) ...
#define OTA_BURST_GAP_MAX_MS 45000  // ... and at most this far (not the periodic one, >= 1 min): it just booted
#endif
#ifndef OTA_WELCOME_SPREAD_MS
#define OTA_WELCOME_SPREAD_MS 8000  // random wait before the answer; cancelled if a node with the same set beacons
#define OTA_WELCOME_EVERY_MS 60000  // at most one such answer per minute
#endif
#ifndef OTA_HEARD_SPREAD_MS
#define OTA_HEARD_SPREAD_MS 8000    // a transfer of an unknown mota is heard: random wait before its manifest is asked for
#define OTA_HEARD_EVERY_MS 600000   // the same mota is not looked at again within this time
#endif
#ifndef OTA_REQ_SPREAD_MS
#define OTA_REQ_SPREAD_MS 3000      // initial random hold before a fetch's first REQ (de-sync N fetchers)
#endif
#ifndef OTA_REQ_SUPPRESS_MS
#define OTA_REQ_SUPPRESS_MS 2500    // after overhearing a peer's REQ for a block, don't also request it —
#endif                              // its DATA is broadcast and will fill our hole too (swarm de-dup)
#ifndef OTA_SERVE_SUPPRESS_MS
#define OTA_SERVE_SUPPRESS_MS 1500  // don't re-serve a block whose DATA we just overheard another holder send
#endif                              // (so multiple sources of the same mota don't duplicate-broadcast it)
// Fragment-train wait (main channel): a block goes out as up to 6 DATA fragments plus its proof, back to back,
// and listen-before-talk does not see the short gaps between them. A fetcher that hears someone else's train
// therefore holds its own next request until the train should be over (fragments left x packet airtime), plus a
// random spread so that several waiting fetchers do not all start at that same moment.
#ifndef OTA_TRAIN_GAP_MS
#define OTA_TRAIN_GAP_MS 50         // slack per packet of a train (the holder's turnaround between packets)
#endif
#ifndef OTA_PEER_ACTIVE_MS
#define OTA_PEER_ACTIVE_MS 300000   // another fetcher was heard this recently: spread our requests randomly (both
#endif                              // complete a block on the same packet, so they would ask on the same instant)
#ifndef OTA_TRAIN_MAX_PKTS
#define OTA_TRAIN_MAX_PKTS 16       // never hold a request longer than this many packets (two whole blocks), so a
#endif                              // busy channel delays a fetcher but cannot starve it
#ifndef OTA_FRAG_DATA
#define OTA_FRAG_DATA 171           // data bytes per DATA fragment (<= MAX_PACKET_PAYLOAD - 9-byte header)
#endif                              // 171 -> a 1 KB block is 6 fragments (was 160 -> 7): ~14% fewer packets
                                    // and one fewer loss opportunity per block. Wire format: both ends must agree.
static_assert(OTA_FRAG_DATA + 9 <= MAX_PACKET_PAYLOAD, "OTA_DATA fragment must fit one packet");
static_assert((OTA_MAX_BLOCK + OTA_FRAG_DATA - 1) / OTA_FRAG_DATA <= 16, "a block must fit the 16-bit fragment mask");
// Retry pacing (fetcher). A request is re-sent only after the expected reply time has passed with no
// progress: (expected packets + 2) x per-packet airtime x 2 (queueing/relay slack), doubled per consecutive
// stalled retry and clamped to [MIN, MAX]. The per-packet airtime is fed by Mesh from the radio
// (set_airtime_ms). A fixed short tick re-requested a whole block before its first fragment could even
// arrive on slow presets (REQ + DATA > 3 s at SF8/BW62.5), which snowballed into congestion collapse.
// OTA_RETRY_MIN_MS must stay above the Mesh OTA dedup TTL (OTA_SEEN_TTL_MS) so an identical retry is
// relayed again by intermediate repeaters.
// Reassembly slots: 1 for the block WE requested + (N-1) for blocks overheard from peers' requests, so a
// swarm actually shares the broadcast DATA instead of every fetcher pulling every block itself. Each slot
// costs OTA_MAX_BLOCK (1 KB) of RAM. 1 = no overhearing (old behaviour, smallest footprint).
#ifndef OTA_REASM_SLOTS
#define OTA_REASM_SLOTS 4
#endif
static_assert(OTA_REASM_SLOTS >= 1 && OTA_REASM_SLOTS <= 8, "OTA_REASM_SLOTS must be 1..8");
#ifndef OTA_XSLOT_TTL_MS
#define OTA_XSLOT_TTL_MS 60000      // an overheard partial block with no new fragment for this long is dropped
#endif
// Deferred re-serve: a node that is NOT the origin of a mota (it re-seeds a completed download, or holds
// a block of an in-progress one) answers a REQ / REQ_PROOF only after a random delay, and cancels if it
// overhears someone else broadcast that data meanwhile. In one broadcast neighbourhood the origin answers
// first and the re-seeders stay silent; where the origin is out of range a re-seeder still answers.
// Without this every holder answered every request (each reply already queued before the others' went out).
// Serve DATA of blocks we already hold WHILE still fetching (swarm re-serve during the transfer). Helps
// only when the origin is out of range of some fetchers; inside one neighbourhood it mostly duplicates
// the origin (measured: 84% of all DATA, 41% needed by nobody). Completed downloads re-seed regardless.
#ifndef OTA_PARTIAL_RESERVE
#define OTA_PARTIAL_RESERVE 1
#endif
#ifndef OTA_RESERVE_SPREAD_MIN_MS
#define OTA_RESERVE_SPREAD_MIN_MS 2000
#endif
// Backpressure: a node whose TX queue already holds this many packets does not take on more OTA answers
// (the fetcher retries later). Without it a busy origin's queue grew to minutes, every reply arrived after
// the requester had already retried, and the duplicates kept the queue long — congestion again.
#ifndef OTA_ANSWER_SLOTS
#define OTA_ANSWER_SLOTS 3          // several holders of one mota take turns answering: latest slot (0 = at once)
#endif
#ifndef OTA_ANSWER_REPEAT_MS
#define OTA_ANSWER_REPEAT_MS 300000 // the same request again within this time: our answer was lost
#endif
#ifndef OTA_SERVE_MAX_BACKLOG
#define OTA_SERVE_MAX_BACKLOG 10
#endif
#ifndef OTA_RETRY_MIN_MS
#define OTA_RETRY_MIN_MS 8000
#endif
#ifndef OTA_SOLO_RETRY_MIN_MS
#define OTA_SOLO_RETRY_MIN_MS 1000  // fastlane: shortest loss-recovery wait (only our seeder on the channel)
#endif
#ifndef OTA_NUDGE_PREEMPT_MS
#define OTA_NUDGE_PREEMPT_MS 600000UL  // a nudge may replace an operator one-shot that gained no block for this long
#endif
#ifndef OTA_REQUEST_TTL_MS
#define OTA_REQUEST_TTL_MS 3600000UL   // an operator's request (`ota get` / `ota update`) whose manifest never came: dropped
#endif
#ifndef OTA_NUDGE_TTL_MS
#define OTA_NUDGE_TTL_MS 600000UL      // the same for a nudge (nobody vouches for it until the manifest is verified)
#endif
#define OTA_UNFIT_STAGED_BETTER 0xFE   // fit_refused(): fits, but the download that waits for `ota install` is better
#ifndef OTA_PARK_RETRIES
#define OTA_PARK_RETRIES 30         // block requests in a row without any answer (about an hour): the source is gone,
#endif                              // so the transfer is parked until its mota is offered again
#ifndef OTA_PARK_QUERY_MS
#define OTA_PARK_QUERY_MS 3600000UL    // parked: ask the known sources after 1 h, 2 h, 4 h, ... (at most a day)
#endif
// Hosting (`ota host`): copy a .mota for OTHER nodes from an attached folder into the fetch store and serve
// it as its origin, so the computer that supplied it can be unplugged. The copy runs a few hundred bytes per
// host_step() (main loop) so the radio keeps being serviced; the host then re-sends the nudges itself.
#ifndef OTA_HOST_STEP_BYTES
#define OTA_HOST_STEP_BYTES 384
#endif
#ifndef OTA_HOST_MAX_NUDGE
#define OTA_HOST_MAX_NUDGE 8           // nodes a host keeps nudging
#endif
#ifndef OTA_HOST_NUDGE_TRIES
#define OTA_HOST_NUDGE_TRIES 5         // nudges per node (one unacknowledged flood each)
#endif
#ifndef OTA_HOST_NUDGE_INTERVAL_MS
#define OTA_HOST_NUDGE_INTERVAL_MS 120000UL
#endif
#ifndef OTA_HOST_BUSY_MS
#define OTA_HOST_BUSY_MS 60000UL       // hold re-sends while the hosted mota was fetched this recently
#endif
#ifndef OTA_RETRY_MAX_MS
#define OTA_RETRY_MAX_MS 120000
#endif
#ifndef OTA_RETRY_BACKOFF_MAX
#define OTA_RETRY_BACKOFF_MAX 4     // max doublings of the retry timeout
#endif
// nRF52 note: a flash page-erase halts the CPU (~85 ms, code runs from flash) and starves the LoRa RX,
// so writing to flash on every received packet drops in-flight DATA and the transfer stalls. The SD-safe
// driver (Adafruit flash_nrf5x) always erases on flush, so there is no erase-free write; instead
// OtaStoreFlashNrf52 COALESCES to the 4 KB page (the erase unit) and writes each page once — RAM stays
// O(one page), never O(mota). It pins flash page 0 (header+manifest+merkle leaves, which update all
// transfer long) in RAM and streams the payload through one sliding page buffer, flushing page 0 and the
// last page at finalize() (radio idle). Flash is then touched ~once per 4 KB (≈1 per 4 blocks), not per
// packet; a small delta that fits page 0 does ZERO flash I/O until COMPLETE. (Pacing alone is not enough.)

class OtaManager {
public:
  // PAUSED: the transfer stands still with its progress kept. Either parked() (see OTA_PARK_RETRIES), or
  // a folder-destination write failed mid-transfer (the seeder link dropped). Then progress is held on
  // the host; the manager stops requesting and does NOT fall back to RAM/flash. resumeStaged() (called on
  // reconnect) re-STATs the host file, recomputes which blocks are missing, and resumes.
  enum FetchState : uint8_t { IDLE, WANT_MANIFEST, WANT_LEAVES, FETCHING, COMPLETE, FAILED, PAUSED };

  // Sentinel for "no block" in the reassembly / peer-REQ / recently-served slots (a real block index is
  // a small uint16, so 0xFFFFFFFF is never valid).
  static const uint32_t NO_BLOCK = 0xFFFFFFFFu;

  // --- multi-mota serve ---  A ServeView is everything a serve handler needs for ONE mota. Two can be
  // resident: view0 = our own fw / a RAM `.mota` (always loaded), plus one on-demand source view that is
  // (re)loaded from a MotaSource when a request targets a different external mota. Requests dispatch by
  // manifest_id (carried in every fetch message) -> the matching ServeView via resolve().
  struct ServeView {
    bool          valid = false;
    MotaManifest  m;                       // parsed manifest (fields/pointers into the backing buffers)
    uint16_t      mfl = 0;                 // manifest-minus-leaves length (the OTA_MANIFEST payload)
    ServeReadFn   read = nullptr;          // payload reader (nullptr => m.payload is contiguous in RAM)
    void*         read_ctx = nullptr;
    uint8_t*      scratch = nullptr;       // proof-gen working buffer (>= block_count*OTA_HASH_LEN)
    uint32_t      scratch_sz = 0;
  };
  // A lightweight catalog entry: what we advertise per mota + how to load its ServeView on demand.
  struct ServeEntry {
    uint8_t     mid[4];
    uint32_t    target_id, fw_version;
    uint8_t     codec_id, flags;
    uint32_t    have_count;                // blocks we currently hold (== block_count when complete)
    bool        is_self;                   // true => entry is view0 (our own fw / RAM mota)
    bool        is_fetch;                  // true => load from our own fetch store (a completed download we re-seed)
    MotaSource* src;                       // else: load from this external source ...
    uint8_t     src_idx;                   // ... at this index
    MotaDesc    desc;                      // cached region offsets (source / fetch entries)
  };
  // Context for the source-payload reader trampoline (maps a payload-relative offset to a backing read:
  // an external MotaSource, or — when `store` is set — our own fetch store, for re-seeding a completed mota).
  struct SrcReadCtx { MotaSource* src; uint8_t idx; uint32_t payload_off; OtaStore* store; };

  void begin(uint32_t my_target_id, OtaSend send, void* ctx);

  // --- serve ---  Provide a complete, contiguous `.mota` to serve (caller keeps it alive).
  bool serve(const uint8_t* mota, uint32_t len);
  // Serve from a non-contiguous source (e.g. our own firmware in flash): a pre-assembled manifest
  // (manifest-minus-leaves, `mfl` bytes), the pre-computed merkle `leaves` (kept alive by caller), and a
  // `read` callback for payload blocks. Lets a node host its own image without holding it in RAM.
  bool serve_self(const uint8_t* manifest, uint16_t mfl, const uint8_t* leaves, uint32_t block_count,
                  uint8_t* proof_scratch, uint32_t proof_scratch_sz, ServeReadFn read, void* ctx);
  // Attach an external "folder" of `.mota` images (USB-serial daemon, BLE, WiFi URLs, NFS/samba, ...).
  // The node then advertises + RELAYS them transparently alongside its own fw — peers just see more mOTAs.
  // Re-enumerates the source into the serve registry. Returns false if no slots remain. (Trustless: the
  // fetcher verifies merkle+signature, so the source is never trusted — see OtaSource.h.)
  bool add_source(MotaSource* src);
  // Re-read every attached source's catalog (call when the folder's contents change). Rebuilds entries
  // [1..] from the sources; entry 0 (our own fw) is preserved.
  void refresh_sources();
  // Drop all external sources (keep serving our own fw).
  void clear_sources();
  // Offer full images? false (`ota config serve delta`): our own running firmware (a full image) is not
  // advertised or served, and a completed FULL download is not re-seeded. Deltas still are (the previous
  // delta, re-seeded delta downloads, hosted motas), and so is whatever the operator attaches (folder).
  void set_serve_full(bool on) { _serve_full = on; _srcv.valid = false; refresh_sources(); }
  bool serve_full() const { return _serve_full; }
  // One source that clear_sources() keeps (e.g. the delta that produced our running firmware, still in the
  // running slot: TailMotaSource). nullptr removes it.
  void set_static_source(MotaSource* s) { _static_src = s; refresh_sources(); }
  uint8_t servedCount() const { return _n_serve; }   // total mOTAs we offer (own fw + folder)
  // Read-only view of one served entry (for `ota serve` listing): mid/target/fwver/codec/flags + is_self.
  const ServeEntry* servedEntry(uint8_t i) const { return i < _n_serve ? &_serve[i] : nullptr; }
  // 4-byte fingerprint of our served set (== the set_digest carried in the beacon); for admin OTA stats.
  void servedDigest(uint8_t out[4]) const { setDigest(out); }

  // Broadcast the tiny per-node BEACON (OTA_ADV): seeder_id + count + set-digest of everything we serve.
  // Constant size regardless of how many mOTAs — peers ask for the catalog via OTA_QUERY only on interest.
  void announce();

  // --- fetch ---  Provide the staging store; fetching starts on a matching OTA_ADV.
  void set_fetch_store(OtaStore* s) {
    if (s != _fetch) { _staged_ok = false; if (_parked) { _parked = false; _fstate = IDLE; } }   // (they are in the old one)
    _fetch = s;
  }
  // While `s` is the fetch store, nothing is fetched, resumed or imported into it (ESP32: the slot holds the
  // firmware the boot guard would go back to). A request made meanwhile waits; nullptr lifts the lock.
  void set_locked_store(const OtaStore* s) {
    if (_locked && !s) { _rescan = true; _req_at = _now_ms; }
    _locked = s;
  }
  bool store_locked() const { return _fetch && _fetch == _locked; }

  // Resume a fetch from a container already persisted in the store (after a reboot). want_mid=nullptr
  // accepts whatever is staged; otherwise only resumes if the staged manifest_id matches. Re-parses the
  // stored manifest, recomputes geometry, counts present blocks, and continues FETCHING the holes (or goes
  // straight to COMPLETE if all blocks are present). Returns true if it adopted a staged container.
  // check_fit: boot resume — skip a staged container the fit check refuses (e.g. a delta for firmware this
  // node no longer runs, left over from before an update)
  bool resumeStaged(const uint8_t* want_mid, bool check_fit = false);

  // Manual cross-target override (decision: deliberate role switch, e.g. companion -> repeater on the
  // same hardware). Normally a node only auto-fetches its OWN target_id; `want(T)` makes it accept an
  // ADV for target T instead (T=0 restores auto). The user takes responsibility for HW compatibility;
  // a hw_id brick-safety check is the planned safety layer (see docs/ota_protocol.md / plan).
  void want(uint32_t target_id) { _desired_target = target_id; reDiscover(); }
  uint32_t wanted() const { return _desired_target; }
  uint32_t target() const { return _target; }   // this node's own OTA target_id (set in begin)

  // Pull a SPECIFIC advertised mOTA by manifest_id (e.g. `ota pull <#>` picks the one more peers have),
  // not just any firmware for the target. mid=nullptr clears the filter (accept any mid for the target).
  void want_mid(const uint8_t* mid) {
    if (mid) { for (int i = 0; i < 4; i++) _desired_mid[i] = mid[i]; _have_desired_mid = true; _req_at = _now_ms; }
    else _have_desired_mid = false;
    reDiscover();
  }

  // Begin fetching a chosen mid now (sets want + starts the manifest fetch / resume). Used by `ota pull`
  // once the user picks a catalogued mOTA (the source is reached via the flooded GET_MANIFEST).
  // `validate` (OTA_FOLDER_PULL builds only) is the folder-capture warm-start: bulk-fetch the target leaves, diff a seed
  // build already staged in the destination, and pull DATA only for the differing blocks. Ignored unless a
  // seed is present (a plain fetch just re-transfers everything). Normal P2P pulls pass false.
  // install_intent: the image is fetched to be installed here (`ota pull <#> flash`), so a delta whose base is
  // not the running firmware is refused on its manifest (base check) instead of after the whole transfer.
  // A folder pull (capture to the host) fetches anything.
  void pull(const uint8_t* mid, uint32_t target, bool validate = false, bool install_intent = false) {
    want(target); want_mid(mid); _install_intent = install_intent; startFetch(mid, target, validate);
  }

  // Ask every known source for its catalog (populates `ota neighbors`). Async — rows arrive via OTA_HAVE.
  void queryAll();

  // ---- one-shot targeted update (`ota update <mid8>` locally, or an OTA_NUDGE from the mesh) ----
  // Fetch exactly `mid` for OUR OWN target or this board's bootloader (never a cross-role image: false if the
  // catalog says it is one), even if it is not catalogued yet
  // (discovery is driven until it is), and — if `install` — let the host install it once COMPLETE.
  // trusted_only (a nudge): the mota must be SIGNED, and its manifest signature + signer must pass the
  // manifest gate (allowlist) BEFORE a single block is fetched. Admin-issued (`ota update`) skips that gate:
  // the admin command is the consent, exactly like `ota pull` + `ota install`.
  bool oneshot(const uint8_t* mid, bool install, bool trusted_only);
  bool oneshot_active() const { return _os_active; }
  // Target id of a bootloader image for this board (nRF52 with a bootloader that installs them); 0 = none.
  void set_bootloader_target(uint32_t t) { _bl_target = t; }
  bool oneshotTargetOk(uint32_t t) const { return !_target || t == _target || (_bl_target && t == _bl_target); }
  // The current fetch was started by an operator (`ota update`, a nudge, `ota get` to flash), not by autofetch.
  bool operator_fetch() const { return _os_active || _install_intent; }
  // ... or it was, before a reboot interrupted it. Only for the choice of channel: the request itself, and with it the
  // consent to install, does not survive a reboot.
  bool operator_started() const { return operator_fetch() || _resumed_op; }
  // This node holds the whole mota (own firmware, folder, hosted or completed download) and can serve every block.
  bool holdsFully(const uint8_t* mid) { return resolve(mid) != nullptr; }
  bool oneshot_install() const { return _os_active && _os_install; }
  bool oneshot_trusted_only() const { return _os_trusted; }
  const uint8_t* oneshot_mid() const { return _os_mid; }
  // End a one-shot completely: oneshot() set want(own target) + want_mid(mid); leaving them behind made the
  // node accept ANY advert for its target afterwards (bypassing autofetch=off and the fit check) — seen on
  // hardware after a refused nudge. Back to normal autofetch policy.
  void clear_oneshot() { _os_active = false; _desired_target = 0; _have_desired_mid = false; }
  // Accept OTA_NUDGE addressed to us? 0 = off (default), 1 = trusted (signed + allowlisted only). Persisted.
  static const uint8_t PUSH_OFF = 0, PUSH_TRUSTED = 1;
  void set_push(uint8_t p) { _push = p; }
  uint8_t push() const { return _push; }
  // Our own public key (first OTA_NUDGE_PREFIX bytes identify us as a nudge target).
  void set_node_pub(const uint8_t* pub) { if (pub) for (int i = 0; i < OTA_NUDGE_PREFIX; i++) _node_pub[i] = pub[i]; }
  // Send a nudge to the node whose public key starts with `target` (>= OTA_NUDGE_PREFIX bytes).
  void send_nudge(const uint8_t* target, const uint8_t* mid, bool install);
  // Manifest gate (signature + allowlist; crypto lives in the host, the engine stays crypto-free). Called
  // with the reassembled manifest-minus-leaves before a trusted_only one-shot starts fetching blocks.
  typedef bool (*ManifestGate)(void* ctx, const uint8_t* mf, uint16_t mfl);
  void set_manifest_gate(ManifestGate fn, void* ctx) { _gate = fn; _gate_ctx = ctx; }
  // Trust only (signature + allowlist, no base check): `ota host` keeps a mota built for OTHER nodes.
  void set_trust_gate(ManifestGate fn, void* ctx) { _trust = fn; _trust_ctx = ctx; }
  // `ota key add|rm`: what the store holds, and what was refused because of it, are judged again (next tick).
  void trust_changed() { _retrust = true; forgetUnfit(OTA_UNFIT_STAGED_BETTER); _rescan = true; }
  // Automatic fetches (autofetch): "can this node use this image?" — checked on the manifest, before any block.
  // A refused mid is remembered (a few) so a neighbour that keeps advertising it does not trigger a refetch.
  // The check may say why with note_fit_reason() (a FitVerdict, OtaFit.h) before it returns false.
  void set_fit_check(ManifestGate fn, void* ctx) { _fit = fn; _fit_ctx = ctx; }
  void note_fit_reason(uint8_t why) { _fit_why = why; }
  // Does a delta's base match the running firmware? (OtaContext: EndF body hash.) Used for install-intent fetches.
  void set_base_check(ManifestGate fn, void* ctx) { _base_check = fn; _base_ctx = ctx; }
  bool fit_refused(const uint8_t* mid, uint8_t* why = nullptr) const {
    for (uint8_t i = 0; i < OTA_MAX_CATALOG; i++)
      if (_unfit_n > i && memcmp(_unfit[i], mid, 4) == 0) { if (why) *why = _unfit_why[i]; return true; }
    return false;
  }
  uint32_t nudges_seen() const { return _nudges_seen; }

  // ---- hosting: hold a .mota for OTHER nodes and serve it as its origin -------------------------------
  // host_import(mid): copy `mid` from an attached source (folder) into the fetch store. It must be SIGNED by a
  // key the manifest gate trusts; its codec/target/base do not matter (it is not installed here). Checked up
  // front: manifest + geometry, servable size (proof scratch: <= 512 blocks), fits the store. The copy then
  // runs in host_step(); when the last byte is in, the container is verified like a download (merkle root
  // over the leaves + payload_hash) and served. A download of our OWN update later reuses the store and ends
  // hosting (host_end() == HOST_END_REPLACED); so do `ota drop` and host_drop().
  enum HostState : uint8_t { HOST_NONE, HOST_IMPORTING, HOST_ACTIVE };
  enum HostEnd : uint8_t { HOST_END_NONE, HOST_END_DROPPED, HOST_END_REPLACED, HOST_END_COPY_FAILED,
                           HOST_END_VERIFY_FAILED };
  bool host_import(const uint8_t* mid, const char** err);
  void host_step(uint32_t budget = OTA_HOST_STEP_BYTES);   // call from the main loop (cheap when idle)
  bool host_adopt(const uint8_t* mid);                      // boot: re-serve a verified hosted container
  void host_drop();
  HostState host_state() const { return _host_state; }
  bool hosting() const { return _host_state == HOST_ACTIVE; }
  HostEnd host_end() const { return _host_end; }
  const uint8_t* host_mid() const { return _host_mid; }
  uint32_t host_copied() const { return _host_off; }
  uint32_t host_total() const { return _host_total; }
  // The host keeps nudging these nodes (first at once, then every OTA_HOST_NUDGE_INTERVAL_MS, up to
  // OTA_HOST_NUDGE_TRIES each). Re-sends wait while the hosted mota is being fetched. RAM only.
  struct HostNudge { uint8_t prefix[OTA_NUDGE_PREFIX]; bool install; uint8_t sent; uint32_t next_ms; };
  bool host_nudge_add(const uint8_t* prefix, bool install);
  void host_nudge_clear() { _host_nudge_n = 0; }
  uint8_t host_nudge_count() const { return _host_nudge_n; }
  const HostNudge* host_nudge(uint8_t i) const { return i < _host_nudge_n ? &_host_nudge[i] : nullptr; }
  bool host_fetched_recently() const {
    return _host_req_seen && (uint32_t)(_now_ms - _host_last_req) < OTA_HOST_BUSY_MS;
  }
  // Coarse clock for source/catalog ages + LRU (the Mesh adapter feeds millis; 0 in host tests is fine).
  void set_clock(uint32_t ms) { _now_ms = ms; }
  // Estimated on-air time of one full-size packet incl. duty-cycle wait (Mesh feeds it from the radio).
  // 0 = unknown -> retry/serve windows fall back to their fixed minimums.
  void set_airtime_ms(uint32_t ms) { _air_ms = ms; }
  // On-air time of one full packet as such (no duty-cycle stretch): how long a reply train physically takes.
  // Used on the fastlane (solo) for the loss-recovery deadline and the seeder's duplicate windows.
  void set_packet_ms(uint32_t ms) { _pkt_ms = ms; }
  // The host's OTA airtime share (`ota config airtime`) is used up: our requests would not go out, so the
  // fetch neither retries nor counts stalled retries toward a give-up cap until it is lifted (Mesh sets it).
  void set_tx_paused(bool p) { _tx_paused = p; }
  // Cap the stalled-retry timeout (0 = none). Used on the fastlane: there the airtime is short, and the
  // backoff after a few lost packets (doubling up to 120 s) would otherwise outlast the lane's stall check.
  void set_retry_cap(uint32_t ms) { _retry_cap = ms; }
  // Only this fetcher and its seeder on the channel (the fastlane): no random anti-collision spread, and a lost
  // packet is re-requested as soon as the reply train is physically over (from _pkt_ms), not after seconds.
  void set_solo(bool s) { _solo = s; }
  // Called on every main-loop pass (loop() runs on the coarse OTA tick): fires a held REQ_PROOF on time
  // instead of at the next tick (up to 3 s later, i.e. most of a block's time on a fast channel), and on the
  // fastlane also the fetch's retry.
  void poll(uint32_t now);
  bool tx_paused() const { return _tx_paused; }
  // Live TX-queue depth of this node (Mesh: packets waiting in the outbound queue). nullptr = unknown.
  typedef uint16_t (*BacklogFn)(void* ctx);
  void set_backlog_fn(BacklogFn fn, void* ctx) { _backlog_fn = fn; _backlog_ctx = ctx; }
  // Take our own request (REQ / REQ_PROOF) back out of the TX queue; true if one was still waiting there. Used
  // when someone else's fragment train starts: a packet stuck behind it is forced out by the radio's busy-channel
  // timeout after 4 s, right into the train.
  typedef bool (*RecallFn)(void* ctx);
  void set_recall_fn(RecallFn fn, void* ctx) { _recall_fn = fn; _recall_ctx = ctx; }
  // A manifest id that was installed and rolled back by the boot guard: never auto-fetched again (a
  // manual `ota pull` of that id still works). nullptr clears it.
  void set_blocked_mid(const uint8_t* mid) {
    _blocked = mid != nullptr; if (mid) for (int i = 0; i < 4; i++) _blocked_mid[i] = mid[i];
  }
  // an update that failed to install here (rolled back / refused by the bootloader): never installed automatically
  bool blocked_any() const { return _blocked; }
  bool blocked(const uint8_t* mid) const { return _blocked && mid && memcmp(mid, _blocked_mid, 4) == 0; }
  uint32_t airtime_ms() const { return _air_ms; }

  // Codec compatibility: a node only fetches/accepts fw it can actually apply. CODEC_FULL is always
  // acceptable; the platform's single delta codec is set here (ESP32 A/B -> sequential, nRF52 single-
  // slot -> in-place). A mismatching `.mota` is rejected at OTA_ADV time, before fetching anything.
  void set_apply_codec(uint8_t c) { _apply_codec = c; }
  // A platform may apply MORE than one codec: the LZMA-wrapped delta (both), a bootloader image (nRF52).
  // 0xFF = unset.
  void set_apply_codec2(uint8_t c) { _apply_codec2 = c; }
  void set_apply_codec3(uint8_t c) { _apply_codec3 = c; }
  bool codecOk(uint8_t c) const { return c == CODEC_FULL || c == _apply_codec || c == _apply_codec2 || c == _apply_codec3; }

  // Auto-fetch policy (manual `ota pull` always works regardless): 0=off (discover only), 1=any
  // compatible own-target advert, 2=only signed adverts. Conservative default = off.
  static const uint8_t AUTOFETCH_OFF = 0, AUTOFETCH_ANY = 1, AUTOFETCH_SIGNED = 2;
  // Turning it on asks every known source for its catalog again (like `ota ls`): a fetch only starts when a
  // catalog reply arrives, so updates already listed would otherwise wait for the next changed beacon.
  void set_autofetch(uint8_t p) {
    _autofetch = p; reDiscover();
    if (p != AUTOFETCH_OFF) { for (uint8_t i = 0; i < _n_src; i++) _sources[i].qtries = 0; queryAll(); }
  }
  uint8_t autofetch() const { return _autofetch; }

  // Resume checkpoint cadence (runtime-tunable, persisted in NodePrefs): persist progress every N
  // committed blocks. 0 = never (resume only from a finalized container). Default OTA_CHECKPOINT_BLOCKS.
  void set_checkpoint_blocks(uint16_t n) { _checkpoint_blocks = n; }
  uint16_t checkpoint_blocks() const { return _checkpoint_blocks; }

  // Beacon re-advertise cadence in MINUTES (runtime-tunable, persisted in NodePrefs): after the boot burst,
  // re-send the discovery beacon every N minutes so a long-running node stays discoverable. 0 = disabled
  // (boot burst only). Default OTA_ADVERT_INTERVAL_MINS (24h).
  void set_advert_mins(uint16_t m) { _advert_mins = m; }
  uint16_t advert_mins() const { return _advert_mins; }

  // Max OTA flood reach in HOPS (runtime-tunable, persisted): a node accepts OTA from up to N hops away and
  // relays packets still under N hops; 0 = direct only (accept path_count 0, never relay). Bounds duty-cycle
  // when crossing repeaters. Default OTA_HOP_LIMIT_DEFAULT. Set via `ota config hops`.
  void set_max_hops(uint8_t h) { _max_hops = h; }
  uint8_t max_hops() const { return _max_hops; }
  // The finished download was asked for with `fetch` (`ota update <mid> fetch`, a nudge without install): it waits for
  // `ota install`. What the operator said is kept per mota (RAM), so no later request, nudge or resume changes it: only
  // the operator does, with `ota update <mid>` or `ota cancel` (all of them). `ota install` installs in spite of it.
  bool fetch_only() const {
    return _fstate == COMPLETE && (heldBack(_fid) || (_os_active && !_os_install && memcmp(_os_mid, _fid, 4) == 0));
  }
  void forget_fetch_only() { _noinst_n = 0; }         // `ota cancel`
  bool fetched_is_signed() const { return (_fflags & MFLAG_SIGNED) != 0; }  // flags of the fetched manifest

  // This node's id (pubkey[0:4]), stamped into adverts we send so receivers can count distinct seeders.
  void set_seeder_id(const uint8_t* id4) { if (id4) for (int i = 0; i < 4; i++) _seeder_id[i] = id4[i]; }

  void on_message(const uint8_t* msg, uint16_t len);   // feed one received OTA message
  void loop();                                         // drive fetch (re-request missing blocks)

  // Drop the current fetch session back to IDLE (so a fresh `ota pull` / advert starts a new one). Also
  // stops re-seeding a previously-completed download — callers clear the staging store right after, so the
  // re-seed view would otherwise advertise a mota we can no longer serve.
  void reset_session() {
    _fstate = IDLE; _have = 0; _req_count = 0; _mf_retries = 0; _install_intent = false; _parked = false; _resumed_op = false;
    _probe_refused = false; _adopt_intact = false; _staged_ok = false;
    forgetUnfit(OTA_UNFIT_STAGED_BETTER);
    clearReassembly();
    _loop_last_have = 0; _loop_last_mask = 0;
    _mf_total = 0; _mf_mask = 0; _mf_len = 0; _loop_last_mfmask = 0;
#if defined(OTA_FOLDER_PULL)
    freeLeaves(); _validate = false; _lv_retries = 0; _loop_last_lvmask = 0;
#endif
    _first_req_pending = false; _backoff = 0;
    clearXSlots();
    unserveFetched();
  }

  // A fetch that ended at its manifest (refused by a gate / the fit check, or the manifest never arrived)
  // while the store still held a completed download or a hosted mota: that one stays current, and these
  // name the mid that was refused (until the next fetch starts).
  bool probe_refused() const { return _probe_refused; }
  void clear_probe_note() { _probe_refused = false; }
  const uint8_t* probe_mid() const { return _probe_mid; }

  FetchState fetchState() const { return _fstate; }
  // PAUSED because nobody answered for a long time. The blocks we have stay staged; the transfer goes on when its
  // mota is offered or heard again, and does not keep anything else from being fetched.
  bool parked() const { return _parked && _fstate == PAUSED; }
  uint32_t blocksHave() const { return _have; }
  uint32_t blocksTotal() const { return _fbc; }
  // Blocks of this fetch we got without requesting their data: heard while a peer fetched them (since the
  // fetch began or was resumed). Shown as `shared:n` by `ota status`.
  uint32_t blocksShared() const { return _shared; }
  const uint8_t* fetchManifestId() const { return _fid; }

  // --- discovery catalog (for `ota neighbors`): mOTAs heard around us via OTA_HAVE, deduped by mid ---
  static const uint8_t OTA_CAT_SEEDERS = 4;   // distinct sources tracked per catalog row (for "N nodes have it")
  struct CatRow {
    uint8_t  mid[4];
    uint32_t target_id, fw_version;
    uint8_t  codec, flags;
    uint8_t  seeders[OTA_CAT_SEEDERS][4];  // distinct sources advertising this mid (deduped; capped)
    uint8_t  n_seeders;                    // count of the above (capped at OTA_CAT_SEEDERS) — "N+ nodes have it"
    uint32_t have_max;                     // best block-count any source reported (== total when a full copy exists)
    uint32_t last_ms;
  };
  uint8_t catalogCount() const { return _n_cat; }
  const CatRow* catalogRow(uint8_t i) const { return i < _n_cat ? &_catalog[i] : nullptr; }
  uint8_t sourceCount() const {                    // distinct OTA sources (beacon senders) heard that offer something
    uint8_t n = 0; for (uint8_t i = 0; i < _n_src; i++) if (_sources[i].n_motas) n++; return n;
  }

private:
  void emit(const uint8_t* b, uint16_t n, bool flood) { if (_send && n) _send(_ctx, b, n, flood); }
  void handleAdv(const uint8_t* m, uint16_t n);     // beacon -> sources table (+ query if interested)
  void handleQuery(const uint8_t* m, uint16_t n);   // serve: reply OTA_HAVE catalog
  void handleHave(const uint8_t* m, uint16_t n);    // peer: catalog rows (+ startFetch if a row matches)
  void handleGetManifest(const uint8_t* m, uint16_t n);
  void handleManifest(const uint8_t* m, uint16_t n);
  void handleNudge(const uint8_t* m, uint16_t n);        // a targeted fetch(+install) request for us?
#if defined(OTA_FOLDER_PULL)
  void handleGetLeaves(const uint8_t* m, uint16_t n);    // serve: send the requested leaf fragments
  void handleLeaves(const uint8_t* m, uint16_t n);       // fetcher (validate): reassemble the target leaves
  bool beginLeafDiff();                                  // enter WANT_LEAVES if a seed diff is viable
  void diffStep();                                       // diff one batch of seed blocks per loop tick
  void freeLeaves();                                     // release the heap leaves buffer + diff state
#endif
  void handleReq(const uint8_t* m, uint16_t n);
  void handleData(const uint8_t* m, uint16_t n);
  void handleReqProof(const uint8_t* m, uint16_t n);
  void handleProof(const uint8_t* m, uint16_t n);
  void startFetch(const uint8_t* mid, uint32_t target, bool validate = false);   // begin/resume a fetch
  bool wantRow(const CatRow& c) const;                    // fetch this row?
  bool fetchBusy() const {                                // a transfer is running (or waits for its folder)
    return _fstate == FETCHING || _fstate == WANT_MANIFEST || _fstate == WANT_LEAVES || (_fstate == PAUSED && !_parked);
  }
  bool fetchWanted() const {                              // worth asking a source for its catalog
    return _autofetch != AUTOFETCH_OFF || _have_desired_mid || _desired_target || parked();
  }
  // May autofetch replace the waiting (or parked) download with this one?
  bool betterThanStaged(uint32_t ver, bool trusted) const;
  void endRequest();                                      // the wanted mid is refused or never came: back to normal policy
  void requestTtlStep();
  void rescanStep();                                      // look through the catalog again for a row we want
  void askSourcesAgain();                                 // retryDiscovery() asks every source once more
  void park();
  void unpark();                                          // the parked transfer goes on: put its request back
  void parkedStep();
  void noteOverheardReq(const uint8_t* m, uint16_t n);    // observe a peer's OTA_REQ (swarm de-dup)
  uint32_t rngNext() { if (_rng == 0) seedBlockRng(); _rng = _rng * 1664525u + 1013904223u; return _rng; }  // per-node LCG (block pick/jitter)
  void seedBlockRng() { _rng = (rd_u32le(_seeder_id) ^ rd_u32le(_fid)) | 1u; }   // distinct per node (id^mid)
  void clearReassembly();                                 // forget the in-flight block (reset to NO_BLOCK)
  void proofHoldStep();                                   // sendOwnProofReq() once its hold (and a train) is over
  void sendOwnProofReq();                                 // REQ_PROOF for our completed block (unless a peer asked)
  void armFirstReqHold();                                 // de-sync the first REQ across swarm peers (jitter)
  uint32_t pickMissingBlock();                            // choose the next block to request (swarm-aware)
  int  serveEntryIndex(const uint8_t* mid) const;         // registry slot serving this mid (-1 if none)
  ServeView* resolve(const uint8_t* mid);                 // pick/load the ServeView for this mid (nullptr)
  bool loadSource(const ServeEntry& e);                   // load an external mota into _srcv (head+leaves)
  void registerSelfEntry();                               // (re)build entry[0] from view0
  static bool srcReadTramp(void* c, uint32_t off, uint8_t* buf, uint32_t len);  // source payload reader
  void serveFetched();                                    // after COMPLETE: re-seed the staged mota (epidemic)
  void unserveFetched();                                  // stop re-seeding (store about to be overwritten)
  void emitBlockData(const uint8_t* mid, uint32_t idx, const uint8_t* data, uint32_t blen,
                     uint16_t want_mask);   // emit only the requested DATA fragments of one block
  bool recentlyServed(uint32_t blk) const;                // a peer just broadcast this block's DATA?
  void noteOverheardData(const uint8_t* m, uint16_t n);   // remember overheard DATA (serve de-dup)
  void sendQuery(const uint8_t* seeder, const uint8_t* digest, uint32_t filter_target);  // ask a source for its catalog
  void scheduleQuery(const uint8_t* seeder, const uint8_t* digest);   // jittered + suppressible
  void reDiscover() { for (uint8_t i = 0; i < _n_src; i++) _sources[i].have_catalog = false; _pq_active = false; }
  void setDigest(uint8_t out[4]) const;                   // sha2-256:4 over our served mids
  bool blockPresent(uint32_t i) const;
  void requestMissing();
  uint32_t blockLen(uint32_t i) const;

  uint32_t _target = 0;
  OtaSend  _send = nullptr;
  void*    _ctx = nullptr;

  // serve (multi-mota): view0 = our own fw / a RAM `.mota`; _srcv = the currently-loaded external mota.
  ServeView   _view0;
  ServeView   _srcv;
  uint8_t     _srcv_mid[4] = {0};
  SrcReadCtx  _srcv_rdctx = {nullptr, 0, 0};
  ServeEntry  _serve[OTA_MAX_SERVE];                 // catalog (what we advertise) — entry 0 is view0
  uint8_t     _n_serve = 0;
  MotaSource* _src_list[OTA_MAX_SOURCE_OBJ] = {nullptr};
  MotaSource* _static_src = nullptr;
  bool        _serve_full = true;                    // offer full images (own fw, full re-seeds)
  uint8_t     _n_src_obj = 0;
  bool        _fetch_served = false;                 // we re-seed our last completed download (epidemic spread)
  MotaDesc    _fetch_desc;                            // its catalog descriptor (mid + region offsets)
  uint8_t     _src_manifest[OTA_SRC_MANIFEST_MAX];   // manifest-minus-leaves of the loaded source mota
  // leaves[] of the loaded source mota (<=512 blocks). Taken from the heap the first time this node serves
  // a mota (folder relay, a completed download, `ota host`) and then kept: a node that never serves one
  // does not carry the 4 KB in .bss.
  uint8_t*    _src_leaves = nullptr;
  bool        srcLeaves();                           // allocate on first use; false = out of memory
  uint8_t     _scratch[OTA_PROOFGEN_SCRATCH];        // proof-gen / fetch root-check working buffer

  // fetch
  OtaStore*  _fetch = nullptr;
  FetchState _fstate = IDLE;
  uint8_t    _fid[4] = {0};
  uint8_t    _froot[OTA_HASH_LEN] = {0};          // merkle root of the fetch (its first 4 bytes == _fid)
  void       finishTransfer();                 // all blocks in: root + payload_hash check -> COMPLETE/FAILED
  bool       payloadHashOk();                  // sha256 of the staged payload == the manifest's payload_hash
  uint32_t   _ftotal = 0, _fpoff = 0, _floff = 0, _fpsize = 0, _fbc = 0, _fbs = 0;
  uint32_t   _have = 0;
  uint32_t   _req_start = 0, _req_count = 0;   // last block requested (per-block serial flow; telemetry)
  uint32_t   _loop_last_have = 0;              // for stall detection in loop()
  // swarm load-spreading (so 50 fetchers don't all hammer the seeder for the same block in lockstep)
  uint32_t   _rng = 0;                         // per-node LCG state (seeded from seeder_id^fid)
  uint32_t   _req_hold_at = 0;                 // _now_ms before which we hold the first REQ (startup jitter)
  uint32_t   _peer_req_block = NO_BLOCK;       // a block a peer just REQ'd (its broadcast DATA will fill us)
  uint32_t   _peer_req_at = 0;                 // when we overheard it (suppression window)
  // serve-side de-dup: blocks whose DATA we recently overheard ANOTHER holder broadcast (don't re-serve)
  uint32_t   _recent_blk[8];
  uint32_t   _recent_at[8] = {0};
  uint8_t    _recent_i = 0;
  // serve-side de-dup of OUR OWN sends: a block we just queued is not queued again (duplicate REQ copies via
  // relays, or several fetchers asking for the same block) until its burst could have gone out.
  struct OwnServe { uint8_t mid[4]; uint32_t blk; uint16_t mask; uint32_t at, ms; };   // for `ms` from `at` on
  OwnServe   _own[4] = {};
  uint8_t    _own_i = 0;
  // retry pacing (see OTA_RETRY_MIN_MS)
  bool       _blocked = false;                 // _blocked_mid valid (rolled-back update)
  uint8_t    _blocked_mid[4] = {0,0,0,0};
  bool       _tx_paused = false;
  uint32_t   _retry_cap = 0;
  uint32_t   _air_ms = 0;                      // est. airtime of one full packet (0 = unknown)
  uint32_t   _pkt_ms = 0;                      // same without the duty-cycle stretch (0 = unknown)
  // fragment-train wait (see OTA_TRAIN_GAP_MS); off on the fastlane and while the airtime is unknown
  bool       trainAware() const { return !_solo && _pkt_ms != 0; }
  uint32_t   trainSlotMs() const { return _pkt_ms + OTA_TRAIN_GAP_MS; }
  // (elapsed time, not a deadline: after 25 days without a train a deadline would look like it is ahead again)
  bool       trainBusy() const { return trainAware() && _train_on && (uint32_t)(_now_ms - _train_at) < _train_ms; }
  void       expectTrain(const uint8_t* mid, uint32_t blk, uint32_t pkts);   // channel taken for `pkts` more packets
  void       noteTrainReq(const uint8_t* m, uint16_t n);    // a REQ heard: remember its want mask
  void       noteTrainData(const uint8_t* m, uint16_t n);   // a DATA fragment heard: how many follow it?
  void       noteTrainProof(const uint8_t* m, uint16_t n);  // a proof ends its block's train
  void       submitRequest();                  // requestMissing() now, or once the current train is over
  void       holdRequest();                    // wait for the train to end, plus a random spread
  void       recallRequest();                  // a train starts: hold a request that is still in the TX queue
  RecallFn   _recall_fn = nullptr;
  void*      _recall_ctx = nullptr;
  void       heldRequestStep();                // send a held request when its time has come
  struct TrainReq { uint8_t mid[4]; uint32_t blk; uint16_t mask; };
  TrainReq   _treq[4] = {{{0}, NO_BLOCK, 0}, {{0}, NO_BLOCK, 0}, {{0}, NO_BLOCK, 0}, {{0}, NO_BLOCK, 0}};
  uint8_t    _treq_i = 0;
  void       rememberTrainReq(const uint8_t* mid, uint32_t blk, uint16_t mask);
  bool       _train_on = false;                // _train_at / _train_ms / _train_mid / _train_blk valid
  uint32_t   _train_at = 0, _train_ms = 0;     // on the air for _train_ms from _train_at on
  uint8_t    _train_mid[4] = {0};
  uint32_t   _train_blk = NO_BLOCK;
  bool       _peer_active = false;             // another fetcher's REQ was heard at _peer_active_at
  uint32_t   _peer_active_at = 0;
  bool       _held = false;                    // a request waits for the train to end
  uint32_t   _held_since = 0, _held_spread = 0;
  uint32_t   _shared = 0;                      // blocksShared()
  uint32_t   _asked_block = NO_BLOCK;          // last block whose DATA we requested
  uint32_t   trainMs(uint32_t pkts) const;     // time a train of pkts packets takes on the air (solo windows)
  void       fetchRetryStep();                 // FETCHING: first REQ after its hold, else retry when due
  uint32_t   _last_prog_ms = 0;                // last progress (or request sent) in the current fetch phase
  uint32_t   _last_gain_ms = 0;                // last time the current fetch actually committed a block (or began)
  uint8_t    _backoff = 0;                     // consecutive stalled retries (timeout doubles each)
  bool       _first_req_pending = false;       // FETCHING: first REQ waits for _req_hold_at
  uint32_t   retryTimeout(uint32_t expect_pkts) const;
  uint32_t   _retry_jitter = 0;                // manifest / leaves: random extra wait of the next retry
  uint32_t   retrySpread() const { return (2 * trainSlotMs()) << (_backoff < 3 ? _backoff : 3); }   // wider per stalled retry
  uint8_t    _dry = 0;                         // block requests since the last answer (OTA_PARK_RETRIES)
  void       noteProgress() { _last_prog_ms = _now_ms; _backoff = 0; _retry_jitter = 0; _dry = 0; }
  bool       retryDue(uint32_t expect_pkts) const {
    return (uint32_t)(_now_ms - _last_prog_ms) >= retryTimeout(expect_pkts);
  }
  void       noteRetry() { _last_prog_ms = _now_ms; if (_backoff < OTA_RETRY_BACKOFF_MAX) _backoff++; }
  bool       ownRecentlyServed(const uint8_t* mid, uint32_t blk, uint16_t want) const;
  BacklogFn  _backlog_fn = nullptr;
  void*      _backlog_ctx = nullptr;
  bool       txBusy() const { return _backlog_fn && _backlog_fn(_backlog_ctx) >= OTA_SERVE_MAX_BACKLOG; }
  struct OwnProof { uint8_t mid[4]; uint32_t blk; uint32_t at, ms; };
  OwnProof   _own_pf[4] = {};
  struct HeardRqpf { uint32_t blk; uint32_t at; };
  HeardRqpf  _heard_rqpf[4] = {{NO_BLOCK, 0}, {NO_BLOCK, 0}, {NO_BLOCK, 0}, {NO_BLOCK, 0}};
  uint8_t    _heard_rqpf_i = 0;
  bool       peerAskedProof(uint32_t blk) const;   // a peer asked for this block's proof very recently
  uint8_t    _own_pf_i = 0;
  struct PendServe { uint8_t mid[4]; uint32_t blk; uint32_t at; uint16_t mask; bool active; uint8_t kind; uint8_t tries; };
  uint32_t   _last_data_heard = 0;              // last time we overheard ANY OTA_DATA (channel busy serving)
  uint32_t   _proof_hold_at = 0;                // own block complete: send REQ_PROOF at this time (jitter)
  bool       _proof_hold = false;
  bool       _solo = false;                     // set_solo(): no random spread on the proof hold
  // A PROOF for our own block that arrived before all its DATA (a fragment was lost and re-requested):
  // kept until the data is complete. A 2^16-block tree needs 16 siblings.
#ifndef OTA_EARLY_PROOF_MAX
#define OTA_EARLY_PROOF_MAX 16
#endif
  uint8_t    _early_pf[OTA_EARLY_PROOF_MAX * OTA_HASH_LEN];
  uint32_t   _early_pf_blk = 0;
  uint8_t    _early_pf_n = 0;                   // 0 = none kept
  PendServe  _ps[4] = {};
  uint32_t   _srng = 0;                        // serve-jitter LCG (independent of the fetch RNG)
  uint32_t   srngNext() { if (_srng == 0) _srng = rd_u32le(_seeder_id) | 1u; _srng = _srng * 1664525u + 1013904223u; return _srng; }
  enum AnsKind : uint8_t { ANS_DATA, ANS_PROOF, ANS_MANIFEST, ANS_LEAVES };
  struct Answered { uint8_t mid[4]; uint32_t blk; uint32_t at; uint8_t kind; bool used; };
  Answered   _ans[8] = {};                     // answers we gave lately: a repeated request means it was lost
  uint8_t    _ans_i = 0;
  void       noteAnswered(const uint8_t* mid, uint32_t blk, AnsKind kind);
  uint32_t   answerSlotMs() const { return _pkt_ms + _pkt_ms / 2 + 500; }   // a first packet is heard by then
  uint32_t   answerDelay(const uint8_t* mid, uint32_t blk, AnsKind kind);
  bool       deferAnswer(const uint8_t* mid, uint32_t blk, uint16_t mask, AnsKind kind, uint32_t reseed_frags);
  void       deferServe(const uint8_t* mid, uint32_t blk, uint16_t mask, AnsKind kind, uint32_t nfrags);
  void       queueServe(const uint8_t* mid, uint32_t blk, uint16_t mask, AnsKind kind, uint32_t delay);
  void       cancelServe(const uint8_t* mid, uint32_t blk, AnsKind kind);
  bool       ownProofQueued(const uint8_t* mid, uint32_t idx) const;
  void       serveManifestNow(const uint8_t* mid, uint16_t want_mask);
#if defined(OTA_FOLDER_PULL)
  void       serveLeavesNow(const uint8_t* mid, uint16_t want_mask);
#endif
  void       runPendingServes();
  void       serveDataNow(const uint8_t* mid, uint32_t idx, uint16_t mask);
  void       serveProofNow(const uint8_t* mid, uint32_t idx);
  void       emitProof(ServeView* v, const uint8_t* mid, uint32_t idx, uint32_t queued_ahead);   // no backpressure check
  void       commitWithProof(uint32_t idx, const uint8_t* proof, uint8_t n_proof);
  bool       isOriginFor(const uint8_t* mid) const;   // we serve this mid as its origin (own fw / folder / host)
  bool       isHosted(const uint8_t* mid) const { return _host_state == HOST_ACTIVE && memcmp(mid, _host_mid, 4) == 0; }
  void       noteHostedFetch(const uint8_t* mid) { if (isHosted(mid)) { _host_req_seen = true; _host_last_req = _now_ms; } }
  void       hostNudgeTick();                        // send at most one due host nudge
  void       endHost(HostEnd why);
  bool       _probe_refused = false;
  uint8_t    _probe_mid[4] = {0,0,0,0};
  bool       _adopt_intact = false;                 // resumeStaged found a complete, finalized container
  bool       _staged_ok = false;                    // the store holds a verified COMPLETE container (_staged_mid)
  bool       _staged_operator = false;              // ... fetched on an operator request (pull / update / nudge)
  uint8_t    _staged_mid[4] = {0,0,0,0};
  uint8_t    _noinst[4][4] = {};                      // `ota update <mid> fetch`: not to be installed, oldest first
  uint8_t    _noinst_n = 0;
  bool       heldBack(const uint8_t* mid) const {
    for (uint8_t i = 0; i < _noinst_n; i++) if (memcmp(_noinst[i], mid, 4) == 0) return true;
    return false;
  }
  void       holdBack(const uint8_t* mid, bool hold);
  uint32_t   _fver = 0;                             // version of the fetch in progress / in the store
  bool       _ftrusted = false;                     // ... signed by a key we trust (`ota key`)
  bool       _retrust = false;                      // _ftrusted is out of date: refreshTrust()
  const OtaStore* _locked = nullptr;                // set_locked_store()
  bool       _rescan = false;                       // rescanStep() at the next tick
  uint32_t   _req_at = 0;                           // when _desired_mid was last asked for
  uint32_t   _bl_target = 0;
  bool       _parked = false;                       // _park_mid: a parked transfer, still the one in the store
  uint8_t    _park_mid[4] = {0,0,0,0};
  // The operator's request it belongs to. Set aside, so that meanwhile the normal policy applies and a nudge or
  // another request cannot spoil it.
  struct ParkedRequest { bool wanted, os, os_install, os_trusted, intent; uint32_t target; } _park_req = {};
  bool       _park_offered = false, _park_next = false;   // listed next to a newer one that goes first
  uint32_t   _park_at = 0, _park_wait = 0;
  void       endManifestPhase(FetchState st);       // manifest refused / never arrived (see probe_refused)
  HostState  _host_state = HOST_NONE;
  HostEnd    _host_end = HOST_END_NONE;
  uint8_t    _host_mid[4] = {0,0,0,0};
  MotaSource* _host_src = nullptr;
  uint8_t    _host_idx = 0;
  uint32_t   _host_off = 0, _host_total = 0;
  bool       _host_any_codec = false;               // host_adopt: resumeStaged accepts any codec
  bool       _host_req_seen = false;
  uint32_t   _host_last_req = 0;
  HostNudge  _host_nudge[OTA_HOST_MAX_NUDGE];
  uint8_t    _host_nudge_n = 0;
  void       noteOverheardProof(const uint8_t* m, uint16_t n);
  void       noteOwnServe(const uint8_t* mid, uint32_t blk, uint16_t want, uint32_t nfrags);
  uint32_t   _desired_target = 0;              // manual cross-target override (0 = auto / own target)
  bool       _os_active = false, _os_install = false, _os_trusted = false;   // one-shot targeted update
  uint8_t    _os_mid[4] = {0,0,0,0};
  uint8_t    _push = PUSH_OFF;                 // accept OTA_NUDGE (persisted)
  uint8_t    _node_pub[OTA_NUDGE_PREFIX] = {0};
  ManifestGate _gate = nullptr;
  void*      _gate_ctx = nullptr;
  ManifestGate _trust = nullptr;
  void*      _trust_ctx = nullptr;
  ManifestGate _base_check = nullptr;
  void*      _base_ctx = nullptr;
  bool       _resumed_op = false;              // the staged download, resumed after a reboot, was operator-started
  void       markOrigin(bool op);              // note that in the store (kept by its checkpoints)
  bool       _install_intent = false;          // current fetch is meant to be installed here (base must match)
  ManifestGate _fit = nullptr;
  void*      _fit_ctx = nullptr;
  // Mids refused by the fit check (ring). As many as the catalog holds: with fewer, rescanStep() could go round
  // in circles over a catalog full of motas that do not fit.
  uint8_t    _unfit[OTA_MAX_CATALOG][4] = {};
  uint8_t    _unfit_why[OTA_MAX_CATALOG] = {0};               // ... and why (FitVerdict; 0 = not told)
  uint8_t    _fit_why = 0;
  void       forgetUnfit(uint8_t why) {
    for (uint8_t i = 0; i < _unfit_n; i++) if (_unfit_why[i] == why) for (uint8_t& b : _unfit[i]) b = 0;
  }
  bool       fitOk(const uint8_t* mf, uint16_t mfl) { _fit_why = 0; return _fit(_fit_ctx, mf, mfl); }
  uint8_t    _unfit_n = 0, _unfit_i = 0;
  uint32_t   _nudges_seen = 0;                 // nudges addressed to us (diagnostic)
  uint8_t    _desired_mid[4] = {0,0,0,0};      // pull a specific manifest_id (see want_mid)
  bool       _have_desired_mid = false;
  uint8_t    _apply_codec = CODEC_DETOOLS_SEQUENTIAL;  // platform's delta codec (OtaContext sets it)
  uint8_t    _apply_codec2 = 0xFF;                     // optional 2nd accepted delta codec (LZMA-wrapped)
  uint8_t    _apply_codec3 = 0xFF;                     // optional 3rd (ESP32: LZMA-wrapped sequential)
  uint8_t    _seeder_id[4] = {0,0,0,0};        // our node id (pubkey[0:4]) for advert seeder counting
  uint8_t    _autofetch = AUTOFETCH_OFF;       // auto-fetch policy (persisted in NodePrefs)
  uint16_t   _checkpoint_blocks = OTA_CHECKPOINT_BLOCKS;  // resume checkpoint cadence (persisted)
  uint16_t   _advert_mins = OTA_ADVERT_INTERVAL_MINS;    // beacon re-advertise cadence, minutes; 0=off (persisted)
  uint8_t    _max_hops = OTA_HOP_LIMIT_DEFAULT;          // OTA flood reach in hops; 0=direct only (persisted)
  uint8_t    _fflags = 0;                       // flags of the manifest currently being fetched
  // multi-fragment reassembly of the current block (per-block 2-phase: fetch data, then its proof)
  uint32_t   _reasm_block = NO_BLOCK;          // block being reassembled / awaiting proof (none)
  uint16_t   _reasm_mask = 0;                  // received FRAG_DATA-slice bitmap (bit k = slice @ k*FRAG_DATA)
  uint16_t   _reasm_need = 0;                  // full mask once all slices of the current block are in
  bool       _awaiting_proof = false;          // data complete; REQ_PROOF sent, verify on PROOF
  uint16_t   _loop_last_mask = 0;              // fragment-level stall detection in loop()
  uint8_t    _reasm_buf[OTA_MAX_BLOCK];
  // overhear slots (OTA_REASM_SLOTS-1): blocks other fetchers requested, assembled from their broadcast
  // DATA and committed when the (also broadcast) PROOF passes. Any missing block is taken, also outside the
  // flash write unit our own requests are filling: that costs a flash store an extra page write now and then, but
  // a node that fell behind would otherwise throw away everything the others fetch.
  static const uint8_t OTA_XSLOTS = OTA_REASM_SLOTS - 1;
  struct XSlot {
    uint32_t block; uint16_t mask, need; uint32_t last_ms; bool proof_asked;
    uint8_t  buf[OTA_MAX_BLOCK];
  };
  XSlot      _xs[OTA_XSLOTS ? OTA_XSLOTS : 1];
  void       clearXSlots() { for (uint8_t i = 0; i < OTA_XSLOTS; i++) _xs[i].block = NO_BLOCK; }
  int        xslotFind(uint32_t blk) const;
  int        xslotAlloc(uint32_t blk);
  bool       inXSlot(uint32_t blk) const { return xslotFind(blk) >= 0; }
  uint32_t   unitOf(uint32_t blk) const;       // write unit of a block's first byte
  uint32_t   unitEndOf(uint32_t blk) const;    // write unit of a block's last byte (!= unitOf: straddles)
  bool       commitBlock(uint32_t idx, const uint8_t* buf);   // write payload + leaf; false = PAUSED
  void       afterCommit(bool request_next);   // checkpoint / next request / finalize after a commit
  // multi-fragment manifest reassembly (a signed v2 manifest exceeds one packet)
  uint8_t    _mf_buf[OTA_MF_MAXFRAG * OTA_MF_FRAG];   // sized to the fragment cap so no valid manifest is silently dropped
  uint16_t   _mf_retries = 0;                          // GET_MANIFEST retries while WANT_MANIFEST (give up after a cap)
  uint8_t    _mf_total = 0;                    // frag_total of the manifest being reassembled (0 = none)
  uint16_t   _mf_mask = 0;                     // received manifest-fragment bitmap
  uint16_t   _loop_last_mfmask = 0;            // manifest bitmap last loop tick (retry only on no-progress)
  uint32_t   _mf_len = 0;                      // assembled manifest length (set by the last fragment)

#if defined(OTA_FOLDER_PULL)
  // leaf-diff warm-start (motatool folder-capture only; buffer is heap-allocated only while WANT_LEAVES)
  bool       _validate = false;                // this fetch should try the seed leaf-diff before transferring
  uint8_t*   _leaves_buf = nullptr;            // target leaves[] (bc*OTA_HASH_LEN), malloc'd on WANT_LEAVES, freed after diff
  uint8_t    _lv_total = 0;                    // frag_total of the leaves reply being reassembled (0 = none)
  uint16_t   _lv_mask = 0;                     // received leaves-fragment bitmap
  uint16_t   _lv_retries = 0;                  // GET_LEAVES *stalled* retries while WANT_LEAVES
  uint16_t   _loop_last_lvmask = 0;            // leaves bitmap last loop tick (retry only on no-progress)
  bool       _diffing = false;                 // leaves are in; diffing the seed a batch per tick
  uint32_t   _diff_idx = 0;                    // next block index to diff against the seed
#endif

  // discovery: heard sources (beacon senders) + the catalog assembled from their OTA_HAVE replies
  struct Source { uint8_t seeder[4]; uint8_t digest[4]; uint8_t n_motas; uint32_t last_ms; bool have_catalog;
                  uint32_t query_ms; uint8_t qtries; };   // discovery retry: last query time + attempts
  void       sourceIsEmpty(const uint8_t* seeder, const uint8_t* digest);   // it beacons that it offers nothing
  void       retryDiscovery();                 // re-query a known source whose catalog never arrived
  void noteBeacon(const uint8_t* seeder, const uint8_t* digest);   // answer a node that just booted with our beacon
  struct Beacon { uint8_t id[4]; uint32_t at; bool used; };
  Beacon   _bcn[8] = {};
  uint8_t  _bcn_i = 0;
  bool     _welcome = false, _welcomed = false;
  uint32_t _welcome_at = 0, _welcomed_at = 0;
  // A transfer heard on the air whose mota we never saw advertised (we booted in the middle of it): every OTA_DATA
  // names its mota, so autofetch looks at that manifest and joins in if it fits.
  void     noteHeardMota(const uint8_t* mid);
  void     heardMotaStep();
  void     manifestRetryStep();
  void     rememberUnfit(uint8_t why);      // the manifest just read: autofetch leaves this mota alone from now on
  void     refreshTrust();
  bool     autoFetching() const { return !_have_desired_mid && !_desired_target && !_os_active; }
  bool     _heard = false;                  // _heard_mid waits for _heard_at
  uint8_t  _heard_mid[4] = {0}, _heard_last[4] = {0};
  uint32_t _heard_at = 0, _heard_last_at = 0;
  bool     _heard_any = false;              // _heard_last valid: looked at not long ago
  void rediscover();                 // autofetch: a manifest never arrived -> query the sources again later
  Source     _sources[OTA_MAX_SOURCES];
  uint8_t    _n_src = 0;
  CatRow     _catalog[OTA_MAX_CATALOG];
  uint8_t    _n_cat = 0;
  uint32_t   _now_ms = 0;                       // coarse clock (fed by set_clock; for ages/LRU/jitter)
  // pending catalog query (jittered + suppressed on overhearing a matching QUERY/HAVE — anti-storm)
  bool       _pq_active = false;
  uint8_t    _pq_seeder[4] = {0};
  uint8_t    _pq_digest[4] = {0};
  uint32_t   _pq_at = 0;                         // _now_ms deadline to actually send the query
};

} // namespace ota
} // namespace mesh
