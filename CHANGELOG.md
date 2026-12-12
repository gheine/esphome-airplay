# Changelog

All notable changes to this project are documented here. Versions are git tags, used as
`github://gheine/esphome-airplay@<version>`.

## Unreleased

### Added

- `sensor` platform `airplay` with six diagnostic counters since boot, chosen with `type`: `lost_packets`,
  `late_packets`, `recovered_packets`, `decode_errors`, `dropped_packets` and `drift_corrections`. They tell Wi-Fi
  trouble from an output that cannot keep up. Published at most once a second.

### Changed

- Skip, seek and pause on the sender are heard at once: the speaker's buffered audio (about 500 ms) is dropped
  instead of playing out.
- The `airplay` media source must be in the sources of exactly one `speaker_source` pipeline. A configuration that
  lists it in none or in several now fails validation.

## 0.0.1

First release.

- AirPlay 1 (RAOP) receiver as a `media_source` for `speaker_source`, next to Sendspin.
- mDNS advertisement, pre-buffering and clock drift correction between the sender and the DAC.
- Sender volume and mute; each source keeps its own volume level.
- Text sensors for the sender and the track (title, artist, album), and a binary sensor while a sender streams.
- Play, pause, next and previous sent back to the sender over DACP.
- Each source plays at its own sample rate.
