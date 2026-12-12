#pragma once

#include "esphome/core/defines.h"

#ifdef USE_ESP32

#include "dacp_client.h"

#include "esphome/components/media_source/media_source.h"
#ifdef USE_BINARY_SENSOR
#include "esphome/components/binary_sensor/binary_sensor.h"
#endif
#ifdef USE_SENSOR
#include "esphome/components/sensor/sensor.h"
#endif
#ifdef USE_TEXT_SENSOR
#include "esphome/components/text_sensor/text_sensor.h"
#endif
#include "esphome/components/ring_buffer/ring_buffer.h"
#include "esphome/components/speaker/speaker.h"
#include "esphome/core/component.h"
#include "esphome/core/helpers.h"
#include "esphome/core/static_task.h"

#include <atomic>
#include <cstdarg>
#include <memory>
#include <string>

struct raop_ctx_s;

namespace esphome::airplay {

enum class TrackField : uint8_t { TITLE, ARTIST, ALBUM };
static constexpr size_t TRACK_FIELD_COUNT = 3;

enum class StreamCounter : uint8_t {
  LOST_PACKETS,
  LATE_PACKETS,
  RECOVERED_PACKETS,
  DECODE_ERRORS,
  DROPPED_PACKETS,
  DRIFT_CORRECTIONS,
};
static constexpr size_t STREAM_COUNTER_COUNT = 6;

class AirPlayMediaSource : public Component, public media_source::MediaSource {
 public:
  float get_setup_priority() const override;
  void setup() override;
  void loop() override;
  void dump_config() override;
  void on_shutdown() override;

  void set_service_name(const std::string &name) { this->service_name_ = name; }
  void set_port(uint16_t port) { this->port_ = port; }
  void set_buffer_size(size_t buffer_size) { this->buffer_size_ = buffer_size; }
  void set_task_stack_in_psram(bool task_stack_in_psram) { this->task_stack_in_psram_ = task_stack_in_psram; }
  void set_speaker(speaker::Speaker *speaker) { this->speaker_ = speaker; }
#ifdef USE_BINARY_SENSOR
  void set_active_binary_sensor(binary_sensor::BinarySensor *sensor) { this->active_binary_sensor_ = sensor; }
#endif
#ifdef USE_SENSOR
  void set_counter_sensor(StreamCounter counter, sensor::Sensor *sensor) {
    this->counter_sensors_[static_cast<size_t>(counter)] = sensor;
  }
#endif
#ifdef USE_TEXT_SENSOR
  void set_sender_text_sensor(text_sensor::TextSensor *sensor) { this->sender_text_sensor_ = sensor; }
  void set_track_text_sensor(TrackField field, text_sensor::TextSensor *sensor) {
    this->track_text_sensors_[static_cast<size_t>(field)] = sensor;
  }
#endif

  bool play_uri(const std::string &uri) override;
  void handle_command(media_source::MediaSourceCommand command) override;
  bool can_handle(const std::string &uri) const override;
  // The sender owns the playlist; replaying airplay://current from the orchestrator's playlist cannot work
  bool has_internal_playlist() const override { return true; }

  void notify_volume_changed(float volume) override;
  void notify_mute_changed(bool is_muted) override;
  void notify_audio_played(uint32_t frames, int64_t timestamp) override;

  /// Handles a RAOP event. Runs on the RTSP or RTP thread.
  bool on_raop_event(int event, va_list args);
  /// Receives decoded PCM. Runs on the RTP thread while it holds the jitter-buffer lock, so it must not block.
  void on_raop_audio(const uint8_t *data, size_t length);

 protected:
  static constexpr size_t MAX_SENDER_LENGTH = 48;
  static constexpr size_t MAX_TRACK_FIELD_LENGTH = 128;

  struct PlayerLevel {
    float volume;
    bool muted;
  };

  void sync_session_();
  void sync_sender_pause_();
  void sync_sender_volume_();
  void sync_track_();
  void publish_track_();
  void send_remote_command_(DacpCommand command);
  bool report_dropped_audio_();
  void count_(StreamCounter counter);
  bool publish_counters_();
  bool sync_speaker_flush_();
  void open_session_(uint32_t generation);
  void end_session_();
  void request_start_();
  void on_start_timeout_();
  void abort_sender_();
  void pause_and_disconnect_sender_();
  void disconnect_paused_sender_();
  void publish_session_(bool active);
  void save_player_level_();
  void restore_player_level_();
  void apply_sender_volume_(float volume);

