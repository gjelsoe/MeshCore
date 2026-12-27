#include "Mesh.h"
//#include <Arduino.h>
#if defined(ENABLE_OTA)
#include "helpers/ota/OtaContext.h"   // OTA mesh-integration is centralized here so every role gets it
#include "helpers/ota/OtaProtocol.h"  // decode_adv -> the `ota neighbors` discovery table
#include "helpers/ota/OtaSelf.h"      // ota_self_firmware -> auto-advertise our own image
#include "helpers/ota/OtaBootGuard.h" // ESP32 app-level rollback of an unconfirmed update
#include "helpers/TransportKeyStore.h" // TransportKey: region transport code for `ota config region`
#ifndef OTA_ANNOUNCE_BOOT_MS
#define OTA_ANNOUNCE_BOOT_MS      8000UL      // first self-advert ~8 s after boot (settled, but quick to discover)
#endif
#ifndef OTA_ANNOUNCE_BURST
#define OTA_ANNOUNCE_BURST        4           // a few closely-spaced boot adverts so co-booting peers catch one
#endif
#ifndef OTA_ANNOUNCE_BURST_MS
#define OTA_ANNOUNCE_BURST_MS     20000UL     // spacing during the boot burst (~1 min total), then ...
#endif
// ... then re-announce at a FIXED cadence so a long-running node stays discoverable (a fresh `ota ls`
// neighbour eventually sees it, not at boot only). The cadence is OtaManager::advert_mins() minutes (default
// 24h, runtime-tunable via `ota config advert` + persisted; 0 = disabled = boot burst only). The beacon is
// tiny + lowest-priority + duty-gated, so even a frequent cadence is cheap.
#ifndef OTA_ANNOUNCE_DISABLED_POLL_MS
#define OTA_ANNOUNCE_DISABLED_POLL_MS  600000UL  // when periodic advert is off, re-check config every 10 min
#endif
#endif

