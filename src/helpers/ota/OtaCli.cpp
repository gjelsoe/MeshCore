#include "OtaCli.h"
#include "OtaBootGuard.h"
#include "OtaContext.h"
#include "FolderMotaStore.h"   // `ota pull <#> folder` destination (set_mid on the connected folder store)
#include "OtaVerify.h"
#include "OtaSelf.h"
#include "OtaFit.h"       // ota_fit_short(): why autofetch skipped an update
#include "OtaTargets.h"   // ota_target_env_name(): human-readable name for a target_id (no string on the wire)
#include "OtaBlImage.h"   // ota_bl_target_id(): the target of a bootloader image for this board
#if defined(NRF52_PLATFORM)
  #include "OtaBlInfo.h"  // ota_bootloader_caps(): can this device's bootloader apply a .mota?
#endif
#include "Utils.h"
#include <stdio.h>
#include <ctype.h>
#include <string.h>
#include <stdlib.h>
#include <Arduino.h>   // millis() for session-age display (device-only command surface)

namespace mesh {
namespace ota {

static uint32_t parse_u32(const char* s) {
  uint32_t n = 0;
  while (*s == ' ') s++;
  while (*s >= '0' && *s <= '9') n = n * 10 + (uint32_t)(*s++ - '0');
  return n;
}

// Parse exactly `n` bytes from the first 2*n hex digits of `s`. Utils::fromHex() demands the WHOLE string be
// exactly 2*n chars, so it can't be used on a token followed by more arguments (`<mid8> fetch`) or on a longer
// key of which only a prefix is wanted. Returns the number of chars consumed (2*n) or 0 on a short/non-hex run.
static int hex_prefix(uint8_t* out, int n, const char* s) {
  for (int i = 0; i < 2 * n; i++) {
    char ch = s[i];
    int v = (ch >= '0' && ch <= '9') ? ch - '0' : (ch >= 'a' && ch <= 'f') ? ch - 'a' + 10
          : (ch >= 'A' && ch <= 'F') ? ch - 'A' + 10 : -1;
    if (v < 0) return 0;
    if (i & 1) out[i >> 1] |= (uint8_t)v; else out[i >> 1] = (uint8_t)(v << 4);
  }
  return 2 * n;
}

// The inactive slot holds the firmware the boot guard would go back to (ESP32): nothing is downloaded over it.
static const char* const TRIAL_ERR = "ERR new firmware still on trial (about 10 min): `ota boot ok` confirms it now";

static char fstate_char(OtaManager::FetchState s) {
  switch (s) {
    case OtaManager::IDLE: return 'I';
    case OtaManager::WANT_MANIFEST: return 'W';
    case OtaManager::WANT_LEAVES: return 'L';
    case OtaManager::FETCHING: return 'F';
    case OtaManager::COMPLETE: return 'C';
    case OtaManager::PAUSED: return 'P';
    default: return 'X';
  }
}

// For users, the only distinction that matters is full image vs. delta (which delta codec is internal).
static const char* codec_kind(uint8_t c) {
  return c == CODEC_FULL ? "full" : c == CODEC_BOOTLOADER ? "bootloader" : "delta";
}

// A plain-language word for the fetch state (shown in `ota status`).
static const char* state_word(OtaManager::FetchState s) {
  switch (s) {
    case OtaManager::IDLE:          return "idle";
    case OtaManager::WANT_MANIFEST: return "starting";
    case OtaManager::WANT_LEAVES:   return "validating seed";
    case OtaManager::FETCHING:      return "downloading";
    case OtaManager::COMPLETE:      return "ready to install";
    case OtaManager::FAILED:        return "failed";
    case OtaManager::PAUSED:        return "paused (folder link lost — reconnect to resume)";
    default:                        return "?";
  }
}

// A compact one-word fetch state for the dense `ota stats` line (state_word's phrases are too long).
static const char* state_short(OtaManager::FetchState s) {
  switch (s) {
    case OtaManager::WANT_MANIFEST: return "manifest";
    case OtaManager::WANT_LEAVES:   return "leaves";
    case OtaManager::FETCHING:      return "dl";
    case OtaManager::COMPLETE:      return "done";
    case OtaManager::FAILED:        return "failed";
    case OtaManager::PAUSED:        return "paused";
    default:                        return "idle";
  }
}

// Render the packed fw_version as "v1.2.3" (or "v1.2.3.4" when a prerelease byte is set).
static void ver_str(char* out, size_t cap, uint32_t v) {
  FwVersion fw = FwVersion::unpack(v);
  if (fw.prerelease) snprintf(out, cap, "v%u.%u.%u.%u", fw.major, fw.minor, fw.patch, fw.prerelease);
  else               snprintf(out, cap, "v%u.%u.%u", fw.major, fw.minor, fw.patch);
}

// Match the first word of `a` against any of the '|'-separated names (so commands have intuitive aliases
// and short forms); on a match, point `*rest` at the argument text. Keeps the dispatch table readable.
static bool is_cmd(const char* a, const char* names, const char** rest) {
  size_t tlen = 0; while (a[tlen] && a[tlen] != ' ') tlen++;
  for (const char* s = names; *s; ) {
    const char* d = s; while (*d && *d != '|') d++;
    if ((size_t)(d - s) == tlen && tlen && strncmp(a, s, tlen) == 0) {
      const char* r = a + tlen; while (*r == ' ') r++;
      if (rest) *rest = r;
      return true;
    }
    s = (*d == '|') ? d + 1 : d;
  }
  return false;
}

// The everyday OTA surface is BitTorrent-shaped: `ota` shows what you're holding (your running firmware
// as a full mOTA + your one fetch session), `ota neighbors` shows the mOTAs heard around you, `ota pull`
// starts fetching one, `ota drop` frees the session. The raw primitives (manual content load, low-level
// apply steps) live under `ota dev ...` so they don't clutter the everyday surface. Every reply fits one
// packet so it works as remote-admin over LoRa.
static bool handle_dev(const char* d, char* reply, OtaContext& c);

static const char* fl_state_word(OtaFastLane::State s) {
  static const char* const W[] = { "idle", "asking", "go sent", "switching", "contacting", "active", "finishing",
                                   "offered", "switching", "waiting for contact", "serving" };
  return (uint8_t)s < sizeof(W) / sizeof(W[0]) ? W[(uint8_t)s] : "?";
}

bool handle_ota_command(const char* command, char* reply, mesh::MainBoard& board) {
  const char* a = command + 3;
  if (*a != 0 && *a != ' ') return false;
  while (*a == ' ') a++;
  OtaContext& c = ota_ctx();
  const char* rest = a;
  // packets this command sends itself are not held back by `ota config airtime` (still charged)
  struct OperatorTx {
    OtaAirtime& air;
    explicit OperatorTx(OtaAirtime& x) : air(x) { air.operator_tx = true; }
    ~OperatorTx() { air.operator_tx = false; }
  } operator_tx(c.air);

  // ---- raw / internal primitives, tucked under `ota dev ...` ----
  if (is_cmd(a, "dev", &rest)) {
    return handle_dev(rest, reply, c);
  }

  // ---- help: list the commands in plain words (aliases in parentheses) ----
  if (is_cmd(a, "help|?|h", &rest)) {
    snprintf(reply, 160,
      "OTA: status | ls | get <#> | install | update <mid8> | nudge <pub> <mid8> | host | cancel | "
      "announce | self | prev | folder | config | key | boot");

  // ---- inventory dashboard: running fw (self), the one fetch session, serving state ----
  } else if (*a == 0 || is_cmd(a, "status|st", &rest)) {
    SelfFwInfo fi; bool s = ota_self_firmware(fi);
    char selfhx[9]; if (s && fi.valid) mesh::Utils::toHex(selfhx, fi.body_hash, 4); else strcpy(selfhx, "?");
    OtaManager::FetchState fs = c.manager.fetchState();
    char dl[96];
    if (fs == OtaManager::IDLE) {
      // prev-delta goes here, early in the line: appended at the end it fell past the 160-char cut on nRF52
      // (the bl:/blrc: part comes first there), so a node that served its delta never showed it.
      if (c.tail_src.active()) {
        char tm[9]; mesh::Utils::toHex(tm, c.tail_src.mid(), 4);
        snprintf(dl, sizeof dl, "no download | prev-delta:%s", tm);
      } else {
        strcpy(dl, "no download");
      }
    } else if (c.manager.hosting()) {                   // the COMPLETE container is kept for other nodes
      char hm[9]; mesh::Utils::toHex(hm, c.manager.host_mid(), 4);
      snprintf(dl, sizeof dl, "hosting %s for other nodes (%u blocks)", hm, (unsigned)c.manager.blocksTotal());
    } else {
      char midhx[9]; mesh::Utils::toHex(midhx, c.manager.fetchManifestId(), 4);
      unsigned have = (unsigned)c.manager.blocksHave(), tot = (unsigned)c.manager.blocksTotal();
      unsigned pct = tot ? (unsigned)((uint64_t)have * 100 / tot) : 0;
      unsigned age = c.session_started_ms ? (unsigned)((millis() - c.session_started_ms) / 1000) : 0;
      snprintf(dl, sizeof dl, "download: %s %u/%u (%u%%) id=%s %us",
               c.manager.parked() ? "paused (nobody offers it)" : state_word(fs), have, tot, pct, midhx, age);
      if (c.manager.blocksShared()) {      // blocks that came for free: a neighbour fetched them, we listened
        size_t l = strlen(dl);
        snprintf(dl + l, sizeof dl - l, " shared:%u", (unsigned)c.manager.blocksShared());
      }
      // a nudge asked to install, but this node has `autoinstall off`: it waits for `ota install` (Mesh::loop)
      if (fs == OtaManager::COMPLETE && c.manager.oneshot_active() && c.manager.oneshot_install()
          && c.manager.oneshot_trusted_only() && c.autoinstall != OtaContext::AUTOINSTALL_TRUSTED
          && memcmp(c.manager.oneshot_mid(), c.manager.fetchManifestId(), 4) == 0)
        snprintf(dl, sizeof dl, "download: complete %u/%u id=%s, install held (autoinstall off)", have, tot, midhx);
      // fastlane on the fetcher side: shown right here (the tail of the 160-char line is often cut off)
      if (c.fastlane.state() != OtaFastLane::IDLE) {
        size_t l = strlen(dl);
        snprintf(dl + l, sizeof dl - l, " fastlane:%s", fl_state_word(c.fastlane.state()));
      }
      // a silent auto-install (nudge / autoinstall) that was refused: show why instead of the progress line
      if ((fs == OtaManager::COMPLETE || fs == OtaManager::FAILED || c.manager.parked()) && c.last_refusal[0]) {
        if (c.manager.probe_refused()) {                 // ANOTHER update was refused; the staged one stands
          char pm[9]; mesh::Utils::toHex(pm, c.manager.probe_mid(), 4);
          snprintf(dl, sizeof dl, "%s id=%s | %s refused: %.30s", c.manager.parked() ? "paused" : state_word(fs), midhx, pm, c.last_refusal);
        } else {
          snprintf(dl, sizeof dl, "id=%s refused: %.60s", midhx, c.last_refusal);
        }
      }
    }
    const char* hw = (c.hw_id[0]) ? c.hw_id : "?";
    const char* tenv = ota_target_env_name(c.manager.target());   // env name, or "?" if not in the table
    // target:… is added LAST (below): when the line is long, its env name is what gets cut, not the state
    int n = snprintf(reply, 160, "OTA | this fw %s (%uK) hw=%s | %s | serving:%s (%u) | keys:%u",
             selfhx, (unsigned)((s ? fi.image_len : 0) / 1024), hw, dl,
             c.serving ? "on" : "off", (unsigned)c.manager.servedCount(),
             (unsigned)c.allow.count());
#if defined(NRF52_PLATFORM)
    // nRF52 applies via the bootloader — show (cached) whether it can, so `ota get`/`install` won't surprise.
    // blrc = the bootloader's last in-place-apply code (diagnostic; 0xB8=success, see ota_delta.c).
    // +high = this node stages in the high layout (repeater/sensor + a bootloader with MOTA_BL_FEAT_HIGH_STAGE)
    if (n < 141) n += snprintf(reply + n, 160 - n, " | bl:%s%s blrc:%02X",
                               !c.bootloaderCaps().present ? "NONE"
                               : (c.bootloaderCaps().features & MOTA_BL_FEAT_JOURNAL) ? "apply+resume" : "apply",
                               mota_nrf52_stage_top() == MOTA_NRF52_STAGE_TOP_HIGH ? "+high" : "",
                               ota_bootloader_last_rc());
#endif
    if (c.manager.oneshot_active() && n < 140) {     // a targeted update (`ota update` / nudge) is pending
      char om[9]; mesh::Utils::toHex(om, c.manager.oneshot_mid(), 4);
      n += snprintf(reply + n, 160 - n, " | upd:%s%s%s", om, c.manager.oneshot_install() ? "+install" : "",
                    c.manager.oneshot_trusted_only() ? "(nudge)" : "");
    }
    // nudges addressed to this node since boot (accepted or not): tells "never arrived" from "arrived but
    // ignored" (push=off) when a remote push does not start
    if (c.manager.nudges_seen() && n < 145)
      n += snprintf(reply + n, 160 - n, " | nudges:%lu%s", (unsigned long)c.manager.nudges_seen(),
                    c.manager.push() == OtaManager::PUSH_TRUSTED ? "" : "(push off)");
    if (c.tail_src.active() && fs != OtaManager::IDLE && n < 140) {   // re-served delta (IDLE: shown above)
      char tm[9]; mesh::Utils::toHex(tm, c.tail_src.mid(), 4);
      n += snprintf(reply + n, 160 - n, " | prev-delta:%s", tm);
    }
    if (c.fastlane.state() >= OtaFastLane::S_OFFERED && n < 130) {   // fastlane, seeder side
      n += snprintf(reply + n, 160 - n, " | fastlane:%s", fl_state_word(c.fastlane.state()));
    }
    if (n < 140 && c.ota_air_blocked(millis(), (uint32_t)(c.manager.airtime_ms() * c.air.duty))) {   // < one full packet left
      // OTA airtime share used up (this channel's: main or fastlane): transfers wait for it
      n += snprintf(reply + n, 160 - n, " | air:used up (`ota config airtime`)");
    }
    if (c.manager.host_state() == OtaManager::HOST_IMPORTING && n < 135) {   // `ota host` copy in progress
      char hm[9]; mesh::Utils::toHex(hm, c.manager.host_mid(), 4);
      n += snprintf(reply + n, 160 - n, " | host:%s importing %u%%", hm, c.manager.host_total()
                    ? (unsigned)((uint64_t)c.manager.host_copied() * 100 / c.manager.host_total()) : 0);
    }
    if (n < 159)   // last, may be cut at the 160-char limit (the env name is the least needed part)
      snprintf(reply + n, 160 - n, " | target:%08X (%s)", (unsigned)c.manager.target(), tenv ? tenv : "?");

  // ---- admin OTA stats: crypto identities (our fw's content-id + body_hash), serving set, live fetch,
  //      policy — one dense line. The remote-admin CLI path is admin-gated, so this is admin-only over the
  //      mesh (send it from the app's repeater command screen, or the WiFi/serial OTA console).
  } else if (is_cmd(a, "stats", &rest)) {
    // our running fw's merkle content-id (mid) comes from the self serve entry; the EndF body_hash (fw
    // identity, matched against a delta base) is separate — surface BOTH (only body_hash showed before).
    const OtaManager::ServeEntry* self = nullptr;
    for (uint8_t i = 0; i < c.manager.servedCount(); i++) {
      const OtaManager::ServeEntry* e = c.manager.servedEntry(i);
      if (e && e->is_self) { self = e; break; }
    }
    SelfFwInfo fi; bool sok = ota_self_firmware(fi);
    char midhx[9], bodyhx[9], verbuf[20], dighx[9];
    if (self)            mesh::Utils::toHex(midhx, self->mid, 4);        else strcpy(midhx, "?");
    if (sok && fi.valid) mesh::Utils::toHex(bodyhx, fi.body_hash, 4);    else strcpy(bodyhx, "?");
    if (self)            ver_str(verbuf, sizeof verbuf, self->fw_version); else strcpy(verbuf, "v?");
    uint8_t dig[4]; c.manager.servedDigest(dig); mesh::Utils::toHex(dighx, dig, 4);
    OtaManager::FetchState fs = c.manager.fetchState();
    char fbuf[72];
    if (fs == OtaManager::IDLE) {
      strcpy(fbuf, "fetch idle");
    } else {
      char fmid[9]; mesh::Utils::toHex(fmid, c.manager.fetchManifestId(), 4);
      unsigned have = (unsigned)c.manager.blocksHave(), tot = (unsigned)c.manager.blocksTotal();
      unsigned pct = tot ? (unsigned)((uint64_t)have * 100 / tot) : 0;
      unsigned age = c.session_started_ms ? (unsigned)((millis() - c.session_started_ms) / 1000) : 0;
      snprintf(fbuf, sizeof fbuf, "fetch %s %u/%u %u%% id=%s %us", state_short(fs), have, tot, pct, fmid, age);
    }
    uint8_t af = c.manager.autofetch();
    snprintf(reply, 160, "OTA | fw %s id=%s body=%s %ub %uK | serv %u dg=%s | %s | af=%s hops=%u",
             verbuf, midhx, bodyhx, (unsigned)(self ? self->have_count : 0),
             (unsigned)((sok ? fi.image_len : 0) / 1024), (unsigned)c.manager.servedCount(), dighx, fbuf,
             af == OtaManager::AUTOFETCH_ANY ? "any" : af == OtaManager::AUTOFETCH_SIGNED ? "signed" : "off",
             (unsigned)c.manager.max_hops());

  // ---- what's available around me (catalogued from beacons + OTA_HAVE), best/most-recent first ----
  } else if (is_cmd(a, "neighbors|nbrs|updates|ls|n", &rest)) {
    // Kick a fresh round of catalog queries (async — rows arrive over the next seconds); render what we
    // have now in plain words. The reply buffer is 160 B (serial / one LoRa packet for remote-admin), so
    // writes are bounded and extra rows collapse to "+N more".
    c.manager.queryAll();
    const int CAP = 160;
    int n = snprintf(reply, CAP, "Updates nearby (%u src) — `ota get <#>` to download:",
                     (unsigned)c.manager.sourceCount());
    OtaManager::FetchState fs = c.manager.fetchState();
    const uint8_t* cur = (fs != OtaManager::IDLE) ? c.manager.fetchManifestId() : nullptr;
    uint32_t myt = c.manager.target();   // effective target (EndF identity if present, else build flag)
    uint32_t now = millis(); int shown = 0, more = 0;
    for (uint8_t i = 0; i < c.manager.catalogCount(); i++) {
      const OtaManager::CatRow* h = c.manager.catalogRow(i);
      if (CAP - n < 48) { more++; continue; }
      bool on = cur && memcmp(cur, h->mid, 4) == 0;
      // Tag the active session by real fetch state (not always "downloading" — COMPLETE is ready).
      const char* tag = "";
      char skip[28];
      uint8_t why = 0;
      if (!on && c.manager.fit_refused(h->mid, &why)) {      // autofetch looked at it and left it
        snprintf(skip, sizeof skip, " [skipped: %s]", ota_fit_short(why)); tag = skip;
      } else if (!on && c.manager.blocked(h->mid)) {
        tag = " [skipped: failed here]";                     // rolled back / refused by the bootloader
      }
      if (on) {
        if (fs == OtaManager::COMPLETE)      tag = " [ready]";
        else if (fs == OtaManager::PAUSED)   tag = " [paused]";
        else if (fs == OtaManager::FAILED)   tag = " [failed]";
        else                                 tag = " [downloading]";  // WANT_*/FETCHING
      }
      uint32_t age = (now - h->last_ms) / 1000; if (age > 99999) age = 99999;
      char ver[20]; ver_str(ver, sizeof ver, h->fw_version);
      // What is this update for? "yours" if same target (hw+role) as us; else the raw target_id hex (the
      // firmware only knows its own env name; `tools/mota/gen_targets.py <id>` names it on the host) or '?'
      // for an unset target.
      char hwbuf[16];
      const char* fit;
      const char* env = ota_target_env_name(h->target_id);
      if (myt && h->target_id == myt) fit = "yours";
      else if (h->codec == CODEC_BOOTLOADER && c.bootloaderCaps().board[0]
               && h->target_id == ota_bl_target_id(c.bootloaderCaps().board)) fit = "your board";
      else if (env)                   fit = env;
      else if (h->target_id == 0)     fit = "?";
      else { snprintf(hwbuf, sizeof hwbuf, "hw %08X", (unsigned)h->target_id); fit = hwbuf; }
      n += snprintf(reply + n, CAP - n, "\n %d) %s %s [%s] %un %us%s", shown + 1, ver,
                    codec_kind(h->codec), fit, (unsigned)h->n_seeders, (unsigned)age, tag);
      shown++;
    }
    if (more && n < CAP) snprintf(reply + n, CAP - n, "\n +%d more", more);
    if (shown == 0) strcpy(reply, "No updates seen yet — re-run `ota ls` in a few seconds (just asked around).");

  // ---- start fetching a specific catalogued mOTA (by list index or manifest_id) ----
  } else if (is_cmd(a, "pull|get|download", &rest)) {
    const char* p = rest; while (*p == ' ') p++;
    // split into "<selector> [destination]": selector = #N / N (catalogue index) or mid hex; destination =
    // flash | folder (MANDATORY — `folder` captures the .mota onto the connected motatool folder as <mid>.mota).
    char selstr[24]; int i = 0;
    while (p[i] && p[i] != ' ' && i < (int)sizeof(selstr) - 1) { selstr[i] = p[i]; i++; }
    selstr[i] = 0;
    const char* dst = p + i; while (*dst == ' ') dst++;
    if (selstr[0] == 0) { strcpy(reply, "usage: ota pull <#> <flash|folder>   (see `ota ls`)"); return true; }
    // resolve the catalogue row (index or explicit manifest_id)
    const OtaManager::CatRow* sel = nullptr; uint8_t mid[4];
    bool isnum = (selstr[0] == '#');
    if (!isnum) { isnum = true; for (const char* x = selstr; *x; x++) if (*x < '0' || *x > '9') { isnum = false; break; } }
    if (isnum) {
      int idx = atoi(selstr[0] == '#' ? selstr + 1 : selstr);
      if (idx >= 1 && idx <= c.manager.catalogCount()) sel = c.manager.catalogRow((uint8_t)(idx - 1));
    } else if (mesh::Utils::fromHex(mid, 4, selstr)) {
      for (uint8_t k = 0; k < c.manager.catalogCount(); k++)
        if (memcmp(c.manager.catalogRow(k)->mid, mid, 4) == 0) { sel = c.manager.catalogRow(k); break; }
    }
    if (!sel) { strcpy(reply, "ERR no such update (see the numbers in `ota ls`)"); return true; }
    // destination is MANDATORY: with none given, show the choices (flash always; folder iff a link is up).
    if (*dst == 0) {
      if (c.folder_dest)
        snprintf(reply, 160, "choose a destination: `ota pull %s flash` | `ota pull %s folder`  (folder: %s)",
                 selstr, selstr, c.folder_dest_info);
      else
        snprintf(reply, 160, "choose a destination: `ota pull %s flash`  (folder: none connected — motatool serve)",
                 selstr);
      return true;
    }
    if (c.apply_pending) { strcpy(reply, "ERR busy applying"); return true; }
    // a pull reuses the staging store (and a folder pull switches it): never silently end a hosting / import
    if (c.manager.host_state() != OtaManager::HOST_NONE) {
      strcpy(reply, "ERR this node is hosting a .mota for other nodes (`ota host drop` first)"); return true; }
    // optional 3rd token: `folder validate` -> leaf-diff warm-start against a seed motatool staged (capture only)
    bool validate = false;
    { const char* q = dst; while (*q && *q != ' ') q++; while (*q == ' ') q++;
      if (strncmp(q, "validate", 8) == 0) validate = true; }
    uint8_t selmid[4]; uint32_t seltgt = sel->target_id; memcpy(selmid, sel->mid, 4);   // sel may move on reset
    OtaStore* store; const char* dname;
    if (strncmp(dst, "flash", 5) == 0) {
      if (bootguard_pending()) { strcpy(reply, TRIAL_ERR); return true; }
      store = &c.fetch_store; c.fetch_store.clear(); dname = "flash"; validate = false;   // seed lives in the folder
    } else if (strncmp(dst, "folder", 6) == 0) {
      if (!c.folder_dest) { strcpy(reply, "ERR no folder connected (run motatool serve --tcp/--serial)"); return true; }
      c.folder_dest->set_mid(selmid); store = c.folder_dest; dname = validate ? "folder+validate" : "folder";
    } else { strcpy(reply, "ERR destination must be `flash` or `folder`"); return true; }
    c.manager.reset_session();
    c.manager.set_fetch_store(store);                        // stage this pull to the chosen destination
    c.manager.pull(selmid, seltgt, validate, store == &c.fetch_store);   // flash = to install: base must match
    char midhx[9]; mesh::Utils::toHex(midhx, selmid, 4);
    snprintf(reply, 160, "OK pulling mid=%s -> %s (low priority)", midhx, dname);

  // ---- discard the current session (e.g. a stalled old fetch) to free the slot ----
  } else if (is_cmd(a, "drop|cancel|stop", &rest)) {
    OtaManager::FetchState fs = c.manager.fetchState();
    char midhx[9]; strcpy(midhx, "-");
    if (fs != OtaManager::IDLE) mesh::Utils::toHex(midhx, c.manager.fetchManifestId(), 4);
    if (c.manager.host_state() != OtaManager::HOST_NONE) c.manager.host_drop();
    if (c.host_set()) { memset(c.host_mid, 0, 4); c.config_dirty = true; }
    c.manager.reset_session(); c.manager.want(0); c.manager.want_mid(nullptr); c.manager.clear_oneshot();
    c.manager.forget_fetch_only();
    c.manager.set_fetch_store(&c.fetch_store);   // revert to the default flash store (a folder pull switched it)
    c.fetch_store.discard(); c.serving = false; c.serve_expected = 0; c.session_started_ms = 0;   // also in flash
    snprintf(reply, 160, "OK dropped session (was %c mid=%s) and erased the staged copy; slot free for a new pull",
             fstate_char(fs), midhx);

  // ---- broadcast our tiny beacon so peers discover us. If not already serving, set up flash-backed
  //      self-serve first (so we're a real, fetchable source of our own running firmware). ----
  } else if (is_cmd(a, "boot|guard", &rest)) {
    // ESP32 boot guard: show the trial state; `ok` confirms the running update now, `rollback` returns to
    // the previous slot (restarts). Works over remote admin, so a misbehaving update can be undone remotely.
    while (*rest == ' ') rest++;
    if (strncmp(rest, "ok", 2) == 0) {
      strcpy(reply, bootguard_confirm() ? "boot guard: update confirmed" : "boot guard: nothing to confirm");
    } else if (strncmp(rest, "rollback", 8) == 0) {
      if (!bootguard_rollback()) strcpy(reply, "boot guard: rollback not possible (no previous slot)");
      // on success the device restarts and never returns here
    } else if (strncmp(rest, "clear", 5) == 0) {
      // forget an update that was rolled back / refused here, so autofetch may take it again
      bool had = bootguard_forget();
      uint8_t staged[4];
      if (ota_failed_install(c, staged)) { c.fetch_store.discard(); had = true; }   // nRF52: the staged copy is the mark
      if (c.manager.blocked_any()) had = true;
      c.manager.set_blocked_mid(nullptr);
      if (had) c.manager.set_autofetch(c.manager.autofetch());                      // ask the known sources again now
      strcpy(reply, had ? "OK forgotten: autofetch may take that update again" : "nothing to forget");
    } else {
      bootguard_status(reply, 160);
    }
  } else if (is_cmd(a, "announce|adv", &rest)) {
    if (!c.serving) c.serving = ota_serve_self(c, 0);
    c.manager.announce();
    sprintf(reply, "OK beacon sent (serving=%s)", !c.serving ? "nothing" : c.manager.serve_full() ? "self fw" : "deltas only");

  // ---- running firmware identity (compare against a delta's base_hash) ----
  } else if (is_cmd(a, "self|id", &rest)) {
    SelfFwInfo fi;
    if (!ota_self_firmware(fi) || !fi.valid) { strcpy(reply, "ERR no EndF (firmware lacks the trailer?)"); return true; }
    char hx[17]; mesh::Utils::toHex(hx, fi.body_hash, 8);
    int n = snprintf(reply, 160, "self body=%u image=%u base_hash=%s", (unsigned)fi.body_len, (unsigned)fi.image_len, hx);
#if defined(NRF52_PLATFORM)
    // nRF52 applies via the bootloader, so surface whether THIS device's bootloader can (delta install gate)
    const OtaBlCaps& bl = c.bootloaderCaps();   // cached (flash scanned once)
    // max delta = room between the apply workspace end and the staging ceiling (low 53248 B, high 155648 B)
    const uint32_t top = mota_nrf52_stage_top(), ws = mota_nrf52_app_base() + MOTA_NRF52_INPLACE_MEMORY;
    if (bl.present && bl.board[0])   // a marker with version + board (bootloaders that install bootloader images)
    {
      // terse: with a release number and a long board name this just fits the 160-byte reply
      char v[OTA_BL_VERSION_STR];
      n += snprintf(reply + n, 160 - n, " | bootloader %s %s", ota_bl_version_str(bl, v), bl.board);
    }
    if (bl.present) snprintf(reply + n, 160 - n, "%s abi=%u codecs=0x%x%s, max delta %uB",
                             bl.board[0] ? ":" : " | bootloader: apply OK", bl.apply_abi, bl.codec_mask,
                             bl.foreign ? ", other OTAFIX fork: plain deltas only"
                             : (bl.features & MOTA_BL_FEAT_JOURNAL) ? ", power-safe" : ", NOT power-safe",
                             (unsigned)(top > ws ? top - ws : 0));
    else            snprintf(reply + n, 160 - n, " | bootloader: NO mota-apply support (delta install will refuse)");
#endif

  } else if (is_cmd(a, "install|apply|applydelta", &rest)) {
    // Apply the fetched update. Destructive (reflashes + reboots) and GATED, not interactive (no "type
    // yes" round-trip — unreliable over LoRa): refuse unless the fetch is COMPLETE, then the apply path
    // validates in order (payload hash -> built-for-this-firmware -> signature/trust) and returns the
    // FIRST failing gate, so the operator knows exactly why it refused; it proceeds only if all pass.
    if (c.manager.hosting()) {
      strcpy(reply, "ERR the staged .mota is hosted for other nodes (`ota host drop` first)"); return true;
    }
    if (c.manager.fetchState() != OtaManager::COMPLETE || c.fetch_store.staged_size() == 0) {
      sprintf(reply, "ERR no complete update fetched (fetch=%c %u/%u)",
              fstate_char(c.manager.fetchState()), (unsigned)c.manager.blocksHave(),
              (unsigned)c.manager.blocksTotal());
      return true;
    }
    if (c.apply_pending || c.install_requested) { strcpy(reply, "ERR busy applying"); return true; }
    // Not applied here: this handler may run deep inside packet reception (remote admin over LoRa), where the
    // verification overflowed the loop task's stack on nRF52. Mesh::loop() runs apply_fetched() from the top
    // of the loop instead (like auto-install), then reboots once this reply has been transmitted. A refusal
    // shows in `ota status` ("refused: ...").
    c.last_refusal[0] = 0;
    c.install_force = strncmp(rest, "force", 5) == 0 && (rest[5] == 0 || rest[5] == ' ');   // older bootloader too
    c.install_requested = true;
    char midhx[9]; mesh::Utils::toHex(midhx, c.manager.fetchManifestId(), 4);
    snprintf(reply, 160, "OK installing %s: verifying, then rebooting to apply (if refused: `ota status` says why)",
             midhx);

  // ---- the delta that produced the running firmware, still offered to neighbours on the old one ----
  } else if (is_cmd(a, "prev", &rest)) {
    if (strncmp(rest, "off", 3) == 0 && (rest[3] == 0 || rest[3] == ' ')) {
      const bool was = c.tail_src.active();
      c.prev_off = true;                                   // also when it has not been opened yet (boot guard trial)
      c.tail_src.close(); c.tail_why = "off";
      c.manager.set_static_source(nullptr);
      if (was) c.manager.announce();                       // our set changed: neighbours ask for the new list
      strcpy(reply, was ? "OK prev-delta no longer offered (until reboot)" : "OK prev-delta stays off until reboot");
    } else if (*rest) {
      strcpy(reply, "usage: ota prev [off]");
    } else if (c.tail_src.active()) {
      char tm[9]; mesh::Utils::toHex(tm, c.tail_src.mid(), 4);
      snprintf(reply, 160, "prev-delta: offering %s (%u blocks). `ota prev off` stops it until reboot", tm,
               (unsigned)c.tail_src.desc().block_count);
    } else {
      snprintf(reply, 160, "prev-delta: none (%s)", c.prev_off ? "off until reboot" : c.tail_why ? c.tail_why : "not checked yet");
    }

  // ---- external folder relay: advertise + serve `.mota` from a host daemon over the seeder UART, so the
  //      node hosts MANY images (any architecture) it doesn't hold in flash. Trustless (fetchers verify). --
  } else if (is_cmd(a, "folder|fold", &rest)) {
    const char* p = rest;
    if (strncmp(p, "on", 2) == 0) {
#if defined(OTA_FOLDER_SERIAL)
      if (!c.serving) c.serving = ota_serve_self(c, 0);   // keep serving our own fw alongside the folder
      char m2[120]; c.attach_folder(m2, sizeof(m2)); c.manager.announce();
      strncpy(reply, m2, 159); reply[159] = 0;
#else
      strcpy(reply, "ERR not built with OTA_FOLDER_SERIAL (set the seeder UART in platformio.ini)");
#endif
    } else if (strncmp(p, "off", 3) == 0) {
      c.detach_folder(); c.manager.announce();
      strcpy(reply, "OK folder detached (still serving own fw)");
    } else {                                              // status + list served entries (* = our own fw)
      int n = snprintf(reply, 159, "folder=%s serving=%u:", c.folder_active ? "on" : "off",
                       (unsigned)c.manager.servedCount());
      for (uint8_t i = 0; i < c.manager.servedCount() && n < 148; i++) {
        const OtaManager::ServeEntry* e = c.manager.servedEntry(i);
        if (!e) break;
        char midhx[9]; mesh::Utils::toHex(midhx, e->mid, 4);
        n += snprintf(reply + n, 159 - n, " %s%s/%08X", e->is_self ? "*" : "", midhx, (unsigned)e->target_id);
      }
    }

  // ---- policy config (persisted via NodePrefs). conservative defaults: autofetch/autoinstall off ----
  // ---- targeted update of ONE node: `ota update <mid8> [fetch]` here (admin consent: like pull + install),
  //      or `ota nudge <pubkey> <mid8> [fetch]` to ask a REMOTE node over the mesh (it acts only if it set
  //      `ota config push trusted` and the mota is signed by a key in its own allowlist) ----
  } else if (is_cmd(a, "update|upd", &rest)) {
    const char* p = rest; while (*p == ' ') p++;
    uint8_t mid[4];
    if (!hex_prefix(mid, 4, p) || (p[8] != 0 && p[8] != ' ')) {
      strcpy(reply, "usage: ota update <mid8> [fetch]   (fetch = download only; default installs when verified)"); return true; }
    bool install = strstr(p + 8, "fetch") == nullptr;
    if (c.apply_pending) { strcpy(reply, "ERR busy applying"); return true; }
    if (c.manager.host_state() == OtaManager::HOST_IMPORTING) {   // the store is being filled right now
      strcpy(reply, "ERR busy importing a hosted .mota (`ota host` shows progress; `ota host drop` cancels)"); return true; }
    if (bootguard_pending()) { strcpy(reply, TRIAL_ERR); return true; }
    for (uint8_t k = 0; k < c.manager.catalogCount(); k++) {
      const OtaManager::CatRow* h = c.manager.catalogRow(k);
      if (memcmp(h->mid, mid, 4) == 0 && !c.manager.oneshotTargetOk(h->target_id)) {
        strcpy(reply, "ERR that update is for another role or board (`ota get <#> flash` fetches it anyway)"); return true; }
    }
    c.manager.set_fetch_store(&c.fetch_store);
    if (!c.manager.oneshot(mid, install, false)) { strcpy(reply, "ERR could not start (no fetch store?)"); return true; }
    char midhx[9]; mesh::Utils::toHex(midhx, mid, 4);
    snprintf(reply, 160, "OK updating to mid=%s: fetching in the background%s — `ota status` for progress",
             midhx, install ? ", installs when verified" : " (download only)");
  } else if (is_cmd(a, "nudge", &rest)) {
    const char* p = rest; while (*p == ' ') p++;
    char pubhex[65] = {0}; int i = 0;
    while (p[i] && p[i] != ' ' && i < 64) { pubhex[i] = p[i]; i++; }
    const char* q = p + i; while (*q == ' ') q++;
    uint8_t pub[OTA_NUDGE_PREFIX], mid[4];
    // the key token may be the full 64-char pubkey or any prefix of >= 12 hex chars; only 6 bytes go on air
    bool key_hex = i >= 2 * OTA_NUDGE_PREFIX;
    for (int k = 0; k < i && key_hex; k++) key_hex = isxdigit((unsigned char)pubhex[k]);
    if (!key_hex || !hex_prefix(pub, OTA_NUDGE_PREFIX, pubhex)
        || !hex_prefix(mid, 4, q) || (q[8] != 0 && q[8] != ' ')) {
      strcpy(reply, "usage: ota nudge <node-pubkey hex, >=12 chars> <mid8> [fetch]"); return true; }
    bool install = strstr(q + 8, "fetch") == nullptr;
    c.manager.send_nudge(pub, mid, install);
    char midhx[9]; mesh::Utils::toHex(midhx, mid, 4);
    char pfx[13]; mesh::Utils::toHex(pfx, pub, OTA_NUDGE_PREFIX);
    snprintf(reply, 160, "OK nudged %s -> mid=%s (%s). It acts only if it set `ota config push trusted` + trusts the signer",
             pfx, midhx, install ? "fetch+install" : "fetch");
  // ---- hosting: keep a .mota from the attached folder (e.g. the OTA Push page) on THIS node and serve it to
  //      the mesh as its origin, so the computer can be unplugged. `ota host nudge <pub> [fetch]` makes this
  //      node keep nudging that node. The mota must be signed by a key in our allowlist. ----
  } else if (is_cmd(a, "host", &rest)) {
    const char* p = rest; while (*p == ' ') p++;
    char midhx[9]; mesh::Utils::toHex(midhx, c.manager.host_mid(), 4);
    uint8_t mid[4];
    if (*p == 0) {                                          // status
      OtaManager::HostState hs = c.manager.host_state();
      if (hs == OtaManager::HOST_IMPORTING) {
        unsigned got = (unsigned)c.manager.host_copied(), tot = (unsigned)c.manager.host_total();
        snprintf(reply, 160, "host: importing mid=%s %u/%u B (%u%%) from the folder — keep it connected",
                 midhx, got, tot, tot ? (unsigned)((uint64_t)got * 100 / tot) : 0);
      } else if (hs == OtaManager::HOST_ACTIVE) {
        int n = snprintf(reply, 160, "host: serving mid=%s (%u blocks)%s", midhx, (unsigned)c.manager.blocksTotal(),
                         c.manager.host_fetched_recently() ? ", being fetched" : "");
        for (uint8_t i = 0; i < c.manager.host_nudge_count() && n < 130; i++) {
          const OtaManager::HostNudge* t = c.manager.host_nudge(i);
          char pfx[13]; mesh::Utils::toHex(pfx, t->prefix, OTA_NUDGE_PREFIX);
          n += snprintf(reply + n, 160 - n, " | %s %u/%u", pfx, (unsigned)t->sent, (unsigned)OTA_HOST_NUDGE_TRIES);
        }
      } else {
        static const char* const why[] = { "", "dropped", "store reused (own update / ota drop)",
                                           "copy from the folder failed", "verification failed" };
        OtaManager::HostEnd e = c.manager.host_end();
        if (e == OtaManager::HOST_END_NONE) strcpy(reply, "host: not hosting. `ota host <mid8>` keeps a .mota from the folder");
        else snprintf(reply, 160, "host: not hosting (last mid=%s: %s)", midhx, why[e]);
      }
    } else if (is_cmd(p, "drop|stop|off", &rest)) {
      c.manager.host_drop();
      if (c.host_set()) { memset(c.host_mid, 0, 4); c.config_dirty = true; }
      strcpy(reply, "OK not hosting any more");
    } else if (is_cmd(p, "nudge", &rest)) {
      const char* q = rest; while (*q == ' ') q++;
      if (strncmp(q, "clear", 5) == 0) { c.manager.host_nudge_clear(); strcpy(reply, "OK host nudges cleared"); return true; }
      char pubhex[65] = {0}; int i = 0;
      while (q[i] && q[i] != ' ' && i < 64) { pubhex[i] = q[i]; i++; }
      uint8_t pub[OTA_NUDGE_PREFIX];
      bool key_hex = i >= 2 * OTA_NUDGE_PREFIX;
      for (int k = 0; k < i && key_hex; k++) key_hex = isxdigit((unsigned char)pubhex[k]);
      if (!key_hex || !hex_prefix(pub, OTA_NUDGE_PREFIX, pubhex)) {
        strcpy(reply, "usage: ota host nudge <node-pubkey hex, >=12 chars> [fetch] | ota host nudge clear"); return true; }
      if (c.manager.host_state() == OtaManager::HOST_NONE) { strcpy(reply, "ERR not hosting (`ota host <mid8>` first)"); return true; }
      bool install = strstr(q + i, "fetch") == nullptr;
      if (!c.manager.host_nudge_add(pub, install)) { strcpy(reply, "ERR nudge list full (`ota host nudge clear`)"); return true; }
      char pfx[13]; mesh::Utils::toHex(pfx, pub, OTA_NUDGE_PREFIX);
      snprintf(reply, 160, "OK this node nudges %s (%s) up to %u times, %us apart, once it is hosting", pfx,
               install ? "fetch+install" : "fetch", (unsigned)OTA_HOST_NUDGE_TRIES, (unsigned)(OTA_HOST_NUDGE_INTERVAL_MS / 1000));
    } else if (hex_prefix(mid, 4, p) && (p[8] == 0 || p[8] == ' ')) {
      if (c.apply_pending) { strcpy(reply, "ERR busy applying"); return true; }
      c.manager.set_fetch_store(&c.fetch_store);
      const char* err = nullptr;
      c.last_refusal[0] = 0;                                  // the trust gate writes its exact reason here
      if (!c.manager.host_import(mid, &err)) {
        snprintf(reply, 160, "ERR %s%s%s", err ? err : "cannot host", c.last_refusal[0] ? ": " : "", c.last_refusal);
        c.last_refusal[0] = 0; return true;
      }
      memcpy(c.host_mid, mid, 4); c.config_dirty = true;     // re-served after a reboot once verified
      mesh::Utils::toHex(midhx, mid, 4);
      snprintf(reply, 160, "OK importing mid=%s (%u B) from the folder; `ota host` shows progress", midhx,
               (unsigned)c.manager.host_total());
    } else {
      strcpy(reply, "usage: ota host [<mid8> | nudge <pub> [fetch] | nudge clear | drop]");
    }
  } else if (is_cmd(a, "config|cfg|set", &rest)) {
    const char* p = rest;
    if (strncmp(p, "push ", 5) == 0) {                  // accept OTA_NUDGE (targeted update) from the mesh
      const char* v = p + 5;
      uint8_t pol = strncmp(v, "trusted", 7) == 0 ? OtaManager::PUSH_TRUSTED
                  : strncmp(v, "off", 3) == 0     ? OtaManager::PUSH_OFF : 0xFF;
      if (pol == 0xFF) { strcpy(reply, "ERR usage: ota config push <off|trusted>"); return true; }
      c.manager.set_push(pol); c.config_dirty = true;
      strcpy(reply, pol == OtaManager::PUSH_TRUSTED
             ? "OK push=trusted (saved): a nudge may fetch+install updates SIGNED by a key in `ota key`"
             : "OK push=off (saved): nudges are ignored");
    } else if (strncmp(p, "autofetch ", 10) == 0) {
      const char* v = p + 10;
      uint8_t pol = strncmp(v, "any", 3) == 0    ? OtaManager::AUTOFETCH_ANY
                  : strncmp(v, "signed", 6) == 0 ? OtaManager::AUTOFETCH_SIGNED
                  : strncmp(v, "off", 3) == 0    ? OtaManager::AUTOFETCH_OFF : 0xFF;
      if (pol == 0xFF) { strcpy(reply, "ERR usage: ota config autofetch <off|any|signed>"); return true; }
      c.manager.set_autofetch(pol); c.config_dirty = true; strcpy(reply, "OK autofetch updated (saved)");
    } else if (strncmp(p, "autoinstall ", 12) == 0) {
      const char* v = p + 12;
      uint8_t pol = strncmp(v, "trusted", 7) == 0 ? OtaContext::AUTOINSTALL_TRUSTED
                  : strncmp(v, "off", 3) == 0     ? OtaContext::AUTOINSTALL_OFF : 0xFF;
      if (pol == 0xFF) { strcpy(reply, "ERR usage: ota config autoinstall <off|trusted>"); return true; }
      c.autoinstall = pol; c.config_dirty = true; strcpy(reply, "OK autoinstall updated (saved)");
    } else if (strncmp(p, "checkpoint ", 11) == 0) {    // resume checkpoint cadence (blocks; 0=never)
      long n = atol(p + 11);
      if (n < 0 || n > 4096) { strcpy(reply, "ERR usage: ota config checkpoint <0..4096>  (blocks; 0=never)"); return true; }
      c.manager.set_checkpoint_blocks((uint16_t)n); c.config_dirty = true;
      sprintf(reply, "OK checkpoint every %ld blocks (saved)%s", n, n == 0 ? " — periodic resume disabled" : "");
    } else if (strncmp(p, "advert ", 7) == 0) {         // beacon re-advertise cadence (minutes; 0=disable)
      long m = atol(p + 7);
      if (m < 0 || m > 10080) { strcpy(reply, "ERR usage: ota config advert <0..10080>  (minutes; 0=disable)"); return true; }
      c.manager.set_advert_mins((uint16_t)m); c.config_dirty = true;
      sprintf(reply, "OK re-advertise every %ld min (saved)%s", m, m == 0 ? " — periodic advert disabled" : "");
    } else if (strncmp(p, "hops ", 5) == 0) {           // OTA flood reach in hops (0 = direct only)
      long h = atol(p + 5);
      if (h < 0 || h > 8) { strcpy(reply, "ERR usage: ota config hops <0..8>  (hops; 0 = direct only)"); return true; }
      c.manager.set_max_hops((uint8_t)h); c.config_dirty = true;
      sprintf(reply, "OK OTA reach = %ld hop%s (saved)%s", h, h == 1 ? "" : "s", h == 0 ? " — direct only" : "");
    } else if (strncmp(p, "serve ", 6) == 0) {          // offer full images (own fw) or deltas only
      const char* v = p + 6;
      int on = strncmp(v, "all", 3) == 0 ? 1 : strncmp(v, "delta", 5) == 0 ? 0 : -1;
      if (on < 0) { strcpy(reply, "ERR usage: ota config serve <all|delta>"); return true; }
      c.manager.set_serve_full(on == 1); c.config_dirty = true; c.manager.announce();
      strcpy(reply, on ? "OK serve=all (saved): own firmware (full image) and deltas are offered"
                       : "OK serve=delta (saved): only deltas are offered (not this node's full image)");
    } else if (strncmp(p, "airtime", 7) == 0 && (p[7] == 0 || p[7] == ' ')) {   // OTA share of the duty budget
      const char* v = p + 7; while (*v == ' ') v++;
      if (*v) {
        long pc = strncmp(v, "off", 3) == 0 ? 0 : (*v >= '0' && *v <= '9') ? atol(v) : -1;
        if (pc < 0 || pc > 100) { strcpy(reply, "ERR usage: ota config airtime <1..100>|off  (% of this node's duty budget)"); return true; }
        c.air.pct = (uint8_t)pc; c.air.reset(); c.config_dirty = true;
      }
      uint32_t now = millis();
      unsigned duty = (unsigned)(c.air.duty * 100.0f + 0.5f);
      unsigned per_h = (unsigned)((uint64_t)c.air.cap_ms() * 3600000ULL / (c.air.window_ms ? c.air.window_ms : 1) / 1000);
      if (c.air.limited())
        snprintf(reply, 160, "%sota airtime: %u%% of duty %u%% = %u s/h | left %lu of %lu s | OTA TX since boot %lu s",
                 *v ? "OK (saved) " : "", (unsigned)c.air.pct, duty, per_h,
                 (unsigned long)(c.air.avail_ms(now) / 1000), (unsigned long)(c.air.bucket_ms() / 1000), (unsigned long)(c.air.used_ms() / 1000));
      else
        snprintf(reply, 160, "%sota airtime: off (only the node's duty %u%%) | OTA TX since boot %lu s",
                 *v ? "OK (saved) " : "", duty, (unsigned long)(c.air.used_ms() / 1000));
    } else if (strncmp(p, "fastlane", 8) == 0 && (p[8] == 0 || p[8] == ' ')) {   // faster side channel
      const char* v = p + 8; while (*v == ' ') v++;
      OtaFastLane& fl = c.fastlane;
      if (strncmp(v, "log", 3) == 0 && (v[3] == 0 || v[3] == ' ')) {   // timeline of the last attempt (debugging)
        long pg = strtol(v + 3, nullptr, 10);
        fl.format_log(reply, 160, (uint8_t)(pg < 1 ? 1 : pg > 255 ? 255 : pg), millis());
        return true;
      }
      if (strncmp(v, "airtime", 7) == 0 && (v[7] == 0 || v[7] == ' ')) {   // OTA share while on the lane
        const char* w = v + 7; while (*w == ' ') w++;
        if (*w) {
          long pc = (*w >= '0' && *w <= '9') ? atol(w) : -1;
          if (pc < 1 || pc > 100) { strcpy(reply, "ERR usage: ota config fastlane airtime <1..100>  (% of this node's duty budget)"); return true; }
          c.lane_air.pct = (uint8_t)pc; c.lane_air.reset(); c.config_dirty = true;
        }
        unsigned duty = (unsigned)(c.lane_air.duty * 100.0f + 0.5f);
        if (c.lane_limited())
          snprintf(reply, 160, "%sfastlane airtime: %u%% of duty %u%% = %lu s/h | left %lu s", *w ? "OK (saved) " : "",
                   (unsigned)c.lane_air.pct, duty,
                   (unsigned long)((uint64_t)c.lane_air.cap_ms() * 3600ULL / (c.lane_air.window_ms ? c.lane_air.window_ms : 1)),
                   (unsigned long)(c.lane_air.avail_ms(millis()) / 1000));
        else
          snprintf(reply, 160, "%sfastlane airtime: 100%% (only the node's duty %u%%)", *w ? "OK (saved) " : "", duty);
        return true;
      }
      if (*v) {
        if (strncmp(v, "off", 3) == 0) {
          fl.abort(millis()); fl.preset = FastLanePreset(); c.config_dirty = true;
        } else {
          char* e = nullptr;
          double f = strtod(v, &e), bw = e ? strtod(e, &e) : 0;
          long sf = e ? strtol(e, &e, 10) : 0, cr = e ? strtol(e, &e, 10) : 0;
          FastLanePreset np;
          np.freq_khz = (uint32_t)(f * 1000.0 + 0.5); np.bw_hz = (uint32_t)(bw * 1000.0 + 0.5);
          np.sf = (uint8_t)sf; np.cr = (uint8_t)cr;
          if (!np.valid()) {
            strcpy(reply, "ERR usage: ota config fastlane <MHz> <kHz> <sf 5-12> <cr 5-8> | off  (EU: 869.475 125 7 5)");
            return true;
          }
          fl.abort(millis()); fl.preset = np; c.config_dirty = true;
        }
      }
      if (!fl.preset.active()) {
        snprintf(reply, 160, "%sota fastlane: off%s", *v ? "OK (saved) " : "",
                 fl.supported ? "" : " (this node type cannot switch its radio)");
      } else {
        const FastLanePreset& q = fl.preset;
        char bws[12];
        if (q.bw_hz % 1000) snprintf(bws, sizeof bws, "%lu.%lu", (unsigned long)(q.bw_hz / 1000), (unsigned long)(q.bw_hz % 1000 / 100));
        else snprintf(bws, sizeof bws, "%lu", (unsigned long)(q.bw_hz / 1000));
        int n = snprintf(reply, 160, "%sota fastlane: %lu.%03lu MHz/%s kHz/SF%u/CR%u [%04x]%s%s%s",
                 *v ? "OK (saved) " : "", (unsigned long)(q.freq_khz / 1000), (unsigned long)(q.freq_khz % 1000),
                 bws, (unsigned)q.sf, (unsigned)q.cr, (unsigned)q.tag(),
                 fl.supported ? "" : " (this node type cannot switch its radio)",
                 fl.state() != OtaFastLane::IDLE ? " | now: " : (fl.last_result()[0] ? " | last: " : ""),
                 fl.state() != OtaFastLane::IDLE ? fl_state_word(fl.state()) : fl.last_result());
        // handshake messages heard since boot (req offer go ack ping pong): shows which side misses what
        if (n > 0 && n < 116)
          snprintf(reply + n, 160 - n, " | heard r%u o%u g%u a%u p%u q%u d%u",
                   fl.rx_count(OTA_FL_REQ), fl.rx_count(OTA_FL_OFFER), fl.rx_count(OTA_FL_GO),
                   fl.rx_count(OTA_FL_ACK), fl.rx_count(OTA_FL_PING), fl.rx_count(OTA_FL_PONG),
                   fl.rx_count(OTA_FL_DONE));
      }
    } else if (strncmp(p, "region", 6) == 0 && (p[6] == 0 || p[6] == ' ')) {   // flood scope of sent OTA
      const char* v = p + 6; while (*v == ' ') v++;
      if (*v == 0) {
        if (c.region.active()) snprintf(reply, 160, "ota region: #%s (OTA floods from this node are scoped)", c.region.name);
        else strcpy(reply, "ota region: * (unscoped). Set: ota config region <name> | *");
        return true;
      }
      if (*v == '$') { strcpy(reply, "ERR private ($) regions are not supported for OTA; use a public region name"); return true; }
      if (!c.region.set(v)) { strcpy(reply, "ERR usage: ota config region <name> | *   (name: letters, digits, '-')"); return true; }
      c.config_dirty = true; c.manager.announce();
      if (c.region.active()) snprintf(reply, 160, "OK region=#%s (saved): OTA floods sent from here carry this scope", c.region.name);
      else strcpy(reply, "OK region=* (saved): OTA floods are unscoped");
    } else {                                            // show current policy
      uint8_t af = c.manager.autofetch();
      int n = snprintf(reply, 160, "ota config: autofetch=%s autoinstall=%s push=%s serve=%s checkpoint=%u advert=%umin hops=%u keys=%u",
              af == OtaManager::AUTOFETCH_ANY ? "any" : af == OtaManager::AUTOFETCH_SIGNED ? "signed" : "off",
              c.autoinstall == OtaContext::AUTOINSTALL_TRUSTED ? "trusted" : "off",
              c.manager.push() == OtaManager::PUSH_TRUSTED ? "trusted" : "off",
              c.manager.serve_full() ? "all" : "delta",
              (unsigned)c.manager.checkpoint_blocks(), (unsigned)c.manager.advert_mins(),
              (unsigned)c.manager.max_hops(), (unsigned)c.allow.count());
      if (n > 0 && n < 160) n += snprintf(reply + n, 160 - n, c.air.limited() ? " air=%u%%" : " air=off",
                                          (unsigned)c.air.pct);
      if (n > 0 && n < 160) snprintf(reply + n, 160 - n, " region=%s%s", c.region.active() ? "#" : "",
                                     c.region.active() ? c.region.name : "*");
    }

  // ---- trusted signer allowlist (security config; persisted): `ota key add|rm <hex>` / `ota key` lists ----
  } else if (is_cmd(a, "key|keys", &rest)) {
    const char* p = rest;
    if (strncmp(p, "add ", 4) == 0) {
      uint8_t pub[32];
      if (mesh::Utils::fromHex(pub, 32, p + 4) && c.allow.add(pub)) { c.config_dirty = true; c.manager.trust_changed(); strcpy(reply, "OK key added (saved)"); }
      else strcpy(reply, "ERR key");
    } else if (strncmp(p, "rm ", 3) == 0 || strncmp(p, "remove ", 7) == 0) {
      uint8_t pub[32]; const char* h = p + (p[0] == 'r' && p[1] == 'm' ? 3 : 7);
      if (mesh::Utils::fromHex(pub, 32, h) && c.allow.remove(pub)) { c.config_dirty = true; c.manager.trust_changed(); strcpy(reply, "OK removed (saved)"); }
      else strcpy(reply, "ERR");
    } else {                                              // bare `ota key` (or `key list`) -> show them
      int n = snprintf(reply, 160, "trusted signer keys (%u):", (unsigned)c.allow.count());
      for (uint8_t i = 0; i < c.allow.count() && n < 140; i++) {
        char hx[17]; mesh::Utils::toHex(hx, c.allow.get(i), 8);
        n += snprintf(reply + n, 160 - n, " %s", hx);
      }
      if (c.allow.count() == 0) strcpy(reply, "no trusted signer keys yet (add one with `ota key add <hex>`)");
    }

  } else {
    strcpy(reply, "Unknown OTA command. Type `ota help`.");
  }
  return true;
}

// Raw / internal primitives (manual content load + low-level apply steps), under `ota dev ...`.
static bool handle_dev(const char* d, char* reply, OtaContext& c) {
  if (strncmp(d, "stage ", 6) == 0) {
    uint32_t sz = parse_u32(d + 6);
    if (sz == 0 || sz > OTA_SERVE_BUF_SIZE) { sprintf(reply, "ERR size 1..%u", OTA_SERVE_BUF_SIZE); }
    else if (!c.ensure_serve_buf()) { strcpy(reply, "ERR out of memory for the upload buffer"); }
    else { memset(c.serve_buf, 0xFF, sz); c.serve_expected = sz; c.serving = false;
           sprintf(reply, "OK stage %u bytes", (unsigned)sz); }

  } else if (strncmp(d, "recv ", 5) == 0) {
    const char* p = d + 5; uint32_t off = parse_u32(p);
    const char* hex = strchr(p, ' ');
    if (!hex) { strcpy(reply, "ERR usage: ota dev recv <off> <hex>"); return true; }
    hex++;
    int blen = (int)strlen(hex) / 2;
    uint8_t tmp[80];
    if (blen <= 0 || blen > (int)sizeof(tmp) || !mesh::Utils::fromHex(tmp, blen, hex)) strcpy(reply, "ERR hex");
    else if (off + blen > c.serve_expected) strcpy(reply, "ERR off>size (stage first)");
    else { memcpy(c.serve_buf + off, tmp, blen); sprintf(reply, "OK %d@%u", blen, (unsigned)off); }

  } else if (strncmp(d, "serve self", 10) == 0) {     // host our own running firmware, served from flash
    if (ota_serve_self(c, 0)) {
      c.serving = true;
      char midhx[9]; mesh::Utils::toHex(midhx, c.serve_self_manifest + MOTA_OFF_ROOT, 4);   // mid = root[0..4)
      uint32_t img = rd_u32le(c.serve_self_manifest + MOTA_OFF_IMAGE_SIZE);
      sprintf(reply, "OK serving self fw mid=%s (%u B, flash-backed) — peers can pull it", midhx, (unsigned)img);
    } else strcpy(reply, "ERR serve self (no EndF / image too big / OOM)");
  } else if (strncmp(d, "serve", 5) == 0) {
    if (!c.serve_buf || c.serve_expected == 0) { strcpy(reply, "ERR nothing staged (ota dev stage first)"); return true; }
    c.serving = c.manager.serve(c.serve_buf, c.serve_expected);
    if (!c.serving) { strcpy(reply, "ERR serve (bad .mota)"); return true; }
    VerifyResult r = ota_verify(c.serve_buf, c.serve_expected, c.allow);
    sprintf(reply, "OK serving | root=%d img=%d sig=%d trust=%d", r.root_ok, r.image_ok, r.sig_ok, r.trusted);

  } else if (strncmp(d, "resume", 6) == 0) {     // re-adopt a container already staged in flash (test/debug)
    bool ok = c.manager.resumeStaged(nullptr);
    sprintf(reply, "%s resume: sess=%c %u/%u", ok ? "OK" : "ERR", fstate_char(c.manager.fetchState()),
            (unsigned)c.manager.blocksHave(), (unsigned)c.manager.blocksTotal());

  } else if (strncmp(d, "announce", 8) == 0) {
    if (!c.serving) { strcpy(reply, "ERR not serving (ota dev serve first)"); return true; }
    c.manager.announce();
    strcpy(reply, "OK announced");

  } else if (strncmp(d, "verify", 6) == 0) {
    const uint8_t* buf; uint32_t len;
    if (c.manager.fetchState() == OtaManager::COMPLETE) { buf = c.fetch_store.data(); len = c.fetch_store.staged_size(); }
    else { buf = c.serve_buf; len = c.serve_expected; }
    if (len == 0 || !buf) { strcpy(reply, "ERR nothing to verify (flash-staged: applydelta verifies)"); return true; }
    VerifyResult r = ota_verify(buf, len, c.allow);
    sprintf(reply, "verify parsed=%d root=%d img=%d signed=%d sig=%d trust=%d | ok=%d auto=%d",
            r.parsed, r.root_ok, r.image_ok, r.is_signed, r.sig_ok, r.trusted, r.integrity_ok(), r.auto_appliable());

  } else if (strncmp(d, "want ", 5) == 0) {
    const char* p = d + 5; while (*p == ' ') p++;
    if (strncmp(p, "auto", 4) == 0) { c.manager.want(0); c.manager.want_mid(nullptr); strcpy(reply, "OK auto (own target only)"); }
    else { uint32_t t = (uint32_t)strtoul(p, nullptr, 16); c.manager.want(t); c.manager.want_mid(nullptr);
           sprintf(reply, "OK cross-target: will fetch %08X (you ensure HW compatible)", (unsigned)t); }

  } else if (strncmp(d, "apply", 5) == 0) {
    const char* sub = d + 5; while (*sub == ' ') sub++;
    if (strncmp(sub, "slot", 4) == 0) {
      uint32_t addr = 0, size = 0;
      if (ota_apply_slot_info(&addr, &size)) sprintf(reply, "inactive slot addr=0x%X size=%u", (unsigned)addr, (unsigned)size);
      else strcpy(reply, "ERR no A/B slot (apply unsupported on this build)");
    } else if (strncmp(sub, "manifest", 8) == 0) {
      if (c.serve_buf && c.serve_expected && ota_apply_set_manifest(c.serve_buf, c.serve_expected, c.allow, c.apply_st))
        sprintf(reply, "manifest ok img=%u sig=%d trust=%d", (unsigned)c.apply_st.image_size, c.apply_st.sig_ok, c.apply_st.trusted);
      else strcpy(reply, "ERR manifest parse / not full-image / unsupported");
    } else if (strncmp(sub, "verify", 6) == 0) {
      bool ok = ota_apply_verify_slot(c.apply_st);
      sprintf(reply, "slot image_hash %s (size=%u)", ok ? "MATCH" : "MISMATCH", (unsigned)c.apply_st.image_size);
    } else if (strncmp(sub, "commit", 6) == 0) {
      if (!c.apply_st.slot_ok) { strcpy(reply, "ERR run 'ota dev apply verify' first (slot must match)"); return true; }
      bootguard_arm(nullptr);             // trial the new slot (dev path: no manifest id)
      ota_apply_commit();                 // set boot partition + reboot; no return
      strcpy(reply, "ERR commit failed (no A/B slot?)");
    } else {
      strcpy(reply, "ERR ota dev apply (slot|manifest|verify|commit)");
    }

  } else if (strncmp(d, "clear", 5) == 0) {
    c.serve_expected = 0; c.serving = false; c.fetch_store.clear(); c.manager.reset_session();
    strcpy(reply, "OK cleared");

  } else {
    strcpy(reply, "ota dev: stage|recv|serve|announce|verify|want|apply slot|manifest|verify|commit|clear");
  }
  return true;
}

} // namespace ota
} // namespace mesh
