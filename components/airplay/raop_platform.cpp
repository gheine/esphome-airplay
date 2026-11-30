// Functions and globals the vendored RAOP code expects its host to provide.

#include "raop_platform.h"

#ifdef USE_ESP32

#include "esphome/components/airplay_raop/log_util.h"
#include "esphome/core/log.h"

#include <esp_heap_caps.h>
#include <esp_timer.h>

#include <cstdarg>
#include <cstdint>

namespace esphome::airplay {

static constexpr const char *RAOP_TAG = "airplay.raop";

static bool raop_task_stack_in_psram = false;

void set_raop_task_stack_in_psram(bool in_psram) { raop_task_stack_in_psram = in_psram; }

static constexpr log_level max_raop_log_level() {
#if ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_VERY_VERBOSE
  return lSDEBUG;
#elif ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_VERBOSE
  return lDEBUG;
#elif ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_DEBUG
  return lINFO;
#else
  return lWARN;
#endif
}

static int to_esphome_level(log_level level) {
  switch (level) {
    case lERROR:
      return ESPHOME_LOG_LEVEL_ERROR;
    case lWARN:
      return ESPHOME_LOG_LEVEL_WARN;
    case lINFO:
      // squeezelite logs every RTSP exchange at INFO, which is debug detail here
      return ESPHOME_LOG_LEVEL_DEBUG;
    case lDEBUG:
      return ESPHOME_LOG_LEVEL_VERBOSE;
    default:
      return ESPHOME_LOG_LEVEL_VERY_VERBOSE;
  }
}

}  // namespace esphome::airplay

extern "C" {

log_level raop_loglevel = esphome::airplay::max_raop_log_level();
log_level util_loglevel = esphome::airplay::max_raop_log_level();

void raop_log(log_level level, int line, const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  esphome::esp_log_vprintf_(esphome::airplay::to_esphome_level(level), esphome::airplay::RAOP_TAG, line, fmt, args);
  va_end(args);
}

uint32_t _gettime_ms_(void) { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

// The RTP context alone is about 18 KB per session, so it never takes internal RAM when PSRAM has room
void *raop_alloc_context(size_t size) {
  return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

void *raop_alloc_task_stack(size_t size) {
  if (esphome::airplay::raop_task_stack_in_psram) {
    return raop_alloc_context(size);
  }
  return heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}
}

#endif