namespace mesh {

#if defined(ENABLE_OTA)
// Adapter so the portable OtaManager can emit packets through the mesh (lowest priority, hop-capped).
void Mesh::otaSendAdapter(void* ctx, const uint8_t* msg, uint16_t len, bool /*flood*/) {
  Mesh* m = (Mesh*)ctx;
  Packet* p = m->createOtaPacket(msg, len);
  if (p) m->sendOtaFlood(p);
}

// Runtime OTA flood reach (`ota config hops`, persisted in NodePrefs): accept packets up to N hops away and
// relay those still under N hops. 0 = direct only. Overridable per-role by subclassing.
uint8_t Mesh::getOtaHopLimit() const { return ota::ota_ctx().manager.max_hops(); }

// Live outbound-queue depth for OTA backpressure (all queued packets: real traffic always goes first, so a
// long queue of any kind means an OTA answer would only arrive late).
// The OTA airtime share (`ota config airtime`) counts as backlog too: with no room for one more full packet
// the manager defers serving, exactly as with a long queue, and the fetcher simply retries later.
uint16_t Mesh::otaBacklogAdapter(void* ctx) {
  Mesh* m = (Mesh*)ctx;
  if (ota::ota_ctx().ota_air_blocked(m->_ms->getMillis(), m->otaPacketMs()))
    return OTA_SERVE_MAX_BACKLOG;
  return (uint16_t)m->_mgr->getOutboundTotal();
}

// Take our own OTA request back out of the TX queue (OtaManager::set_recall_fn). Own = no hop in the path yet.
bool Mesh::otaRecallAdapter(void* ctx) {
  Mesh* m = (Mesh*)ctx;
  bool any = false;
  for (int i = m->_mgr->getOutboundTotal() - 1; i >= 0; i--) {
    Packet* p = m->_mgr->getOutboundByIdx(i);
    if (!p || p->getPayloadType() != PAYLOAD_TYPE_OTA || p->getPathHashCount() != 0) continue;
    uint8_t t = ota::ota_msg_type(p->payload, p->payload_len);
    if (t != ota::OTA_REQ && t != ota::OTA_REQ_PROOF) continue;
    p = m->_mgr->removeOutboundByIdx(i);
    if (!p) continue;
    ota::ota_ctx().air.refund(m->otaAirtimeFor(p));
    m->releasePacket(p);
    any = true;
  }
  return any;
}

// `ota config fastlane`: handshake messages go zero-hop (never relayed, highest priority — they are few and
// the switch waits for them to be on the air).
void Mesh::otaFlSendAdapter(void* ctx, const uint8_t* msg, uint16_t len) {
  Mesh* m = (Mesh*)ctx;
  Packet* p = m->createOtaPacket(msg, len);
  if (p) m->sendZeroHop(p);
}

bool Mesh::otaFlRadioAdapter(void* ctx, const ota::FastLanePreset* p) {
  Mesh* m = (Mesh*)ctx;
  if (!p) return m->otaFastLaneRadio(false, 0, 0, 0, 0);
  return m->otaFastLaneRadio(true, p->freq_khz / 1000.0f, p->bw_hz / 1000.0f, p->sf, p->cr);
}

// `ota config airtime`: charge one OTA transmission (own or relayed) to the OTA share of this node's duty
// budget. Over budget -> false: the packet is not sent (OTA is best-effort; requests are retried).
bool Mesh::otaAirtimeTake(const Packet* pkt) {
  ota::OtaAirtime& a = ota::ota_ctx().air;
  if (ota::ota_ctx().fastlane.on_lane()) {   // own side channel: the OTA share is for the main channel ...
    const uint32_t cost = otaAirtimeFor(pkt);
    // ... the lane has its own (`ota config fastlane airtime`, default no limit)
    if (ota::ota_ctx().lane_limited() && !ota::ota_ctx().lane_air.take(_ms->getMillis(), cost)) return false;
    a.spend(cost);
    return true;
  }
  return a.take(_ms->getMillis(), otaAirtimeFor(pkt));
}

// Airtime for OTA pacing WITHOUT talking to the radio while it receives. RadioLib's getTimeOnAir() sends an
// SPI command (SX126x: GetPacketType), and any SPI access wakes an SX126x out of its RX duty cycle (RXPS):
// the chip drops to standby while the wrapper still believes it is receiving. OTA asked on every loop pass,
// which broke RXPS completely. So the radio is only asked while it is NOT in receive mode (transmitting, or
// idle between a send / a fastlane retune and the next startRecv), and the value is cached in between.
uint32_t Mesh::otaPacketMs() {
  if (!_radio->isInRecvMode()) _ota_pkt_ms = _radio->getEstAirtimeFor(MAX_TRANS_UNIT);
  return _ota_pkt_ms;
}

uint32_t Mesh::otaAirtimeFor(const Packet* pkt) {
  if (!_radio->isInRecvMode()) return _radio->getEstAirtimeFor(pkt->getRawLength());
  return otaPacketMs();   // receiving: the cached full-packet airtime (an upper bound, fine for a budget)
}

static_assert(OTA_SEEN_TTL_MS < OTA_RETRY_MIN_MS, "OTA dedup TTL must be shorter than the minimum fetcher retry");

bool Mesh::otaHasSeen(const Packet* pkt) {
  uint8_t hb[MAX_HASH_SIZE];
  pkt->calculatePacketHash(hb);
  uint32_t h; memcpy(&h, hb, 4);
  if (h == 0) h = 1;                                  // 0 marks an empty slot
  unsigned long now = _ms->getMillis();
  for (int i = 0; i < OTA_SEEN_SLOTS; i++) {
    if (_ota_seen[i].h == h && (now - _ota_seen[i].at) < OTA_SEEN_TTL_MS) return true;
  }
  _ota_seen[_ota_seen_i].h = h; _ota_seen[_ota_seen_i].at = now;   // ring: oldest entry is overwritten
  _ota_seen_i = (uint8_t)((_ota_seen_i + 1) % OTA_SEEN_SLOTS);
  return false;
}
#endif

void Mesh::begin() {
  Dispatcher::begin();
#if defined(ENABLE_OTA)
  uint32_t my_tid = 0;
  #ifdef MOTA_TARGET_ID
    my_tid = (uint32_t)(MOTA_TARGET_ID);   // sha2-256:4(env name), injected by build.sh
  #endif
  const char* my_hw = "";
  #ifdef MOTA_HW_ID
    my_hw = MOTA_HW_ID;                     // human-readable hardware tag (per-variant), for the apply hw gate
  #endif
  ota::bootguard_on_boot();                 // no-op if the early hook already ran; may roll back + restart
  ota::ota_ctx().begin(my_tid, Mesh::otaSendAdapter, this, my_hw);   // also sets the platform apply codec
  ota::ota_ctx().manager.set_blocked_mid(ota::bootguard_rejected_mid());   // never auto-refetch a rolled-back fw
  ota::ota_ctx().manager.set_seeder_id(self_id.pub_key);      // node id (pubkey[0:4]) for advert seeder count
  ota::ota_ctx().manager.set_node_pub(self_id.pub_key);       // OTA_NUDGE addresses us by pubkey prefix
  ota::ota_ctx().manager.set_backlog_fn(Mesh::otaBacklogAdapter, this);   // OTA serve backpressure
  ota::ota_ctx().manager.set_recall_fn(Mesh::otaRecallAdapter, this);
  ota::ota_ctx().air.set_budget(1.0f / (1.0f + getAirtimeBudgetFactor()), getDutyCycleWindowMs());
  ota::ota_ctx().lane_air.set_budget(1.0f / (1.0f + getAirtimeBudgetFactor()), getDutyCycleWindowMs());
  ota::ota_ctx().fastlane.begin(Mesh::otaFlSendAdapter, Mesh::otaFlRadioAdapter, this, self_id.pub_key);
  ota::ota_ctx().fastlane.supported = otaFastLaneSupported();
  if (ota::bootguard_pending()) ota::ota_ctx().manager.set_locked_store(&ota::ota_ctx().fetch_store);
  _next_ota_announce = futureMillis(OTA_ANNOUNCE_BOOT_MS);    // advertise our own fw shortly after boot
#endif
}

void Mesh::loop() {
#if defined(ENABLE_OTA)
  // refresh the cached airtime before the Dispatcher re-arms reception (the radio is idle at boot and right
  // after a fastlane retune; during a transmission otaPacketMs() refreshes it too)
  if (!_radio->isInRecvMode()) otaPacketMs();
#endif
  Dispatcher::loop();
#if defined(ENABLE_OTA)
  // Deferred apply-reboot: a verified `ota applydelta` approves the update but does NOT reboot inline,
  // so its "verified; applying" reply can be delivered first (over LoRa that reply is the operator's
  // only confirmation the apply started). Reboot once that reply has actually been transmitted (the
  // outbound queue drains) after a short grace to let it be queued, with a hard cap for a busy node
  // whose queue never idles.
  {
    ota::OtaContext& oc = ota::ota_ctx();
    // `ota install` (OtaCli) only requests the install; verify + approve here, at the top of the loop, never
    // inside packet reception (its stack is too deep for the SHA-256/Ed25519 verification on nRF52).
    if (oc.install_requested) {
      oc.install_requested = false;
      const bool force = oc.install_force;
      oc.install_force = false;
      if (!oc.apply_pending && oc.manager.fetchState() == ota::OtaManager::COMPLETE && !oc.manager.hosting()) {
        char msg[ota::OTA_APPLY_MSG_MAX];
#if defined(OTA_TRACE) && defined(NRF52_PLATFORM)
        char tb[56]; snprintf(tb, sizeof tb, "install: stack free min=%u words (before)",
                              (unsigned)uxTaskGetStackHighWaterMark(nullptr));
        OTA_MARK(tb);
#endif
        oc.apply_fetched(msg, true, force);   // sets apply_pending on success, else last_refusal (shown by `ota status`)
#if defined(OTA_TRACE) && defined(NRF52_PLATFORM)
        snprintf(tb, sizeof tb, "install: stack free min=%u words (after)",
                 (unsigned)uxTaskGetStackHighWaterMark(nullptr));
        OTA_MARK(tb);
        OTA_MARK(msg);
#endif
      }
    }
    if (oc.apply_pending) {
      oc.manager.set_locked_store(&oc.fetch_store);   // no new download may overwrite it before the reboot
      if (oc.apply_at == 0) {
        oc.apply_at = futureMillis(1500);
        oc.apply_hard = futureMillis(15000);
      } else if (millisHasNowPassed(oc.apply_at) &&
                 (_mgr->getOutboundTotal() == 0 || millisHasNowPassed(oc.apply_hard))) {
        ota::bootguard_arm(oc.manager.fetchManifestId());   // trial the new slot; roll back if unconfirmed
        ota::ota_reboot_to_apply();          // does not return
      }
    }
  }
  if (millisHasNowPassed(_next_ota_tick)) {
    // one-shot on first tick: resume an interrupted fetch left staged in flash before a reboot. Only adopt
    // a PARTIAL container (continue fetching the holes); a COMPLETE one is left for manual/auto-install,
    // not re-adopted at boot. requestMissing() (inside resumeStaged) drives the rest via REQ/DATA.
    // Not while new firmware is on trial (ESP32): the store is the slot with the firmware we would go back to.
    if (!_ota_resumed && !ota::bootguard_pending()) {
      ota::ota_ctx().manager.set_locked_store(nullptr);
      _ota_resumed = true;
      ota::OtaContext& oc = ota::ota_ctx();
      // nRF52: an update the bootloader refused last time (still staged, approval consumed, we still run its
      // base) is blocked from automatic installs, so it is not fetched + installed again in a reboot loop
      uint8_t failed_mid[4];
      if (ota::ota_failed_install(oc, failed_mid)) oc.manager.set_blocked_mid(failed_mid);
      // a mota hosted for other nodes (`ota host`) is served again (re-verified; any codec/target)
      if (oc.host_set() && oc.manager.fetchState() == ota::OtaManager::IDLE) oc.manager.host_adopt(oc.host_mid);
      if (oc.manager.fetchState() == ota::OtaManager::IDLE && oc.manager.resumeStaged(nullptr, true)
          && oc.manager.fetchState() == ota::OtaManager::COMPLETE) {
        oc.manager.reset_session();        // don't auto-adopt a complete staged container on boot
      }
    }
    // Retry pacing follows the real radio: airtime of a full packet, stretched by the duty-cycle budget
    // (a packet waits budget_factor x its airtime before the next TX), so slow presets retry slower.
    ota::ota_ctx().air.set_budget(1.0f / (1.0f + getAirtimeBudgetFactor()), getDutyCycleWindowMs());
    ota::ota_ctx().lane_air.set_budget(1.0f / (1.0f + getAirtimeBudgetFactor()), getDutyCycleWindowMs());
    ota::ota_ctx().manager.set_tx_paused(ota::ota_ctx().fastlane.holding_fetch()
        || ota::ota_ctx().ota_air_blocked(_ms->getMillis(), otaPacketMs()));
    ota::ota_ctx().manager.set_airtime_ms(
        (uint32_t)(otaPacketMs() * (1.0f + getAirtimeBudgetFactor())));
    ota::ota_ctx().manager.set_clock(_ms->getMillis());   // for discovery jitter/ages + the pending-query timer
    ota::ota_ctx().manager.loop();         // re-request still-missing OTA blocks + fire scheduled queries
    // boot guard: confirm a trial image after enough uptime + proof the radio works, else roll back
    ota::bootguard_loop(_ms->getMillis(), getNumRecvFlood() + getNumRecvDirect());
    // a folder host that went away without `ota folder off` (tab closed, cable pulled): stop offering it
    if (ota::ota_ctx().folder_link_lost()) ota::ota_ctx().manager.announce();
    // once the running image is confirmed: keep serving the delta that produced it (still in the running
    // slot on ESP32), so neighbours on the old firmware fetch the small delta from us; beacon it right away
    if (!_ota_tail_tried && !ota::bootguard_pending()) {
      _ota_tail_tried = true;
      if (ota::ota_open_tail(ota::ota_ctx())) {        // beacon it like at boot: a single one may get lost, and
        _ota_announce_count = 0;                       // the next would be a day away
        _next_ota_announce = futureMillis(0);
      }
    }
    _next_ota_tick = futureMillis(3000);
  }
  // fastlane handshake: every pass, not on the 3 s tick (GO repeats, switch and pings are timed in seconds)
  ota::ota_ctx().fastlane.loop(_ms->getMillis(), ota::ota_ctx().manager, _mgr->getOutboundTotal() == 0);
  if (ota::ota_ctx().fastlane.holding_fetch()) ota::ota_ctx().manager.set_tx_paused(true);   // (tick resets it)
  ota::ota_ctx().manager.set_retry_cap(ota::ota_ctx().fastlane.on_lane() ? FL_RETRY_CAP_MS : 0);
  ota::ota_ctx().manager.set_solo(ota::ota_ctx().fastlane.on_lane());
  ota::ota_ctx().manager.set_packet_ms(otaPacketMs());   // current preset (lane or main), cached: no SPI while RX
  ota::ota_ctx().manager.poll(_ms->getMillis());   // a held REQ_PROOF goes out on time, not at the next tick
  if (millisHasNowPassed(_next_ota_announce)) {   // auto-advertise so peers discover us (tiny beacon)
    ota::OtaContext& oc = ota::ota_ctx();
    bool in_burst = _ota_announce_count < OTA_ANNOUNCE_BURST;
    uint32_t mins = oc.manager.advert_mins();     // periodic cadence in minutes; 0 = disabled (boot burst only)
    if (in_burst || mins != 0) {
      // To be discoverable as a source of our OWN firmware, set up flash-backed self-serve once; then the
      // beacon (announce) advertises our served set and peers can QUERY + fetch it.
      if (!oc.serving) oc.serving = ota::ota_serve_self(oc, 0);
      oc.manager.announce();
      if (_ota_announce_count < 250) _ota_announce_count++;
    }
    // Re-arm: tight spacing during the boot burst; afterwards the fixed cadence (default 24h). When periodic
    // advert is disabled (0), re-check on a slow timer so a later `ota config advert <mins>` takes effect live.
    uint32_t gap = in_burst       ? OTA_ANNOUNCE_BURST_MS
                 : (mins != 0)    ? mins * 60000UL
                                  : OTA_ANNOUNCE_DISABLED_POLL_MS;
    _next_ota_announce = futureMillis(gap);
  }
  ota::ota_ctx().manager.host_step();       // `ota host`: copy the next few hundred bytes from the folder
  {   // auto-install (once per COMPLETE fetch): only signed images, and apply_fetched enforces trust
    ota::OtaContext& oc = ota::ota_ctx();
    if (oc.fastlane.busy()) {
      // not while on (or leaving) the fastlane: the install blocks the loop (ESP32 writes the whole slot), so
      // FL_DONE would only go out after it — seen on hardware: the seeder had already given up (30 s idle).
      // Back on the main channel, the next pass installs.
    } else if (oc.manager.fetchState() != ota::OtaManager::COMPLETE || oc.manager.hosting()) {   // hosted: for others
      _ota_autoinstall_tried = false;
      if (oc.manager.fetchState() != ota::OtaManager::FAILED && !oc.manager.parked()) oc.last_refusal[0] = 0;   // keep a FAILED reason
    } else if (!_ota_autoinstall_tried && !oc.apply_pending && oc.manager.oneshot_install()
               && memcmp(oc.manager.fetchManifestId(), oc.manager.oneshot_mid(), 4) == 0
               && !ota::bootguard_pending()
               && !ota::bootguard_rejected(oc.manager.fetchManifestId())
               // a nudged update must be signed (apply_fetched then refuses an untrusted signer); an admin
               // `ota update` installs like a manual `ota install`
               && (!oc.manager.oneshot_trusted_only() || oc.manager.fetched_is_signed())
               // the node's owner decides, not the sender: with `autoinstall off` a nudge only fetches, and the
               // install waits for `ota install` (local or remote admin). `ota update` is local consent: installs.
               && (!oc.manager.oneshot_trusted_only() || oc.autoinstall == ota::OtaContext::AUTOINSTALL_TRUSTED)
               // a nudge does not retry an update that already failed here (`ota update` / `ota install` still can)
               && (!oc.manager.oneshot_trusted_only() || !oc.manager.blocked(oc.manager.fetchManifestId()))) {
      _ota_autoinstall_tried = true;
      const bool by_operator = !oc.manager.oneshot_trusted_only();   // `ota update` (admin), not a nudge
      oc.manager.clear_oneshot();
      char msg[ota::OTA_APPLY_MSG_MAX];
      // only the operator's own request may install a bootloader image (codec 5)
      oc.apply_fetched(msg, by_operator);   // hw / base / signature / allowlist gates; arms + sets apply_pending
    } else if (!_ota_autoinstall_tried && !oc.apply_pending
               && oc.autoinstall == ota::OtaContext::AUTOINSTALL_TRUSTED
               // a targeted fetch-only request (`ota update <mid> fetch`, nudge `fetch`) is not installed here
               && !(oc.manager.oneshot_active() && !oc.manager.oneshot_install()
                    && memcmp(oc.manager.fetchManifestId(), oc.manager.oneshot_mid(), 4) == 0)
               && oc.manager.fetched_is_signed()
               && !ota::bootguard_pending()                                      // finish the current trial first
               && !ota::bootguard_rejected(oc.manager.fetchManifestId())         // never auto-reinstall a rollback
               && !oc.manager.blocked(oc.manager.fetchManifestId())) {            // ... nor a refused nRF52 apply
      _ota_autoinstall_tried = true;
      char msg[ota::OTA_APPLY_MSG_MAX];
      oc.apply_fetched(msg);   // arms + sets apply_pending only if signed & allowlisted; refused otherwise
    }
  }
#endif
}

bool Mesh::allowPacketForward(const mesh::Packet* packet) { 
  return false;  // by default, Transport NOT enabled
}
uint32_t Mesh::getRetransmitDelay(const mesh::Packet* packet) { 
  uint32_t t = (_radio->getEstAirtimeFor(packet->getRawLength()) * 52 / 50) / 2;

  return _rng->nextInt(0, 5)*t;
}
uint32_t Mesh::getDirectRetransmitDelay(const Packet* packet) {
  return 0;  // by default, no delay
}
uint8_t Mesh::getExtraAckTransmitCount() const {
  return 0;
}

uint32_t Mesh::getCADFailRetryDelay() const {
  return _rng->nextInt(1, 4)*120;
}

int Mesh::searchPeersByHash(const uint8_t* hash) {
  return 0;  // not found
}

int Mesh::searchChannelsByHash(const uint8_t* hash, GroupChannel channels[], int max_matches) {
  return 0;  // not found
}

DispatcherAction Mesh::onRecvPacket(Packet* pkt) {
  if (pkt->isRouteDirect() && pkt->getPayloadType() == PAYLOAD_TYPE_TRACE) {
    if (pkt->path_len < MAX_PATH_SIZE) {
      uint8_t i = 0;
      uint32_t trace_tag;
      memcpy(&trace_tag, &pkt->payload[i], 4); i += 4;
      uint32_t auth_code;
      memcpy(&auth_code, &pkt->payload[i], 4); i += 4;
      uint8_t flags = pkt->payload[i++];
      uint8_t path_sz = flags & 0x03;  // NEW v1.11+: lower 2 bits is path hash size

      uint8_t len = pkt->payload_len - i;
      // path_len*entry_size can exceed 255 (path_len up to 63, entry_size up to 8);
      // a uint8_t offset would wrap and steer the isHashMatch() read to the wrong place.
      uint16_t offset = (uint16_t)pkt->path_len << path_sz;
      if (offset >= len) {   // TRACE has reached end of given path
        onTraceRecv(pkt, trace_tag, auth_code, flags, pkt->path, &pkt->payload[i], len);
      } else if (self_id.isHashMatch(&pkt->payload[i + offset], 1 << path_sz) && allowPacketForward(pkt) && !_tables->wasSeen(pkt)) {
        _tables->markSeen(pkt);
        // append SNR (Not hash!)
        pkt->path[pkt->path_len++] = (int8_t) (pkt->getSNR()*4);

        uint32_t d = getDirectRetransmitDelay(pkt);
        return ACTION_RETRANSMIT_DELAYED(5, d);  // schedule with priority 5 (for now), maybe make configurable?
      }
    }
    return ACTION_RELEASE;
  }

  if (pkt->isRouteDirect() && pkt->getPayloadType() == PAYLOAD_TYPE_CONTROL && (pkt->payload[0] & 0x80) != 0) {
    if (pkt->getPathHashCount() == 0) {
      onControlDataRecv(pkt);
    }
    // just zero-hop control packets allowed (for this subset of payloads)
    return ACTION_RELEASE;
  }

  if (pkt->isRouteDirect() && pkt->getPathHashCount() > 0) {
    // check for 'early received' ACK
    if (pkt->getPayloadType() == PAYLOAD_TYPE_ACK) {
      int i = 0;
      uint32_t ack_crc;
      memcpy(&ack_crc, &pkt->payload[i], 4); i += 4;
      if (i <= pkt->payload_len) {
        onAckRecv(pkt, ack_crc);
      }
    }

    if (self_id.isHashMatch(pkt->path, pkt->getPathHashSize()) && allowPacketForward(pkt)) {
      uint32_t d = getDirectRetransmitDelay(pkt);
      if (pkt->getPayloadType() == PAYLOAD_TYPE_MULTIPART) {
        return forwardMultipartDirect(pkt, d);
      } else if (pkt->getPayloadType() == PAYLOAD_TYPE_ACK) {
        if (!_tables->wasSeen(pkt)) {  // don't retransmit!
          _tables->markSeen(pkt);
          removeSelfFromPath(pkt);
          routeDirectRecvAcks(pkt, d);
        }
        return ACTION_RELEASE;
      }

      if (!_tables->wasSeen(pkt)) {
        _tables->markSeen(pkt);
        removeSelfFromPath(pkt);

        return ACTION_RETRANSMIT_DELAYED(0, d);  // Routed traffic is HIGHEST priority 
      }
    }
    return ACTION_RELEASE;   // this node is NOT the next hop (OR this packet has already been forwarded), so discard.
  }

  if (pkt->isRouteFlood() && filterRecvFloodPacket(pkt)) return ACTION_RELEASE;

  DispatcherAction action = ACTION_RELEASE;

  switch (pkt->getPayloadType()) {
    case PAYLOAD_TYPE_ACK: {
      int i = 0;
      uint32_t ack_crc;
      memcpy(&ack_crc, &pkt->payload[i], 4); i += 4;
      if (i > pkt->payload_len) {
        MESH_DEBUG_PRINTLN("%s Mesh::onRecvPacket(): incomplete ACK packet", getLogDateTime());
      } else if (!_tables->wasSeen(pkt)) {
        _tables->markSeen(pkt);
        onAckRecv(pkt, ack_crc);
        action = routeRecvPacket(pkt);
      }
      break;
    }
    case PAYLOAD_TYPE_PATH:
    case PAYLOAD_TYPE_REQ:
    case PAYLOAD_TYPE_RESPONSE:
    case PAYLOAD_TYPE_TXT_MSG: {
      int i = 0;
      uint8_t dest_hash = pkt->payload[i++];
      uint8_t src_hash = pkt->payload[i++];

      uint8_t* macAndData = &pkt->payload[i];   // MAC + encrypted data 
      if (i + CIPHER_MAC_SIZE >= pkt->payload_len) {
        MESH_DEBUG_PRINTLN("%s Mesh::onRecvPacket(): incomplete data packet", getLogDateTime());
      } else if (!_tables->wasSeen(pkt)) {
        _tables->markSeen(pkt);
        // NOTE: this is a 'first packet wins' impl. When receiving from multiple paths, the first to arrive wins.
        //       For flood mode, the path may not be the 'best' in terms of hops.
        // FUTURE: could send back multiple paths, using createPathReturn(), and let sender choose which to use(?)

        if (self_id.isHashMatch(&dest_hash)) {
          // scan contacts DB, for all matching hashes of 'src_hash' (max 4 matches supported ATM)
          int num = searchPeersByHash(&src_hash);
          // for each matching contact, try to decrypt data
          bool found = false;
          for (int j = 0; j < num; j++) {
            uint8_t secret[PUB_KEY_SIZE];
            getPeerSharedSecret(secret, j);

            // decrypt, checking MAC is valid
            uint8_t data[MAX_PACKET_PAYLOAD];
            int len = Utils::MACThenDecrypt(secret, data, macAndData, pkt->payload_len - i);
            if (len > 0) {  // success!
              if (pkt->getPayloadType() == PAYLOAD_TYPE_PATH) {
                int k = 0;
                uint8_t path_len = data[k++];
                if (!Packet::isValidPathLen(path_len)) {
                  MESH_DEBUG_PRINTLN("%s PAYLOAD_TYPE_PATH, bad path_len: %u", getLogDateTime(), (uint32_t)path_len);
                  break;   // reject bad encoding
                }
                uint8_t hash_size = (path_len >> 6) + 1;
                uint8_t hash_count = path_len & 63;
                uint8_t* path = &data[k]; k += hash_size*hash_count;
                uint8_t extra_type = data[k++] & 0x0F;   // upper 4 bits reserved for future use
                uint8_t* extra = &data[k];
                uint8_t extra_len = len - k;   // remainder of packet (may be padded with zeroes!)
                if (onPeerPathRecv(pkt, j, secret, path, path_len, extra_type, extra, extra_len)) {
                  if (pkt->isRouteFlood()) {
                    // send a reciprocal return path to sender, but send DIRECTLY!
                    mesh::Packet* rpath = createPathReturn(&src_hash, secret, pkt->path, pkt->path_len, 0, NULL, 0);
                    if (rpath) sendDirect(rpath, path, path_len, 500);
                  }
                }
              } else {
                onPeerDataRecv(pkt, pkt->getPayloadType(), j, secret, data, len);
              }
              found = true;
              break;
            }
          }
          if (found) {
            pkt->markDoNotRetransmit();  // packet was for this node, so don't retransmit
          } else {
            MESH_DEBUG_PRINTLN("%s recv matches no peers, src_hash=%02X", getLogDateTime(), (uint32_t)src_hash);
          }
        }
        action = routeRecvPacket(pkt);
      }
      break;
    }
    case PAYLOAD_TYPE_ANON_REQ: {
      int i = 0;
      uint8_t dest_hash = pkt->payload[i++];
      uint8_t* sender_pub_key = &pkt->payload[i]; i += PUB_KEY_SIZE;

      uint8_t* macAndData = &pkt->payload[i];   // MAC + encrypted data 
      if (i + 2 >= pkt->payload_len) {
        MESH_DEBUG_PRINTLN("%s Mesh::onRecvPacket(): incomplete data packet", getLogDateTime());
      } else if (!_tables->wasSeen(pkt)) {
        _tables->markSeen(pkt);
        if (self_id.isHashMatch(&dest_hash)) {
          Identity sender(sender_pub_key);

          uint8_t secret[PUB_KEY_SIZE];
          self_id.calcSharedSecret(secret, sender);

          // decrypt, checking MAC is valid
          uint8_t data[MAX_PACKET_PAYLOAD];
          int len = Utils::MACThenDecrypt(secret, data, macAndData, pkt->payload_len - i);
          if (len > 0) {  // success!
            onAnonDataRecv(pkt, secret, sender, data, len);
            pkt->markDoNotRetransmit();
          }
        }
        action = routeRecvPacket(pkt);
      }
      break;
    }
    case PAYLOAD_TYPE_GRP_DATA: 
    case PAYLOAD_TYPE_GRP_TXT: {
      int i = 0;
      uint8_t channel_hash = pkt->payload[i++];

      uint8_t* macAndData = &pkt->payload[i];   // MAC + encrypted data 
      if (i + 2 >= pkt->payload_len) {
        MESH_DEBUG_PRINTLN("%s Mesh::onRecvPacket(): incomplete data packet", getLogDateTime());
      } else if (!_tables->wasSeen(pkt)) {
        _tables->markSeen(pkt);
        // scan channels DB, for all matching hashes of 'channel_hash' (max 4 matches supported ATM)
        GroupChannel channels[4];
        int num = searchChannelsByHash(&channel_hash, channels, 4);
        // for each matching channel, try to decrypt data
        for (int j = 0; j < num; j++) {
          // decrypt, checking MAC is valid
          uint8_t data[MAX_PACKET_PAYLOAD];
          int len = Utils::MACThenDecrypt(channels[j].secret, data, macAndData, pkt->payload_len - i);
          if (len > 0) {  // success!
            onGroupDataRecv(pkt, pkt->getPayloadType(), channels[j], data, len);
            break;
          }
        }
        action = routeRecvPacket(pkt);
      }
      break;
    }
    case PAYLOAD_TYPE_ADVERT: {
      int i = 0;
      Identity id;
      memcpy(id.pub_key, &pkt->payload[i], PUB_KEY_SIZE); i += PUB_KEY_SIZE;

      uint32_t timestamp;
      memcpy(&timestamp, &pkt->payload[i], 4); i += 4;
      const uint8_t* signature = &pkt->payload[i]; i += SIGNATURE_SIZE;

      if (i > pkt->payload_len) {
        MESH_DEBUG_PRINTLN("%s Mesh::onRecvPacket(): incomplete advertisement packet", getLogDateTime());
      } else if (self_id.matches(id.pub_key)) {
        MESH_DEBUG_PRINTLN("%s Mesh::onRecvPacket(): receiving SELF advert packet", getLogDateTime());
      } else if (!_tables->wasSeen(pkt)) {
        _tables->markSeen(pkt);
        uint8_t* app_data = &pkt->payload[i];
        int app_data_len = pkt->payload_len - i;
        if (app_data_len > MAX_ADVERT_DATA_SIZE) { app_data_len = MAX_ADVERT_DATA_SIZE; }

        // check that signature is valid
        bool is_ok;
        {
          uint8_t message[PUB_KEY_SIZE + 4 + MAX_ADVERT_DATA_SIZE];
          int msg_len = 0;
          memcpy(&message[msg_len], id.pub_key, PUB_KEY_SIZE); msg_len += PUB_KEY_SIZE;
          memcpy(&message[msg_len], &timestamp, 4); msg_len += 4;
          memcpy(&message[msg_len], app_data, app_data_len); msg_len += app_data_len;

          is_ok = id.verify(signature, message, msg_len);
        }
        if (is_ok) {
          MESH_DEBUG_PRINTLN("%s Mesh::onRecvPacket(): valid advertisement received!", getLogDateTime());
          onAdvertRecv(pkt, id, timestamp, app_data, app_data_len);
          action = routeRecvPacket(pkt);
        } else {
          MESH_DEBUG_PRINTLN("%s Mesh::onRecvPacket(): received advertisement with forged signature! (app_data_len=%d)", getLogDateTime(), app_data_len);
        }
      }
      break;
    }
    case PAYLOAD_TYPE_RAW_CUSTOM: {
      if (pkt->isRouteDirect() && !_tables->wasSeen(pkt)) {
        _tables->markSeen(pkt);
        onRawDataRecv(pkt);
        //action = routeRecvPacket(pkt);    don't flood route these (yet)
      }
      break;
    }
    case PAYLOAD_TYPE_MULTIPART:
      if (pkt->payload_len > 2) {
        uint8_t remaining = pkt->payload[0] >> 4;  // num of packets in this multipart sequence still to be sent
        uint8_t type = pkt->payload[0] & 0x0F;

        if (type == PAYLOAD_TYPE_ACK && pkt->payload_len >= 5) {    // a multipart ACK
          Packet tmp;
          tmp.header = pkt->header;
          tmp.path_len = Packet::copyPath(tmp.path, pkt->path, pkt->path_len);
          tmp.payload_len = pkt->payload_len - 1;
          memcpy(tmp.payload, &pkt->payload[1], tmp.payload_len);

          if (!_tables->wasSeen(&tmp)) {
            _tables->markSeen(&tmp);
            uint32_t ack_crc;
            memcpy(&ack_crc, tmp.payload, 4);

            onAckRecv(&tmp, ack_crc);
            //action = routeRecvPacket(&tmp);  // NOTE: currently not needed, as multipart ACKs not sent Flood
          }
        } else {
          // FUTURE: other multipart types??
        }
      }
      break;

#if defined(ENABLE_OTA)
    case PAYLOAD_TYPE_OTA: {
      uint8_t n = pkt->getPathHashCount();   // hops travelled to reach us (flood path-hash count)
      // Accept-gate (duty-cycle horizon): ignore OTA from further than our hop limit — neither process nor
      // relay it. 0 = only directly-received OTA. Runtime-tunable via `ota config hops`.
      if (n > getOtaHopLimit()) break;
      // ALWAYS process every accepted copy: OTA handlers are idempotent, and "eventually reliable" retries
      // deliberately re-send IDENTICAL requests — if we gated processing on hasSeen(), the dedup would
      // suppress those retries and the transfer could never recover from a lost reply. hasSeen() is used
      // ONLY to avoid re-flooding the same packet more than once.
      // fastlane handshake (`ota config fastlane`): zero-hop only; not for the engine, never relayed
      if (ota::is_fl_type(ota::ota_msg_type(pkt->payload, pkt->payload_len))) {
        if (n == 0 && pkt->isRouteDirect())
          ota::ota_ctx().fastlane.on_message(pkt->payload, pkt->payload_len, _ms->getMillis(), ota::ota_ctx().manager);
        break;
      }
      ota::ota_ctx().fastlane.note_ota_rx(_ms->getMillis());
      bool seen = otaHasSeen(pkt);         // OTA-only cache (expires), NOT the shared mesh table
      ota::ota_ctx().manager.set_clock(_ms->getMillis());                 // discovery jitter/ages
      ota::ota_ctx().manager.on_message(pkt->payload, pkt->payload_len);  // central OTA receive (beacon/query/
                                                                         // have/manifest/data/proof; all roles)
      ota::ota_ctx().track_session(ota::ota_ctx().manager.fetchState(), _ms->getMillis());
      onOtaRecv(pkt);                                                     // optional per-example hook
      // Re-flood at the LOWEST priority and only while still under the hop limit, so OTA never competes with
      // mesh traffic. The free-pool guard keeps heavy OTA from monopolising the shared packet pool — dropping
      // a relay is safe (OTA is best-effort; the source retries).
      if (!seen && pkt->isRouteFlood() && !pkt->isMarkedDoNotRetransmit()
          && n < getOtaHopLimit()
          && (n + 1) * pkt->getPathHashSize() <= MAX_PATH_SIZE
          && _mgr->getFreeCount() > OTA_FWD_MIN_FREE
          && allowPacketForward(pkt)
          && otaAirtimeTake(pkt)) {        // last: charge only a relay that really goes out
        self_id.copyHashTo(&pkt->path[n * pkt->getPathHashSize()], pkt->getPathHashSize());
        pkt->setPathHashCount(n + 1);
        action = ACTION_RETRANSMIT_DELAYED(OTA_TX_PRIORITY, getRetransmitDelay(pkt));
      }
      break;
    }
#endif
    default:
      MESH_DEBUG_PRINTLN("%s Mesh::onRecvPacket(): unknown payload type, header: %d", getLogDateTime(), (int) pkt->header);
      // Don't flood route unknown packet types!   action = routeRecvPacket(pkt);
      break;
  }
  return action;
}

void Mesh::removeSelfFromPath(Packet* pkt) {
  // remove our hash from 'path'
  pkt->setPathHashCount(pkt->getPathHashCount() - 1);  // decrement the count

  uint8_t sz = pkt->getPathHashSize();
  for (int k = 0; k < pkt->getPathHashCount()*sz; k += sz) {  // shuffle path by 1 'entry'
    memcpy(&pkt->path[k], &pkt->path[k + sz], sz);
  }
}

DispatcherAction Mesh::routeRecvPacket(Packet* packet) {
  uint8_t n = packet->getPathHashCount();
  if (packet->isRouteFlood() && !packet->isMarkedDoNotRetransmit()
    && (n + 1)*packet->getPathHashSize() <= MAX_PATH_SIZE && allowPacketForward(packet)) {
    // append this node's hash to 'path'
    self_id.copyHashTo(&packet->path[n * packet->getPathHashSize()], packet->getPathHashSize());
    packet->setPathHashCount(n + 1);

    uint32_t d = getRetransmitDelay(packet);
    // as this propagates outwards, give it lower and lower priority
    return ACTION_RETRANSMIT_DELAYED(packet->getPathHashCount(), d);   // give priority to closer sources, than ones further away
  }
  return ACTION_RELEASE;
}

DispatcherAction Mesh::forwardMultipartDirect(Packet* pkt, uint32_t delay_millis) {
  uint8_t remaining = pkt->payload[0] >> 4;  // num of packets in this multipart sequence still to be sent
  uint8_t type = pkt->payload[0] & 0x0F;

  if (type == PAYLOAD_TYPE_ACK && pkt->payload_len >= 5) {    // a multipart ACK
    Packet tmp;
    tmp.header = pkt->header;
    tmp.path_len = Packet::copyPath(tmp.path, pkt->path, pkt->path_len);
    tmp.payload_len = pkt->payload_len - 1;
    memcpy(tmp.payload, &pkt->payload[1], tmp.payload_len);

    if (!_tables->wasSeen(&tmp)) {   // don't retransmit!
      _tables->markSeen(&tmp);
      removeSelfFromPath(&tmp);
      routeDirectRecvAcks(&tmp, delay_millis + ((uint32_t)remaining + 1) * 300);  // expect multipart ACKs 300ms apart (x2)
    }
  }
  return ACTION_RELEASE;
}

void Mesh::routeDirectRecvAcks(Packet* packet, uint32_t delay_millis) {
  if (!packet->isMarkedDoNotRetransmit()) {
    uint8_t extra = getExtraAckTransmitCount();
    while (extra > 0) {
      auto a1 = createMultiAck(packet->payload, packet->payload_len, extra);
      if (a1) {
        a1->path_len = Packet::copyPath(a1->path, packet->path, packet->path_len);
        a1->header &= ~PH_ROUTE_MASK;
        a1->header |= ROUTE_TYPE_DIRECT;
        sendPacket(a1, 0, delay_millis);
        delay_millis += 300;
      }
      extra--;
    }

    auto a2 = createAck(packet->payload, packet->payload_len);
    if (a2) {
      a2->path_len = Packet::copyPath(a2->path, packet->path, packet->path_len);
      a2->header &= ~PH_ROUTE_MASK;
      a2->header |= ROUTE_TYPE_DIRECT;
      sendPacket(a2, 0, delay_millis);
    }
  }
}

Packet* Mesh::createAdvert(const LocalIdentity& id, const uint8_t* app_data, size_t app_data_len) {
  if (app_data_len > MAX_ADVERT_DATA_SIZE) return NULL;

  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createAdvert(): error, packet pool empty", getLogDateTime());
    return NULL;
  }

