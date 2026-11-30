#pragma once

#include "esphome/core/defines.h"

#ifdef USE_ESP32

#include "esphome/core/component.h"
#include "esphome/core/static_task.h"

#include <atomic>
#include <cstdint>

namespace esphome::airplay {

enum class DacpCommand : uint8_t { NONE, PLAY, PAUSE, NEXT, PREVIOUS };

/// The DACP server of a sender, as announced in its DACP-ID and Active-Remote headers.
struct DacpRemote {
  /// Keeps only well-formed values (hex DACP-ID, decimal Active-Remote); anything else leaves the remote unusable.
  void assign(const char *dacp_id, const char *active_remote, uint32_t address);
  bool is_valid() const { return this->dacp_id[0] != '\0' && this->active_remote[0] != '\0'; }

  char dacp_id[17]{};
  char active_remote[11]{};
  uint32_t address{0};  // network byte order
  uint16_t port{0};
};

/// Sends play, pause, next and previous to the AirPlay sender. Each request (the port lookup, or a command) runs on
/// a short-lived task, so the stack exists only while DACP is in use and the main loop never blocks on the network.
class DacpClient {
 public:
  explicit DacpClient(Component *parent) : parent_(parent) {}

  void set_task_stack_in_psram(bool in_psram) { this->task_stack_in_psram_ = in_psram; }

  /// Main loop. Replaces the remote of the previous session, drops a command for it that has not started yet, and
  /// looks up the port in the background. The remote stays until then, so a command sent as a session ends still
  /// reaches its sender.
  void set_remote(const DacpRemote &remote);
  /// Main loop. Returns false when the sender offers no remote control.
  bool send(DacpCommand command);
  /// Main loop. Frees a finished request and starts the next one. Returns true while it needs to run again.
  bool loop();
  /// Main loop. True when no request is running or waiting.
  bool is_idle() const {
    return !this->task_.is_created() && this->pending_command_ == DacpCommand::NONE && !this->lookup_needed_;
  }

 protected:
  static void request_task(void *params);
  void run_request_();
  void start_request_();
  bool lookup_port_();
  bool send_command_();

  Component *parent_;
  StaticTask task_;
  bool task_stack_in_psram_{false};

  // Main loop only
  DacpRemote remote_;
  uint32_t generation_{0};
  bool lookup_needed_{false};
  DacpCommand pending_command_{DacpCommand::NONE};

  // Written by the main loop before the task starts, then owned by the task until request_done_
  DacpRemote request_;
  DacpCommand request_command_{DacpCommand::NONE};
  uint32_t request_generation_{0};
  std::atomic<bool> request_done_{false};
};

}  // namespace esphome::airplay

#endif
