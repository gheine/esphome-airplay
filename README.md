# esphome-airplay

[![CI](https://github.com/gheine/esphome-airplay/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/gheine/esphome-airplay/actions/workflows/ci.yml)

An [ESPHome](https://esphome.io) external component that turns an ESP32 speaker into an AirPlay 1 (RAOP) receiver.
iPhones, iPads and Macs see it in the AirPlay picker and stream to it directly. It plugs into ESPHome's
`speaker_source` media player as a `media_source`, so it shares the speaker with
[Sendspin](https://esphome.io/components/sendspin/) / Music Assistant: whichever source starts last plays.

The RAOP protocol code comes from [squeezelite-esp32](https://github.com/sle118/squeezelite-esp32) and the decoder
is Apple's ALAC reference decoder; see [THIRD_PARTY.md](THIRD_PARTY.md).

**Status:** early. Tested on an ESP32-S3 with octal PSRAM and a PCM5102A DAC, next to Sendspin from Music Assistant.

## Requirements

- ESP32 with PSRAM (an ESP32-S3 with octal PSRAM is tested), ESP-IDF framework, mDNS enabled
- An I2S DAC
- ESPHome **2026.11.1** (the `media_source` API is new and still changing; see `requirements.txt`)

## Configuration

```yaml
external_components:
  - source: github://gheine/esphome-airplay
    components: [airplay, airplay_raop, airplay_alac]

speaker:
  - platform: i2s_audio
    id: i2s_speaker
    # ... pins and DAC settings

sendspin:

media_source:
  - platform: sendspin
    id: sendspin_source
  - platform: airplay
    id: airplay_source

media_player:
  - platform: speaker_source
    id: speaker_player
    name: Speaker
    media_pipeline:
      speaker: i2s_speaker
      sources: [sendspin_source, airplay_source]

binary_sensor:
  - platform: airplay
    name: AirPlay Active

text_sensor:
  - platform: airplay
    type: sender
    name: AirPlay Sender
  - platform: airplay
    type: title
    name: AirPlay Title
  - platform: airplay
    type: artist
    name: AirPlay Artist
  - platform: airplay
    type: album
    name: AirPlay Album
```

A complete device is in [`example/speaker.yaml`](example/speaker.yaml).

### `media_source` platform `airplay`

| Option | Default | Description |
|---|---|---|
| `name` | `friendly_name`, else the node name | Name shown in the AirPlay picker, at most 50 bytes |
| `port` | `5000` | RTSP port |
| `buffer_size` | `720896` | Jitter buffer in bytes, allocated in PSRAM: 720896 to 1441792 (512 to 1024 packets of 1408 bytes, about 4 to 8 s). Only a power-of-two number of packets is used, so values between the two ends add nothing |
| `task_stack_in_psram` | `false` | Put the RTSP, RTP and output task stacks in PSRAM. The session contexts (about 18 KB) go to PSRAM either way |

One `airplay` media source per device, in the sources of exactly one `speaker_source` pipeline.

### Sensors

- `binary_sensor` platform `airplay`: on while a sender is streaming.
- `text_sensor` platform `airplay`, chosen with `type`:
  - `sender` (the default): the sender's device name, or its IP address when it sends none.
  - `title`, `artist`, `album`: the track playing, as far as the sender reports it (Music and most players do;
    some apps send nothing). Cut to 127 bytes.

  All are empty while no sender is streaming. Artwork is not supported.
- `sensor` platform `airplay`, chosen with `type`: diagnostic counters since boot, to tell Wi-Fi trouble from an
  output that cannot keep up. Published at most once a second.
  - `lost_packets`: packets that never arrived in time and played as silence.
  - `late_packets`: packets dropped because they were already due when they left the jitter buffer.
  - `recovered_packets`: packets that went missing and came back through a resend request.
  - `decode_errors`: packets that did not decode and played as silence.
  - `dropped_packets`: decoded packets dropped because the output fell behind.
  - `drift_corrections`: frames dropped or repeated to keep the sender's and the DAC's clocks in step; a steady
    trickle is normal.

When the sender skips, seeks or pauses, the receiver also drops what the speaker has buffered, so the change is heard
at once instead of after the speaker's buffer (about 500 ms) has played out.

### Remote control

Play and pause in Home Assistant are passed on to the sender (DACP), as are the media player's
`media_player.next` and `media_player.previous` actions. Home Assistant's media card has no next and previous
buttons for ESPHome media players, so use the actions, for example from template buttons:

```yaml
button:
  - platform: template
    name: Next Track
    on_press:
      - media_player.next: speaker_player
  - platform: template
    name: Previous Track
    on_press:
      - media_player.previous: speaker_player
```

The media player follows the sender: it shows paused once the sender pauses. With a sender that offers no
remote control (no `DACP-ID` header), the commands are only logged.

### Volume

AirPlay and the other sources each keep their own volume. When a sender starts streaming, the receiver remembers the
media player's volume and mute, and the sender's volume slider takes over; at the bottom it mutes the player.
iPhones, iPads and Macs send their own volume for each receiver when they connect, so AirPlay starts at the level it
had last time on that sender.

During the session, every volume or mute change, from the sender, Home Assistant or Music Assistant, is AirPlay's.
Moving the sender's slider above the bottom always unmutes and plays at its level, whoever set the mute: Home
Assistant, Music Assistant, or the other sources before the session.

When the session ends, whether Sendspin or Home Assistant took over, Home Assistant pressed stop, the sender
disconnected or went silent, the remembered volume and mute come back and Sendspin reports them to Music Assistant.
A second sender taking over continues the same session and does not change what is remembered. The remembered level
is kept in RAM only; after a reboot during AirPlay the media player starts at its last volume, which is AirPlay's.

### Sample rate

AirPlay 1 always sends 44.1 kHz; Sendspin defaults to 48 kHz. Neither needs resampling: an I2S speaker in the
default `i2s_mode: primary` re-clocks the bus to each stream's rate when it starts, and `speaker_source` restarts the
speaker when it switches sources. The DAC has to follow the rate change on its own, as DACs that derive their clock
from BCK do (PCM5102A, MAX98357A). A `mixer` runs at one fixed rate, so with an announcement pipeline both sources
are set to 44.1 kHz (below).

### Announcements

To play announcements over music, put a `mixer` speaker with two inputs in front of the I2S speaker: one input
for the `media_pipeline`, the other for an `announcement_pipeline` with a media source of its own. With an
`audio_file` source, for example, a chime stored in the firmware plays over AirPlay or Sendspin:

```yaml
speaker:
  - platform: i2s_audio
    id: i2s_speaker
    # ... pins and DAC settings
    sample_rate: 44100
  - platform: mixer
    output_speaker: i2s_speaker
    source_speakers:
      - id: media_input
      - id: announcement_input

audio_file:
  - id: chime
    file:
      type: local
      path: chime.flac

media_source:
  - platform: sendspin
    id: sendspin_source
    sample_rate: 44100
  - platform: airplay
    id: airplay_source
  - platform: audio_file
    id: chime_source

media_player:
  - platform: speaker_source
    name: Speaker
    media_pipeline:
      speaker: media_input
      sources: [sendspin_source, airplay_source]
    announcement_pipeline:
      speaker: announcement_input
      sources: [chime_source]
```

Play it with `media_player.play_media`, `media_content_id: audio-file://chime` and `announce: true`.

## Behaviour

| Situation | What happens |
|---|---|
| A sender starts streaming | The receiver asks the media player to play `airplay://current`; whatever was playing (e.g. Sendspin) is stopped |
| Sendspin or Home Assistant starts something else, or Home Assistant presses stop | The sender is paused (if it offers remote control) and the AirPlay session disconnected, so the sender does not carry on playing on its own speaker |
| A second sender starts streaming while one is playing | The new sender takes over |
| Pause, skip or seek on the sender | The media player shows paused until audio resumes |
| Play, pause, next or previous in Home Assistant during AirPlay | Sent to the sender, which pauses, resumes or skips |
| The sender changes track | Title, artist and album sensors update |
| Play in Home Assistant after AirPlay ended | Nothing; playback is started from the sender |
| Sender volume slider | Sets the media player's volume (and mute at the bottom) |
| Volume or mute changed in Home Assistant or Music Assistant during AirPlay | Applied to AirPlay, but the sender's slider does not move |
| The AirPlay session ends, however it ends | The volume and mute from before the session come back (see [Volume](#volume)) |
| No audio for 30 s (e.g. paused that long, or the sender vanished) | The session is disconnected |

Not supported: AirPlay 2, multi-room sync, password/PIN pairing, artwork, track progress, and moving the
sender's volume slider from Home Assistant.

## Development

- Host test for the DMAP metadata parser: `make -C tests/dmap test`.
- Host test for the ALAC decoder: `make -C tests/alac test`. `make -C tests/alac fixture ALAC_SRC=<path>/alac/codec`
  regenerates the test fixture with Apple's encoder from a checkout of [philippe44/alac](https://github.com/philippe44/alac).
- Build check: `esphome compile example/speaker.yaml` (needs an `example/secrets.yaml` with `wifi_ssid` and
  `wifi_password`).
- [CI](.github/workflows/ci.yml) runs both host tests and the build check on every push and pull request, and fails
  on any compiler warning in `airplay`, `airplay_raop` or `airplay_alac`.
- Design notes are in [`docs/NOTES.md`](docs/NOTES.md).

## License

GPLv3, see [LICENSE](LICENSE). Vendored code keeps its own license; see [THIRD_PARTY.md](THIRD_PARTY.md).

AirPlay is a trademark of Apple Inc. This project is not affiliated with or endorsed by Apple.