  packet->header = (PAYLOAD_TYPE_ADVERT << PH_TYPE_SHIFT);  // ROUTE_TYPE_* is set later

  int len = 0;
  memcpy(&packet->payload[len], id.pub_key, PUB_KEY_SIZE); len += PUB_KEY_SIZE;

  uint32_t emitted_timestamp = _rtc->getCurrentTime();
  memcpy(&packet->payload[len], &emitted_timestamp, 4); len += 4;

  uint8_t* signature = &packet->payload[len]; len += SIGNATURE_SIZE;  // will fill this in later

  memcpy(&packet->payload[len], app_data, app_data_len); len += app_data_len;

  packet->payload_len = len;

  {
    uint8_t message[PUB_KEY_SIZE + 4 + MAX_ADVERT_DATA_SIZE];
    int msg_len = 0;
    memcpy(&message[msg_len], id.pub_key, PUB_KEY_SIZE); msg_len += PUB_KEY_SIZE;
    memcpy(&message[msg_len], &emitted_timestamp, 4); msg_len += 4;
    memcpy(&message[msg_len], app_data, app_data_len); msg_len += app_data_len;

    id.sign(signature, message, msg_len);
  }

  return packet;
}

#define MAX_COMBINED_PATH  (MAX_PACKET_PAYLOAD - 2 - CIPHER_BLOCK_SIZE)

