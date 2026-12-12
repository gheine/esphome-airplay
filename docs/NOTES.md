# Design notes

Based on ESPHome 2026.11.1, squeezelite-esp32 `master-v4.3` (`ee1720c`) and philippe44/alac `30e5265`.

## MediaSource lifecycle and threads

| Call | Direction | Thread |
|---|---|---|
| `play_uri(uri)` | orchestrator → source | main loop; return false when busy |
| `handle_command(cmd)` | orchestrator → source | main loop |
| `notify_volume_changed` / `notify_mute_changed` | orchestrator → every source | main loop; also fires for the source's own requests |
| `notify_audio_played` | orchestrator → active source | speaker playback callback task; AirPlay uses it to measure what the speaker still holds |
| `set_state_(state)` | source → orchestrator (`report_state`) | main loop only |
| `request_play_uri_` / `request_volume_` / `request_mute_` | source → orchestrator | any thread; `speaker_source` marshals them with `defer()` |
| `write_output(...)` | source → orchestrator | source's audio task; blocks up to `timeout_ms`; returns 0 and sleeps when the source is not the active one |

`speaker_source` preemption: `try_execute_play_uri_` stops the active source with `STOP`, waits until it reports
IDLE and the speaker has stopped, then calls `play_uri` on the target. A source that is not IDLE when targeted is
also sent `STOP` first. When the active source reports IDLE on its own, the speaker is finished and the playlist
advances, unless the orchestrator itself asked for the stop.

## How the Sendspin source starts itself

`on_stream_start()` sets `pending_start_` and calls `request_play_uri_("sendspin://current")` once. The orchestrator
answers with `play_uri()`, which clears `pending_start_` and sets PLAYING. While `pending_start_` is set, `STOP` is
ignored, because the orchestrator may stop the source before it delivers `play_uri`. `on_stream_end()` sets IDLE.
Audio arrives on a library task and goes straight to `write_output()`; when the source is not PLAYING it sleeps
`timeout_ms` and drops the data. The AirPlay source follows the same pattern.

## RAOP code

| File | Contents | Notes |
|---|---|---|
| `raop.c` | `raop_create`, `raop_delete`, `raop_abort`, RTSP thread, RSA, base64, DMAP metadata | DACP remote control lives in `DacpClient` |
| `rtp.c` | all | jitter buffer, resend requests, NTP/sync, AES, ALAC |
| `util.c` | sockets, HTTP/RTSP parsing, `kd_*` | `get_localhost` uses esp_netif |
| `dmap_parser.c/h` | all | reduced field table (title, artist, album); by Matt Stevens, MIT |
| `raop.h`, `rtp.h`, `util.h`, `platform.h` | all | |
| `raop_sink.h` | all | only the event enum and callback typedefs; CC0 |

Events `rtp.c`/`raop.c` raise through `cmd_cb` and what `AirPlayMediaSource` does with them. The callback only
sets atomic flags and calls `enable_loop_soon_any_context()`; `loop()` applies them and disables itself again.
Session start and end are flags rather than queued events, so they cannot be lost: a RECORD outside a session
starts a new generation, and `loop()` ends the session it has open when the generation changes or the sender is
gone.

