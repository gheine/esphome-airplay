#include "dacp_client.h"

#ifdef USE_ESP32

#include "esphome/core/log.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <mdns.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>

namespace esphome::airplay {

ESPHOME_LOG_TAG(TAG, "airplay.dacp");

static constexpr uint32_t TASK_STACK_SIZE = 4096;
static constexpr UBaseType_t TASK_PRIORITY = 3;
static constexpr uint32_t LOOKUP_TIMEOUT_MS = 2000;
static constexpr size_t LOOKUP_MAX_RESULTS = 16;
static constexpr uint32_t SOCKET_TIMEOUT_MS = 2000;
static constexpr char INSTANCE_PREFIX[] = "iTunes_Ctrl_";

template<size_t N> static void copy_token(char (&dest)[N], const char *src, int (*is_valid)(int)) {
  dest[0] = '\0';
  if (src == nullptr) {
    return;
  }
  const size_t length = strnlen(src, N);
  if (length == 0 || length == N) {
    return;
  }
  for (size_t i = 0; i < length; i++) {
    if (!is_valid(static_cast<unsigned char>(src[i]))) {
      return;
    }
  }
  std::memcpy(dest, src, length + 1);
}

void DacpRemote::assign(const char *dacp_id, const char *active_remote, uint32_t address) {
  copy_token(this->dacp_id, dacp_id, isxdigit);
  copy_token(this->active_remote, active_remote, isdigit);
  this->address = address;
  this->port = 0;
}

static const char *command_path(DacpCommand command) {
  switch (command) {
    case DacpCommand::PLAY:
      return "play";
    case DacpCommand::PAUSE:
      return "pause";
    case DacpCommand::NEXT:
      return "nextitem";
    case DacpCommand::PREVIOUS:
      return "previtem";
    default:
      return nullptr;
  }
}

void DacpClient::set_remote(const DacpRemote &remote) {
  this->generation_++;
  this->remote_ = remote;
  this->lookup_needed_ = remote.is_valid();
  this->pending_command_ = DacpCommand::NONE;
  this->start_request_();
}

bool DacpClient::send(DacpCommand command) {
  if (!this->remote_.is_valid()) {
    return false;
  }
  // A newer command replaces one that is still waiting for the running request
  this->pending_command_ = command;
  this->start_request_();
  return true;
}

bool DacpClient::loop() {
  if (!this->task_.is_created() || !this->request_done_.load(std::memory_order_acquire)) {
    return false;
  }
  // The task has parked itself, but may still be switching out on the other core
  if (!this->task_.deallocate()) {
    return true;
  }
  if (this->request_generation_ == this->generation_) {
    this->remote_.port = this->request_.port;
  }
  this->start_request_();
  return false;
}

void DacpClient::start_request_() {
  if (this->task_.is_created() || (this->pending_command_ == DacpCommand::NONE && !this->lookup_needed_)) {
    return;
  }
  this->request_ = this->remote_;
  this->request_command_ = this->pending_command_;
  this->request_generation_ = this->generation_;
  this->pending_command_ = DacpCommand::NONE;
  this->lookup_needed_ = false;
  this->request_done_.store(false, std::memory_order_relaxed);
  if (!this->task_.create(DacpClient::request_task, "airplay_dacp", TASK_STACK_SIZE, this, TASK_PRIORITY,
                          this->task_stack_in_psram_)) {
    ESP_LOGW(TAG, "Cannot start the DACP task");
  }
}

void DacpClient::request_task(void *params) {
  auto *client = static_cast<DacpClient *>(params);
  client->run_request_();
  client->request_done_.store(true, std::memory_order_release);
  client->parent_->enable_loop_soon_any_context();
  vTaskSuspend(nullptr);
}

// THREAD CONTEXT: DACP task
void DacpClient::run_request_() {
  const bool cached_port = this->request_.port != 0;
  if (!cached_port && !this->lookup_port_()) {
    return;
  }
  if (this->request_command_ == DacpCommand::NONE) {
    return;
  }
  // The sender may have restarted its DACP server on another port
  if (!this->send_command_() && cached_port && this->lookup_port_()) {
    this->send_command_();
  }
}

// THREAD CONTEXT: DACP task. The sender's address is known from its RTSP connection; mDNS only yields the port.
bool DacpClient::lookup_port_() {
  this->request_.port = 0;
  char instance[sizeof(INSTANCE_PREFIX) + sizeof(this->request_.dacp_id)];
  snprintf(instance, sizeof(instance), "%s%s", INSTANCE_PREFIX, this->request_.dacp_id);

  mdns_result_t *results = nullptr;
  const esp_err_t err = mdns_query_ptr("_dacp", "_tcp", LOOKUP_TIMEOUT_MS, LOOKUP_MAX_RESULTS, &results);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "DACP lookup failed: %s", esp_err_to_name(err));
    return false;
  }
  for (const mdns_result_t *result = results; result != nullptr; result = result->next) {
    if (result->instance_name != nullptr && strcasecmp(result->instance_name, instance) == 0) {
      this->request_.port = result->port;
      break;
    }
  }
  mdns_query_results_free(results);

  if (this->request_.port == 0) {
    ESP_LOGW(TAG, "The AirPlay sender's remote control %s was not found", instance);
    return false;
  }
  ESP_LOGD(TAG, "Remote control at port %u", this->request_.port);
  return true;
}