Packet* Mesh::createPathReturn(const Identity& dest, const uint8_t* secret, const uint8_t* path, uint8_t path_len, uint8_t extra_type, const uint8_t*extra, size_t extra_len) {
  uint8_t dest_hash[PATH_HASH_SIZE];
  dest.copyHashTo(dest_hash);
  return createPathReturn(dest_hash, secret, path, path_len, extra_type, extra, extra_len);
}

Packet* Mesh::createPathReturn(const uint8_t* dest_hash, const uint8_t* secret, const uint8_t* path, uint8_t path_len, uint8_t extra_type, const uint8_t*extra, size_t extra_len) {
  uint8_t path_hash_size = (path_len >> 6) + 1;
  uint8_t path_hash_count = path_len & 63;

  if (path_hash_count*path_hash_size + extra_len + 5 > MAX_COMBINED_PATH) return NULL;  // too long!!

  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createPathReturn(): error, packet pool empty", getLogDateTime());
    return NULL;
  }
  packet->header = (PAYLOAD_TYPE_PATH << PH_TYPE_SHIFT);  // ROUTE_TYPE_* set later

  int len = 0;
  memcpy(&packet->payload[len], dest_hash, PATH_HASH_SIZE); len += PATH_HASH_SIZE;  // dest hash
  len += self_id.copyHashTo(&packet->payload[len]);  // src hash

  {
    int data_len = 0;
    uint8_t data[MAX_PACKET_PAYLOAD];

    data[data_len++] = path_len;
    memcpy(&data[data_len], path, path_hash_count*path_hash_size); data_len += path_hash_count*path_hash_size;
    if (extra_len > 0) {
      data[data_len++] = extra_type;
      memcpy(&data[data_len], extra, extra_len); data_len += extra_len;
    } else {
      // append a timestamp, or random blob (to make packet_hash unique)
      data[data_len++] = 0xFF;  // dummy payload type
      getRNG()->random(&data[data_len], 4); data_len += 4;
    }

    len += Utils::encryptThenMAC(secret, &packet->payload[len], data, data_len);
  }

  packet->payload_len = len;

  return packet;
}