| Event | Raised from | AirPlayMediaSource |
|---|---|---|
| `RAOP_SETUP` (out: buffer, size) | RTSP thread, SETUP | hand over the PSRAM jitter buffer (`buffer_size`) |
| `RAOP_SENDER` (name) | RTSP thread, ANNOUNCE | remember the sender name for the text sensor; forget the previous track |
| `RAOP_REMOTE` (DACP-ID, Active-Remote, address) | RTSP thread, ANNOUNCE | remember the sender's remote control, validated and bounded; used when the session opens |
| `RAOP_METADATA` (artist, album, title, rtptime) | RTSP thread, SET_PARAMETER with DMAP | copy into fixed buffers (cut at a UTF-8 boundary) → text sensors while the session is open |
| `RAOP_STREAM` | RTSP thread, RECORD | session active (new generation) → `request_play_uri_("airplay://current")` |
| `RAOP_PLAY` (playtime) | RTP thread, first packet after RECORD or FLUSH | not paused → PLAYING |
| `RAOP_FLUSH` | RTSP thread, FLUSH (skip, seek, pause) | discard queued PCM and, while playing, the speaker's buffer; paused → PAUSED until `RAOP_PLAY` |
| `RAOP_STOP` | RTSP thread, TEARDOWN or any session end | session inactive → IDLE; track cleared, no further remote commands |
| `RAOP_STALLED` | RTP thread, 30 s without packets | `raop_abort()`; the abort then raises STOP |
| `RAOP_VOLUME` (float 0–1, as double) | RTSP thread, SET_PARAMETER | clamped, coalesced → `request_mute_` / `request_volume_` |
| `RAOP_PACKET` (lost, late, recovered, undecodable) | RTP thread, holding the jitter-buffer lock | count; `loop()` publishes the counter sensors at most once a second |
| `RAOP_TIMING`, `RAOP_PROGRESS`, `RAOP_ARTWORK` | | ignored; the TXT record advertises `md=0` (text only), so senders send neither progress nor artwork |

`data_cb(pcm, len, playtime)` is called from the RTP thread while it holds the jitter-buffer mutex, so it must not
block. It copies into a ring buffer; an output task drains that into `write_output()`.

## squeezelite's `raop_sink.c` and its counterparts here

`raop_sink.c` is squeezelite's glue and is not vendored. Its jobs are done by `AirPlayMediaSource`:

| raop_sink.c | esphome-airplay |
|---|---|
| reads `airplay_name` from NVS (`platform_config`, `nvs`) | `name` from YAML (default: `friendly_name`) |
| starts on Wi-Fi/Ethernet connected (`network_services`) | `setup()` at `AFTER_CONNECTION` priority, after the mdns component |
| IP and MAC from `esp_netif` | ESPHome network IP and `get_mac_address_raw()` |
| button/IR mappings (`audio_controls`) | none; Home Assistant controls the media player |
| display updates (`display`) | binary sensor and text sensors (sender, title, artist, album) |
| `raop_disconnect()`: DACP `stop`, else `RAOP_STALLED` → `raop_abort()` | `handle_command(STOP)` → IDLE at once; DACP `pause`, then `raop_abort()` once it is answered (at most 1 s) |
| `raop_cmd()` from buttons (play, pause, next, previous) | `handle_command(PLAY/PAUSE/NEXT/PREVIOUS)` → `DacpClient` |
| `raop_loglevel` / `util_loglevel` globals (`accessors`, `esp_console` commands) | defined in the glue; logging goes to ESPHome's logger |

## squeezelite dependencies of the vendored files

| Dependency in squeezelite | Where | Here |
|---|---|---|
| `log_util.h` (GPLv3, `logprint`, `logtime`) | raop.c, rtp.c, util.c | own `log_util.h` mapping `LOG_*` to ESPHome's logger |
| `alac_wrapper.h` + prebuilt `libalac.a` | rtp.c | `airplay_alac` component: Apple decoder + own wrapper |
| `tcpip_adapter_*` (not in ESP-IDF 5) | util.c `get_localhost` | `esp_netif` default STA/ETH interface |
| `CONFIG_ESP32_PTHREAD_TASK_PRIO_DEFAULT` | rtp.c | `CONFIG_PTHREAD_TASK_PRIO_DEFAULT` (its ESP-IDF 5 name) |
| `mdns_query_ptr` for DACP in `search_remote` | raop.c | `DacpClient` queries the port itself (see below) |
| `dmap_parser.c` (metadata) | raop.c | vendored; license from its origin, mattstevens/dmap-parser |
| port fixed at 5000 | raop.c | `port` parameter from YAML |
| `gettime_ms` "provided by somebody" | platform.h | `_gettime_ms_()` in the glue (`esp_timer`) |

