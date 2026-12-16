#pragma once

// Temporary install-path trace (build with -D OTA_TRACE). Each mark is flushed to the USB console at once,
// so the last line printed before a hang shows where it stopped. No-op without OTA_TRACE.
#if defined(OTA_TRACE) && defined(ARDUINO)
  #include <Arduino.h>
  namespace mesh { namespace ota {
    void ota_trace_note(const char* s);   // remember the last mark (read by the heartbeat task)
    void ota_trace_start();               // nRF52: start the heartbeat task (no-op elsewhere)
  } }
  #define OTA_MARK(s) do { const char* _m = (s); mesh::ota::ota_trace_note(_m); \
                           Serial.print("[otatrace] "); Serial.print(millis()); Serial.print(' '); \
                           Serial.println(_m); Serial.flush(); } while (0)
#else
  #define OTA_MARK(s) do { } while (0)
#endif