Packet* Mesh::createDatagram(uint8_t type, const Identity& dest, const uint8_t* secret, const uint8_t* data, size_t data_len) {
  if (type == PAYLOAD_TYPE_TXT_MSG || type == PAYLOAD_TYPE_REQ || type == PAYLOAD_TYPE_RESPONSE) {
    if (data_len + CIPHER_MAC_SIZE + CIPHER_BLOCK_SIZE-1 > MAX_PACKET_PAYLOAD) return NULL;
  } else {
    return NULL;  // invalid type
  }

  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createDatagram(): error, packet pool empty", getLogDateTime());
    return NULL;
  }
  packet->header = (type << PH_TYPE_SHIFT);  // ROUTE_TYPE_* set later

  int len = 0;
  len += dest.copyHashTo(&packet->payload[len]);  // dest hash
  len += self_id.copyHashTo(&packet->payload[len]);  // src hash
  len += Utils::encryptThenMAC(secret, &packet->payload[len], data, data_len);

  packet->payload_len = len;

  return packet;
}

Packet* Mesh::createAnonDatagram(uint8_t type, const LocalIdentity& sender, const Identity& dest, const uint8_t* secret, const uint8_t* data, size_t data_len) {
  if (type == PAYLOAD_TYPE_ANON_REQ) {
    if (data_len + 1 + PUB_KEY_SIZE + CIPHER_BLOCK_SIZE-1 > MAX_PACKET_PAYLOAD) return NULL;
  } else {
    return NULL;  // invalid type
  }

  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createAnonDatagram(): error, packet pool empty", getLogDateTime());
    return NULL;
  }
  packet->header = (type << PH_TYPE_SHIFT);  // ROUTE_TYPE_* set later

  int len = 0;
  if (type == PAYLOAD_TYPE_ANON_REQ) {
    len += dest.copyHashTo(&packet->payload[len]);  // dest hash
    memcpy(&packet->payload[len], sender.pub_key, PUB_KEY_SIZE); len += PUB_KEY_SIZE;  // sender pub_key
  } else {
    // FUTURE:
  }
  len += Utils::encryptThenMAC(secret, &packet->payload[len], data, data_len);

  packet->payload_len = len;

  return packet;
}

