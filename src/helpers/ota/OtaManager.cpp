#include "OtaManager.h"
#include "OtaProtocol.h"
#include "MerkleTree.h"
#include "Multihash.h"
#include "OtaByteIO.h"
#include "OtaDebug.h"
#include <string.h>
#include <stdlib.h>   // malloc/free for the (transient) leaf-diff buffer
#include <SHA256.h>   // streaming sha256 for the payload_hash check (rweather Crypto on device; mock on host)

namespace mesh {
namespace ota {

void OtaManager::begin(uint32_t my_target_id, OtaSend send, void* ctx) {
  _target = my_target_id; _send = send; _ctx = ctx;
  _fstate = IDLE; _have = 0; _fbc = 0;
  _n_serve = 0; _n_src_obj = 0; _view0.valid = false; _srcv.valid = false; _fetch_served = false;
  for (uint8_t i = 0; i < 8; i++) _recent_blk[i] = NO_BLOCK;      // empty slot (never a real block index)
  clearXSlots();
}

// ---------------- serve (multi-mota registry) ----------------
//
// A node offers a SET of mOTAs: its own firmware (view0) plus any external "folder" sources (OtaSource).
// Every fetch message carries the manifest_id, so a request dispatches to the matching ServeView via
// resolve() — view0 is resident; an external mota is (re)loaded on demand into _srcv. The catalog (what
// we advertise / answer OTA_QUERY with) is the lightweight _serve[] registry.

bool OtaManager::serve(const uint8_t* mota, uint32_t len) {
  if (!mota_parse(mota, len, _view0.m)) return false;
  _view0.mfl = (uint16_t)(_view0.m.leaves - _view0.m.manifest_start);  // contiguous container
  _view0.read = nullptr; _view0.read_ctx = nullptr;                    // payload is contiguous _view0.m.payload
  _view0.scratch = _scratch; _view0.scratch_sz = sizeof(_scratch);     // <=1024 blocks (RAM .mota is small)
  _view0.valid = true;
  refresh_sources();     // entry 0 = our own fw (unless `serve delta`), then the sources
  return true;
}

bool OtaManager::serve_self(const uint8_t* manifest, uint16_t mfl, const uint8_t* leaves,
                            uint32_t block_count, uint8_t* proof_scratch, uint32_t proof_scratch_sz,
                            ServeReadFn read, void* ctx) {
  if (proof_scratch_sz < (uint64_t)block_count * OTA_HASH_LEN) return false;   // proof-gen working bytes
  if (!mota_parse_manifest(manifest, mfl, _view0.m)) return false;  // fixed fields: root, image_hash, sizes
  _view0.m.manifest_start = manifest;
  _view0.m.leaves   = leaves;        // pre-computed, caller-owned (heap)
  _view0.m.payload  = nullptr;       // read on demand via `read`
  _view0.m.block_count = block_count;
  _view0.mfl = mfl; _view0.read = read; _view0.read_ctx = ctx;
  _view0.scratch = proof_scratch; _view0.scratch_sz = proof_scratch_sz;   // sized for our (large) image
  _view0.valid = true;
  refresh_sources();     // entry 0 = our own fw (unless `serve delta`), then the sources
  return true;
}

// (Re)build registry slot 0 from view0 (our own fw / RAM mota). Keeps any source entries in [1..].
void OtaManager::registerSelfEntry() {
  if (!_view0.valid || !_serve_full) return;          // `serve delta`: our own full image is not offered
  ServeEntry& e = _serve[0];
  memcpy(e.mid, _view0.m.merkle_root, 4);
  e.target_id = _view0.m.target_id; e.fw_version = _view0.m.fw_version;
  e.codec_id = _view0.m.codec_id; e.flags = _view0.m.flags; e.have_count = _view0.m.block_count;
  e.is_self = true; e.is_fetch = false; e.src = nullptr; e.src_idx = 0;
  if (_n_serve == 0) _n_serve = 1;
}

bool OtaManager::add_source(MotaSource* src) {
  if (!src || _n_src_obj >= OTA_MAX_SOURCE_OBJ) return false;
  _src_list[_n_src_obj++] = src;
  refresh_sources();
  return true;
}

void OtaManager::refresh_sources() {
  bool self_on = _view0.valid && _serve_full;
  uint8_t base = self_on ? 1 : 0;             // entry 0 stays our own fw
  if (self_on) registerSelfEntry();
  _n_serve = base;
  for (int s = -1; s < (int)_n_src_obj; s++) {         // -1 = the static source (kept by clear_sources)
    MotaSource* src = s < 0 ? _static_src : _src_list[s];
    if (!src) continue;
    uint8_t cnt = src->count();
    for (uint8_t i = 0; i < cnt && _n_serve < OTA_MAX_SERVE; i++) {
      MotaDesc d;
      if (!src->describe(i, d)) continue;
      if (serveEntryIndex(d.mid) >= 0) continue;             // already offered (e.g. our own fw in the folder)
      ServeEntry& e = _serve[_n_serve++];
      memcpy(e.mid, d.mid, 4);
      e.target_id = d.target_id; e.fw_version = d.fw_version;
      e.codec_id = d.codec_id; e.flags = d.flags; e.have_count = d.block_count;   // a folder mota is fully held
      e.is_self = false; e.is_fetch = false; e.src = src; e.src_idx = i; e.desc = d;
    }
  }
  // re-seed a completed download (epidemic spread) as one more served mota, backed by the fetch store
  bool fetch_on = _serve_full || !(_fetch_desc.flags & MFLAG_FULL) || _host_state == HOST_ACTIVE;   // hosted: operator's choice
  if (_fetch_served && fetch_on && _n_serve < OTA_MAX_SERVE && serveEntryIndex(_fetch_desc.mid) < 0) {
    ServeEntry& e = _serve[_n_serve++];
    memcpy(e.mid, _fetch_desc.mid, 4);
    e.target_id = _fetch_desc.target_id; e.fw_version = _fetch_desc.fw_version;
    e.codec_id = _fetch_desc.codec_id; e.flags = _fetch_desc.flags; e.have_count = _fetch_desc.block_count;
    e.is_self = false; e.is_fetch = true; e.src = nullptr; e.src_idx = 0; e.desc = _fetch_desc;
  }
  _srcv.valid = false;                        // a loaded source view may now be stale; reloads on demand
}

void OtaManager::clear_sources() {
  _n_src_obj = 0; _srcv.valid = false;
  refresh_sources();        // own fw + (if any) the re-seeded / hosted fetch entry stay served
}

int OtaManager::serveEntryIndex(const uint8_t* mid) const {
  for (uint8_t i = 0; i < _n_serve; i++)
    if (memcmp(_serve[i].mid, mid, 4) == 0) return i;
  return -1;
}

OtaManager::ServeView* OtaManager::resolve(const uint8_t* mid) {
  if (_view0.valid && _serve_full && memcmp(mid, _view0.m.merkle_root, 4) == 0) return &_view0;
  if (_srcv.valid  && memcmp(mid, _srcv_mid, 4) == 0)             return &_srcv;
  int i = serveEntryIndex(mid);
  if (i < 0) return nullptr;
  if (_serve[i].is_self) return (_view0.valid && _serve_full) ? &_view0 : nullptr;
  return loadSource(_serve[i]) ? &_srcv : nullptr;
}

// Load an external mota into the on-demand _srcv: read its manifest-minus-leaves + leaves[] from the
// source into RAM, parse, and wire a payload reader that streams blocks from the source on REQ. (The
// payload itself is NOT held in RAM — only the small head + the leaves, <=4 KB for <=1024 blocks.)
bool OtaManager::srcLeaves() {
  if (!_src_leaves) _src_leaves = (uint8_t*)malloc(OTA_PROOFGEN_SCRATCH);   // kept once allocated
  return _src_leaves != nullptr;
}

bool OtaManager::loadSource(const ServeEntry& e) {
  const MotaDesc& d = e.desc;
  if (!srcLeaves()) return false;
  if (d.leaves_off < 8) return false;
  if (e.is_fetch ? (_fetch == nullptr) : (e.src == nullptr)) return false;
  uint16_t mfl = (uint16_t)(d.leaves_off - 8);
  if (mfl == 0 || mfl > sizeof(_src_manifest)) return false;
  if (d.block_count == 0 || (uint64_t)d.block_count * OTA_HASH_LEN > OTA_PROOFGEN_SCRATCH) return false;
  // read the manifest-minus-leaves + leaves[] from the backing — an external folder MotaSource, or (for a
  // completed download we re-seed) our own fetch store. Container offsets are absolute, so a store read
  // at the same offsets works identically.
  bool ok = e.is_fetch ? _fetch->read(8, _src_manifest, mfl)
                       : e.src->read(e.src_idx, 8, _src_manifest, mfl);
  if (!ok || !mota_parse_manifest(_src_manifest, mfl, _srcv.m)) return false;
  if (memcmp(_srcv.m.merkle_root, d.mid, 4) != 0) return false;       // descriptor/bytes disagree
  if (_srcv.m.block_count != d.block_count) return false;
  ok = e.is_fetch ? _fetch->read(d.leaves_off, _src_leaves, d.block_count * OTA_HASH_LEN)
                  : e.src->read(e.src_idx, d.leaves_off, _src_leaves, d.block_count * OTA_HASH_LEN);
  if (!ok) return false;
  _srcv.m.manifest_start = _src_manifest;
  _srcv.m.leaves   = _src_leaves;
  _srcv.m.payload  = nullptr;
  _srcv.mfl = mfl;
  _srcv_rdctx.src = e.is_fetch ? nullptr : e.src; _srcv_rdctx.idx = e.src_idx;
  _srcv_rdctx.payload_off = d.payload_off; _srcv_rdctx.store = e.is_fetch ? _fetch : nullptr;
  _srcv.read = srcReadTramp; _srcv.read_ctx = &_srcv_rdctx;
  _srcv.scratch = _scratch; _srcv.scratch_sz = sizeof(_scratch);
  memcpy(_srcv_mid, d.mid, 4);
  _srcv.valid = true;
  return true;
}

// ServeReadFn trampoline: payload-relative offset -> absolute read of the backing (external source or fetch store).
bool OtaManager::srcReadTramp(void* c, uint32_t off, uint8_t* buf, uint32_t len) {
  SrcReadCtx* x = (SrcReadCtx*)c;
  if (x->store) return x->store->read(x->payload_off + off, buf, len);
  return x->src->read(x->idx, x->payload_off + off, buf, len);
}

// After a download COMPLETEs, advertise + serve the staged container so this node re-seeds it to peers
// (epidemic spread: the origin seeds a few, they seed the next ring -> load on the origin is O(log N), not
// O(N)). The completed container has ALL blocks + leaves, so it serves DATA *and* proofs correctly. Re-uses
// the on-demand source view; serving is reactive + lowest-priority, so it never competes with real traffic.
void OtaManager::serveFetched() {
  if (!_fetch || _fstate != COMPLETE || _fbc == 0 || _floff < 8) return;
  uint16_t mfl = (uint16_t)(_floff - 8);
  if (mfl == 0 || mfl > sizeof(_src_manifest)) return;
  if ((uint64_t)_fbc * OTA_HASH_LEN > OTA_PROOFGEN_SCRATCH) return;   // proof-gen scratch caps re-seed at <=512 blocks
  uint8_t head[OTA_SRC_MANIFEST_MAX];
  if (!_fetch->read(8, head, mfl)) return;
  MotaManifest m;
  if (!mota_parse_manifest(head, mfl, m)) return;
  MotaDesc& d = _fetch_desc;
  memcpy(d.mid, _fid, 4);
  d.target_id = m.target_id; d.fw_version = m.fw_version; d.codec_id = m.codec_id; d.flags = m.flags;
  d.total_size = _ftotal; d.leaves_off = _floff; d.block_count = _fbc;
  d.payload_off = _fpoff; d.payload_size = _fpsize;
  _fetch_served = true;
  refresh_sources();        // add the fetch entry to the catalog; the set-digest change makes the next beacon advertise it
}

void OtaManager::unserveFetched() {
  if (_host_state == HOST_ACTIVE) endHost(HOST_END_REPLACED);   // the store is about to be reused
  if (!_fetch_served) return;
  _fetch_served = false;
  _srcv.valid = false;      // the loaded source view may be the fetch we're dropping
  refresh_sources();
}

// sha2-256:4 over the SORTED set of mids we serve — peers use it to tell if our offering changed. Sorting
// makes it canonical across nodes regardless of insert order; for a single mota it is mh4(mid) (unchanged).
void OtaManager::setDigest(uint8_t out[4]) const {
  if (_n_serve == 0) { memset(out, 0, 4); return; }
  uint8_t order[OTA_MAX_SERVE];
  for (uint8_t i = 0; i < _n_serve; i++) order[i] = i;
  for (uint8_t i = 1; i < _n_serve; i++) {                 // insertion sort by mid (n <= 12)
    uint8_t v = order[i]; int j = (int)i - 1;
    while (j >= 0 && memcmp(_serve[order[j]].mid, _serve[v].mid, 4) > 0) { order[j+1] = order[j]; j--; }
    order[j+1] = v;
  }
  uint8_t cat[OTA_MAX_SERVE * 4];
  for (uint8_t i = 0; i < _n_serve; i++) memcpy(cat + (uint32_t)i * 4, _serve[order[i]].mid, 4);
  mh4(out, cat, (size_t)_n_serve * 4);
}

void OtaManager::announce() {       // tiny per-node beacon (constant size, independent of how many mOTAs)
  AdvMsg a;
  memcpy(a.seeder_id, _seeder_id, 4);
  a.n_motas = _n_serve;
  setDigest(a.set_digest);
  uint8_t b[16];
  emit(b, encode_adv(b, sizeof(b), a), true);
}

// OTA_QUERY: two roles. (1) OVERHEAR-SUPPRESSION — any node that has a pending query for the same
// {source,digest} cancels it (someone else already asked; the broadcast HAVE is coming). (2) If the query
// is addressed to US, reply with our catalog (broadcast, tagged with our digest so every overhearer caches
// it). All served mOTAs matching filter_target are returned, fragmented if they exceed one packet.
// Smallest mask covering `nf` fragments: bit k set for k in [0, nf). Caps at 16 (matches _reasm_mask and
// the manifest reassembly), which bounds a block at 16 fragments — our 1 KB blocks are 6.
static inline uint16_t frag_full_mask(uint32_t nf) {
  return (nf >= 16) ? 0xFFFFu : (uint16_t)((1u << nf) - 1);
}

void OtaManager::handleQuery(const uint8_t* m, uint16_t n) {
  QueryMsg q;
  if (!decode_query(m, n, q)) return;
  if (_pq_active && memcmp(_pq_seeder, q.seeder_id, 4) == 0 && memcmp(_pq_digest, q.set_digest, 4) == 0)
    _pq_active = false;                                      // (1) suppress our own pending query
  if (_n_serve == 0 || memcmp(q.seeder_id, _seeder_id, 4) != 0) return;   // (2) only WE answer queries to us
  uint8_t dg[4]; setDigest(dg);
  uint8_t rowbuf[OTA_MAX_SERVE * OTA_HAVE_ROW_BYTES];
  uint8_t nm = 0;
  for (uint8_t i = 0; i < _n_serve; i++) {
    const ServeEntry& e = _serve[i];
    if (q.filter_target != 0 && q.filter_target != e.target_id) continue;
    uint8_t* row = rowbuf + (uint32_t)nm * OTA_HAVE_ROW_BYTES;
    memcpy(row, e.mid, 4);
    wr_u32le(row + 4, e.target_id); wr_u32le(row + 8, e.fw_version);
    row[12] = e.codec_id; row[13] = e.flags;
    uint32_t hc = e.have_count > 0xFFFFu ? 0xFFFFu : e.have_count;   // blocks we hold (awareness for fetchers)
    row[14] = (uint8_t)(hc & 0xFF); row[15] = (uint8_t)(hc >> 8);
    nm++;
  }
  const uint8_t per = (uint8_t)((MAX_PACKET_PAYLOAD - 13) / OTA_HAVE_ROW_BYTES);  // rows per HAVE fragment (13 B header)
  uint8_t ftotal = (uint8_t)((nm + per - 1) / per); if (ftotal == 0) ftotal = 1;
  for (uint8_t fi = 0; fi < ftotal; fi++) {
    uint8_t bse = (uint8_t)(fi * per);
    uint8_t cnt = (uint8_t)((nm - bse > per) ? per : (nm - bse));
    HaveMsg hv; memcpy(hv.seeder_id, _seeder_id, 4); memcpy(hv.set_digest, dg, 4);
    hv.frag_idx = fi; hv.frag_total = ftotal; hv.n_rows = cnt;
    hv.rows = cnt ? (rowbuf + (uint32_t)bse * OTA_HAVE_ROW_BYTES) : nullptr;
    uint8_t b[MAX_PACKET_PAYLOAD];
    emit(b, encode_have(b, sizeof(b), hv), true);            // broadcast: all neighbours cache it
  }
}

void OtaManager::handleGetManifest(const uint8_t* m, uint16_t n) {
  GetManifestMsg gm;
  if (!decode_get_manifest(m, n, gm)) return;
  noteHostedFetch(gm.manifest_id);
  // A peer asks for (at least) the fragments we lack: the broadcast answer serves us too.
  if (trainAware() && _fstate == WANT_MANIFEST && memcmp(gm.manifest_id, _fid, 4) == 0) {
    uint16_t holes = _mf_total ? (uint16_t)(frag_full_mask(_mf_total) & ~_mf_mask) : 0xFFFF;
    if ((holes & ~gm.want_mask) == 0) _last_prog_ms = _now_ms;   // (backoff unchanged)
  }
  if (serveEntryIndex(gm.manifest_id) >= 0 && !deferAnswer(gm.manifest_id, 0, gm.want_mask, ANS_MANIFEST, 2))
    serveManifestNow(gm.manifest_id, gm.want_mask);
}

void OtaManager::serveManifestNow(const uint8_t* mid, uint16_t want_mask) {
  ServeView* v = resolve(mid);
  if (!v) return;
  noteAnswered(mid, 0, ANS_MANIFEST);
  // A signed v2 manifest (with hw_id[32]) exceeds one LoRa packet, so send it as fragments. Each carries
  // up to OTA_MF_FRAG manifest bytes; the client reassembles by frag_idx. Only the fragments requested in
  // want_mask are sent (0xFFFF = all), so a retry re-sends just the holes, not the whole manifest.
  uint32_t mfl = v->mfl;
  const uint8_t* src = v->m.manifest_start;
  uint8_t ftotal = (uint8_t)((mfl + OTA_MF_FRAG - 1) / OTA_MF_FRAG); if (ftotal == 0) ftotal = 1;
  for (uint8_t fi = 0; fi < ftotal; fi++) {
    if (!(want_mask & (1u << fi))) continue;      // fetcher didn't ask for this manifest fragment
    uint32_t off = (uint32_t)fi * OTA_MF_FRAG;
    uint32_t fl = mfl - off; if (fl > OTA_MF_FRAG) fl = OTA_MF_FRAG;
    ManifestMsg mm;
    memcpy(mm.manifest_id, v->m.merkle_root, 4);
    mm.frag_idx = fi; mm.frag_total = ftotal;
    mm.bytes = src + off; mm.len = (uint16_t)fl;
    uint8_t b[MAX_PACKET_PAYLOAD];
    emit(b, encode_manifest(b, sizeof(b), mm), false);
  }
}

// The operator's last word on installing `mid`.
void OtaManager::holdBack(const uint8_t* mid, bool hold) {
  uint8_t n = 0;
  for (uint8_t i = 0; i < _noinst_n; i++) if (memcmp(_noinst[i], mid, 4) != 0) memmove(_noinst[n++], _noinst[i], 4);
  if (hold) {
    if (n == sizeof(_noinst) / 4) { memmove(_noinst[0], _noinst[1], sizeof(_noinst) - 4); n--; }
    memcpy(_noinst[n++], mid, 4);
  }
  _noinst_n = n;
}

bool OtaManager::oneshot(const uint8_t* mid, bool install, bool trusted_only) {
  if (!mid || !_fetch) return false;
  bool busy = fetchBusy();
  for (uint8_t i = 0; i < _n_cat; i++)                          // known to be for another role or board
    if (memcmp(_catalog[i].mid, mid, 4) == 0 && !oneshotTargetOk(_catalog[i].target_id)) return false;
  if (!trusted_only) holdBack(mid, !install);
  else if (heldBack(mid)) install = false;                      // the operator said: download only
  if (_os_active && memcmp(_os_mid, mid, 4) == 0) {             // same request again: refresh + re-drive it
    if (!trusted_only) { _os_trusted = false; _os_install = install; }   // the operator's last word counts
    else if (_os_trusted) _os_install = _os_install || install;          // (a nudge adds none to an operator's)
    _req_at = _now_ms;
    if (!busy) { queryAll(); if (_fstate != COMPLETE) startFetch(mid, _target); }
    return true;
  }
  // Another transfer is running. An admin `ota update` always replaces it (explicit local consent). A nudge
  // replaces an automatic or resumed transfer, or a requested one (`ota get`, `ota update`, a nudge) that has gained
  // no block for OTA_NUDGE_PREEMPT_MS — otherwise a dead transfer (its source gone) would block every nudge forever
  // (seen on hardware: a stale resumed delta kept refusing the new update). A live one is left alone: a nudge is not
  // verified yet, anyone can send one.
  if (trusted_only && _have_desired_mid && memcmp(_desired_mid, mid, 4) != 0) {
    if (busy && memcmp(_fid, _desired_mid, 4) == 0 && (uint32_t)(_now_ms - _last_gain_ms) < OTA_NUDGE_PREEMPT_MS)
      return false;
    // `ota update` / `ota get` still waiting for its mota to be found
    if (!busy && _fstate != FAILED && (_fstate == IDLE || memcmp(_fid, _desired_mid, 4) != 0)
        && !(_os_active && _os_trusted) && (uint32_t)(_now_ms - _req_at) < OTA_NUDGE_PREEMPT_MS)
      return false;
  }
  // A nudge for a parked `ota get` / `ota update`: go on with it as the operator asked for it.
  if (trusted_only && parked() && memcmp(_park_mid, mid, 4) == 0 && _park_req.wanted
      && !(_park_req.os && _park_req.os_trusted) && (!install || _park_req.os)
      && resumeStaged(mid)) return true;
  if (busy && memcmp(_fid, mid, 4) != 0) reset_session();
  memcpy(_os_mid, mid, 4); _os_active = true; _os_install = install; _os_trusted = trusted_only;
  _install_intent = true;
  want(_target);                       // OUR target only (or our bootloader, wantRow): never a different role/board
  want_mid(mid);                       // ...and only this exact image
  if (_fstate == COMPLETE && memcmp(_fid, mid, 4) == 0) return true;   // already downloaded: host installs
  // resume a partial download of this mid if one is staged, else request it; also ask every known source
  // for its catalog so the mid is found even if it was never catalogued (the HAVE starts the fetch)
  if (resumeStaged(mid)) return true;
  for (uint8_t i = 0; i < _n_cat; i++) {                               // already catalogued -> start now
    const CatRow& c = _catalog[i];
    if (memcmp(c.mid, mid, 4) == 0 && wantRow(c)) { startFetch(mid, _target); return true; }
  }
  queryAll();
  return true;
}

void OtaManager::send_nudge(const uint8_t* target, const uint8_t* mid, bool install) {
  NudgeMsg nm; memcpy(nm.target, target, OTA_NUDGE_PREFIX); memcpy(nm.manifest_id, mid, 4);
  nm.flags = install ? NUDGE_FLAG_INSTALL : 0;
  uint8_t b[24];
  emit(b, encode_nudge(b, sizeof(b), nm), true);
}

void OtaManager::handleNudge(const uint8_t* m, uint16_t n) {
  NudgeMsg nm;
  if (!decode_nudge(m, n, nm)) return;
  if (memcmp(nm.target, _node_pub, OTA_NUDGE_PREFIX) != 0) return;   // not for us (the flood relays it on)
  _nudges_seen++;
  if (_push != PUSH_TRUSTED) return;                                   // opt-in only
  oneshot(nm.manifest_id, (nm.flags & NUDGE_FLAG_INSTALL) != 0, true);
}

#if defined(OTA_FOLDER_PULL)
// Serve the target's merkle leaves[] in fragments (for a motatool folder-capture warm-start). Only the
// fragments set in want_mask are emitted, so a want_mask retry re-sends just the holes — never a full burst
// (same anti-deadlock rationale as OTA_MANIFEST). This is the serving side; the fetching side is further down.
void OtaManager::handleGetLeaves(const uint8_t* m, uint16_t n) {
  GetLeavesMsg gl;
  if (!decode_get_leaves(m, n, gl)) return;
  if (serveEntryIndex(gl.manifest_id) >= 0 && !deferAnswer(gl.manifest_id, 0, gl.want_mask, ANS_LEAVES, 2))
    serveLeavesNow(gl.manifest_id, gl.want_mask);
}

void OtaManager::serveLeavesNow(const uint8_t* mid, uint16_t want_mask) {
  ServeView* v = resolve(mid);
  if (!v || !v->m.leaves) return;
  noteAnswered(mid, 0, ANS_LEAVES);
  uint32_t leaves_len = v->m.block_count * OTA_HASH_LEN;
  uint8_t ftotal = (uint8_t)((leaves_len + OTA_LEAVES_FRAG - 1) / OTA_LEAVES_FRAG); if (ftotal == 0) ftotal = 1;
  for (uint8_t fi = 0; fi < ftotal; fi++) {
    if (!(want_mask & (1u << fi))) continue;      // fetcher didn't ask for this leaves fragment
    uint32_t off = (uint32_t)fi * OTA_LEAVES_FRAG;
    uint32_t fl = leaves_len - off; if (fl > OTA_LEAVES_FRAG) fl = OTA_LEAVES_FRAG;
    LeavesMsg lm;
    memcpy(lm.manifest_id, v->m.merkle_root, 4);
    lm.frag_idx = fi; lm.frag_total = ftotal;
    lm.bytes = v->m.leaves + off; lm.len = (uint16_t)fl;
    uint8_t b[MAX_PACKET_PAYLOAD];
    emit(b, encode_leaves(b, sizeof(b), lm), false);
  }
}
#endif

// Retry timeout for a request expecting `expect_pkts` reply packets: room for the request + replies at the
// radio's real airtime (x2 for queueing / relay hops), doubled per consecutive stalled retry.
uint32_t OtaManager::trainMs(uint32_t pkts) const {
  return pkts * (_pkt_ms ? _pkt_ms : _air_ms);
}

uint32_t OtaManager::retryTimeout(uint32_t expect_pkts) const {
  if (_solo && _pkt_ms) {
    // fastlane: only our seeder on the channel. The timer restarts at every fragment, so this is the silence
    // after the last thing heard: a couple of packets plus the seeder's turnaround (incl. reading the block
    // from a USB folder), doubled per stalled retry up to the lane's cap.
    (void)expect_pkts;
    uint64_t t = (uint64_t)trainMs(3) + 500;
    if (t < OTA_SOLO_RETRY_MIN_MS) t = OTA_SOLO_RETRY_MIN_MS;
    t <<= _backoff;
    if (_retry_cap && t > _retry_cap) t = _retry_cap;
    return (uint32_t)t;
  }
  uint64_t t = (uint64_t)(expect_pkts + 2) * _air_ms * 2;
  t <<= _backoff;
  if (t < OTA_RETRY_MIN_MS) t = OTA_RETRY_MIN_MS;
  if (t > OTA_RETRY_MAX_MS) t = OTA_RETRY_MAX_MS;
  if (_retry_cap && t > _retry_cap) t = _retry_cap;
  return (uint32_t)t;
}

// True if we ourselves queued DATA for this block (covering every fragment in `want`) recently enough that it
// may still be in our TX queue / on the air — a duplicate REQ copy (relays) or a second fetcher's REQ for the
// same block is then already answered by that broadcast.
bool OtaManager::ownRecentlyServed(const uint8_t* mid, uint32_t blk, uint16_t want) const {
  for (uint8_t i = 0; i < 4; i++) {
    const OwnServe& o = _own[i];
    if (o.blk == blk && memcmp(o.mid, mid, 4) == 0 && (want & ~o.mask) == 0
        && (uint32_t)(_now_ms - o.at) < o.ms) return true;
  }
  return false;
}

void OtaManager::noteOwnServe(const uint8_t* mid, uint32_t blk, uint16_t want, uint32_t nfrags) {
  noteAnswered(mid, blk, ANS_DATA);
  OwnServe& o = _own[_own_i];
  _own_i = (uint8_t)((_own_i + 1) & 3);
  memcpy(o.mid, mid, 4); o.blk = blk; o.mask = want;
  // window = time to put the burst on the air (+1 s slack); never longer than the fetcher's minimum retry,
  // so a genuine retry for a lost fragment is always served.
  uint32_t w = nfrags * _air_ms + 1000;
  if (w < OTA_SERVE_SUPPRESS_MS) w = OTA_SERVE_SUPPRESS_MS;
  if (w > OTA_RETRY_MIN_MS - 1000) w = OTA_RETRY_MIN_MS - 1000;
  // fastlane: the burst's real on-air time; must stay below the fetcher's (much shorter) solo retry
  if (_solo && _pkt_ms) { w = trainMs(nfrags) + 300; if (w > OTA_SOLO_RETRY_MIN_MS - 200) w = OTA_SOLO_RETRY_MIN_MS - 200; }
  o.at = _now_ms; o.ms = w;
}

// Emit one block's data as self-describing DATA fragments (frag_off); only the fragments whose bit is set
// in `want_mask` are sent (bit k = the slice at k*OTA_FRAG_DATA). The proof is fetched separately.
void OtaManager::emitBlockData(const uint8_t* mid, uint32_t idx, const uint8_t* data, uint32_t blen,
                               uint16_t want_mask) {
  uint32_t k = 0;
  for (uint32_t fo = 0; fo < blen; fo += OTA_FRAG_DATA, k++) {
    if (!(want_mask & (1u << k))) continue;         // fetcher didn't ask for this fragment
    uint32_t fl = (fo + OTA_FRAG_DATA <= blen) ? OTA_FRAG_DATA : (blen - fo);
    DataMsg dm;
    memcpy(dm.manifest_id, mid, 4);
    dm.block_idx = (uint16_t)idx; dm.frag_off = (uint16_t)fo;
    dm.data = data + fo; dm.data_len = (uint16_t)fl;
    uint8_t b[MAX_PACKET_PAYLOAD];
    emit(b, encode_data(b, sizeof(b), dm), false);
  }
}

// True if we recently overheard ANOTHER holder broadcast this block's DATA — so we should not re-serve it
// (avoids N sources duplicate-broadcasting one block; keeps OTA airtime minimal). See noteOverheardData().
bool OtaManager::recentlyServed(uint32_t blk) const {
  for (uint8_t i = 0; i < 8; i++)
    if (_recent_blk[i] == blk && (uint32_t)(_now_ms - _recent_at[i]) < OTA_SERVE_SUPPRESS_MS) return true;
  return false;
}

void OtaManager::noteOverheardData(const uint8_t* m, uint16_t n) {
  DataMsg dm;
  if (!decode_data(m, n, dm)) return;
  _recent_blk[_recent_i] = dm.block_idx; _recent_at[_recent_i] = _now_ms;
  _recent_i = (uint8_t)((_recent_i + 1) & 7);
  _last_data_heard = _now_ms ? _now_ms : 1;
  // someone else is already serving this block: drop our whole deferred answer for it. (Cancelling only the
  // overheard fragments made every re-seeder that missed a few — packet loss — send exactly those, which
  // grows with the swarm; the fetcher re-requests any real holes itself.)
  cancelServe(dm.manifest_id, dm.block_idx, ANS_DATA);
}

// Origin = we hold this mota as our own firmware or from an attached folder (not a re-seeded download).
bool OtaManager::isOriginFor(const uint8_t* mid) const {
  int i = serveEntryIndex(mid);
  return i >= 0 && (!_serve[i].is_fetch || isHosted(mid));   // a hosted mota: we are its origin
}

void OtaManager::serveDataNow(const uint8_t* mid, uint32_t idx, uint16_t mask) {
  if (txBusy()) return;                             // backpressure: our queue is long, let the fetcher retry
  if (recentlyServed(idx)) return;                  // another holder just broadcast it — don't dup
  ServeView* v = resolve(mid);
  if (v) {                                          // a fully-held mota (own fw / folder / completed fetch)
    if (idx >= v->m.block_count) return;
    if (ownRecentlyServed(v->m.merkle_root, idx, mask)) return;   // already queued by us
    uint32_t bs = v->m.block_size();
    uint32_t off = idx * bs;
    uint32_t blen = (off + bs <= v->m.payload_size) ? bs : (v->m.payload_size - off);
    uint8_t blk[OTA_MAX_BLOCK];
    const uint8_t* data;
    if (v->read) { if (!v->read(v->read_ctx, off, blk, blen)) return; data = blk; }
    else         { data = v->m.payload + off; }
    uint32_t nf = (blen + OTA_FRAG_DATA - 1) / OTA_FRAG_DATA;
    emitBlockData(v->m.merkle_root, idx, data, blen, mask);
    noteOwnServe(v->m.merkle_root, idx, mask, nf);
    // The proof right behind the data (the fetcher would ask for it next): saves the REQ_PROOF and a turnaround
    // per block. Only for a whole-block request — a retry for a few holes means the proof already went out.
    // Not subject to txBusy(): it belongs to the burst just queued.
    if ((mask & frag_full_mask(nf)) == frag_full_mask(nf)) emitProof(v, mid, idx, nf);
    return;
  }
  // Partial re-serve (swarm DURING the transfer): we're fetching this mid and already hold this block — serve
  // its DATA (not proofs; we may lack sibling leaves) from our staging store.
  if (_fetch && _fstate == FETCHING && memcmp(mid, _fid, 4) == 0) {
    if (idx >= _fbc || !blockPresent(idx)) return;
    if (ownRecentlyServed(_fid, idx, mask)) return;
    uint8_t blk[OTA_MAX_BLOCK];
    uint32_t blen = blockLen(idx);
    if (!_fetch->read(_fpoff + idx * _fbs, blk, blen)) return;
    emitBlockData(_fid, idx, blk, blen, mask);
    noteOwnServe(_fid, idx, mask, (blen + OTA_FRAG_DATA - 1) / OTA_FRAG_DATA);
  }
}

void OtaManager::handleReq(const uint8_t* m, uint16_t n) {
  ReqMsg rq;
  if (!decode_req(m, n, rq)) return;
  noteHostedFetch(rq.manifest_id);
  if (isOriginFor(rq.manifest_id)) {
    if (ownRecentlyServed(rq.manifest_id, rq.block_idx, rq.want_mask)) return;   // a second copy of the request
    if (!deferAnswer(rq.manifest_id, rq.block_idx, rq.want_mask, ANS_DATA, 0))
      serveDataNow(rq.manifest_id, rq.block_idx, rq.want_mask);
    return;
  }
  bool reseed = serveEntryIndex(rq.manifest_id) >= 0;                       // completed download we re-seed
  bool partial = OTA_PARTIAL_RESERVE && _fetch && _fstate == FETCHING && memcmp(rq.manifest_id, _fid, 4) == 0
                 && rq.block_idx < _fbc && blockPresent(rq.block_idx);
  if (reseed || partial) deferServe(rq.manifest_id, rq.block_idx, rq.want_mask, ANS_DATA,
                                    (uint32_t)__builtin_popcount(rq.want_mask ? rq.want_mask : 1));
}

void OtaManager::serveProofNow(const uint8_t* mid, uint32_t idx) {
  if (txBusy()) return;                             // backpressure
  ServeView* v = resolve(mid);
  if (!v) return;
  emitProof(v, mid, idx, 0);
}

bool OtaManager::ownProofQueued(const uint8_t* mid, uint32_t idx) const {
  for (uint8_t i = 0; i < 4; i++) {
    const OwnProof& o = _own_pf[i];
    if (o.blk == idx && memcmp(o.mid, mid, 4) == 0 && (uint32_t)(_now_ms - o.at) < o.ms) return true;
  }
  return false;
}

// queued_ahead = DATA packets queued just before this proof (proactive proof): a REQ_PROOF that arrives while
// they and the proof are still going out crossed it and is ignored; one that comes later means it was lost.
void OtaManager::emitProof(ServeView* v, const uint8_t* mid, uint32_t idx, uint32_t queued_ahead) {
  if (ownProofQueued(mid, idx)) return;             // one broadcast serves all
  if (idx >= v->m.block_count) return;
  if ((uint64_t)v->m.block_count * OTA_HASH_LEN > v->scratch_sz) return;   // proof-gen scratch
  uint8_t proof[32 * OTA_HASH_LEN];
  uint8_t np = merkle_gen_proof(v->m.leaves, v->m.block_count, idx, v->scratch, proof);
  ProofMsg pm;
  memcpy(pm.manifest_id, v->m.merkle_root, 4);
  pm.block_idx = (uint16_t)idx; pm.n_proof = np; pm.proof = proof;
  uint8_t b[MAX_PACKET_PAYLOAD];
  emit(b, encode_proof(b, sizeof(b), pm), false);
  noteAnswered(mid, idx, ANS_PROOF);
  OwnProof& o = _own_pf[_own_pf_i]; _own_pf_i = (uint8_t)((_own_pf_i + 1) & 3);
  uint32_t w = 2 * _air_ms + 1000; if (w > OTA_RETRY_MIN_MS - 1000) w = OTA_RETRY_MIN_MS - 1000;
  if (queued_ahead) {                               // the proof is behind its burst: until that is on the air
    w = (queued_ahead + 1) * (_solo && _pkt_ms ? _pkt_ms : _air_ms) + 200;
    if (w > OTA_RETRY_MIN_MS - 1000) w = OTA_RETRY_MIN_MS - 1000;
    if (_solo && w > OTA_SOLO_RETRY_MIN_MS - 200) w = OTA_SOLO_RETRY_MIN_MS - 200;
  }
  memcpy(o.mid, mid, 4); o.blk = idx; o.at = _now_ms; o.ms = w;
}

bool OtaManager::peerAskedProof(uint32_t blk) const {
  uint32_t w = 2 * _air_ms + 1000; if (w > OTA_RETRY_MIN_MS - 1000) w = OTA_RETRY_MIN_MS - 1000;
  for (uint8_t i = 0; i < 4; i++)
    if (_heard_rqpf[i].blk == blk && (uint32_t)(_now_ms - _heard_rqpf[i].at) < w) return true;
  return false;
}

void OtaManager::handleReqProof(const uint8_t* m, uint16_t n) {
  ReqProofMsg rp;
  if (!decode_req_proof(m, n, rp)) return;
  if (_fstate == FETCHING && memcmp(rp.manifest_id, _fid, 4) == 0) {   // remember a peer's proof request
    _heard_rqpf[_heard_rqpf_i].blk = rp.block_idx; _heard_rqpf[_heard_rqpf_i].at = _now_ms;
    _heard_rqpf_i = (uint8_t)((_heard_rqpf_i + 1) & 3);
    // The proof we were about to ask for ourselves: the broadcast answer serves us too, so give it a reply time.
    if (_held && _awaiting_proof && rp.block_idx == _reasm_block) {
      _held = false; _last_prog_ms = _now_ms;          // (backoff unchanged)
    }
  }
  if (isOriginFor(rp.manifest_id)) {
    if (ownProofQueued(rp.manifest_id, rp.block_idx)) return;
    if (!deferAnswer(rp.manifest_id, rp.block_idx, 0, ANS_PROOF, 0)) serveProofNow(rp.manifest_id, rp.block_idx);
    return;
  }
  if (serveEntryIndex(rp.manifest_id) >= 0) deferServe(rp.manifest_id, rp.block_idx, 0, ANS_PROOF, 1);
}

// ---- several holders in range of each other ----
//
// After an update every node offers the same delta, so one request reaches many holders. Answering at once, they
// all transmit on the same instant and the fetcher hears none of them, at every retry. So they take turns: a
// holder waits one slot for each other known holder with a lower id, and drops its answer when it hears someone
// else give it. If a request is repeated after we answered it, the answer was lost, perhaps to a holder we do not
// know of (or the holder we wait for is gone): then the slot is random.

void OtaManager::noteAnswered(const uint8_t* mid, uint32_t blk, AnsKind kind) {
  Answered& a = _ans[_ans_i]; _ans_i = (uint8_t)((_ans_i + 1) & 7);
  memcpy(a.mid, mid, 4); a.blk = blk; a.kind = kind; a.at = _now_ms; a.used = true;
}

uint32_t OtaManager::answerDelay(const uint8_t* mid, uint32_t blk, AnsKind kind) {
  if (!trainAware()) return 0;                      // fastlane, or airtime unknown
  uint32_t slot = 0;
  for (uint8_t i = 0; i < 8; i++)
    if (_ans[i].used && _ans[i].kind == kind && _ans[i].blk == blk && memcmp(_ans[i].mid, mid, 4) == 0
        && (uint32_t)(_now_ms - _ans[i].at) < OTA_ANSWER_REPEAT_MS)
      return ((srngNext() >> 16) % (OTA_ANSWER_SLOTS + 1)) * answerSlotMs();
  for (uint8_t c = 0; c < _n_cat; c++) {
    if (memcmp(_catalog[c].mid, mid, 4) != 0) continue;
    for (uint8_t k = 0; k < _catalog[c].n_seeders; k++) {
      int d = memcmp(_catalog[c].seeders[k], _seeder_id, 4);
      if (d < 0) slot++;
    }
  }
  return (slot > OTA_ANSWER_SLOTS ? OTA_ANSWER_SLOTS : slot) * answerSlotMs();
}

// True: the answer is queued for later (or already was). False: answer now. reseed_frags: packets of the answer if
// a re-seeded download gives way to the origin for this kind here (0 = the caller has dealt with that).
bool OtaManager::deferAnswer(const uint8_t* mid, uint32_t blk, uint16_t mask, AnsKind kind, uint32_t reseed_frags) {
  if (trainAware() && reseed_frags && !isOriginFor(mid)) { deferServe(mid, blk, mask, kind, reseed_frags); return true; }
  uint32_t d = answerDelay(mid, blk, kind);
  if (d == 0) return false;
  queueServe(mid, blk, mask, kind, d);
  return true;
}

// Queue a non-origin answer after a random delay spread over a few reply airtimes (de-correlates several
// re-seeders, and lets the origin's answer — usually already on the air — cancel ours).
void OtaManager::deferServe(const uint8_t* mid, uint32_t blk, uint16_t mask, AnsKind kind, uint32_t nfrags) {
  uint32_t spread = 2 * nfrags * _air_ms;
  if (spread < OTA_RESERVE_SPREAD_MIN_MS) spread = OTA_RESERVE_SPREAD_MIN_MS;
  queueServe(mid, blk, mask, kind, nfrags * _air_ms + (srngNext() % spread));   // at least one reply airtime: let others go first
}

void OtaManager::queueServe(const uint8_t* mid, uint32_t blk, uint16_t mask, AnsKind kind, uint32_t delay) {
  int slot = -1;
  for (uint8_t i = 0; i < 4; i++) {
    PendServe& p = _ps[i];
    if (p.active && p.kind == kind && p.blk == blk && memcmp(p.mid, mid, 4) == 0) { p.mask |= mask; return; }
    if (!p.active && slot < 0) slot = i;
  }
  if (slot < 0) return;                             // busy: drop (origin / other holders / retry cover it)
  PendServe& p = _ps[slot];
  memcpy(p.mid, mid, 4); p.blk = blk; p.mask = mask; p.kind = kind; p.active = true; p.tries = 0;
  p.at = _now_ms + delay;
}

// Someone else gives an answer that we have queued: ours is not needed.
void OtaManager::cancelServe(const uint8_t* mid, uint32_t blk, AnsKind kind) {
  for (uint8_t i = 0; i < 4; i++) {
    PendServe& p = _ps[i];
    if (p.active && p.kind == kind && p.blk == blk && memcmp(p.mid, mid, 4) == 0) p.active = false;
  }
}

void OtaManager::runPendingServes() {
  uint32_t quiet = 2 * _air_ms; if (quiet < 1000) quiet = 1000;
  for (uint8_t i = 0; i < 4; i++) {
    PendServe& p = _ps[i];
    if (!p.active || (int32_t)(_now_ms - p.at) < 0) continue;
    // listen before serving: if someone is serving OTA data right now, postpone (a few times, then give up
    // — the origin or another holder is evidently answering, and the fetcher re-requests real holes)
    if (p.kind == ANS_DATA && _last_data_heard && (uint32_t)(_now_ms - _last_data_heard) < quiet) {
      if (++p.tries > 4) { p.active = false; continue; }
      p.at = _now_ms + quiet + (srngNext() % quiet);
      continue;
    }
    p.active = false;
    switch (p.kind) {
      case ANS_PROOF:    serveProofNow(p.mid, p.blk); break;
      case ANS_MANIFEST: serveManifestNow(p.mid, p.mask); break;
#if defined(OTA_FOLDER_PULL)
      case ANS_LEAVES:   serveLeavesNow(p.mid, p.mask); break;
#endif
      default:           if (p.mask) serveDataNow(p.mid, p.blk, p.mask);
    }
  }
}

void OtaManager::noteOverheardProof(const uint8_t* m, uint16_t n) {
  ProofMsg pm;
  if (!decode_proof(m, n, pm)) return;
  cancelServe(pm.manifest_id, pm.block_idx, ANS_PROOF);
}

// ---------------- fetch ----------------

// A tiny per-node BEACON: record the source; ask it for its catalog (OTA_QUERY) only when we're
// interested AND its set-digest is one we haven't catalogued yet (so a stable mesh is query-free).
void OtaManager::handleAdv(const uint8_t* m, uint16_t n) {
  AdvMsg a;
  if (!decode_adv(m, n, a)) return;
  bool have_sid = (_seeder_id[0] | _seeder_id[1] | _seeder_id[2] | _seeder_id[3]) != 0;
  if (have_sid && memcmp(a.seeder_id, _seeder_id, 4) == 0) return;   // our own beacon, re-flooded
  noteBeacon(a.seeder_id, a.set_digest);                             // (also from a node that offers nothing)
  if (a.n_motas == 0) { sourceIsEmpty(a.seeder_id, a.set_digest); return; }

  int slot = -1, lru = 0;                                            // find/insert the source (LRU evict)
  for (int i = 0; i < _n_src; i++) {
    if (memcmp(_sources[i].seeder, a.seeder_id, 4) == 0) { slot = i; break; }
    if (_sources[i].last_ms < _sources[lru].last_ms) lru = i;
  }
  bool fresh = (slot < 0);
  if (fresh) { slot = (_n_src < OTA_MAX_SOURCES) ? _n_src++ : lru; _sources[slot] = Source{}; }
  Source& s = _sources[slot];
  bool changed = fresh || memcmp(s.digest, a.set_digest, 4) != 0;
  memcpy(s.seeder, a.seeder_id, 4); memcpy(s.digest, a.set_digest, 4);
  s.n_motas = a.n_motas; s.last_ms = _now_ms;
  if (changed) { s.have_catalog = false; s.qtries = 0; s.query_ms = 0; }

  // interested = auto-fetch enabled, or a manual pull/want is pending. (Browsing queries via queryAll().)
  if (fetchWanted() && !s.have_catalog) scheduleQuery(a.seeder_id, a.set_digest);  // jittered + suppressible
}

// A source that stopped offering (`ota config serve delta`, folder detached, ...) says so with an empty beacon and does
// not answer queries, so retryDiscovery() leaves it alone. queryAll() (an operator's command, a parked transfer) still
// asks it: it may have come back with a beacon we missed. A beacon with an offer makes it a normal source again.
void OtaManager::sourceIsEmpty(const uint8_t* seeder, const uint8_t* digest) {
  if (_pq_active && memcmp(_pq_seeder, seeder, 4) == 0) _pq_active = false;
  for (uint8_t i = 0; i < _n_src; i++)
    if (memcmp(_sources[i].seeder, seeder, 4) == 0) { _sources[i].n_motas = 0; memcpy(_sources[i].digest, digest, 4); }
}

void OtaManager::noteBeacon(const uint8_t* seeder, const uint8_t* digest) {
  int slot = -1;
  for (uint8_t i = 0; i < 8; i++) if (_bcn[i].used && memcmp(_bcn[i].id, seeder, 4) == 0) { slot = i; break; }
  uint32_t gap = slot >= 0 ? _now_ms - _bcn[slot].at : 0;
  if (slot < 0) { slot = _bcn_i; _bcn_i = (uint8_t)((_bcn_i + 1) & 7); memcpy(_bcn[slot].id, seeder, 4); }
  else if (gap < OTA_BURST_GAP_MIN_MS) return;                       // a relayed copy
  _bcn[slot].at = _now_ms; _bcn[slot].used = true;
  if (_n_serve == 0) return;
  uint8_t mine[4]; setDigest(mine);
  if (memcmp(digest, mine, 4) == 0) { _welcome = false; return; }    // it offers what we offer: nothing to tell it,
                                                                     // and it has told the others
  if (gap == 0 || gap > OTA_BURST_GAP_MAX_MS || _welcome) return;
  if (_welcomed && (uint32_t)(_now_ms - _welcomed_at) < OTA_WELCOME_EVERY_MS) return;
  _welcome = true; _welcome_at = _now_ms + 500 + (srngNext() >> 8) % OTA_WELCOME_SPREAD_MS;
}

// Schedule a catalog query after a random jitter (id ⊕ digest, so neighbours pick different delays). The
// node with the shortest jitter sends; the rest overhear that QUERY (or the broadcast HAVE) and suppress.
void OtaManager::scheduleQuery(const uint8_t* seeder, const uint8_t* digest) {
  if (_pq_active && memcmp(_pq_seeder, seeder, 4) == 0 && memcmp(_pq_digest, digest, 4) == 0) return;  // already pending
  memcpy(_pq_seeder, seeder, 4); memcpy(_pq_digest, digest, 4);
  uint32_t j = (rd_u32le(seeder) ^ rd_u32le(digest) ^ rd_u32le(_seeder_id)) % OTA_QUERY_SPREAD_MS;
  _pq_at = _now_ms + OTA_QUERY_MIN_MS + j;
  _pq_active = true;
}

// A lost QUERY or HAVE used to leave a source uncatalogued until its next beacon (24 h after the boot
// burst by default). Re-query an interested-in, still-uncatalogued source on a backoff (30 s, 60 s, ...
// up to 8 min), a few times; any overheard HAVE marks it catalogued and stops this.
#ifndef OTA_DISCOVERY_RETRIES
#define OTA_DISCOVERY_RETRIES 6
#endif
void OtaManager::retryDiscovery() {
  if (!fetchWanted() || _pq_active || fetchBusy()) return;
  for (uint8_t i = 0; i < _n_src; i++) {
    Source& s = _sources[i];
    if (s.n_motas == 0 || s.have_catalog || s.query_ms == 0 || s.qtries >= OTA_DISCOVERY_RETRIES) continue;
    uint32_t wait = 30000u << (s.qtries > 4 ? 4 : s.qtries - 1);
    if ((uint32_t)(_now_ms - s.query_ms) < wait) continue;
    scheduleQuery(s.seeder, s.digest);   // jittered + overhear-suppressed, like the first query
    return;                              // one at a time
  }
}

// Autofetch gave up on a manifest that never arrived (e.g. many nodes fetching at once): ask the sources again
// later. Bounded: retryDiscovery() counts these with the source's other queries.
void OtaManager::rediscover() {
  if (_autofetch == AUTOFETCH_OFF || _have_desired_mid || _desired_target) return;   // the operator's own fetch: report it
  for (uint8_t i = 0; i < _n_src; i++) {
    Source& s = _sources[i];
    s.have_catalog = false; s.query_ms = _now_ms ? _now_ms : 1; if (!s.qtries) s.qtries = 1;
  }
}

void OtaManager::askSourcesAgain() {
  for (uint8_t i = 0; i < _n_src; i++) {
    _sources[i].have_catalog = false; _sources[i].query_ms = _now_ms ? _now_ms : 1; _sources[i].qtries = 1;
  }
}

// The requested mid was refused, or never found: nothing of the request may stay behind. A leftover target alone
// made wantRow() accept ANY image for it, with autofetch off and without the fit check; a leftover mid kept
// autofetch from taking anything else.
void OtaManager::endRequest() {
  clear_oneshot(); _install_intent = false;
  _rescan = true;
  if (_parked) askSourcesAgain();                // its source may have shown up while the request had priority
}

// A request whose manifest never arrived (its mota is not around, or a nudge named one that does not exist).
void OtaManager::requestTtlStep() {
  if (!_have_desired_mid || fetchBusy() || store_locked()) return;
  if (_fstate == COMPLETE && memcmp(_fid, _desired_mid, 4) == 0) return;
  if ((uint32_t)(_now_ms - _req_at) < (_os_active && _os_trusted ? OTA_NUDGE_TTL_MS : OTA_REQUEST_TTL_MS)) return;
  OTA_DBG("OTA: requested mota not found -> request dropped\n");
  endRequest();
  if (_autofetch != AUTOFETCH_OFF) askSourcesAgain();
}

// A HAVE starts a fetch on its first row that matches; the rows behind it are only catalogued. If that one is then
// refused on its manifest, one of the others may still be the right one.
void OtaManager::rescanStep() {
  if (!_rescan || fetchBusy() || store_locked()) return;
  _rescan = false;
  // A newer mota was tried before the parked one that was offered with it, and refused: other newer ones, then the parked
  // one. `direct`: it was not refused but never came, trying it again now would hold the parked one up. A request that
  // was made meanwhile goes first.
  const bool offered = _park_offered && parked() && autoFetching(), direct = offered && _park_next;
  _park_offered = _park_offered && offered; _park_next = false;
  for (uint8_t i = 0; i < _n_cat && !direct; i++) {
    if (offered && _catalog[i].fw_version <= _fver) continue;
    if (parked() && memcmp(_catalog[i].mid, _park_mid, 4) == 0) continue;   // only when someone offers it again
    if (wantRow(_catalog[i])) { startFetch(_catalog[i].mid, _catalog[i].target_id); return; }
  }
  _park_offered = false;
  if (offered) startFetch(_park_mid, _target);
}

void OtaManager::sendQuery(const uint8_t* seeder, const uint8_t* digest, uint32_t filter_target) {
  for (uint8_t i = 0; i < _n_src; i++)                // note the attempt (discovery retry pacing)
    if (memcmp(_sources[i].seeder, seeder, 4) == 0) { _sources[i].query_ms = _now_ms ? _now_ms : 1; if (_sources[i].qtries < 255) _sources[i].qtries++; }
  QueryMsg q; memcpy(q.seeder_id, seeder, 4); memcpy(q.set_digest, digest, 4); q.filter_target = filter_target;
  uint8_t b[16];
  emit(b, encode_query(b, sizeof(b), q), true);     // FLOODED so neighbours overhear it and suppress
}

// User-initiated browse (`ota neighbors`): ask every known source now (no jitter — infrequent + explicit).
void OtaManager::queryAll() { for (uint8_t i = 0; i < _n_src; i++) sendQuery(_sources[i].seeder, _sources[i].digest, 0); }

// A catalog reply: record each mOTA (deduped by mid; distinct-source count for the UI), and if a row
// matches our fetch interest (auto-fetch own-target, or a pending pull/want), begin fetching it.
void OtaManager::handleHave(const uint8_t* m, uint16_t n) {
  HaveMsg hv;
  if (!decode_have(m, n, hv)) return;
  bool have_sid = (_seeder_id[0] | _seeder_id[1] | _seeder_id[2] | _seeder_id[3]) != 0;
  if (have_sid && memcmp(hv.seeder_id, _seeder_id, 4) == 0) return;   // our own catalog
  // PASSIVE: any overheard HAVE marks its source catalogued + cancels a pending query for it (storm
  // suppression) — every node caches the rows below, even one that never queried.
  for (uint8_t i = 0; i < _n_src; i++)
    if (memcmp(_sources[i].seeder, hv.seeder_id, 4) == 0 && memcmp(_sources[i].digest, hv.set_digest, 4) == 0)
      _sources[i].have_catalog = true;
  if (_pq_active && memcmp(_pq_seeder, hv.seeder_id, 4) == 0 && memcmp(_pq_digest, hv.set_digest, 4) == 0)
    _pq_active = false;
  // The parked transfer goes before another image of the same version in an earlier row, which would replace it. A newer
  // one in the list goes before both, the newest first, unless an operator asked for the parked one.
  int back = -1, newer = -1; uint32_t nver = _fver;
  for (uint8_t r = 0; r < hv.n_rows && hv.rows && parked(); r++) {
    const uint8_t* row = hv.rows + (uint32_t)r * OTA_HAVE_ROW_BYTES;
    CatRow c{}; memcpy(c.mid, row, 4);
    c.target_id = rd_u32le(row + 4); c.fw_version = rd_u32le(row + 8); c.codec = row[12]; c.flags = row[13];
    if (!wantRow(c)) continue;
    if (memcmp(c.mid, _park_mid, 4) == 0) back = r;
    else if (c.fw_version > nver && !_park_req.wanted) { newer = r; nver = c.fw_version; }
  }
  if (back >= 0 || newer >= 0) {
    _park_offered = back >= 0 && newer >= 0;                  // refused? then the parked one after all (rescanStep)
    const uint8_t* row = hv.rows + (uint32_t)(newer >= 0 ? newer : back) * OTA_HAVE_ROW_BYTES;
    startFetch(row, rd_u32le(row + 4));
  }
  for (uint8_t r = 0; r < hv.n_rows && hv.rows; r++) {
    const uint8_t* row = hv.rows + (uint32_t)r * OTA_HAVE_ROW_BYTES;
    const uint8_t* mid = row;
    uint32_t target = rd_u32le(row + 4), fwver = rd_u32le(row + 8);
    uint8_t codec = row[12], flags = row[13];
    uint32_t have_count = rd_u16le(row + 14);   // this source's progress
    int slot = -1, lru = 0;                                           // upsert into the catalog (dedup by mid)
    for (int i = 0; i < _n_cat; i++) {
      if (memcmp(_catalog[i].mid, mid, 4) == 0) { slot = i; break; }
      if (_catalog[i].last_ms < _catalog[lru].last_ms) lru = i;
    }
    if (slot < 0) {
      slot = (_n_cat < OTA_MAX_CATALOG) ? _n_cat++ : lru;
      _catalog[slot] = CatRow{};
      memcpy(_catalog[slot].mid, mid, 4);
      memcpy(_catalog[slot].seeders[0], hv.seeder_id, 4);
      _catalog[slot].n_seeders = 1;
    } else {
      CatRow& cc = _catalog[slot];                                   // count DISTINCT sources (no double-count)
      bool known = false;
      for (uint8_t k = 0; k < cc.n_seeders; k++)
        if (memcmp(cc.seeders[k], hv.seeder_id, 4) == 0) { known = true; break; }
      if (!known && cc.n_seeders < OTA_CAT_SEEDERS) memcpy(cc.seeders[cc.n_seeders++], hv.seeder_id, 4);
    }
    CatRow& c = _catalog[slot];
    c.target_id = target; c.fw_version = fwver; c.codec = codec; c.flags = flags; c.last_ms = _now_ms;
    if (have_count > c.have_max) c.have_max = have_count;             // best-known progress among sources
    if (wantRow(c)) startFetch(mid, target);
    // another source lists the parked one while a newer one is asked for: remember it for rescanStep()
    else if (_parked && _fstate == WANT_MANIFEST && memcmp(mid, _park_mid, 4) == 0 && memcmp(_fid, _park_mid, 4) != 0)
      _park_offered = true;
  }
}

bool OtaManager::wantRow(const CatRow& c) const {
  const uint8_t* mid = c.mid;
  const uint32_t target = c.target_id;
  const uint8_t codec = c.codec, flags = c.flags;
  if (!_fetch || fetchBusy() || store_locked()) return false;
  if (_fstate == COMPLETE && memcmp(mid, _fid, 4) == 0) return false;             // already have it
  if (!codecOk(codec)) return false;                                              // can't apply this codec
  if (_have_desired_mid) {                                                        // manual pull / one-shot of a mid
    if (memcmp(mid, _desired_mid, 4) != 0) return false;
    if (_os_active ? !oneshotTargetOk(target) : (_desired_target != 0 && target != _desired_target)) return false;
    if (_os_active && _os_trusted && !(flags & MFLAG_SIGNED)) return false;       // nudge: signed images only
    return true;
  }
  if (_desired_target) return target == _desired_target;                          // cross-target want (role switch)
  if (parked() && memcmp(mid, _park_mid, 4) == 0) return true;                    // its source is back: go on with it
  if (_autofetch == AUTOFETCH_OFF || !_fetch->can_hash_payload()) return false;   // discover only / the operator's folder
  if (_blocked && memcmp(mid, _blocked_mid, 4) == 0) return false;               // rolled back before
  if (fit_refused(mid)) return false;                                             // its manifest didn't fit us
  if (target != _target) return false;                                            // auto-fetch = our own target
  if (_autofetch == AUTOFETCH_SIGNED && !(flags & MFLAG_SIGNED)) return false;    // signed-only policy
  return betterThanStaged(c.fw_version, (flags & MFLAG_SIGNED) != 0);   // (signed by whom: see handleManifest)
}

// Is the mota in the store signed by a key we trust? Asked again after a resume and when `ota key` changed. Not done on
// the spot: the callers can be deep in a command handler, and the signature check needs a lot of stack on nRF52.
void OtaManager::refreshTrust() {
  if (!_retrust) return;
  _retrust = false;
  uint8_t mf[MOTA_MFL];
  _ftrusted = _fetch && _trust && _fetch->can_hash_payload() && _fetch->staged_size() > 8 + MOTA_MFL
              && _fetch->read(8, mf, MOTA_MFL) && (mf[MOTA_OFF_FLAGS] & MFLAG_SIGNED)
              && _trust(_trust_ctx, mf, (uint16_t)MOTA_MFL);
}

// An automatic download that waits for `ota install` is only replaced by a higher version: two motas that both fit
// would otherwise replace each other for good. Trust goes before version, or one image that nobody can vouch for
// could keep every real update away with a high version number. A parked transfer also gives way to the same version.
bool OtaManager::betterThanStaged(uint32_t ver, bool trusted) const {
  if (!_parked && (!_staged_ok || _staged_operator || hosting() || blocked(_staged_mid))) return true;   // (other rules)
  if (_parked && _park_req.wanted && ver < _fver) return false;      // the operator asked for a newer one
  if (trusted != _ftrusted) return trusted;
  return _parked ? ver >= _fver : ver > _fver;
}

// Forget the block currently being reassembled / awaited (back to NO_BLOCK). Safe to call between blocks:
// the next DATA fragment re-derives the slice mask for whatever block it belongs to.
void OtaManager::clearReassembly() {
  _proof_hold = false; _held = false;
  _reasm_block = NO_BLOCK; _reasm_mask = 0; _reasm_need = 0; _awaiting_proof = false; _early_pf_n = 0;
}

// De-sync the first REQ across the swarm: hold it a random fraction of OTA_REQ_SPREAD_MS so N nodes that
// just discovered the same mid don't burst-request block 0 in lockstep (loop() fires it once the hold
// elapses). Assumes the per-node RNG is already seeded; also forgets any peer-REQ note from a prior session.
void OtaManager::armFirstReqHold() {
  _req_hold_at = _now_ms + (rngNext() % OTA_REQ_SPREAD_MS);
  _peer_req_block = NO_BLOCK; _peer_req_at = 0;
  _first_req_pending = true; noteProgress();
}

// Begin (or resume) fetching a chosen mid: try a staged-partial resume first, else request the manifest.
void OtaManager::startFetch(const uint8_t* mid, uint32_t target, bool validate) {
  (void)target; (void)validate;
  if (!_fetch || fetchBusy() || store_locked()) return;
  if (_host_state == HOST_IMPORTING) return;     // the store is being filled by `ota host`
#if defined(OTA_FOLDER_PULL)
  _validate = validate;                          // motatool folder-capture warm-start (seed leaf-diff)
#endif
  _last_gain_ms = _now_ms;
  _probe_refused = false;
  // A validate pull is a FRESH seed capture, not a resume: the store already holds the seed's payload (not a
  // real partial), so never adopt it via resumeStaged — always re-begin and run the manifest→leaves→diff.
#if defined(OTA_FOLDER_PULL)
  if (!validate)
#endif
  if (resumeStaged(mid)) return;                 // resume a partial container left in the store
  memcpy(_fid, mid, 4);
  seedBlockRng();                                // per-node block-pick/jitter sequence (distinct per node)
  _fstate = WANT_MANIFEST;
  _mf_total = 0; _mf_mask = 0; _mf_len = 0; _mf_retries = 0; _loop_last_mfmask = 0;   // fresh manifest reassembly
  GetManifestMsg gm; memcpy(gm.manifest_id, _fid, 4); gm.want_mask = 0xFFFF;   // first ask: send all fragments
  uint8_t b[16];
  emit(b, encode_get_manifest(b, sizeof(b), gm), false);
  noteProgress();                                // retry clock starts now
}

void OtaManager::rememberUnfit(uint8_t why) {
  memcpy(_unfit[_unfit_i], _fid, 4); _unfit_why[_unfit_i] = why;
  _unfit_i = (uint8_t)((_unfit_i + 1) % OTA_MAX_CATALOG); if (_unfit_n < OTA_MAX_CATALOG) _unfit_n++;
  _rescan = true;                                // something else in the catalog may fit
}

void OtaManager::handleManifest(const uint8_t* m, uint16_t n) {
  ManifestMsg mm;
  if (!decode_manifest(m, n, mm) || !_fetch) return;
  if (_fstate != WANT_MANIFEST || memcmp(mm.manifest_id, _fid, 4) != 0) return;
  if (mm.frag_total == 0 || mm.frag_total > OTA_MF_MAXFRAG || mm.frag_idx >= mm.frag_total) return;

  // reassemble the (possibly multi-fragment) manifest into _mf_buf; place fragment frag_idx at its offset
  uint32_t foff = (uint32_t)mm.frag_idx * OTA_MF_FRAG;
  if (foff + mm.len > sizeof(_mf_buf)) return;
  if (mm.frag_total != _mf_total) { _mf_total = mm.frag_total; _mf_mask = 0; _mf_len = 0; }  // (re)start
  memcpy(_mf_buf + foff, mm.bytes, mm.len);
  if (!(_mf_mask & (1u << mm.frag_idx))) noteProgress();
  _mf_mask |= (uint16_t)(1u << mm.frag_idx);
  if (mm.frag_idx == mm.frag_total - 1) _mf_len = foff + mm.len;     // last fragment fixes the length
  uint16_t full = (mm.frag_total >= 16) ? 0xFFFF : (uint16_t)((1u << mm.frag_total) - 1);
  if (_mf_mask != full || _mf_len == 0) return;                     // wait until every fragment is in

  const uint8_t* mf = _mf_buf;                   // fully reassembled manifest-minus-leaves
  uint32_t mfl = _mf_len;
  if (mfl != MOTA_MFL || mf[0] != MOTA_FORMAT_VER) { endManifestPhase(FAILED); return; }   // fixed 233-byte v3 manifest
  // The manifest must be the one we asked for: its merkle root's first 4 bytes ARE the manifest_id. Without
  // this check any node could answer GET_MANIFEST with a different (e.g. unsigned, forged) manifest.
  if (memcmp(mf + MOTA_OFF_ROOT, _fid, 4) != 0) { _mf_mask = 0; _mf_total = 0; _mf_len = 0; return; }
  if (!codecOk(mf[MOTA_OFF_CODEC])) { if (autoFetching()) rememberUnfit(0xFF); else endRequest(); endManifestPhase(IDLE); return; }   // codec we can't apply (lying/stale ADV) — abort
  // A nudged (trusted_only) one-shot: the manifest must be SIGNED by a key in our allowlist before we spend
  // any airtime on its blocks. A forged / untrusted nudge therefore costs one manifest, never a transfer.
  if (_os_active && _os_trusted && memcmp(_fid, _os_mid, 4) == 0) {
    if (!(mf[MOTA_OFF_FLAGS] & MFLAG_SIGNED) || !_gate || !_gate(_gate_ctx, mf, (uint16_t)mfl)) {
      OTA_DBG("OTA: nudged mota not signed by a trusted key -> refused\n");
      endRequest(); endManifestPhase(FAILED); return;
    }
  }
  // A one-shot is for our own firmware or bootloader (one that was not in the catalog is only checked here).
  if (_os_active && memcmp(_fid, _os_mid, 4) == 0 && !oneshotTargetOk(rd_u32le(mf + MOTA_OFF_TARGET))) {
    OTA_DBG("OTA: one-shot mota is for another target -> refused\n");
    endRequest(); endManifestPhase(FAILED); return;
  }
  // Fetched to be installed here (`ota pull <#> flash`, `ota update`, nudge): a delta must be for the firmware we
  // run, or it can never be applied — stop now rather than after the transfer (seen on hardware).
  if (_install_intent && _base_check && !(mf[MOTA_OFF_FLAGS] & MFLAG_FULL) && !_base_check(_base_ctx, mf, (uint16_t)mfl)) {
    OTA_DBG("OTA: delta base is not our running firmware -> refused\n");
    endRequest(); endManifestPhase(FAILED); return;
  }
  // An automatic fetch: the advert's rules again, on the manifest itself. A mota found by overhearing its transfer
  // had no advert.
  if (autoFetching() && _autofetch != AUTOFETCH_OFF && (rd_u32le(mf + MOTA_OFF_TARGET) != _target
      || (_autofetch == AUTOFETCH_SIGNED && !(mf[MOTA_OFF_FLAGS] & MFLAG_SIGNED)))) {
    rememberUnfit(0xFF); endManifestPhase(IDLE); return;
  }
  // An automatic fetch (autofetch saw an advert; no operator chose this mid): refuse an image this node cannot
  // or should not use — a delta for other firmware, the image it already runs, an older version — before any
  // block, and remember it so the neighbour that keeps advertising it does not start the same fetch again.
  if (!_have_desired_mid && !_desired_target && !_os_active && _fit && !fitOk(mf, (uint16_t)mfl)) {
    rememberUnfit(_fit_why);
    OTA_DBG("OTA: auto-fetched mota does not fit this node -> skipped\n");
    endManifestPhase(IDLE); return;
  }
  // An automatic fetch never replaces a COMPLETE container that is hosted for other nodes or that an
  // operator chose (pull / update / nudge, waiting for `ota install`): it stays a refused probe. Only another
  // operator request for a specific mid may reuse the staging area then.
  if (!_have_desired_mid && !_desired_target && !_os_active && _staged_ok && (hosting() || _staged_operator)) {
    OTA_DBG("OTA: auto-fetch would replace a hosted / operator-chosen download -> skipped\n");
    endManifestPhase(IDLE); return;
  }
  refreshTrust();
  const bool trusted = (mf[MOTA_OFF_FLAGS] & MFLAG_SIGNED) && _trust && _trust(_trust_ctx, mf, (uint16_t)mfl);
  const bool park_again = _parked && memcmp(_fid, _park_mid, 4) == 0;      // the parked one itself, from its start
  if (autoFetching() && !park_again && !betterThanStaged(rd_u32le(mf + MOTA_OFF_FWVER), trusted)) {
    rememberUnfit(OTA_UNFIT_STAGED_BETTER); endManifestPhase(IDLE); return;
  }
  uint32_t payload_size = rd_u32le(mf + MOTA_OFF_PAYLOAD_SIZE);
  uint8_t  bsl = mf[MOTA_OFF_BSL];
  uint32_t bs = 1u << bsl;
  // a block must fit our reassembly buffer (and be non-empty) — reject an oversized block_size up front
  if (bs == 0 || bs > OTA_MAX_BLOCK || payload_size == 0) { endManifestPhase(FAILED); return; }
  uint32_t bc = (payload_size + bs - 1) / bs;
  if (bc > 0xFFFFu) { endManifestPhase(FAILED); return; }   // block_idx is uint16 on the wire — can't address more

  uint32_t leaves_off = 8 + mfl;
  uint32_t payload_off = leaves_off + bc * OTA_HASH_LEN;
  uint32_t total = payload_off + payload_size + 5;

  // Hand the store the parsed layout BEFORE begin(), so a partition-backed store (ESP32) can choose
  // placement and refuse an unfittable fetch up front: a FULL payload streams to the inactive slot,
  // a delta's whole container is staged together. (image_size at mf+11, is_full from flags at mf+1.)
  bool is_full = (mf[MOTA_OFF_FLAGS] & MFLAG_FULL) != 0;
  // The metadata extent too (a flash store pins it, leaves are written all transfer long): begin() gives up what is
  // in the store.
  if (!_fetch->set_meta_size(payload_off)
      || !_fetch->plan_layout(is_full, rd_u32le(mf + MOTA_OFF_IMAGE_SIZE), payload_off, payload_size)) {
    if (autoFetching()) rememberUnfit(0xFF); else endRequest();   // it will not fit next time either
    endManifestPhase(FAILED); return;
  }
  unserveFetched();   // the store is about to be overwritten by this new fetch — stop re-seeding the old one
  _staged_ok = false; _parked = false;
  forgetUnfit(OTA_UNFIT_STAGED_BETTER);
  _fver = rd_u32le(mf + MOTA_OFF_FWVER); _ftrusted = trusted;
  if (!_fetch->begin(total)) { if (autoFetching()) rememberUnfit(0xFF); _fstate = FAILED; return; }
  memcpy(_froot, mf + MOTA_OFF_ROOT, OTA_HASH_LEN);   // (only now: a refused probe must not change the root in use)
  _adopt_intact = false;
  uint8_t hdr[8];
  memcpy(hdr, MOTA_MAGIC, 4);
  wr_u32le(hdr + 4, total);
  if (!_fetch->write(0, hdr, 8) ||
      !_fetch->write(8, mf, mfl) ||
      !_fetch->write(total - 5, MOTA_TRAILER, 5)) { _fstate = FAILED; return; }
  _resumed_op = false;
  markOrigin(operator_fetch());     // (also replaces whatever the sender had in that field)

  _fflags = mf[MOTA_OFF_FLAGS];   // manifest flags (FULL/SIGNED) of the fetch in progress (auto-install gate)
  _fpoff = payload_off; _floff = leaves_off; _fpsize = payload_size; _fbc = bc; _fbs = bs;
  _ftotal = total; _have = 0; _shared = 0; _asked_block = NO_BLOCK;
  clearReassembly(); clearXSlots();              // fresh transfer: drop any prior per-block state
  _loop_last_have = 0; _loop_last_mask = 0;
  if (_rng == 0) seedBlockRng();
#if defined(OTA_FOLDER_PULL)
  // Warm-start (folder-capture): if requested and the image is small enough for the fixed leaves bitmap,
  // bulk-fetch the target leaves and diff the seed already staged in the store; else just transfer normally.
  if (_validate && beginLeafDiff()) {
    OTA_DBG("OTA: WANT_LEAVES bc=%u (seed leaf-diff)\n", (unsigned)bc);
    return;
  }
#endif
  _fstate = FETCHING;
  armFirstReqHold();
  OTA_DBG("OTA: FETCHING bc=%u bs=%u total=%u\n", (unsigned)bc, (unsigned)bs, (unsigned)total);
}

#if defined(OTA_FOLDER_PULL)
// --- leaf-diff warm-start (fetcher side; motatool folder-capture only) -----------------------------

void OtaManager::freeLeaves() {
  if (_leaves_buf) { free(_leaves_buf); _leaves_buf = nullptr; }
  _lv_total = 0; _lv_mask = 0; _diffing = false; _diff_idx = 0;
}

// Enter WANT_LEAVES: allocate the target-leaves buffer and request them (bitmap-fragmented). Returns false
// — caller falls back to a normal full fetch — if the image is too big for the fixed uint16 leaves bitmap or
// the heap allocation fails. Called from handleManifest once geometry is known.
bool OtaManager::beginLeafDiff() {
  freeLeaves();
  if (_fbc == 0 || _fbc > OTA_DIFF_MAX_BLOCKS) return false;   // must fit the fixed want_mask (16 fragments)
  _leaves_buf = (uint8_t*)malloc((size_t)_fbc * OTA_HASH_LEN);
  if (!_leaves_buf) return false;
  _lv_total = 0; _lv_mask = 0; _lv_retries = 0; _loop_last_lvmask = 0;
  _fstate = WANT_LEAVES;
  GetLeavesMsg gl; memcpy(gl.manifest_id, _fid, 4); gl.want_mask = 0xFFFF;   // first ask: all fragments
  uint8_t b[16];
  emit(b, encode_get_leaves(b, sizeof(b), gl), false);
  noteProgress();
  return true;
}

// Reassemble the target leaves[] (like the manifest), authenticate them against _froot, then diff the seed.
void OtaManager::handleLeaves(const uint8_t* m, uint16_t n) {
  LeavesMsg lv;
  if (!decode_leaves(m, n, lv) || !_fetch || !_leaves_buf) return;
  if (_fstate != WANT_LEAVES || memcmp(lv.manifest_id, _fid, 4) != 0) return;
  uint32_t leaves_len = _fbc * OTA_HASH_LEN;
  uint8_t ftotal = (uint8_t)((leaves_len + OTA_LEAVES_FRAG - 1) / OTA_LEAVES_FRAG); if (ftotal == 0) ftotal = 1;
  if (lv.frag_total != ftotal || lv.frag_idx >= ftotal) return;
  uint32_t foff = (uint32_t)lv.frag_idx * OTA_LEAVES_FRAG;
  if (foff + lv.len > leaves_len) return;                       // slice out of range
  if (lv.frag_total != _lv_total) { _lv_total = lv.frag_total; _lv_mask = 0; }   // (re)start
  memcpy(_leaves_buf + foff, lv.bytes, lv.len);
  if (!(_lv_mask & (1u << lv.frag_idx))) noteProgress();
  _lv_mask |= (uint16_t)(1u << lv.frag_idx);
  OTA_DBG("OTA: LEAVES rx frag=%u/%u len=%u mask=%04x\n",
          (unsigned)lv.frag_idx, (unsigned)lv.frag_total, (unsigned)lv.len, (unsigned)_lv_mask);
  uint16_t full = (ftotal >= 16) ? 0xFFFF : (uint16_t)((1u << ftotal) - 1);
  if (_lv_mask != full) return;                                 // wait for every fragment
  uint8_t root[OTA_HASH_LEN]; merkle_root(root, _leaves_buf, _fbc);   // authenticate the leaves against the root
  if (memcmp(root, _froot, OTA_HASH_LEN) != 0) {                           // can't trust them -> just fetch normally
    OTA_DBG("OTA: leaves root mismatch -> full fetch\n");
    freeLeaves(); _fstate = FETCHING; armFirstReqHold(); _first_req_pending = false; requestMissing(); return;
  }
  // leaves authenticated -> diff the seed against them a batch at a time in loop() (559 store reads must not
  // block the mesh loop / starve the radio / trip the watchdog). Stay WANT_LEAVES; diffStep() drives it.
  _diffing = true; _diff_idx = 0;
  OTA_DBG("OTA: leaves ok (root match); diffing seed...\n");
}

// Diff up to OTA_DIFF_BATCH seed blocks per call: every block whose seed bytes (already staged in the store
// payload) hash to the authenticated target leaf is marked present; the rest stay missing and are pulled over
// LoRa. When all blocks are diffed, continue as a normal FETCHING of the holes (or finalize if none differ).
void OtaManager::diffStep() {
  uint8_t blk[OTA_MAX_BLOCK];
  for (uint32_t k = 0; k < OTA_DIFF_BATCH && _diff_idx < _fbc; k++, _diff_idx++) {
    uint32_t blen = blockLen(_diff_idx);
    if (!_fetch->read(_fpoff + _diff_idx * _fbs, blk, blen)) continue;      // read fail -> leave missing
    uint8_t leaf[OTA_HASH_LEN]; merkle_leaf(leaf, blk, blen);
    const uint8_t* want = _leaves_buf + (size_t)_diff_idx * OTA_HASH_LEN;
    if (memcmp(leaf, want, OTA_HASH_LEN) == 0 &&                             // seed block == target block
        _fetch->write(_floff + _diff_idx * OTA_HASH_LEN, want, OTA_HASH_LEN))
      _have++;                                                             // mark present (payload already seeded)
  }
  if (_diff_idx < _fbc) return;                                            // more to diff on the next tick
  OTA_DBG("OTA: leaf-diff %u/%u already valid; fetching the rest\n", (unsigned)_have, (unsigned)_fbc);
  freeLeaves();                                                            // clears _diffing + frees the buffer
  if (_have >= _fbc) {                                                      // seed covered the whole image
    finishTransfer();
    return;
  }
  _fstate = FETCHING; armFirstReqHold(); _first_req_pending = false; requestMissing();
}
#endif

bool OtaManager::resumeStaged(const uint8_t* want_mid, bool check_fit) {
  if (!_fetch || _fstate == FETCHING || _fstate == WANT_MANIFEST || store_locked()) return false;
  if (_host_state == HOST_IMPORTING) return false;      // the store is being filled by `ota host`
  // A parked transfer in our own flash is still open in the store. reopen() would only find what the last checkpoint
  // wrote (nothing before the first one), the blocks since then are in RAM.
  // (A folder store has to look at the host's file again.)
  if (parked() && _fetch->can_hash_payload()) {
    if (want_mid && memcmp(want_mid, _park_mid, 4) != 0) return false;
    unpark(); _probe_refused = false; _last_gain_ms = _now_ms;
    _fstate = FETCHING; seedBlockRng(); armFirstReqHold();
    return true;
  }
  if (!_fetch->reopen()) return false;                  // nothing persisted in the store
  uint32_t total = _fetch->staged_size();
  uint8_t hdr[8];
  if (total < 13 || !_fetch->read(0, hdr, 8) || memcmp(hdr, MOTA_MAGIC, 4) != 0) return false;
  // read + parse the stored manifest (everything before leaves[]) to recompute the geometry
  uint8_t mbuf[256];
  uint32_t mread = total - 8; if (mread > sizeof(mbuf)) mread = sizeof(mbuf);
  MotaManifest m;
  if (!_fetch->read(8, mbuf, mread) || !mota_parse_manifest(mbuf, mread, m)) return false;
  if (want_mid && memcmp(m.merkle_root, want_mid, 4) != 0) return false;   // a different fw is staged
  if (!_host_any_codec && !codecOk(m.codec_id)) return false;
  if (check_fit && _fit && mread >= MOTA_MFL && !_fit(_fit_ctx, mbuf, (uint16_t)MOTA_MFL)) return false;
  uint32_t mfl = (uint32_t)(m.approval - m.manifest_start) + 4;            // manifest-minus-leaves length (== MOTA_MFL)
  uint32_t bs = m.block_size();
  if (bs == 0 || bs > OTA_MAX_BLOCK) return false;
  uint32_t bc = m.block_count;
  uint32_t leaves_off = 8 + mfl;
  uint32_t payload_off = leaves_off + bc * OTA_HASH_LEN;
  if ((uint64_t)payload_off + m.payload_size + 5 != total) return false;   // geometry must match the header

  memcpy(_fid, m.merkle_root, 4);
  memcpy(_froot, m.merkle_root, OTA_HASH_LEN);
  _fflags = m.flags;
  _fpoff = payload_off; _floff = leaves_off; _fpsize = m.payload_size; _fbc = bc; _fbs = bs;
  _ftotal = total;
  _last_gain_ms = _now_ms;
  _have = 0; _shared = 0; _asked_block = NO_BLOCK;
  for (uint32_t i = 0; i < bc; i++) if (blockPresent(i)) _have++;   // count blocks whose leaf survived
  // The flash stores keep the 5-byte trailer in RAM until finalize(), so after a reboot it is gone unless the
  // container had been finalized: put it back, or a resumed download would end WITHOUT a trailer in flash
  // (nRF52 apply and the bootloader then refuse it). A complete container that still has its trailer is
  // already final: adopting it must not rewrite flash (e.g. a hosted mota on every boot).
  uint8_t tr[5];
  bool trailer_ok = _fetch->read(total - 5, tr, 5) && memcmp(tr, MOTA_TRAILER, 5) == 0;
  if (!trailer_ok) _fetch->write(total - 5, MOTA_TRAILER, 5);
  _probe_refused = false;
  _resumed_op = _fetch->can_hash_payload() && memcmp(m.approval, APPROVAL_OPERATOR, 4) == 0;
  _adopt_intact = trailer_ok && _have >= bc && !_resumed_op;   // still marked: rebooted just before its finalize()
  if (_parked) unpark();
  _fver = m.fw_version; _ftrusted = false; _retrust = true;
  clearReassembly(); clearXSlots();
  _loop_last_have = 0; _loop_last_mask = 0;
  OTA_DBG("OTA: RESUME have=%u/%u total=%u\n", (unsigned)_have, (unsigned)bc, (unsigned)total);

  if (_have >= bc) {                                  // already complete -> verify root + payload, finalize
    finishTransfer();
    return true;
  }
  _fstate = FETCHING;                                 // resume fetching the holes
  // De-sync the first REQ exactly like a fresh fetch, so a coordinated reboot (whole-site power-cycle)
  // doesn't make every resuming node REQ in lockstep.
  seedBlockRng();
  armFirstReqHold();
  _loop_last_have = _have; _loop_last_mask = _reasm_mask;   // "no progress yet" -> loop will request after the hold
  return true;
}

uint32_t OtaManager::blockLen(uint32_t i) const {
  uint32_t off = i * _fbs;
  return (off + _fbs <= _fpsize) ? _fbs : (_fpsize - off);
}

bool OtaManager::blockPresent(uint32_t i) const {
  uint8_t leaf[OTA_HASH_LEN];
  if (!_fetch->read(_floff + i * OTA_HASH_LEN, leaf, OTA_HASH_LEN)) return false;
  for (uint8_t k = 0; k < OTA_HASH_LEN; k++) if (leaf[k] != 0xFF) return true;   // erased slot = missing
  return false;
}

// ---- reassembly slots / write-unit helpers ----

uint32_t OtaManager::unitOf(uint32_t blk) const    { return _fetch->write_unit(_fpoff + blk * _fbs); }
uint32_t OtaManager::unitEndOf(uint32_t blk) const { return _fetch->write_unit(_fpoff + blk * _fbs + blockLen(blk) - 1); }

int OtaManager::xslotFind(uint32_t blk) const {
  for (uint8_t i = 0; i < OTA_XSLOTS; i++) if (_xs[i].block == blk) return i;
  return -1;
}

// Free slot, else an expired one, else the least-recently-fed one (a stalled overheard block is the cheapest
// thing to lose: we can always request it ourselves later).
int OtaManager::xslotAlloc(uint32_t blk) {
  if (OTA_XSLOTS == 0) return -1;
  int pick = -1;
  for (uint8_t i = 0; i < OTA_XSLOTS; i++) {
    if (_xs[i].block == NO_BLOCK || (uint32_t)(_now_ms - _xs[i].last_ms) > OTA_XSLOT_TTL_MS) { pick = i; break; }
    if (pick < 0 || (int32_t)(_xs[i].last_ms - _xs[pick].last_ms) < 0) pick = i;
  }
  XSlot& x = _xs[pick];
  uint32_t nf = (blockLen(blk) + OTA_FRAG_DATA - 1) / OTA_FRAG_DATA;
  x.block = blk; x.mask = 0; x.need = frag_full_mask(nf); x.last_ms = _now_ms; x.proof_asked = false;
  return pick;
}

// sha2-256:32 over the staged payload == the signed manifest's payload_hash. Defence in depth on top of the
// per-block proofs: a download is only COMPLETE — and only then re-seeded to peers — if the whole payload is
// exactly what the manifest committed to. Streams the payload through a small buffer (no RAM copy).
bool OtaManager::payloadHashOk() {
  uint8_t want[32];
  if (!_fetch->read(8 + MOTA_OFF_PAYLOAD_HASH, want, 32)) return false;
  SHA256 sha;
  uint8_t buf[256];
  for (uint32_t off = 0; off < _fpsize; ) {
    uint32_t n = _fpsize - off; if (n > sizeof(buf)) n = sizeof(buf);
    if (!_fetch->read(_fpoff + off, buf, n)) return false;
    sha.update(buf, n); off += n;
  }
  uint8_t got[32]; sha.finalize(got, 32);
  return memcmp(got, want, 32) == 0;
}

// Every block is in. COMPLETE (finalize + re-seed) only if the leaves reproduce the root AND the payload
// hashes to payload_hash; otherwise FAILED (a forged / corrupt container is never spread further).
// The approval field is not used before the install, and the flash stores keep it in RAM between checkpoints: no extra
// flash write. (Not in a folder store: that is the host's file, written over the serial link.)
void OtaManager::markOrigin(bool op) {
  if (_fetch->can_hash_payload()) _fetch->write(8 + MOTA_OFF_APPROVAL, op ? APPROVAL_OPERATOR : APPROVAL_NOT, 4);
}

void OtaManager::finishTransfer() {
  bool ok = true;
  if (!_adopt_intact) markOrigin(false);
  if (_fbc * OTA_HASH_LEN <= sizeof(_scratch) && _fetch->read(_floff, _scratch, _fbc * OTA_HASH_LEN)) {
    uint8_t root[OTA_HASH_LEN]; merkle_root(root, _scratch, _fbc);
    ok = memcmp(root, _froot, OTA_HASH_LEN) == 0;
  }
  if (ok && _fetch->can_hash_payload()) ok = payloadHashOk();
  _fstate = ok ? COMPLETE : FAILED;
  if (!ok && _os_active && memcmp(_fid, _os_mid, 4) == 0) clear_oneshot();
  clearReassembly(); clearXSlots();
  _staged_ok = (_fstate == COMPLETE);
  if (_staged_ok) { memcpy(_staged_mid, _fid, 4); _staged_operator = operator_fetch(); }
  if (_fstate == COMPLETE) {
    if (!_adopt_intact) _fetch->finalize();          // commit (an adopted, already-final container needs none)
    serveFetched();                                  // re-seed (epidemic spread)
  }
  _adopt_intact = false;
  OTA_DBG("OTA: transfer %s\n", _fstate == COMPLETE ? "COMPLETE" : "FAILED(root/payload hash)");
}

// Verified block -> payload first, then its leaf (the present marker). A write failure means a FOLDER
// destination's seeder link dropped: PAUSE (hold progress on the host, stop requesting, no RAM/flash
// fallback). The block stays uncommitted (leaf 0xFF), so resumeStaged() re-requests exactly it.
bool OtaManager::commitBlock(uint32_t idx, const uint8_t* buf) {
  uint32_t blen = blockLen(idx);
  uint8_t leaf[OTA_HASH_LEN]; merkle_leaf(leaf, buf, blen);
  if (!_fetch->write(_fpoff + idx * _fbs, buf, blen) || !_fetch->write(_floff + idx * OTA_HASH_LEN, leaf, OTA_HASH_LEN)) {
    _fstate = PAUSED; clearReassembly(); clearXSlots(); return false;
  }
  _have++;
  if (idx != _asked_block) _shared++;                               // came with a peer's request, not ours
  noteProgress(); _last_gain_ms = _now_ms;
  int xi = xslotFind(idx); if (xi >= 0) _xs[xi].block = NO_BLOCK;   // never keep a committed block in a slot
  OTA_DBG("OTA: block %u OK  have=%u/%u\n", (unsigned)idx, (unsigned)_have, (unsigned)_fbc);
  return true;
}

void OtaManager::afterCommit(bool request_next) {
  // periodically persist progress (meta/leaf page + open payload) so a reboot can resume (no-op for RAM);
  // cadence is runtime-tunable via `ota config checkpoint <N>` (0 = never)
  if (_checkpoint_blocks && _have % _checkpoint_blocks == 0) { markOrigin(operator_started()); _fetch->checkpoint(); }
  if (_have < _fbc) { if (request_next) submitRequest(); return; }
  finishTransfer();                                           // all blocks present
}

void OtaManager::handleData(const uint8_t* m, uint16_t n) {
  DataMsg dm;
  if (!decode_data(m, n, dm) || !_fetch) return;
  if (_fstate != FETCHING || memcmp(dm.manifest_id, _fid, 4) != 0) return;
  uint32_t idx = dm.block_idx;
  if (idx >= _fbc) return;
  if (blockPresent(idx)) return;                            // already stored + verified
  uint32_t blen = blockLen(idx);
  if (dm.frag_off % OTA_FRAG_DATA != 0) return;             // canonical FRAG_DATA-aligned slices only
  if ((uint32_t)dm.frag_off + dm.data_len > blen) return;   // slice out of the block
  uint32_t kf = dm.frag_off / OTA_FRAG_DATA;
  if (kf >= 16) return;

  bool own_busy = _reasm_block != NO_BLOCK && (_reasm_mask != 0 || _awaiting_proof);
  int xi = (idx == _reasm_block) ? -1 : xslotFind(idx);
  if (idx != _reasm_block && xi < 0) {
    // A block nobody here is assembling yet (overheard from a peer's request).
    if (own_busy) {                                         // our own block is in flight -> overhear slot
      xi = xslotAlloc(idx);
      if (xi < 0) return;                                   // OTA_REASM_SLOTS == 1: no overhearing
    } else {                                                // nothing of ours in flight -> adopt it as ours
      _reasm_block = idx; _reasm_mask = 0; _awaiting_proof = false;
      _reasm_need = frag_full_mask((blen + OTA_FRAG_DATA - 1) / OTA_FRAG_DATA);
    }
  }
  if (xi >= 0) {                                            // ---- overhear slot ----
    XSlot& x = _xs[xi];
    memcpy(x.buf + dm.frag_off, dm.data, dm.data_len);
    x.mask |= (uint16_t)(1u << kf);
    x.last_ms = _now_ms;                                    // (not our progress: our own retry clock is untouched)
    return;                                                 // complete -> wait for the peer's broadcast PROOF
  }
  // ---- our own block ----
  memcpy(_reasm_buf + dm.frag_off, dm.data, dm.data_len);
  if (!(_reasm_mask & (1u << kf))) noteProgress();
  _reasm_mask |= (uint16_t)(1u << kf);
  if (_reasm_mask != _reasm_need || _awaiting_proof) return;  // wait for all slices (or proof already asked)
  _held = false;                                              // a held request has nothing left to ask for
  // block fully reassembled. Its proof may already be here (sent right behind the first burst, a fragment of
  // which was lost and re-requested): verify and commit now.
  if (_early_pf_n && _early_pf_blk == idx) {
    uint8_t np = _early_pf_n; _early_pf_n = 0;
    _awaiting_proof = true;
    commitWithProof(idx, _early_pf, np);
    return;
  }
  // Every node that overheard this block completes it at the same instant (the last fragment), so asking
  // right away made all of them send REQ_PROOF together. Hold a random fraction of a reply airtime; if a
  // peer's REQ_PROOF is heard meanwhile, its broadcast PROOF serves us too.
  // Otherwise ask for it — but a current seeder sends it right behind the data, so first wait a grace of about
  // one packet for that. Off the fastlane add a random spread: every node that overheard this block completes
  // it at the same instant, and a peer's REQ_PROOF heard meanwhile serves us too.
  _awaiting_proof = true;
  uint32_t grace = (_solo && _pkt_ms ? _pkt_ms : _air_ms) + 200; if (grace < 500) grace = 500;
  uint32_t spread = 2 * _air_ms; if (spread < 1000) spread = 1000;
  _proof_hold = true; _proof_hold_at = _now_ms + grace + (_solo ? 0 : rngNext() % spread);
  if (_air_ms == 0) { _proof_hold = false; sendOwnProofReq(); }   // airtime unknown (host tests): ask now
}

// Verify our own block against a proof and commit it (then request the next one).
void OtaManager::commitWithProof(uint32_t idx, const uint8_t* proof, uint8_t n_proof) {
  if (!merkle_verify(_reasm_buf, blockLen(idx), idx, proof, n_proof, _froot, _fbc)) {
    clearReassembly();                                      // bad -> drop, re-fetch the block
    return;
  }
  if (!commitBlock(idx, _reasm_buf)) return;
  clearReassembly();
  afterCommit(true);                                        // next block
}

void OtaManager::poll(uint32_t now) {
  _now_ms = now;
  if (trainAware() && !_tx_paused) runPendingServes();   // the holders' turns are shorter than the loop() tick
  if (trainAware() && !_tx_paused) {
    heardMotaStep();
    if (_fstate == WANT_MANIFEST) manifestRetryStep();   // the gap between two trains is shorter than the tick
  }
  if (_fstate != FETCHING || _tx_paused) return;
  proofHoldStep();
  heldRequestStep();
  if (_solo && _pkt_ms) fetchRetryStep();          // fastlane: recover a loss now, not at the next 3 s tick
}

// ---- fragment-train wait ----
//
// A and C fetch from B; each hears B but not always the other. A's REQ, sent into the gap between two of the
// fragments B is sending to C, collides with B's next one (and B, transmitting, is deaf to it anyway).
// Listen-before-talk cannot see a train, but its length is known: the REQ says which fragments were asked for,
// and each fragment says where in the block it is.

void OtaManager::rememberTrainReq(const uint8_t* mid, uint32_t blk, uint16_t mask) {
  for (uint8_t i = 0; i < 4; i++)
    if (_treq[i].blk == blk && memcmp(_treq[i].mid, mid, 4) == 0) { _treq[i].mask = mask; return; }
  TrainReq& t = _treq[_treq_i]; _treq_i = (uint8_t)((_treq_i + 1) & 3);
  memcpy(t.mid, mid, 4); t.blk = blk; t.mask = mask;
}

// The channel is taken for `pkts` more packets by the train of (mid, blk). The newest estimate wins for the same
// train (it gets shorter with every fragment); a second train heard meanwhile only extends the wait.
void OtaManager::expectTrain(const uint8_t* mid, uint32_t blk, uint32_t pkts) {
  if (!trainAware()) return;
  const uint32_t ms = pkts * trainSlotMs();
  bool same = _train_on && _train_blk == blk && memcmp(_train_mid, mid, 4) == 0;
  if (trainBusy() && !same && ms <= _train_ms - (_now_ms - _train_at)) return;
  memcpy(_train_mid, mid, 4); _train_blk = blk; _train_at = _now_ms; _train_ms = ms; _train_on = true;
}

void OtaManager::noteTrainReq(const uint8_t* m, uint16_t n) {
  ReqMsg rq;
  if (!trainAware() || !decode_req(m, n, rq)) return;
  rememberTrainReq(rq.manifest_id, rq.block_idx, rq.want_mask);
  // our own request coming back from a relay is not a peer
  if (_fstate == FETCHING && rq.block_idx == _asked_block && memcmp(rq.manifest_id, _fid, 4) == 0) return;
  _peer_active = true; _peer_active_at = _now_ms;
  expectTrain(rq.manifest_id, rq.block_idx, 2);     // room for the first fragment; that one tells the rest
  recallRequest();
}

void OtaManager::noteTrainData(const uint8_t* m, uint16_t n) {
  DataMsg dm;
  if (!trainAware() || !decode_data(m, n, dm)) return;
  const uint32_t k = dm.frag_off / OTA_FRAG_DATA;
  if (k >= 16) return;
  // fragments of the whole block: known for our own mota; else a short fragment is the last one, and a full one
  // may be followed by the rest of a 1 KB block
  uint32_t nf;
  if (_fstate == FETCHING && memcmp(dm.manifest_id, _fid, 4) == 0 && dm.block_idx < _fbc)
    nf = (blockLen(dm.block_idx) + OTA_FRAG_DATA - 1) / OTA_FRAG_DATA;
  else
    nf = dm.data_len < OTA_FRAG_DATA ? k + 1 : (OTA_MAX_BLOCK + OTA_FRAG_DATA - 1) / OTA_FRAG_DATA;
  uint16_t mask = frag_full_mask(nf);                // REQ not heard (hidden fetcher): assume the whole block
  for (uint8_t i = 0; i < 4; i++)
    if (_treq[i].blk == dm.block_idx && memcmp(_treq[i].mid, dm.manifest_id, 4) == 0) { mask &= _treq[i].mask; break; }
  uint32_t left = (uint32_t)__builtin_popcount((uint32_t)mask >> (k + 1));
  if (mask == frag_full_mask(nf)) left++;            // the proof goes out behind a whole block
  expectTrain(dm.manifest_id, dm.block_idx, left);
  recallRequest();
}

void OtaManager::noteTrainProof(const uint8_t* m, uint16_t n) {
  ProofMsg pm;
  if (!trainAware() || !decode_proof(m, n, pm)) return;
  if (_train_on && _train_blk == pm.block_idx && memcmp(_train_mid, pm.manifest_id, 4) == 0) {
    _train_at = _now_ms; _train_ms = 0;              // over now
  }
}

// Our next request: at once, unless someone else's train is on the air. While other fetchers are active it also
// waits the random spread, or everyone who heard the train end would start on the same instant.
void OtaManager::submitRequest() {
  bool peers = _peer_active && (uint32_t)(_now_ms - _peer_active_at) < OTA_PEER_ACTIVE_MS;
  if (!trainAware() || (!trainBusy() && !peers)) { _held = false; requestMissing(); return; }
  if (!_held) holdRequest();
}

void OtaManager::holdRequest() {
  // Wider for every stalled retry: with many fetchers a fixed spread keeps colliding.
  uint32_t spread = retrySpread(); if (spread < 500) spread = 500;
  _held = true; _held_since = _now_ms; _held_spread = rngNext() % spread;
}

// Our request may already be in the TX queue when the first packet of someone else's train is heard.
void OtaManager::recallRequest() {
  if (_fstate != FETCHING || !trainBusy() || !_recall_fn || !_recall_fn(_recall_ctx)) return;
  _proof_hold = false;                               // (requestMissing() asks for the proof if that was it)
  holdRequest();
}

void OtaManager::heldRequestStep() {
  if (!_held) return;
  if (trainAware() && (uint32_t)(_now_ms - _held_since) < OTA_TRAIN_MAX_PKTS * trainSlotMs() + _held_spread) {
    if (trainBusy()) return;
    uint32_t from = _held_since;                     // the spread counts from the end of the train
    const uint32_t end = _train_at + _train_ms;
    if (_train_on && (uint32_t)(_now_ms - end) < (uint32_t)(_now_ms - from)) from = end;
    if ((uint32_t)(_now_ms - from) < _held_spread) return;
  }
  _held = false;
  _last_prog_ms = _now_ms;                           // the reply is due from now on (backoff unchanged)
  requestMissing();
}

void OtaManager::proofHoldStep() {
  if (!_proof_hold || (int32_t)(_now_ms - _proof_hold_at) < 0) return;
  if (trainBusy() && (uint32_t)(_now_ms - _proof_hold_at) < OTA_TRAIN_MAX_PKTS * trainSlotMs()) return;
  sendOwnProofReq();
}

void OtaManager::fetchRetryStep() {
  if (_held) return;                                   // a request is already waiting for the channel
  if ((int32_t)(_now_ms - _req_hold_at) < 0) return;   // swarm: initial random hold (de-sync N fetchers)
  if (_first_req_pending) {                              // hold elapsed: fire the first REQ
    _first_req_pending = false; noteProgress(); submitRequest();
    return;
  }
  // retry only after the expected reply time passed with NO progress (no new fragment / block / proof);
  // a proof is one packet, a block up to its fragment count
  uint32_t expect = _awaiting_proof ? 1 : (_fbs + OTA_FRAG_DATA - 1) / OTA_FRAG_DATA;
  if (!retryDue(expect)) return;
  if (!_solo && ++_dry > OTA_PARK_RETRIES) { park(); return; }   // (the fastlane has its own stall check)
  noteRetry();
  // Fetchers that lost the same packet stalled at the same instant and have the same timeout: without a random
  // spread they retry together, collide again, and stay in step for good.
  if (trainAware()) holdRequest(); else submitRequest();
}

// Nobody has answered for about an hour: stop asking, keep what we have. Counted in unanswered requests, not in time,
// so a node that waits for its own airtime does not give up.
void OtaManager::park() {
  markOrigin(operator_started());
  _fetch->checkpoint();
  clearReassembly(); clearXSlots(); _first_req_pending = false;
  memcpy(_park_mid, _fid, 4); _parked = true; _park_offered = _park_next = false; _fstate = PAUSED;
  _park_req = {_have_desired_mid, _os_active, _os_install, _os_trusted, _install_intent, _desired_target};
  clear_oneshot(); _install_intent = false;
  _park_at = _now_ms; _park_wait = OTA_PARK_QUERY_MS;
  askSourcesAgain();                               // a catalog that lists it (now or with a later beacon) resumes it
  _rescan = true;                                  // and an update that was offered meanwhile is not held up any longer
  OTA_DBG("OTA: nobody answers -> parked at %u/%u\n", (unsigned)_have, (unsigned)_fbc);
}

void OtaManager::unpark() {
  _parked = false; _park_offered = false;
  if (_have_desired_mid && memcmp(_desired_mid, _park_mid, 4) == 0) return;   // asked for again just now: that counts
  clear_oneshot();                                 // (a request for another mota does not pass to this one)
  _install_intent = _park_req.intent;
  if (!_park_req.wanted) return;
  memcpy(_desired_mid, _park_mid, 4); _have_desired_mid = true; _desired_target = _park_req.target; _req_at = _now_ms;
  _os_active = _park_req.os; _os_install = _park_req.os_install; _os_trusted = _park_req.os_trusted;
  if (_os_active) memcpy(_os_mid, _park_mid, 4);
}

void OtaManager::parkedStep() {
  if (!parked() || (uint32_t)(_now_ms - _park_at) < _park_wait) return;
  _park_at = _now_ms; if (_park_wait < 24 * OTA_PARK_QUERY_MS) _park_wait *= 2;
  queryAll();
}

void OtaManager::sendOwnProofReq() {
  _proof_hold = false;
  if (!_awaiting_proof || _reasm_block == NO_BLOCK || peerAskedProof(_reasm_block)) return;
  ReqProofMsg rp; memcpy(rp.manifest_id, _fid, 4); rp.block_idx = (uint16_t)_reasm_block;
  uint8_t b[16]; emit(b, encode_req_proof(b, sizeof(b), rp), false);
}

void OtaManager::handleProof(const uint8_t* m, uint16_t n) {
  ProofMsg pm;
  if (!decode_proof(m, n, pm) || !_fetch) return;
  if (_fstate != FETCHING || memcmp(pm.manifest_id, _fid, 4) != 0) return;
  uint32_t idx = pm.block_idx;
  if (_awaiting_proof && idx == _reasm_block) {             // ---- our own block ----
    commitWithProof(idx, pm.proof, pm.n_proof);
    return;
  }
  if (idx == _reasm_block && pm.n_proof <= OTA_EARLY_PROOF_MAX) {   // data still incomplete: keep it for later
    memcpy(_early_pf, pm.proof, (size_t)pm.n_proof * OTA_HASH_LEN);
    _early_pf_blk = idx; _early_pf_n = pm.n_proof;          // (a 1-block tree has an empty proof: nothing kept)
    return;
  }
  int xi = xslotFind(idx);                                  // ---- an overheard block (proof also overheard) ----
  if (xi < 0) return;
  XSlot& x = _xs[xi];
  if (x.mask != x.need) return;                             // data not complete yet
  if (!merkle_verify(x.buf, blockLen(idx), idx, pm.proof, pm.n_proof, _froot, _fbc)) { x.block = NO_BLOCK; return; }
  if (!commitBlock(idx, x.buf)) return;
  afterCommit(false);                                       // our own request is still in flight
}

void OtaManager::requestMissing() {
  if (_fstate != FETCHING) return;
  // An overheard block whose data is complete but whose proof we never heard: ask for the proof ourselves
  // — one small packet buys a whole block. Once per slot; the slot expires if it still doesn't come.
  uint32_t proof_wait = 3 * _air_ms; if (proof_wait < 3000) proof_wait = 3000;
  for (uint8_t i = 0; i < OTA_XSLOTS; i++) {
    XSlot& x = _xs[i];
    if (x.block == NO_BLOCK || x.mask != x.need || x.proof_asked) continue;
    if ((uint32_t)(_now_ms - x.last_ms) < proof_wait) continue;
    x.proof_asked = true; x.last_ms = _now_ms;
    if (peerAskedProof(x.block)) continue;
    ReqProofMsg rp; memcpy(rp.manifest_id, _fid, 4); rp.block_idx = (uint16_t)x.block;
    uint8_t b[16]; emit(b, encode_req_proof(b, sizeof(b), rp), false);
  }
  // Per-block serial flow (split data/proof). If the current block's data is fully reassembled and we
  // are waiting on its proof, (re)send the proof request rather than re-fetching the data — this also
  // recovers from a lost PROOF reply.
  if (_awaiting_proof && _reasm_block != NO_BLOCK) {
    ReqProofMsg rp; memcpy(rp.manifest_id, _fid, 4); rp.block_idx = (uint16_t)_reasm_block;
    uint8_t b[16]; emit(b, encode_req_proof(b, sizeof(b), rp), false);
    OTA_DBG("OTA: REQ_PROOF block=%u (have=%u/%u)\n",
            (unsigned)_reasm_block, (unsigned)_have, (unsigned)_fbc);
    return;
  }
  // Otherwise request the DATA fragments of the next missing block. One block at a time keeps the
  // server's TX queue tiny so OTA never floods the mesh (docs/ota_protocol.md §8); a block's fragments
  // are self-describing (frag_off) so they may be served by ANY peer, BitTorrent-style.
  uint32_t start = pickMissingBlock();
  if (start >= _fbc) return;
  _req_start = start; _req_count = 1;
  // Requesting a block we already hold (partly) in an overhear slot: adopt it as OUR block, so the normal
  // own-block flow (fragment holes, proof request + retries) drives it. Left in the slot it could stall:
  // its DATA keeps landing in the slot, and a lost proof was only ever asked for once.
  int ax = xslotFind(start);
  if (ax >= 0) {
    XSlot& x = _xs[ax];
    memcpy(_reasm_buf, x.buf, blockLen(start));
    _reasm_block = start; _reasm_mask = x.mask; _reasm_need = x.need; _awaiting_proof = false;
    x.block = NO_BLOCK;
    if (_reasm_mask == _reasm_need) {                // data already complete -> just ask for its proof
      _awaiting_proof = true;
      ReqProofMsg rp; memcpy(rp.manifest_id, _fid, 4); rp.block_idx = (uint16_t)start;
      uint8_t b[16]; emit(b, encode_req_proof(b, sizeof(b), rp), false);
      return;
    }
  }
  // Ask only for fragments we still lack: the holes of our in-flight block, or of an overhear slot holding
  // this block, or all fragments of a fresh block. A lost fragment then costs one fragment, not the block.
  uint32_t nf = (blockLen(start) + OTA_FRAG_DATA - 1) / OTA_FRAG_DATA;
  uint16_t need = frag_full_mask(nf);
  int xi = xslotFind(start);
  uint16_t have = (start == _reasm_block) ? _reasm_mask : (xi >= 0 ? _xs[xi].mask : 0);
  (void)xi;   // (adopted above, so xi is normally -1 here)
  uint16_t want = (uint16_t)(need & ~have);
  if (want == 0) want = need;                       // safety: never send an empty request
  ReqMsg rq; memcpy(rq.manifest_id, _fid, 4);
  rq.block_idx = (uint16_t)start; rq.want_mask = want;
  _asked_block = start;
  rememberTrainReq(_fid, start, want);
  uint8_t b[16];
  OTA_DBG("OTA: REQ block=%u want=%04x (have=%u/%u mask=%04x)\n",
          (unsigned)start, (unsigned)want, (unsigned)_have, (unsigned)_fbc, (unsigned)_reasm_mask);
  emit(b, encode_req(b, sizeof(b), rq), false);
}

// Choose which block to request next:
//  - finish our own in-flight partially-reassembled block first (don't waste received fragments);
//  - otherwise fill ONE flash write unit at a time (the lowest unit with missing blocks), picking RANDOMLY
//    within it so N fetchers still de-correlate; blocks straddling into the next unit go last, since writing
//    one advances a flash store's sliding page. With a store that has no units (RAM/folder) this is the old
//    fully-random pick;
//  - skip a block a peer just REQ'd, or one we are already assembling from overheard DATA, unless nothing
//    else is left.
// Returns _fbc if nothing to request.
uint32_t OtaManager::pickMissingBlock() {
  if (_fbc == 0) return _fbc;
  if (_reasm_block < _fbc && !blockPresent(_reasm_block) && _reasm_mask != 0) return _reasm_block;
  bool suppress = (_peer_req_block < _fbc) && ((uint32_t)(_now_ms - _peer_req_at) < OTA_REQ_SUPPRESS_MS);
  // pass 1: focus unit + candidate counts per class (0 = inside the unit, 1 = straddles out, 2 = deprioritised)
  uint32_t focus = 0xFFFFFFFFu, cnt[3] = {0, 0, 0}, any = _fbc;
  for (uint32_t i = 0; i < _fbc; i++) {
    if (blockPresent(i)) continue;
    if (any == _fbc) any = i;
    uint32_t u = unitOf(i);
    if (u < focus) { focus = u; cnt[0] = cnt[1] = cnt[2] = 0; }
    if (u != focus) continue;
    bool depri = (suppress && i == _peer_req_block) || inXSlot(i);
    cnt[depri ? 2 : (unitEndOf(i) != u ? 1 : 0)]++;
  }
  if (any == _fbc) return _fbc;                              // nothing missing
  uint8_t cls = cnt[0] ? 0 : (cnt[1] ? 1 : 2);
  if (cnt[cls] == 0) return any;
  // pass 2: the k-th candidate of the chosen class (k from the per-node RNG)
  uint32_t k = rngNext() % cnt[cls], seen = 0;
  for (uint32_t i = 0; i < _fbc; i++) {
    if (blockPresent(i) || unitOf(i) != focus) continue;
    bool depri = (suppress && i == _peer_req_block) || inXSlot(i);
    uint8_t c = depri ? 2 : (unitEndOf(i) != focus ? 1 : 0);
    if (c != cls) continue;
    if (seen++ == k) return i;
  }
  return any;
}

// Observe a peer's OTA_REQ for the mid we're fetching: its block's DATA is broadcast, so it will fill our
// hole too — note it so pickMissingBlock() spends our next REQ on a DIFFERENT block (swarm de-dup).
void OtaManager::noteOverheardReq(const uint8_t* m, uint16_t n) {
  if (_fstate != FETCHING) return;
  ReqMsg rq;
  if (!decode_req(m, n, rq) || memcmp(rq.manifest_id, _fid, 4) != 0) return;
  _peer_req_block = rq.block_idx;
  _peer_req_at = _now_ms;
  // NACK suppression: a peer just asked for (at least) every fragment we still lack of our own in-flight
  // block — its broadcast answer fills our holes too, so hold our own retry for another reply time.
  if (rq.block_idx == _reasm_block && !_awaiting_proof) {
    uint16_t holes = (uint16_t)(_reasm_need & ~_reasm_mask);
    if (holes && (holes & ~rq.want_mask) == 0) {
      _last_prog_ms = _now_ms;                       // (backoff unchanged)
      _held = false;                                 // ... also a retry that was waiting for the channel
    }
  }
}

void OtaManager::manifestRetryStep() {
  // Retry GET_MANIFEST ONLY when a tick passed with no new fragment — re-bursting every tick would congest
  // the link and burn the retry cap while fragments are still arriving (mirrors FETCHING + WANT_LEAVES).
  // Give up after a cap of stalled retries so an unreachable mid doesn't pin the single fetch slot forever.
  const uint32_t due = retryTimeout(2) + _retry_jitter, waited = _now_ms - _last_prog_ms;   // signed manifest = 2 fragments
  // someone else's fragment train is on the air: after it, not into it
  if (trainBusy() && waited < due + OTA_TRAIN_MAX_PKTS * trainSlotMs()) return;
  if (waited >= due) {
    if (++_mf_retries > OTA_MANIFEST_MAX_RETRY) { endManifestPhase(FAILED); rediscover(); return; }
    noteRetry();
    // every node that heard the same HAVE asked on the same instant: do not retry in step
    if (trainAware()) _retry_jitter = (rngNext() >> 8) % retrySpread();
    GetManifestMsg gm; memcpy(gm.manifest_id, _fid, 4);
    // request only the manifest fragments still missing; 0xFFFF ("send all") until we know frag_total
    gm.want_mask = (_mf_total > 0) ? (uint16_t)(frag_full_mask(_mf_total) & ~_mf_mask) : 0xFFFF;
    if (gm.want_mask == 0) gm.want_mask = 0xFFFF;    // safety: never send an empty request
    uint8_t b[16];
    emit(b, encode_get_manifest(b, sizeof(b), gm), false);
  }
}

void OtaManager::noteHeardMota(const uint8_t* mid) {
  if (!_fetch || _heard || !trainAware() || store_locked()) return;
  if (!autoFetching()) return;                       // a request for another mota waits: that one goes first
  const bool mine = parked() && memcmp(_park_mid, mid, 4) == 0;     // someone sends blocks of our parked transfer
  if (!mine && (_autofetch == AUTOFETCH_OFF || !_fetch->can_hash_payload())) return;
  if (_fstate != IDLE && _fstate != FAILED && !parked()) return;
  if (_heard_any && memcmp(_heard_last, mid, 4) == 0 && (uint32_t)(_now_ms - _heard_last_at) < OTA_HEARD_EVERY_MS) return;
  if (!mine && (blocked(mid) || fit_refused(mid) || serveEntryIndex(mid) >= 0)) return;
  for (int i = 0; i < _n_cat && !mine; i++)          // advertised to us: the usual rules have the details
    if (memcmp(_catalog[i].mid, mid, 4) == 0 && !wantRow(_catalog[i])) return;
  memcpy(_heard_mid, mid, 4); _heard = true;
  _heard_at = _now_ms + 500 + (srngNext() >> 8) % OTA_HEARD_SPREAD_MS;
}

void OtaManager::heardMotaStep() {
  if (!_heard || (int32_t)(_now_ms - _heard_at) < 0) return;
  if (trainBusy() && (uint32_t)(_now_ms - _heard_at) < OTA_TRAIN_MAX_PKTS * trainSlotMs()) return;
  _heard = false;
  if (!autoFetching() || !_fetch) return;
  const bool mine = parked() && memcmp(_park_mid, _heard_mid, 4) == 0;
  if (!mine && (_autofetch == AUTOFETCH_OFF || !_fetch->can_hash_payload())) return;
  if (_fstate != IDLE && _fstate != FAILED && !parked()) return;
  memcpy(_heard_last, _heard_mid, 4); _heard_last_at = _now_ms; _heard_any = true;
  startFetch(_heard_mid, _target);
}

void OtaManager::loop() {
  hostNudgeTick();
  runPendingServes();                        // deferred (non-origin) answers whose delay has elapsed
  requestTtlStep();
  refreshTrust();
  rescanStep();
  parkedStep();
  retryDiscovery();
  if (_welcome && !_tx_paused && (int32_t)(_now_ms - _welcome_at) >= 0) {
    _welcome = false; _welcomed = true; _welcomed_at = _now_ms;
    announce();
  }
  // fire a scheduled catalog query once its jitter has elapsed (unless overhearing already suppressed it)
  if (_pq_active && (int32_t)(_now_ms - _pq_at) >= 0) {
    _pq_active = false;
    sendQuery(_pq_seeder, _pq_digest, 0);    // unfiltered: one broadcast HAVE serves everyone
  }
  // No airtime left for OTA (`ota config airtime`): a request now would be dropped unsent, so hold the stall
  // timer instead of spending retries (and the manifest/leaves give-up cap) on it.
  bool waiting = _fstate == WANT_MANIFEST || _fstate == FETCHING;
#if defined(OTA_FOLDER_PULL)
  waiting = waiting || (_fstate == WANT_LEAVES && !_diffing);
#endif
  if (_tx_paused && waiting) {
    _last_prog_ms = _now_ms;
    return;
  }
  if (_fstate == WANT_MANIFEST) {
    manifestRetryStep();
    if (_fstate != WANT_MANIFEST) return;
    _loop_last_mfmask = _mf_mask;
    return;
  }
#if defined(OTA_FOLDER_PULL)
  if (_fstate == WANT_LEAVES) {
    if (_diffing) { diffStep(); return; }   // leaves in — diff the seed a batch at a time (non-blocking)
    // Re-request ONLY when a whole tick passed with no new fragment — otherwise re-bursting the holes every
    // tick congests the link (and burns the retry cap) while fragments are still streaming in. On a stall,
    // ask for just the missing bitmap (anti-burst); give up (FAILED) after a cap of stalled retries.
    if (retryDue(_lv_total ? _lv_total : 16)) {
      if (++_lv_retries > OTA_LEAVES_MAX_RETRY) { freeLeaves(); _fstate = FAILED; return; }
      noteRetry();
      GetLeavesMsg gl; memcpy(gl.manifest_id, _fid, 4);
      gl.want_mask = (_lv_total > 0) ? (uint16_t)(frag_full_mask(_lv_total) & ~_lv_mask) : 0xFFFF;
      if (gl.want_mask == 0) gl.want_mask = 0xFFFF;    // safety: never send an empty request
      OTA_DBG("OTA: GET_LEAVES retry=%u want=%04x (mask=%04x/%u)\n",
              (unsigned)_lv_retries, (unsigned)gl.want_mask, (unsigned)_lv_mask, (unsigned)_lv_total);
      uint8_t b[16];
      emit(b, encode_get_leaves(b, sizeof(b), gl), false);
    }
    _loop_last_lvmask = _lv_mask;
    return;
  }
#endif
  if (_fstate != FETCHING) return;
  proofHoldStep();
  heldRequestStep();
  fetchRetryStep();
  _loop_last_have = _have;
  _loop_last_mask = _reasm_mask;
}

// ---------------- dispatch ----------------

void OtaManager::on_message(const uint8_t* msg, uint16_t len) {
  switch (ota_msg_type(msg, len)) {                  // who has the channel, before anything below sends
    case OTA_REQ:          noteTrainReq(msg, len); break;
    case OTA_DATA:         noteTrainData(msg, len); break;
    case OTA_PROOF:        noteTrainProof(msg, len); break;
    default: break;
  }
  switch (ota_msg_type(msg, len)) {
    case OTA_ADV:          handleAdv(msg, len); break;
    case OTA_QUERY:        handleQuery(msg, len); break;
    case OTA_HAVE:         handleHave(msg, len); break;
    case OTA_GET_MANIFEST: handleGetManifest(msg, len); break;
    case OTA_MANIFEST:     { ManifestMsg mm; if (decode_manifest(msg, len, mm)) cancelServe(mm.manifest_id, 0, ANS_MANIFEST); }
                           handleManifest(msg, len); break;
#if defined(OTA_FOLDER_PULL)
    case OTA_GET_LEAVES:   handleGetLeaves(msg, len); break;
    case OTA_LEAVES:       { LeavesMsg lm; if (decode_leaves(msg, len, lm)) cancelServe(lm.manifest_id, 0, ANS_LEAVES); }
                           handleLeaves(msg, len); break;
#endif
    case OTA_REQ:          noteOverheardReq(msg, len); handleReq(msg, len); break;
    case OTA_DATA:         handleData(msg, len); noteOverheardData(msg, len);
                           { DataMsg dm; if (decode_data(msg, len, dm)) noteHeardMota(dm.manifest_id); } break;
    case OTA_REQ_PROOF:    handleReqProof(msg, len); break;
    case OTA_PROOF:        handleProof(msg, len); noteOverheardProof(msg, len); break;
    case OTA_NUDGE:        handleNudge(msg, len); break;
    default: break;
  }
}

} // namespace ota
} // namespace mesh

