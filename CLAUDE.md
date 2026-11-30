# esphome-airplay

ESPHome external component adding an AirPlay 1 (RAOP) receiver as a `media_source`
platform, used next to the Sendspin media source in a `speaker_source` media player.

## Layout
- components/airplay/        the component (media_source.py, airplay_media_source.*, dacp_client.* remote control,
                             raop_platform.* glue, sensors)
- components/airplay_raop/   vendored from squeezelite-esp32 (MIT), keep headers; raop_sink.c is not vendored
- components/airplay_alac/   vendored Apple ALAC decoder (Apache 2.0), decoder only, plus our alac_wrapper
                             (ESPHome compiles no subdirectories, so each vendored part is its own component)
- example/speaker.yaml       generic device: ESP32-S3 + PSRAM, i2s re-clocked per source, no mixer
- tests/                     host-side tests (g++, no ESPHome): alac/ decoder, dmap/ metadata parser
- docs/NOTES.md              design notes: threads, events, audio path, DACP, volume
- THIRD_PARTY.md             one entry per vendored directory

## Reference code
- ESPHome 2026.11.1 (https://github.com/esphome/esphome): `media_source`, `speaker_source`, `sendspin/media_source`
  (the pattern new code follows), `mdns`, `socket`
- squeezelite-esp32 (https://github.com/sle118/squeezelite-esp32), `components/raop/` on `master-v4.3`: origin of
  the vendored RAOP code; the commit is in THIRD_PARTY.md
- philippe44/alac (https://github.com/philippe44/alac), `codec/`: origin of the vendored decoder and the encoder used
  to generate the test fixture
- shairport-sync (https://github.com/mikebrady/shairport-sync): protocol reference only; different license, don't copy

## Rules
- ESP32 + ESP-IDF only. ESPHome 2026.11.1, pinned in requirements.txt; read reference code at the same version.
- Model new code on ESPHome's `esphome/components/sendspin/media_source/`.
- State changes only through set_state_(). RAOP/RTP threads never touch
  component state directly: they set atomic flags and call enable_loop_soon_any_context();
  loop() applies them and disables itself again.
- The RTP thread only copies PCM into a ring buffer (it holds the jitter-buffer lock); the
  output task drains it into write_output(), which may block up to timeout_ms.
- Large buffers and the RAOP contexts go in PSRAM first; task stacks go in PSRAM only when
  task_stack_in_psram is set.
- Keep vendored code diffs minimal and mark changes with `// esphome-airplay:`.
- Every vendored directory keeps its LICENSE file and an entry in THIRD_PARTY.md.
- Build check: `esphome compile example/speaker.yaml`. Host tests: `make -C tests/alac test`, `make -C tests/dmap test`.