Packet* Mesh::createGroupDatagram(uint8_t type, const GroupChannel& channel, const uint8_t* data, size_t data_len) {
  if (!(type == PAYLOAD_TYPE_GRP_TXT || type == PAYLOAD_TYPE_GRP_DATA)) return NULL;   // invalid type
  if (data_len + 1 + CIPHER_BLOCK_SIZE-1 > MAX_PACKET_PAYLOAD) return NULL; // too long

  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createGroupDatagram(): error, packet pool empty", getLogDateTime());
    return NULL;
  }
  packet->header = (type << PH_TYPE_SHIFT);  // ROUTE_TYPE_* set later

  int len = 0;
  memcpy(&packet->payload[len], channel.hash, PATH_HASH_SIZE); len += PATH_HASH_SIZE;
  len += Utils::encryptThenMAC(channel.secret, &packet->payload[len], data, data_len);

  packet->payload_len = len;

  return packet;
}

Packet* Mesh::createAck(const uint8_t* ack, uint8_t len) {
  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createAck(): error, packet pool empty", getLogDateTime());
    return NULL;
  }
  packet->header = (PAYLOAD_TYPE_ACK << PH_TYPE_SHIFT);  // ROUTE_TYPE_* set later

  memcpy(packet->payload, ack, len);
  packet->payload_len = len;

  return packet;
}