static bool connect_with_timeout(int sock, const sockaddr_in &address) {
  const int flags = fcntl(sock, F_GETFL, 0);
  fcntl(sock, F_SETFL, flags | O_NONBLOCK);
  int result = connect(sock, reinterpret_cast<const sockaddr *>(&address), sizeof(address));
  if (result != 0 && errno == EINPROGRESS) {
    fd_set writable;
    FD_ZERO(&writable);
    FD_SET(sock, &writable);
    timeval timeout{SOCKET_TIMEOUT_MS / 1000, (SOCKET_TIMEOUT_MS % 1000) * 1000};
    int error = 0;
    socklen_t error_length = sizeof(error);
    result = select(sock + 1, nullptr, &writable, nullptr, &timeout) == 1 &&
                     getsockopt(sock, SOL_SOCKET, SO_ERROR, &error, &error_length) == 0 && error == 0
                 ? 0
                 : -1;
  }
  fcntl(sock, F_SETFL, flags);
  return result == 0;
}

// THREAD CONTEXT: DACP task
bool DacpClient::send_command_() {
  const char *path = command_path(this->request_command_);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = this->request_.address;
  address.sin_port = htons(this->request_.port);
  char host[INET_ADDRSTRLEN];
  inet_ntop(AF_INET, &address.sin_addr, host, sizeof(host));

  const int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (sock < 0) {
    ESP_LOGW(TAG, "Cannot create a socket for the remote control");
    return false;
  }
  bool success = false;
  if (connect_with_timeout(sock, address)) {
    const timeval timeout{SOCKET_TIMEOUT_MS / 1000, (SOCKET_TIMEOUT_MS % 1000) * 1000};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    char request[160];
    const int length = snprintf(request, sizeof(request),
                                "GET /ctrl-int/1/%s HTTP/1.1\r\nHost: %s:%u\r\nActive-Remote: %s\r\n"
                                "Connection: close\r\n\r\n",
                                path, host, this->request_.port, this->request_.active_remote);
    char response[16]{};
    if (::send(sock, request, length, 0) == length && recv(sock, response, sizeof(response) - 1, 0) > 0) {
      const char *status = std::strchr(response, ' ');
      success = std::strncmp(response, "HTTP/", 5) == 0 && status != nullptr && status[1] == '2';
    }
  }
  close(sock);

  if (success) {
    ESP_LOGD(TAG, "Sent %s to %s:%u", path, host, this->request_.port);
  } else {
    ESP_LOGW(TAG, "Cannot send %s to the AirPlay sender at %s:%u", path, host, this->request_.port);
  }
  return success;
}

}  // namespace esphome::airplay

#endif
