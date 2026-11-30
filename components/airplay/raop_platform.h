#pragma once

#include "esphome/core/defines.h"

#ifdef USE_ESP32

namespace esphome::airplay {

/// Puts the RTSP and RTP task stacks into PSRAM.
void set_raop_task_stack_in_psram(bool in_psram);

}  // namespace esphome::airplay

#endif