Packet* Mesh::createMultiAck(const uint8_t* ack, uint8_t len, uint8_t remaining) {
  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createMultiAck(): error, packet pool empty", getLogDateTime());
    return NULL;
  }
  packet->header = (PAYLOAD_TYPE_MULTIPART << PH_TYPE_SHIFT);  // ROUTE_TYPE_* set later

  packet->payload[0] = (remaining << 4) | PAYLOAD_TYPE_ACK;
  memcpy(&packet->payload[1], ack, len);
  packet->payload_len = 1 + len;

  return packet;
}

Packet* Mesh::createRawData(const uint8_t* data, size_t len) {
  if (len > sizeof(Packet::payload)) return NULL;  // invalid arg

  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createRawData(): error, packet pool empty", getLogDateTime());
    return NULL;
  }
  packet->header = (PAYLOAD_TYPE_RAW_CUSTOM << PH_TYPE_SHIFT);  // ROUTE_TYPE_* set later

  memcpy(packet->payload, data, len);
  packet->payload_len = len;

  return packet;
}

Packet* Mesh::createTrace(uint32_t tag, uint32_t auth_code, uint8_t flags) {
  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createTrace(): error, packet pool empty", getLogDateTime());
    return NULL;
  }
  packet->header = (PAYLOAD_TYPE_TRACE << PH_TYPE_SHIFT);  // ROUTE_TYPE_* set later

  memcpy(packet->payload, &tag, 4);
  memcpy(&packet->payload[4], &auth_code, 4);
  packet->payload[8] = flags;
  packet->payload_len = 9;  // NOTE: path will be appended to payload[] later

  return packet;
}