## mbedtls 3.x (ESP-IDF 5.5)

squeezelite's `raop.c` targets mbedtls 2.x. The calls used here:

| squeezelite's raop.c | here |
|---|---|
| `mbedtls_pk_parse_key(ctx, key, len, NULL, 0)` | adds `f_rng, p_rng` |
| `trsa->len` | `mbedtls_rsa_get_len(trsa)` |
| AUTH: `mbedtls_rsa_pkcs1_encrypt(trsa, NULL, NULL, MBEDTLS_RSA_PRIVATE, ...)` | `mbedtls_rsa_pkcs1_sign(trsa, f_rng, NULL, MBEDTLS_MD_NONE, inlen, input, out)` with PKCS#1 v1.5 padding (same bytes: type-1 padding + private op) |
| KEY: `mbedtls_rsa_pkcs1_decrypt(trsa, NULL, NULL, MBEDTLS_RSA_PRIVATE, &olen, in, out, max)` | `mbedtls_rsa_pkcs1_decrypt(trsa, f_rng, NULL, &olen, in, out, max)`; private ops need an RNG for blinding |
| AES (`mbedtls_aes_setkey_dec`, `mbedtls_aes_crypt_cbc`) in rtp.c | unchanged |

`f_rng` is a small wrapper around `esp_fill_random`.

## Audio path and session handling

- **Component layout.** ESPHome compiles only the files directly in an external component's directory
  (`loader.py`; `recursive_sources` is core-only). The vendored code therefore lives in two helper components,
  `airplay_raop/` and `airplay_alac/`, which `airplay` auto-loads.
- **Memory.** `buffer_size` (default and minimum 720 896, maximum 1 441 792) is allocated once in PSRAM and handed to
  rtp.c through `RAOP_SETUP`; without it rtp.c would malloc every 1408-byte frame separately. rtp.c indexes the
  frames by sequence number modulo their count, so the count is a power of two (512 or 1024, whichever fits):
  otherwise slots would collide when the 16-bit sequence number wraps (every 8.7 min). The RTSP and RTP contexts
  (the RTP one about 18 KB, mostly its frame index) are allocated PSRAM-first through a hook; their task stacks
  (8 KB and 6 KB) are allocated apart from them and follow `task_stack_in_psram`.
- **Pre-buffer and clock drift.** The output task waits for about 100 ms of PCM before it writes, after the start
  and after every FLUSH. rtp.c releases frames by the sender's clock and the DAC plays by its own, so the audio
  queued between them grows or shrinks by tens of ppm. The output task measures it as ring buffer + chunk in hand +
  frames written but not yet reported by `notify_audio_played` (the I2S speaker buffers about 500 ms, so the ring
  buffer alone does not show the drift). After 2 s of playback that level becomes the target; while its average is
  more than 10 ms off, one frame per 704-frame chunk is dropped or repeated, the way squeezelite-esp32 skips or
  pauses frames for AirPlay (`components/squeezelite/decode_external.c`). Without playback reports nothing is
  corrected.
- **Skip, seek and pause.** A FLUSH empties the ring buffer, but the I2S speaker still holds about 500 ms of the old
  audio. While the source plays, `loop()` therefore stops the speaker (`speaker::Speaker::stop()` discards its buffer)
  and the output task holds the new audio back until the speaker reports stopped; the next write starts it again.
  `loop()` stops it only once the output task has parked: the I2S speaker's `play()` starts a speaker that is not
  running, so a write still in flight would restart it with stale audio and the flush would never see it stopped.
  `media_source` has no flush of its own, so the source gets the speaker of its one `speaker_source` pipeline
  (enforced at validation). Once the source is IDLE it never stops the speaker, because the next source may be using
  it.
