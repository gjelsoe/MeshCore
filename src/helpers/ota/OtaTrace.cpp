#include "OtaTrace.h"

#if defined(OTA_TRACE) && defined(ARDUINO)
#include "OtaContext.h"
#include <string.h>

namespace mesh {
namespace ota {

static char s_last[64] = "";   // copy of the last OTA_MARK text (marks are often stack buffers)

void ota_trace_note(const char* s) {
  strncpy(s_last, s ? s : "", sizeof s_last - 1);
  s_last[sizeof s_last - 1] = 0;
}

#if defined(NRF52_PLATFORM)
// Heartbeat from its own FreeRTOS task, once a second while an apply-reboot is pending. It tells the two
// kinds of "hang" apart: heartbeats keep coming -> only the loop task is blocked (and the last mark says
// where); heartbeats stop too -> the CPU is stuck lower down (HardFault, interrupt storm, critical section).
static void hb_task(void*) {
  uint32_t n = 0;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(1000));
    if (!ota_ctx().apply_pending) continue;
    Serial.print("[otahb] "); Serial.print(millis()); Serial.print(" #"); Serial.print(++n);
    Serial.print(" last: "); Serial.println(s_last);
    Serial.flush();
  }
}

void ota_trace_start() {
  static bool started = false;
  if (started) return;
  started = true;
  xTaskCreate(hb_task, "otahb", 512, nullptr, TASK_PRIO_NORMAL, nullptr);
}
#else
void ota_trace_start() { }
#endif

} // namespace ota
} // namespace mesh
#endif