namespace mesh {
namespace ota {

// ---- hosting -------------------------------------------------------------------------------------------

// A fetch ended at its manifest — refused by a gate / the fit check, wrong format, or it never arrived —
// before the store was touched. If the store still holds the completed download we re-seed (or the mota we
// host), that container is current again: without this the node "forgot" a finished download waiting for
// `ota install`, and a hosted mota kept being served under a stale fetch id.
void OtaManager::endManifestPhase(FetchState st) {
  _fstate = st;
  if (_parked) {
    memcpy(_probe_mid, _fid, 4); _probe_refused = true;
    memcpy(_fid, _park_mid, 4); _fstate = PAUSED;
    if (_park_offered && !_rescan && autoFetching()) _park_next = _rescan = true;       // not a remembered refusal: do not try it again now
    return;
  }   // the parked transfer is still in the store
  if (!_staged_ok) return;                       // (also set for a download too large to re-seed)
  memcpy(_probe_mid, _fid, 4); _probe_refused = true;
  memcpy(_fid, _staged_mid, 4);                  // geometry (_fbc, _fpoff, ...) was never changed by the probe
  _fstate = COMPLETE;
}

void OtaManager::endHost(HostEnd why) {
  _host_state = HOST_NONE; _host_end = why; _host_nudge_n = 0; _host_src = nullptr;
}

bool OtaManager::host_import(const uint8_t* mid, const char** err) {
  const char* e = nullptr;
  if (err) *err = nullptr;
  if (!_fetch) e = "no staging store";
  else if (store_locked()) e = "new firmware still on trial (`ota boot ok` confirms it now)";
  else if (fetchBusy())
    e = "busy: a download is running (`ota drop` first)";
  else if (_host_state == HOST_IMPORTING) e = "busy: already importing";
  if (e) { if (err) *err = e; return false; }
  int i = serveEntryIndex(mid);
  if (i < 0 || _serve[i].is_self || _serve[i].is_fetch || !_serve[i].src) {
    if (err) *err = "not in the attached folder (`ota folder` lists it)";
    return false;
  }
  MotaSource* src = _serve[i].src; uint8_t idx = _serve[i].src_idx;
  const MotaDesc d = _serve[i].desc;
  uint8_t mf[MOTA_MFL];
  if (d.leaves_off != 8 + MOTA_MFL || !src->read(idx, 8, mf, MOTA_MFL)) { if (err) *err = "cannot read its manifest"; return false; }
  if (mf[0] != MOTA_FORMAT_VER || memcmp(mf + MOTA_OFF_ROOT, mid, 4) != 0) { if (err) *err = "bad manifest"; return false; }
  // Only firmware signed by a key this node trusts (`ota key add`): the same trust a nudge needs.
  if (!(mf[MOTA_OFF_FLAGS] & MFLAG_SIGNED) || !_trust || !_trust(_trust_ctx, mf, MOTA_MFL)) {
    if (err) *err = "not signed by a trusted key (`ota key add <signer>`)";
    return false;
  }
  uint32_t payload_size = rd_u32le(mf + MOTA_OFF_PAYLOAD_SIZE);
  uint32_t bs = 1u << mf[MOTA_OFF_BSL];
  if (bs == 0 || bs > OTA_MAX_BLOCK || payload_size == 0) { if (err) *err = "bad block size"; return false; }
  uint32_t bc = (payload_size + bs - 1) / bs;
  uint32_t leaves_off = 8 + MOTA_MFL, payload_off = leaves_off + bc * OTA_HASH_LEN;
  uint32_t total = payload_off + payload_size + 5;
  if (bc != d.block_count || payload_off != d.payload_off || total != d.total_size) { if (err) *err = "bad geometry"; return false; }
  if ((uint64_t)bc * OTA_HASH_LEN > OTA_PROOFGEN_SCRATCH) { if (err) *err = "too large to serve (max 512 blocks)"; return false; }
  bool is_full = (mf[MOTA_OFF_FLAGS] & MFLAG_FULL) != 0;
  if (!_fetch->set_meta_size(payload_off)
      || !_fetch->plan_layout(is_full, rd_u32le(mf + MOTA_OFF_IMAGE_SIZE), payload_off, payload_size)) {
    if (err) *err = "does not fit the staging area";
    return false;
  }
  reset_session();                               // ends a previous hosting / re-seed; the store is reused
  if (!_fetch->begin(total)) {
    if (err) *err = "the staging area refused it";
    return false;
  }
  memcpy(_fid, mid, 4); memcpy(_froot, mf + MOTA_OFF_ROOT, OTA_HASH_LEN);
  _adopt_intact = false; _probe_refused = false;
  _fflags = mf[MOTA_OFF_FLAGS];
  _fpoff = payload_off; _floff = leaves_off; _fpsize = payload_size; _fbc = bc; _fbs = bs;
  _ftotal = total; _have = 0;
  memcpy(_host_mid, mid, 4); _host_src = src; _host_idx = idx; _host_off = 0; _host_total = total;
  _host_state = HOST_IMPORTING; _host_end = HOST_END_NONE; _host_nudge_n = 0; _host_req_seen = false;
  return true;
}

void OtaManager::host_step(uint32_t budget) {
  if (_host_state != HOST_IMPORTING) return;
  uint8_t buf[256];
  while (budget && _host_off < _host_total) {
    uint32_t n = _host_total - _host_off;
    if (n > sizeof(buf)) n = sizeof(buf);
    if (n > budget) n = budget;
    if (!_host_src || !_host_src->read(_host_idx, _host_off, buf, n) || !_fetch->write(_host_off, buf, n)) {
      endHost(HOST_END_COPY_FAILED); _fetch->clear(); _fstate = IDLE; _staged_ok = false;
      OTA_DBG("OTA host: copy failed at %u/%u\n", (unsigned)_host_off, (unsigned)_host_total);
      return;
    }
    _host_off += n; budget -= n;
  }
  if (_host_off < _host_total) return;
  // every byte is in: verify exactly like a finished download (root over the leaves + payload_hash), then
  // finalize and serve (finishTransfer -> serveFetched)
  _have = _fbc;
  _host_state = HOST_NONE;                       // not ACTIVE yet: serveFetched must not end it
  finishTransfer();
  if (_fstate == COMPLETE) {
    _host_state = HOST_ACTIVE; _host_src = nullptr;
    refresh_sources();                           // a hosted FULL image is offered even with `serve delta`
    OTA_DBG("OTA host: hosting %02X%02X%02X%02X (%u blocks)\n", _host_mid[0], _host_mid[1], _host_mid[2], _host_mid[3], (unsigned)_fbc);
  } else {
    endHost(HOST_END_VERIFY_FAILED); _fetch->clear(); _fstate = IDLE; _staged_ok = false;
  }
}

bool OtaManager::host_adopt(const uint8_t* mid) {
  if (!mid || !_fetch || _host_state != HOST_NONE) return false;
  _host_any_codec = true;
  bool ok = resumeStaged(mid, false);
  _host_any_codec = false;
  if (!ok) return false;
  if (_fstate != COMPLETE) { reset_session(); return false; }   // partial / failed: not a hosted copy
  uint8_t mf[MOTA_MFL];                                           // trust is re-checked, not just remembered
  if (!_fetch->read(8, mf, MOTA_MFL) || !(mf[MOTA_OFF_FLAGS] & MFLAG_SIGNED) || !_trust || !_trust(_trust_ctx, mf, MOTA_MFL)) {
    reset_session(); return false;
  }
  memcpy(_host_mid, mid, 4); _host_state = HOST_ACTIVE; _host_end = HOST_END_NONE;
  _host_off = _host_total = _ftotal; _host_req_seen = false;
  refresh_sources();
  return true;
}

void OtaManager::host_drop() {
  if (_host_state == HOST_NONE) return;
  bool importing = _host_state == HOST_IMPORTING;
  _host_state = HOST_NONE;                       // reset_session must not report REPLACED
  reset_session();
  if (importing || _fetch) _fetch->clear();
  endHost(HOST_END_DROPPED);
}

bool OtaManager::host_nudge_add(const uint8_t* prefix, bool install) {
  if (!prefix) return false;
  for (uint8_t i = 0; i < _host_nudge_n; i++)
    if (memcmp(_host_nudge[i].prefix, prefix, OTA_NUDGE_PREFIX) == 0) {   // again: start its tries over
      _host_nudge[i].install = install; _host_nudge[i].sent = 0; _host_nudge[i].next_ms = _now_ms; return true;
    }
  if (_host_nudge_n >= OTA_HOST_MAX_NUDGE) return false;
  HostNudge& t = _host_nudge[_host_nudge_n++];
  memcpy(t.prefix, prefix, OTA_NUDGE_PREFIX); t.install = install; t.sent = 0; t.next_ms = _now_ms;
  return true;
}

void OtaManager::hostNudgeTick() {
  if (_host_state != HOST_ACTIVE) return;
  bool busy = host_fetched_recently();
  for (uint8_t i = 0; i < _host_nudge_n; i++) {
    HostNudge& t = _host_nudge[i];
    if (t.sent >= OTA_HOST_NUDGE_TRIES || (int32_t)(_now_ms - t.next_ms) < 0) continue;
    if (t.sent > 0 && busy) continue;            // a transfer is running: don't add floods to it
    send_nudge(t.prefix, _host_mid, t.install);
    t.sent++; t.next_ms = _now_ms + OTA_HOST_NUDGE_INTERVAL_MS;
    return;                                      // one flood per tick
  }
}

} // namespace ota
} // namespace mesh