- **Diagnostic counters.** Since boot: packets rtp.c played as silence because they never came (lost), dropped
  because they were already due (late) or got back through a resend request (recovered), packets that did not decode,
  packets dropped because the output fell behind (ring buffer full) and drift corrections. The RTP context and its own
  counters (reset on every FLUSH) end with the session, so rtp.c raises an event per packet instead of being polled.
- **Playout timing.** rtp.c hands frames over only within `hold` ms of their playtime, rather than as soon as they
  are ready (about 2 s early), so the jitter buffer absorbs late packets and the PCM ring buffer stays small. The RTP
  thread also pushes on a 20 ms timer, not only when a packet arrives, so Wi-Fi gaps and the end of a stream do not
  starve the output.
- **Session end without TEARDOWN.** When the sender vanishes or the session is aborted, `rtsp_thread` raises
  `RAOP_STOP`, so the source goes IDLE.
- **Second sender.** `rtsp_thread` accepts one waiting connection besides the session, answers its OPTIONS (with
  Apple-Challenge), and drops the current session only when that connection sends a full ANNOUNCE (take-over). Any
  other request from it would act on the running session, so it closes that connection; so does 5 s of silence. A
  probe or port scan does not end the session.
- **Unauthenticated input.** Anyone on the network can talk to port 5000, so the RTSP parser and the ALAC decoder
  bound what a sender controls; see `THIRD_PARTY.md` for the list. RTSP sockets have 2 s send and receive timeouts,
  so a sender that vanishes mid-request cannot block the RTSP task or the shutdown.

## Metadata and remote control

- **Metadata.** Only text metadata is advertised (`md=0`). The RTSP thread parses the DMAP body with
  `dmap_parser.c` (bounded: lengths are checked without pointer overflow, nesting stops at 8 levels) and raises
  `RAOP_METADATA`. The component copies title, artist and album into 128-byte buffers and publishes them from
  `loop()`; they are cleared when the session ends. The RTSP body cap is 16 KB, plenty for text.
