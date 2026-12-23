#pragma once

#include <Arduino.h>
#include "OtaSource.h"

// A MotaSource backed by a host "mota-seeder" daemon over a dedicated Stream (a spare UART / USB-UART).
// The device pulls catalog + bytes on demand (MotaSeederProto.h); the folder image is never held on the
// device — it streams through. Use a stream that is NOT the text-CLI console so the binary framing never
// collides with command/log text. Reads block on the Stream up to `timeout_ms` (OTA is lowest priority,
// so a serial round-trip's latency is acceptable; keep the daemon on a fast link).

// Dead-link detection. A host that stopped answering without detaching (browser tab closed, cable pulled, no
// `ota folder off`) used to cost a full timeout per transaction for as long as peers kept asking for a folder
// mota — several seconds of blocked main loop per block request. After MOTA_SEEDER_DEAD_FAILS unanswered
// transactions in a row and MOTA_SEEDER_DEAD_MS without any answer the source is `dead()`: transactions then
// fail at once, except one probe every MOTA_SEEDER_PROBE_MS so a host that comes back is noticed. A reply
// with an error status still counts as an answer.
#ifndef MOTA_SEEDER_DEAD_FAILS
#define MOTA_SEEDER_DEAD_FAILS 4
#endif
#ifndef MOTA_SEEDER_DEAD_MS
#define MOTA_SEEDER_DEAD_MS 5000UL
#endif
#ifndef MOTA_SEEDER_PROBE_MS
#define MOTA_SEEDER_PROBE_MS 15000UL
#endif

// An idle folder is checked too: without peers asking, a closed page or a pulled USB plug was never noticed and
// the folder stayed attached. After MOTA_SEEDER_IDLE_MS without a transaction keepalive() asks for the COUNT;
// unanswered, it asks again every MOTA_SEEDER_RETRY_MS until the source is dead() (about 45 s in all).
#ifndef MOTA_SEEDER_IDLE_MS
#define MOTA_SEEDER_IDLE_MS 30000UL
#endif
#ifndef MOTA_SEEDER_RETRY_MS
#define MOTA_SEEDER_RETRY_MS 2000UL
#endif

namespace mesh {
namespace ota {

class SerialMotaSource : public MotaSource {
public:
  explicit SerialMotaSource(Stream& io, uint32_t timeout_ms = 400) : _io(io), _to(timeout_ms) {}

  bool dead() const {
    return _fails >= MOTA_SEEDER_DEAD_FAILS && (uint32_t)(millis() - _last_ok_ms) >= MOTA_SEEDER_DEAD_MS;
  }
  void revive() { _fails = 0; _last_ok_ms = millis(); _last_probe_ms = millis(); }   // on (re)attach

  void keepalive();               // call every few seconds while attached

  uint8_t count() override;
  bool    describe(uint8_t idx, MotaDesc& out) override;
  bool    read(uint8_t idx, uint32_t off, uint8_t* buf, uint32_t len) override;

private:
  // Send a request (op+args) and read its response header; on OK, `payload` (if non-null) receives
  // `payload_len` bytes. Returns true iff a well-formed OK response for `op` arrived in time.
  bool txn(uint8_t op, const uint8_t* args, uint8_t arglen, uint8_t* payload, uint32_t payload_len);
  bool txnRaw(uint8_t op, const uint8_t* args, uint8_t arglen, uint8_t* payload, uint32_t payload_len);
  bool readByteT(uint8_t& b);          // one byte within the timeout
  bool readExact(uint8_t* b, uint32_t n);

  Stream&  _io;
  uint32_t _to;
  uint8_t  _fails = 0;            // consecutive transactions without a well-formed reply
  bool     _answered = false;     // the last txnRaw got a well-formed reply (OK or error status)
  uint32_t _last_ok_ms = 0;       // last well-formed reply
  uint32_t _last_probe_ms = 0;    // last transaction attempted while dead
};

} // namespace ota
} // namespace mesh
