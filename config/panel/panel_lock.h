#pragma once
// Shared recursive lock between the ESPHome main loop / web / HA callbacks and
// the canvas UI task. On host builds (simulator) it compiles to a no-op.
#include <cstdint>

#ifdef USE_ESP32
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

namespace panel_sync {
inline SemaphoreHandle_t mutex() {
  static SemaphoreHandle_t h = xSemaphoreCreateRecursiveMutex();
  return h;
}
struct Guard {
  Guard() {
    auto h = mutex();
    if (h != nullptr) xSemaphoreTakeRecursive(h, portMAX_DELAY);
  }
  ~Guard() {
    auto h = mutex();
    if (h != nullptr) xSemaphoreGiveRecursive(h);
  }
  Guard(const Guard &) = delete;
  Guard &operator=(const Guard &) = delete;
};
}  // namespace panel_sync
#else
namespace panel_sync {
struct Guard {
  Guard() {}
  ~Guard() {}
  Guard(const Guard &) = delete;
  Guard &operator=(const Guard &) = delete;
};
}  // namespace panel_sync
#endif
