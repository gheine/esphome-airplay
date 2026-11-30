#pragma once

#include <cstddef>

// Packets file: for each packet a little-endian uint16 length, then the ALAC packet.
// PCM file: interleaved little-endian int16 stereo, the encoder's input.

// The fmtp line AirPlay senders announce: "96 352 0 16 40 10 14 2 255 0 0 44100"
static constexpr int FIXTURE_FMTP[12] = {96, 352, 0, 16, 40, 10, 14, 2, 255, 0, 0, 44100};

static constexpr unsigned FIXTURE_SAMPLE_RATE = 44100;
static constexpr unsigned FIXTURE_CHANNELS = 2;
static constexpr unsigned FIXTURE_FRAMES_PER_PACKET = 352;
static constexpr unsigned FIXTURE_PB = 40;
static constexpr unsigned FIXTURE_MB = 10;
static constexpr unsigned FIXTURE_KB = 14;
static constexpr unsigned FIXTURE_MAX_RUN = 255;
static constexpr size_t FIXTURE_PACKETS = 64;
static constexpr size_t FIXTURE_FRAMES = FIXTURE_PACKETS * FIXTURE_FRAMES_PER_PACKET;