  static void output_task(void *params);
  void run_output_();
  void start_output_();
  int drift_correction_(size_t chunk_length);

  struct raop_ctx_s *raop_{nullptr};
  RAMUniquePtr<uint8_t[]> jitter_buffer_;
  std::unique_ptr<ring_buffer::RingBuffer> pcm_buffer_;
  RAMUniquePtr<uint8_t[]> output_chunk_;
  StaticTask output_task_;

  // Written by the RAOP threads, applied by loop(). Session start and end are flags rather than queued events, so
  // they cannot be lost; a new session gets a new generation.
  std::atomic<uint32_t> session_generation_{0};
  std::atomic<bool> session_active_{false};
  std::atomic<bool> sender_paused_{false};
  std::atomic<bool> stalled_{false};
  std::atomic<float> sender_volume_{0.0f};
  std::atomic<bool> volume_changed_{false};
  std::atomic<uint32_t> dropped_bytes_{0};
  std::atomic<bool> track_changed_{false};
  // Since boot; any thread counts, loop() publishes
  std::atomic<uint32_t> counters_[STREAM_COUNTER_COUNT]{};
  std::atomic<bool> counters_changed_{false};
  // Guards what the RTSP thread announces: the sender's name and remote control, and the track playing
  Mutex sender_lock_;
  char sender_name_[MAX_SENDER_LENGTH]{};
  DacpRemote sender_remote_;
  char track_[TRACK_FIELD_COUNT][MAX_TRACK_FIELD_LENGTH]{};

  // The orchestrator routes our output, so PCM is buffered and written instead of dropped
  std::atomic<bool> playing_{false};
  // Queued PCM is stale (skip, seek, pause or a new session) and the output task discards it
  std::atomic<bool> flush_requested_{false};
  // The sender skipped, sought or paused: the output waits until loop() has emptied the speaker of the stale audio
  std::atomic<bool> speaker_flush_pending_{false};
  // The output task waits out the speaker flush and writes nothing; a write in flight would restart a stopped speaker
  std::atomic<bool> output_parked_{false};

  // Output task only, except played_frames_, which the speaker's playback callback adds to
  uint32_t written_frames_{0};
  std::atomic<uint32_t> played_frames_{0};
  float queued_frames_average_{0.0f};
  optional<float> queued_frames_target_;

  // Main loop only
  bool session_open_{false};
  uint32_t open_generation_{0};
  // play_uri requests sent to the orchestrator and not yet answered; they can outlive the session that sent them
  uint8_t outstanding_requests_{0};
  // The sender sets its volume before playback starts; it is applied once this source plays
  optional<float> pending_volume_;
  float last_requested_volume_{-1.0f};
  float player_volume_{0.0f};
  bool player_muted_{false};
  // What the other sources were playing at; the player returns to it when AirPlay ends
  optional<PlayerLevel> level_before_session_;
  uint32_t last_drop_report_ms_{0};
  uint32_t last_counter_publish_ms_{0};
  bool speaker_stop_sent_{false};
  std::string sender_;
  DacpClient dacp_{this};
  // The session a STOP ended; its sender is disconnected once the DACP pause has been answered
  optional<uint32_t> disconnect_generation_;

#ifdef USE_BINARY_SENSOR
  binary_sensor::BinarySensor *active_binary_sensor_{nullptr};
#endif
#ifdef USE_SENSOR
  sensor::Sensor *counter_sensors_[STREAM_COUNTER_COUNT]{};
#endif
#ifdef USE_TEXT_SENSOR
  text_sensor::TextSensor *sender_text_sensor_{nullptr};
  text_sensor::TextSensor *track_text_sensors_[TRACK_FIELD_COUNT]{};
#endif

  speaker::Speaker *speaker_{nullptr};
  std::string service_name_;
  size_t buffer_size_{0};
  uint16_t port_{5000};
  bool task_stack_in_psram_{false};
};

}  // namespace esphome::airplay

#endif