- **No artwork.** The only ESPHome sink for a JPEG is `runtime_image`, which decodes for a local display (as
  Sendspin's `image` platform does, with its own decode task and frame buffers). The native API cannot hand an
  image to Home Assistant, and a typical speaker has no display. Artwork would also need a body cap of several
  hundred KB in PSRAM for every sender. So `md=1` is not advertised.
- **DACP and `CONFIG_MDNS_ENABLE_BROWSE`.** ESPHome's `mdns` component sets `CONFIG_MDNS_ENABLE_BROWSE=n`, but in
  `espressif/mdns` 1.15.0 that option only removes the continuous browse API (`mdns_browse_new`/`_delete`, guarded
  in `mdns.h`). The one-shot queries (`mdns_query_ptr`, `mdns_query_srv`, in `mdns_querier.c`) are not guarded and
  work with it off, so no override is needed. One would be possible: `add_idf_sdkconfig_option()` is last-write-wins
  and a platform's `to_code` (priority 0) runs after `mdns`'s (`NETWORK_SERVICES`, 55); a user's `sdkconfig_options`
  could not do it, because `esp32` applies those first (priority 1000).
- **Finding the sender's DACP server.** Like shairport-sync, the address is the RTSP peer and only the port comes
  from mDNS: a `_dacp._tcp` PTR query (as squeezelite does), matching the instance `iTunes_Ctrl_<DACP-ID>`. The port
  is looked up when the session opens and cached; a failed command looks it up again once.
- **Commands.** `GET /ctrl-int/1/{play,pause,nextitem,previtem}` with the `Active-Remote` header. Each lookup or
  command runs on a short-lived task (4 KB stack, PSRAM with `task_stack_in_psram`) that the main loop starts and
  frees, so no stack is held while DACP is idle and `loop()` never blocks. Connect, send and receive time out after
  2 s. The state follows when the sender acts on the command (FLUSH → PAUSED, packets → PLAYING); a sender paused for
  30 s is still disconnected by the stall timeout.
- **Stopping.** When `speaker_source` preempts AirPlay or Home Assistant stops it, `handle_command(STOP)` sends DACP
  `pause` and only then disconnects, so the sender does not carry on playing on its own speaker. The source goes
  IDLE at once and discards the audio, so the next source never waits for DACP. The disconnect follows the answer,
  or 1 s at the latest, because a sender may withdraw its remote control together with the receiver (shairport-sync
  treats the remote as valid only until the sender deselects it). The remote stays known after the session ends, so
  the pause still goes out when a lookup is running; a new session replaces it and drops a pause that has not
  started, and a sender that took over meanwhile is not disconnected. Sessions the sender ends itself (TEARDOWN,
  disconnect, take-over) and the stall and start timeouts disconnect without a pause.
- **`pause`, not `stop`.** squeezelite's `raop_disconnect()` sends `stop` and relies on the sender to end the session
  itself (it aborts only when the command fails), so `stop` ends playback and makes the sender give up the receiver.
  `pause` leaves the sender paused on its track and position; the disconnect then ends the session. shairport-sync
  sends neither when it drops a session (D-Bus `DropSession`, a second sender taking over).
- **Next and previous** reach the source only through the `media_player.next`/`previous` actions: ESPHome's native
  API does not carry those commands from Home Assistant, and `speaker_source` advertises only pause.

## Volume per source

`speaker_source` has one volume and mute for all sources. `request_volume_`/`request_mute_` are deferred to the next
scheduler pass and applied in order; `set_volume_`/`set_mute_state_` then notify every source on the main loop
(volume always, mute only when it changes) and save the level to flash. The Sendspin source passes each notification
on to Music Assistant and applies Music Assistant's volume through `request_volume_`, like the sender's.

- **Tracking.** `AirPlayMediaSource` follows the player's level from `notify_volume_changed`/`notify_mute_changed`.
  The player's `setup()` (priority `PROCESSOR`) always reports the volume, long before a sender can connect.
- **Saving.** `open_session_` saves the level before anything of the sender's is applied: the sender's volume only
  takes effect once the source plays, and `play_uri` requires an open session. It is kept in RAM only.
- **Restoring.** `end_session_` requests the saved volume and mute. Every way a session ends passes through it: STOP
  from `speaker_source` (preemption by Sendspin or another URI, Home Assistant's stop), and `sync_session_` for the
  sender's TEARDOWN or disconnect, a second sender's take-over, and the stall and start timeouts (both `raop_abort()`,
  which raises `RAOP_STOP`). A STOP ignored while our `play_uri` request is outstanding does not end the session.
- **Why at the session end.** The restore is issued after any volume this source requested during the session, so
  the deferred queue applies it last; a sender volume that arrives in the same loop pass after the end is only kept
  as pending, because the source is IDLE. It is also applied on the very next scheduler pass, before `speaker_source`
  starts the next source: after the STOP it waits for the speaker to stop before it calls `play_uri`. A volume set as
  Sendspin starts (by Music Assistant or Home Assistant) therefore comes after the restore and stays. Restoring later,
  once the next source plays, would override it. Only a change made in the same loop pass as the STOP is lost.
- **Take-over.** The restore requests are applied a pass later, so `restore_player_level_` takes the restored level as
  the player's at once. A session opening before they are applied saves that level, not the first sender's. A
  take-over is normally seen as a session end and a new session in separate passes, so the player briefly returns to
  the saved level in between, while no audio plays.
- **Mute.** The sender mutes at volume 0, and any volume above 0 from the sender unmutes, whoever set the mute (Home
  Assistant, Music Assistant, or the other sources before the session). The sender's slider is the AirPlay listener's
  control; a mute set elsewhere has no way to show on it. A mute in place when the session opens is part of the saved
  level, so the restore brings it back.