Packet* Mesh::createControlData(const uint8_t* data, size_t len) {
  if (len > sizeof(Packet::payload)) return NULL;  // invalid arg

  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createControlData(): error, packet pool empty", getLogDateTime());
    return NULL;
  }
  packet->header = (PAYLOAD_TYPE_CONTROL << PH_TYPE_SHIFT);  // ROUTE_TYPE_* set later

  memcpy(packet->payload, data, len);
  packet->payload_len = len;

  return packet;
}

#if defined(ENABLE_OTA)
Packet* Mesh::createOtaPacket(const uint8_t* data, size_t len) {
  if (len > sizeof(Packet::payload)) return NULL;
  Packet* packet = obtainNewPacket();
  if (packet == NULL) {
    MESH_DEBUG_PRINTLN("%s Mesh::createOtaPacket(): error, packet pool empty", getLogDateTime());
    return NULL;
  }
  packet->header = (PAYLOAD_TYPE_OTA << PH_TYPE_SHIFT);  // ROUTE_TYPE_* set by sendOtaFlood
  memcpy(packet->payload, data, len);
  packet->payload_len = len;
  return packet;
}

void Mesh::sendOtaFlood(Packet* packet, uint32_t delay_millis) {
  packet->header &= ~PH_ROUTE_MASK;
  const ota::OtaRegion& rg = ota::ota_ctx().region;
  if (rg.active()) {
    // `ota config region`: scoped like any other region flood, so repeaters that only relay scoped floods
    // pass it on (relays keep the code). Same code as RegionMap + TransportKey give for that region.
    TransportKey k;
    memcpy(k.key, rg.key, sizeof(k.key));
    packet->header |= ROUTE_TYPE_TRANSPORT_FLOOD;
    packet->transport_codes[0] = k.calcTransportCode(packet);
    packet->transport_codes[1] = 0;
  } else {
    packet->header |= ROUTE_TYPE_FLOOD;
  }
  packet->setPathHashSizeAndCount(1, 0);
  if (!otaAirtimeTake(packet)) {   // OTA share of the duty budget used up: drop (the peer retries)
    releasePacket(packet);
    return;
  }
  otaHasSeen(packet);         // mark as sent, in case it floods back to us (OTA-only cache)
  sendPacket(packet, OTA_TX_PRIORITY, delay_millis);
}
#endif

void Mesh::sendFlood(Packet* packet, uint32_t delay_millis, uint8_t path_hash_size) {
  if (packet->getPayloadType() == PAYLOAD_TYPE_TRACE) {
    MESH_DEBUG_PRINTLN("%s Mesh::sendFlood(): TRACE type not suspported", getLogDateTime());
    return;
  }
  if (path_hash_size == 0 || path_hash_size > 3) {
    MESH_DEBUG_PRINTLN("%s Mesh::sendFlood(): invalid path_hash_size", getLogDateTime());
    return;
  }

  packet->header &= ~PH_ROUTE_MASK;
  packet->header |= ROUTE_TYPE_FLOOD;
  packet->setPathHashSizeAndCount(path_hash_size, 0);

  _tables->markSeen(packet); // mark this packet as already sent in case it is rebroadcast back to us

  uint8_t pri;
  if (packet->getPayloadType() == PAYLOAD_TYPE_PATH) {
    pri = 2;
  } else if (packet->getPayloadType() == PAYLOAD_TYPE_ADVERT) {
    pri = 3;   // de-prioritie these
  } else {
    pri = 1;
  }
  sendPacket(packet, pri, delay_millis);
}

void Mesh::sendFlood(Packet* packet, uint16_t* transport_codes, uint32_t delay_millis, uint8_t path_hash_size) {
  if (packet->getPayloadType() == PAYLOAD_TYPE_TRACE) {
    MESH_DEBUG_PRINTLN("%s Mesh::sendFlood(): TRACE type not suspported", getLogDateTime());
    return;
  }
  if (path_hash_size == 0 || path_hash_size > 3) {
    MESH_DEBUG_PRINTLN("%s Mesh::sendFlood(): invalid path_hash_size", getLogDateTime());
    return;
  }

  packet->header &= ~PH_ROUTE_MASK;
  packet->header |= ROUTE_TYPE_TRANSPORT_FLOOD;
  packet->transport_codes[0] = transport_codes[0];
  packet->transport_codes[1] = transport_codes[1];
  packet->setPathHashSizeAndCount(path_hash_size, 0);

  _tables->markSeen(packet); // mark this packet as already sent in case it is rebroadcast back to us

  uint8_t pri;
  if (packet->getPayloadType() == PAYLOAD_TYPE_PATH) {
    pri = 2;
  } else if (packet->getPayloadType() == PAYLOAD_TYPE_ADVERT) {
    pri = 3;   // de-prioritie these
  } else {
    pri = 1;
  }
  sendPacket(packet, pri, delay_millis);
}

void Mesh::sendDirect(Packet* packet, const uint8_t* path, uint8_t path_len, uint32_t delay_millis) {
  packet->header &= ~PH_ROUTE_MASK;
  packet->header |= ROUTE_TYPE_DIRECT;

  uint8_t pri;
  if (packet->getPayloadType() == PAYLOAD_TYPE_TRACE) {   // TRACE packets are different
    // for TRACE packets, path is appended to end of PAYLOAD. (path is used for SNR's)
    memcpy(&packet->payload[packet->payload_len], path, path_len);  // NOTE: path_len here can be > 64, and NOT in the new scheme
    packet->payload_len += path_len;

    packet->path_len = 0;
    pri = 5;   // maybe make this configurable
  } else {
    packet->path_len = Packet::copyPath(packet->path, path, path_len);
    if (packet->getPayloadType() == PAYLOAD_TYPE_PATH) {
      pri = 1;   // slightly less priority
    } else {
      pri = 0;
    }
  }
  _tables->markSeen(packet); // mark this packet as already sent in case it is rebroadcast back to us
  sendPacket(packet, pri, delay_millis);
}

void Mesh::sendZeroHop(Packet* packet, uint32_t delay_millis) {
  packet->header &= ~PH_ROUTE_MASK;
  packet->header |= ROUTE_TYPE_DIRECT;

  packet->path_len = 0;  // path_len of zero means Zero Hop

  _tables->markSeen(packet); // mark this packet as already sent in case it is rebroadcast back to us

  sendPacket(packet, 0, delay_millis);
}

void Mesh::sendZeroHop(Packet* packet, uint16_t* transport_codes, uint32_t delay_millis) {
  packet->header &= ~PH_ROUTE_MASK;
  packet->header |= ROUTE_TYPE_TRANSPORT_DIRECT;
  packet->transport_codes[0] = transport_codes[0];
  packet->transport_codes[1] = transport_codes[1];

  packet->path_len = 0;  // path_len of zero means Zero Hop

  _tables->markSeen(packet); // mark this packet as already sent in case it is rebroadcast back to us

  sendPacket(packet, 0, delay_millis);
}

}