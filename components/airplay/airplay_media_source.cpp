#include "airplay_media_source.h"

#ifdef USE_ESP32

#include "raop_platform.h"

#include "esphome/components/audio/audio.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <algorithm>
#include <cmath>
#include <cstring>

extern "C" {
#include "esphome/components/airplay_raop/raop.h"
}

namespace esphome::airplay {

ESPHOME_LOG_TAG(TAG, "airplay");

static constexpr char URI_PREFIX[] = "airplay://";
static constexpr char CURRENT_URI[] = "airplay://current";

static constexpr uint32_t BYTES_PER_FRAME = 4;  // 16-bit stereo
// rtp.c hands frames over about 280 ms before they are due; this holds about 740 ms
static constexpr size_t PCM_BUFFER_SIZE = 32 * 1024 * BYTES_PER_FRAME;
static constexpr size_t OUTPUT_CHUNK_SIZE = 2 * 352 * BYTES_PER_FRAME;
// Output starts with about 100 ms queued, so the speaker does not start on a trickle and run dry
static constexpr size_t PREBUFFER_SIZE = RAOP_SAMPLE_RATE / 10 * BYTES_PER_FRAME;
static constexpr uint32_t OUTPUT_TIMEOUT_MS = 25;
static constexpr uint32_t OUTPUT_TASK_STACK_SIZE = 3072;
static constexpr UBaseType_t OUTPUT_TASK_PRIORITY = 5;
// The queued audio settles for 2 s before its level becomes the target; a 10 ms deviation is corrected
static constexpr uint32_t DRIFT_SETTLE_FRAMES = 2 * RAOP_SAMPLE_RATE;
static constexpr float DRIFT_TOLERANCE_FRAMES = RAOP_SAMPLE_RATE / 100;
static constexpr float DRIFT_AVERAGE_WEIGHT = 1.0f / 32;
// The orchestrator stops the playing source before it starts this one, which normally takes well under a second
static constexpr uint32_t START_TIMEOUT_MS = 5000;
static constexpr char START_TIMEOUT_NAME[] = "start";
static constexpr uint32_t DROP_REPORT_INTERVAL_MS = 5000;
static constexpr uint32_t COUNTER_PUBLISH_INTERVAL_MS = 1000;
// Ample for a DACP round trip on the local network; a sender that does not answer is still disconnected promptly
static constexpr uint32_t SENDER_PAUSE_TIMEOUT_MS = 1000;
static constexpr char DISCONNECT_TIMEOUT_NAME[] = "disconnect";

// The RAOP callbacks are plain C functions without a context argument, and one RTSP port serves one receiver
static AirPlayMediaSource *active_instance = nullptr;

// Truncates at a character boundary, so Home Assistant never gets half a UTF-8 sequence
template<size_t N> static void copy_utf8(char (&dest)[N], const char *src) {
  if (src == nullptr) {
    dest[0] = '\0';
    return;
  }
  size_t length = strnlen(src, N);
  if (length == N) {
    length = N - 1;
    while (length > 0 && (static_cast<uint8_t>(src[length]) & 0xC0) == 0x80) {
      length--;
    }
  }
  std::memcpy(dest, src, length);
  dest[length] = '\0';
}

static bool raop_command_callback(raop_event_t event, ...) {
  va_list args;
  va_start(args, event);
  const bool result = active_instance->on_raop_event(event, args);
  va_end(args);
  return result;
}

static void raop_data_callback(const u8_t *data, size_t length, u32_t playtime) {
  active_instance->on_raop_audio(data, length);
}

static StreamCounter packet_counter(raop_packet_t packet) {
  switch (packet) {
    case RAOP_PACKET_LOST:
      return StreamCounter::LOST_PACKETS;
    case RAOP_PACKET_LATE:
      return StreamCounter::LATE_PACKETS;
    case RAOP_PACKET_RECOVERED:
      return StreamCounter::RECOVERED_PACKETS;
    default:
      return StreamCounter::DECODE_ERRORS;
  }
}

// After the mdns component, which initialises the ESP-IDF mDNS responder that RAOP registers with
float AirPlayMediaSource::get_setup_priority() const { return setup_priority::AFTER_CONNECTION - 1.0f; }

void AirPlayMediaSource::setup() {
  if (active_instance != nullptr) {
    ESP_LOGE(TAG, "Only one AirPlay receiver is supported");
    this->mark_failed();
    return;
  }
  active_instance = this;

  RAMAllocator<uint8_t> allocator;
  this->jitter_buffer_ = allocator.make_unique_array_for_overwrite(this->buffer_size_);
  // One extra frame, so drift correction can repeat the last frame of a full chunk
  this->output_chunk_ = allocator.make_unique_array_for_overwrite(OUTPUT_CHUNK_SIZE + BYTES_PER_FRAME);
  this->pcm_buffer_ = ring_buffer::RingBuffer::create(PCM_BUFFER_SIZE);
  if (this->jitter_buffer_ == nullptr || this->output_chunk_ == nullptr || this->pcm_buffer_ == nullptr) {
    ESP_LOGE(TAG, "Cannot allocate the audio buffers (jitter buffer: %zu bytes)", this->buffer_size_);
    this->mark_failed();
    return;
  }

  if (!this->output_task_.create(AirPlayMediaSource::output_task, "airplay_out", OUTPUT_TASK_STACK_SIZE, this,
                                 OUTPUT_TASK_PRIORITY, this->task_stack_in_psram_)) {
    ESP_LOGE(TAG, "Cannot start the output task");
    this->mark_failed();
    return;
  }

  set_raop_task_stack_in_psram(this->task_stack_in_psram_);
  this->dacp_.set_task_stack_in_psram(this->task_stack_in_psram_);

  uint8_t mac[6];
  get_mac_address_raw(mac);
  // The address is filled in per connection, from the socket the sender connected to
  this->raop_ = raop_create(INADDR_ANY, const_cast<char *>(this->service_name_.c_str()), mac, 0,
                            raop_command_callback, raop_data_callback, this->port_);
  if (this->raop_ == nullptr) {
    ESP_LOGE(TAG, "Cannot start the RAOP service on port %u", this->port_);
    this->mark_failed();
    return;
  }
  this->publish_session_(false);
  this->counters_changed_ = true;
}

// Runs only while the RAOP threads have changed something; they re-enable it
void AirPlayMediaSource::loop() {
  this->sync_session_();
  this->sync_sender_pause_();
  const bool speaker_flushed = this->sync_speaker_flush_();
  this->sync_sender_volume_();
  this->sync_track_();
  if (this->stalled_.exchange(false)) {
    ESP_LOGW(TAG, "No audio from the AirPlay sender for 30 s, disconnecting");
    this->abort_sender_();
  }
  const bool dacp_busy = this->dacp_.loop();
  if (this->disconnect_generation_.has_value() && this->dacp_.is_idle()) {
    this->cancel_timeout(DISCONNECT_TIMEOUT_NAME);
    this->disconnect_paused_sender_();
  }
  const bool drops_reported = this->report_dropped_audio_();
  const bool counters_published = this->publish_counters_();
  if (speaker_flushed && drops_reported && counters_published && !dacp_busy) {
    this->disable_loop();
  }
}

void AirPlayMediaSource::on_shutdown() {
  if (this->raop_ != nullptr) {
    raop_delete(this->raop_);
    this->raop_ = nullptr;
  }
}

void AirPlayMediaSource::dump_config() {
  ESP_LOGCONFIG(TAG,
                "AirPlay Media Source:\n"
                "  Name: %s\n"
                "  Port: %u\n"
                "  Buffer Size: %zu\n"
                "  Task Stack in PSRAM: %s",
                this->service_name_.c_str(), this->port_, this->buffer_size_, YESNO(this->task_stack_in_psram_));
#ifdef USE_BINARY_SENSOR
  LOG_BINARY_SENSOR("  ", "Active", this->active_binary_sensor_);
#endif
#ifdef USE_TEXT_SENSOR
  LOG_TEXT_SENSOR("  ", "Sender", this->sender_text_sensor_);
  LOG_TEXT_SENSOR("  ", "Title", this->track_text_sensors_[static_cast<size_t>(TrackField::TITLE)]);
  LOG_TEXT_SENSOR("  ", "Artist", this->track_text_sensors_[static_cast<size_t>(TrackField::ARTIST)]);
  LOG_TEXT_SENSOR("  ", "Album", this->track_text_sensors_[static_cast<size_t>(TrackField::ALBUM)]);
#endif
#ifdef USE_SENSOR
  static constexpr const char *COUNTER_NAMES[STREAM_COUNTER_COUNT] = {
      "Lost Packets", "Late Packets", "Recovered Packets", "Decode Errors", "Dropped Packets", "Drift Corrections",
  };
  for (size_t counter = 0; counter < STREAM_COUNTER_COUNT; counter++) {
    LOG_SENSOR("  ", COUNTER_NAMES[counter], this->counter_sensors_[counter]);
  }
#endif
}

bool AirPlayMediaSource::can_handle(const std::string &uri) const { return uri.starts_with(URI_PREFIX); }

// THREAD CONTEXT: Main loop
bool AirPlayMediaSource::play_uri(const std::string &uri) {
  if (this->outstanding_requests_ > 0 && --this->outstanding_requests_ == 0) {
    this->cancel_timeout(START_TIMEOUT_NAME);
  }
  if (!this->is_ready() || this->is_failed() || !this->has_listener()) {
    return false;
  }
  if (this->get_state() != media_source::MediaSourceState::IDLE) {
    ESP_LOGE(TAG, "Cannot play '%s': source is busy", uri.c_str());
    return false;
  }
  if (uri != CURRENT_URI) {
    ESP_LOGE(TAG, "Invalid URI: '%s'", uri.c_str());
    return false;
  }
  if (!this->session_open_ || !this->session_active_) {
    ESP_LOGW(TAG, "The AirPlay sender disconnected before playback started");
    return false;
  }

  this->flush_requested_ = true;
  this->playing_ = true;
  // The orchestrator activates a source only on PLAYING, so a paused sender is reported paused afterwards
  this->set_state_(media_source::MediaSourceState::PLAYING);
  this->sync_sender_pause_();
  if (this->pending_volume_.has_value()) {
    this->apply_sender_volume_(this->pending_volume_.value());
    this->pending_volume_.reset();
  }
  return true;
}

// THREAD CONTEXT: Main loop. Also fires for the changes this source requested itself.
void AirPlayMediaSource::notify_volume_changed(float volume) {
  this->player_volume_ = volume;
  if (this->get_state() != media_source::MediaSourceState::IDLE &&
      std::abs(volume - this->last_requested_volume_) > 0.005f) {
    ESP_LOGD(TAG, "Volume set to %.2f outside AirPlay; the sender's slider stays where it is", volume);
  }
}

// THREAD CONTEXT: Main loop. Also fires for the changes this source requested itself.
void AirPlayMediaSource::notify_mute_changed(bool is_muted) { this->player_muted_ = is_muted; }

// THREAD CONTEXT: Speaker playback callback task
void AirPlayMediaSource::notify_audio_played(uint32_t frames, int64_t timestamp) {
  this->played_frames_.fetch_add(frames, std::memory_order_relaxed);
}

// THREAD CONTEXT: Main loop
void AirPlayMediaSource::save_player_level_() {
  this->level_before_session_ = PlayerLevel{this->player_volume_, this->player_muted_};
}

// THREAD CONTEXT: Main loop. The requests are applied on a later pass, so the level is taken as the player's at once:
// a session opening before then (a second sender taking over) saves the restored level, not this session's.
void AirPlayMediaSource::restore_player_level_() {
  if (!this->level_before_session_.has_value()) {
    return;
  }
  const PlayerLevel level = this->level_before_session_.value();
  this->level_before_session_.reset();
  ESP_LOGD(TAG, "Restoring the volume from before AirPlay: %.2f%s", level.volume, level.muted ? ", muted" : "");
  this->player_volume_ = level.volume;
  this->player_muted_ = level.muted;
  this->request_volume_(level.volume);
  this->request_mute_(level.muted);
}

// THREAD CONTEXT: Main loop
void AirPlayMediaSource::apply_sender_volume_(float volume) {
  const bool mute = volume <= 0.0f;
  if (mute != this->player_muted_) {
    // Taken as the player's state at once, so a slider raised again before the request is applied still unmutes
    this->player_muted_ = mute;
    this->request_mute_(mute);
  }
  if (mute) {
    return;
  }
  this->last_requested_volume_ = volume;
  this->request_volume_(volume);
}

// THREAD CONTEXT: Main loop
void AirPlayMediaSource::handle_command(media_source::MediaSourceCommand command) {
  switch (command) {
    case media_source::MediaSourceCommand::STOP:
      // The orchestrator may stop this source before it delivers the play_uri we asked for; if that request
      // gets lost instead, the start timeout disconnects the sender
      if (this->outstanding_requests_ > 0 && this->get_state() == media_source::MediaSourceState::IDLE) {
        return;
      }
      ESP_LOGD(TAG, "Stopping");
      this->pause_and_disconnect_sender_();
      this->end_session_();
      break;
    case media_source::MediaSourceCommand::PLAY:
      this->send_remote_command_(DacpCommand::PLAY);
      break;
    case media_source::MediaSourceCommand::PAUSE:
      this->send_remote_command_(DacpCommand::PAUSE);
      break;
    case media_source::MediaSourceCommand::NEXT:
      this->send_remote_command_(DacpCommand::NEXT);
      break;
    case media_source::MediaSourceCommand::PREVIOUS:
      this->send_remote_command_(DacpCommand::PREVIOUS);
      break;
    default:
      break;
  }
}

// THREAD CONTEXT: Main loop. The state follows once the sender acts on the command.
void AirPlayMediaSource::send_remote_command_(DacpCommand command) {
  if (!this->session_open_) {
    ESP_LOGD(TAG, "Playback is started from the AirPlay sender");
  } else if (!this->dacp_.send(command)) {
    ESP_LOGD(TAG, "The AirPlay sender offers no remote control");
  }
}

// THREAD CONTEXT: Main loop. A session this source ended keeps its generation, so it is not opened again while
// the sender is being disconnected.
void AirPlayMediaSource::sync_session_() {
  const uint32_t generation = this->session_generation_;
  const bool active = this->session_active_;
  if (this->session_open_ && (!active || generation != this->open_generation_)) {
    this->end_session_();
  }
  if (!this->session_open_ && active && generation != this->open_generation_) {
    this->open_session_(generation);
  }
}

// THREAD CONTEXT: Main loop. AirPlay 1 pauses, skips and seeks with a FLUSH; playback resumes with the next packet.
void AirPlayMediaSource::sync_sender_pause_() {
  const bool paused = this->sender_paused_;
  const auto state = this->get_state();
  if (paused && state == media_source::MediaSourceState::PLAYING) {
    this->set_state_(media_source::MediaSourceState::PAUSED);
  } else if (!paused && state == media_source::MediaSourceState::PAUSED) {
    this->set_state_(media_source::MediaSourceState::PLAYING);
  }
}

// THREAD CONTEXT: Main loop
void AirPlayMediaSource::sync_sender_volume_() {
  if (!this->volume_changed_.exchange(false)) {
    return;
  }
  const float volume = this->sender_volume_;
  if (this->get_state() != media_source::MediaSourceState::IDLE) {
    this->apply_sender_volume_(volume);
  } else {
    this->pending_volume_ = volume;
  }
}

// THREAD CONTEXT: Main loop
void AirPlayMediaSource::sync_track_() {
  if (this->track_changed_.exchange(false) && this->session_open_) {
    this->publish_track_();
  }
}

// THREAD CONTEXT: Main loop. The speaker is stopped only while this source owns it; after a STOP the next source may
// be using it. Returns false while the speaker is still stopping.
bool AirPlayMediaSource::sync_speaker_flush_() {
  if (!this->speaker_flush_pending_) {
    return true;
  }
  if (this->get_state() != media_source::MediaSourceState::IDLE) {
    if (!this->speaker_stop_sent_) {
      if (!this->output_parked_) {
        return false;
      }
      this->speaker_->stop();
      this->speaker_stop_sent_ = true;
    }
    if (!this->speaker_->is_stopped()) {
      return false;
    }
  }
  this->speaker_stop_sent_ = false;
  this->speaker_flush_pending_ = false;
  return true;
}

// THREAD CONTEXT: Any
void AirPlayMediaSource::count_(StreamCounter counter) {
  const auto index = static_cast<size_t>(counter);
  this->counters_[index].fetch_add(1, std::memory_order_relaxed);
#ifdef USE_SENSOR
  if (this->counter_sensors_[index] != nullptr && !this->counters_changed_.exchange(true)) {
    this->enable_loop_soon_any_context();
  }
#endif
}

// THREAD CONTEXT: Main loop. Returns false while changed counters wait for their rate-limited publish.
bool AirPlayMediaSource::publish_counters_() {
#ifdef USE_SENSOR
  if (!this->counters_changed_) {
    return true;
  }
  const uint32_t now = millis();
  if (now - this->last_counter_publish_ms_ < COUNTER_PUBLISH_INTERVAL_MS) {
    return false;
  }
  this->last_counter_publish_ms_ = now;
  this->counters_changed_ = false;
  for (size_t counter = 0; counter < STREAM_COUNTER_COUNT; counter++) {
    auto *sensor = this->counter_sensors_[counter];
    const auto value = static_cast<float>(this->counters_[counter].load(std::memory_order_relaxed));
    if (sensor != nullptr && (!sensor->has_state() || sensor->state != value)) {
      sensor->publish_state(value);
    }
  }
#endif
  return true;
}

// THREAD CONTEXT: Main loop. Returns false while dropped audio waits for its rate-limited report.
bool AirPlayMediaSource::report_dropped_audio_() {
  if (this->dropped_bytes_ == 0) {
    return true;
  }
  const uint32_t now = millis();
  if (now - this->last_drop_report_ms_ < DROP_REPORT_INTERVAL_MS) {
    return false;
  }
  this->last_drop_report_ms_ = now;
  const uint32_t dropped = this->dropped_bytes_.exchange(0);
  ESP_LOGW(TAG, "Output fell behind, dropped %" PRIu32 " ms of audio", dropped / (BYTES_PER_FRAME * RAOP_SAMPLE_RATE / 1000));
  return true;
}

void AirPlayMediaSource::open_session_(uint32_t generation) {
  this->session_open_ = true;
  this->open_generation_ = generation;
  this->save_player_level_();
  DacpRemote remote;
  {
    LockGuard lock(this->sender_lock_);
    this->sender_ = this->sender_name_;
    remote = this->sender_remote_;
  }
  ESP_LOGI(TAG, "AirPlay stream from %s", this->sender_.c_str());
  this->dacp_.set_remote(remote);
  this->publish_session_(true);
  this->publish_track_();
  if (this->get_state() == media_source::MediaSourceState::IDLE && this->outstanding_requests_ == 0) {
    this->request_start_();
  }
}

void AirPlayMediaSource::end_session_() {
  this->session_open_ = false;
  this->pending_volume_.reset();
  this->playing_ = false;
  this->flush_requested_ = true;
  this->restore_player_level_();
  this->set_state_(media_source::MediaSourceState::IDLE);
  this->publish_session_(false);
}

void AirPlayMediaSource::request_start_() {
  this->outstanding_requests_++;
  this->request_play_uri_(CURRENT_URI);
  this->set_timeout(START_TIMEOUT_NAME, START_TIMEOUT_MS, [this]() { this->on_start_timeout_(); });
}

// The request can be dropped, e.g. when Home Assistant replaces the playlist while it is queued
void AirPlayMediaSource::on_start_timeout_() {
  this->outstanding_requests_ = 0;
  if (this->session_active_ && this->get_state() == media_source::MediaSourceState::IDLE) {
    ESP_LOGW(TAG, "The media player did not start AirPlay playback, disconnecting the sender");
    this->abort_sender_();
  }
}

void AirPlayMediaSource::abort_sender_() {
  if (this->session_active_) {
    raop_abort(this->raop_);
  }
}

// THREAD CONTEXT: Main loop. A sender that merely loses its receiver may carry on playing on its own speaker, so it
// is paused first. A sender may withdraw its remote control along with the receiver, so the disconnect waits briefly
// for the answer; the source is IDLE meanwhile and discards the audio.
void AirPlayMediaSource::pause_and_disconnect_sender_() {
  // Not when the sender has just ended the session itself, or another sender has just taken over
  const bool streaming =
      this->session_open_ && this->session_active_ && this->session_generation_ == this->open_generation_;
  if (streaming && this->dacp_.send(DacpCommand::PAUSE)) {
    this->disconnect_generation_ = this->open_generation_;
    this->set_timeout(DISCONNECT_TIMEOUT_NAME, SENDER_PAUSE_TIMEOUT_MS,
                      [this]() { this->disconnect_paused_sender_(); });
  } else if (!this->disconnect_generation_.has_value()) {
    this->abort_sender_();
  }
}

// THREAD CONTEXT: Main loop. A sender that took over meanwhile has a session of its own.
void AirPlayMediaSource::disconnect_paused_sender_() {
  if (this->session_generation_ == *this->disconnect_generation_) {
    this->abort_sender_();
  }
  this->disconnect_generation_.reset();
}

#ifdef USE_TEXT_SENSOR
static void publish_text(text_sensor::TextSensor *sensor, const char *value) {
  if (sensor != nullptr && sensor->get_state() != value) {
    sensor->publish_state(value);
  }
}
#endif

void AirPlayMediaSource::publish_session_(bool active) {
#ifdef USE_BINARY_SENSOR
  if (this->active_binary_sensor_ != nullptr) {
    this->active_binary_sensor_->publish_state(active);
  }
#endif
#ifdef USE_TEXT_SENSOR
  publish_text(this->sender_text_sensor_, active ? this->sender_.c_str() : "");
  if (!active) {
    for (auto *sensor : this->track_text_sensors_) {
      publish_text(sensor, "");
    }
  }
#endif
}

void AirPlayMediaSource::publish_track_() {
#ifdef USE_TEXT_SENSOR
  char value[MAX_TRACK_FIELD_LENGTH];
  for (size_t field = 0; field < TRACK_FIELD_COUNT; field++) {
    if (this->track_text_sensors_[field] == nullptr) {
      continue;
    }
    {
      LockGuard lock(this->sender_lock_);
      std::memcpy(value, this->track_[field], sizeof(value));
    }
    publish_text(this->track_text_sensors_[field], value);
  }
#endif
}

// THREAD CONTEXT: RTSP or RTP thread
bool AirPlayMediaSource::on_raop_event(int event, va_list args) {
  switch (event) {
    case RAOP_SETUP: {
      // rtp.c carves its jitter buffer out of this instead of allocating hundreds of small frames
      auto **buffer = va_arg(args, uint8_t **);
      auto *size = va_arg(args, size_t *);
      *buffer = this->jitter_buffer_.get();
      *size = this->buffer_size_;
      return true;
    }
    case RAOP_SENDER: {
      LockGuard lock(this->sender_lock_);
      copy_utf8(this->sender_name_, va_arg(args, const char *));
      std::memset(this->track_, 0, sizeof(this->track_));
      return true;
    }
    case RAOP_REMOTE: {
      const char *dacp_id = va_arg(args, const char *);
      const char *active_remote = va_arg(args, const char *);
      const uint32_t address = va_arg(args, uint32_t);
      LockGuard lock(this->sender_lock_);
      this->sender_remote_.assign(dacp_id, active_remote, address);
      return true;
    }
    case RAOP_METADATA: {
      const char *artist = va_arg(args, const char *);
      const char *album = va_arg(args, const char *);
      const char *title = va_arg(args, const char *);
      {
        LockGuard lock(this->sender_lock_);
        copy_utf8(this->track_[static_cast<size_t>(TrackField::TITLE)], title);
        copy_utf8(this->track_[static_cast<size_t>(TrackField::ARTIST)], artist);
        copy_utf8(this->track_[static_cast<size_t>(TrackField::ALBUM)], album);
      }
      this->track_changed_ = true;
      break;
    }
    case RAOP_STREAM:
      this->flush_requested_ = true;
      this->sender_paused_ = false;
      // A RECORD within a running session does not start a new one
      if (!this->session_active_.exchange(true)) {
        this->session_generation_++;
      }
      break;
    case RAOP_FLUSH:
      // Set before the flush, so the output task holds back the new audio until the speaker has dropped the old
      if (this->playing_) {
        this->speaker_flush_pending_ = true;
      }
      this->flush_requested_ = true;
      this->sender_paused_ = true;
      break;
    case RAOP_PLAY:
      this->sender_paused_ = false;
      break;
    case RAOP_STOP: {
      this->session_active_ = false;
      this->flush_requested_ = true;
      LockGuard lock(this->sender_lock_);
      std::memset(this->track_, 0, sizeof(this->track_));
      break;
    }
    case RAOP_STALLED:
      this->stalled_ = true;
      break;
    case RAOP_VOLUME: {
      // raop.c maps -30..0 dB to 0..1 and mute (-144 dB) to 0; floats travel as double
      const float volume = static_cast<float>(va_arg(args, double));
      if (std::isnan(volume)) {
        return true;
      }
      this->sender_volume_ = std::clamp(volume, 0.0f, 1.0f);
      this->volume_changed_ = true;
      break;
    }
    case RAOP_PACKET:
      this->count_(packet_counter(static_cast<raop_packet_t>(va_arg(args, int))));
      return true;
    default:
      return true;
  }
  this->enable_loop_soon_any_context();
  return true;
}

// THREAD CONTEXT: RTP thread, holding the jitter-buffer lock
void AirPlayMediaSource::on_raop_audio(const uint8_t *data, size_t length) {
  if (!this->playing_) {
    return;
  }
  // Whole packets only, so the stream never loses its frame alignment
  if (this->pcm_buffer_->free() < length) {
    this->count_(StreamCounter::DROPPED_PACKETS);
    if (this->dropped_bytes_.fetch_add(length) == 0) {
      this->enable_loop_soon_any_context();
    }
    return;
  }
  this->pcm_buffer_->write_without_replacement(data, length, 0);
}

void AirPlayMediaSource::output_task(void *params) { static_cast<AirPlayMediaSource *>(params)->run_output_(); }

// THREAD CONTEXT: Output task. Runs for the lifetime of the device.
void AirPlayMediaSource::run_output_() {
  const audio::AudioStreamInfo stream_info(16, 2, RAOP_SAMPLE_RATE);
  uint8_t *chunk = this->output_chunk_.get();
  bool buffering = true;
  while (true) {
    if (this->flush_requested_.exchange(false)) {
      this->pcm_buffer_->reset();
      buffering = true;
    }
    if (buffering) {
      const bool speaker_flush_pending = this->speaker_flush_pending_;
      this->output_parked_ = speaker_flush_pending;
      if (speaker_flush_pending || this->pcm_buffer_->available() < PREBUFFER_SIZE) {
        vTaskDelay(pdMS_TO_TICKS(OUTPUT_TIMEOUT_MS));
        continue;
      }
      buffering = false;
      this->start_output_();
    }

    size_t length = this->pcm_buffer_->read(chunk, OUTPUT_CHUNK_SIZE, pdMS_TO_TICKS(OUTPUT_TIMEOUT_MS));
    if (length >= 2 * BYTES_PER_FRAME) {
      const int correction = this->drift_correction_(length);
      if (correction != 0) {
        this->count_(StreamCounter::DRIFT_CORRECTIONS);
      }
      if (correction < 0) {
        length -= BYTES_PER_FRAME;
      } else if (correction > 0) {
        std::memcpy(chunk + length, chunk + length - BYTES_PER_FRAME, BYTES_PER_FRAME);
        length += BYTES_PER_FRAME;
      }
    }

    size_t written = 0;
    while (written < length && this->playing_ && !this->flush_requested_) {
      written += this->write_output(chunk + written, length - written, OUTPUT_TIMEOUT_MS, stream_info);
    }
    this->written_frames_ += written / BYTES_PER_FRAME;
  }
}

// THREAD CONTEXT: Output task
void AirPlayMediaSource::start_output_() {
  this->written_frames_ = 0;
  this->played_frames_ = 0;
  this->queued_frames_average_ = static_cast<float>(this->pcm_buffer_->available() / BYTES_PER_FRAME);
  this->queued_frames_target_.reset();
}

// THREAD CONTEXT: Output task. Sender and DAC clocks drift apart by tens of ppm, so the audio queued between them
// (ring buffer, the chunk in hand and what the speaker has not played yet) is held near the level it settled at.
// Returns -1 to drop a frame from the chunk, 1 to repeat one, 0 to leave it.
int AirPlayMediaSource::drift_correction_(size_t chunk_length) {
  const uint32_t played = this->played_frames_;
  const int32_t queued = static_cast<int32_t>((this->pcm_buffer_->available() + chunk_length) / BYTES_PER_FRAME) +
                         static_cast<int32_t>(this->written_frames_ - played);
  this->queued_frames_average_ += (queued - this->queued_frames_average_) * DRIFT_AVERAGE_WEIGHT;

  if (!this->queued_frames_target_.has_value()) {
    // Without playback reports from the speaker the level cannot be measured, so nothing is corrected
    if (this->written_frames_ >= DRIFT_SETTLE_FRAMES && played > 0) {
      this->queued_frames_target_ = this->queued_frames_average_;
    }
    return 0;
  }
  const float error = this->queued_frames_average_ - this->queued_frames_target_.value();
  if (error > DRIFT_TOLERANCE_FRAMES) {
    return -1;
  }
  if (error < -DRIFT_TOLERANCE_FRAMES) {
    return 1;
  }
  return 0;
}

}  // namespace esphome::airplay

#endif
