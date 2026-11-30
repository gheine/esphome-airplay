// Generates the ALAC fixture used by test_alac.cpp with Apple's reference encoder.
// Build and run with `make -C tests/alac fixture`; needs the philippe44/alac checkout (ALAC_SRC).

#include <arpa/inet.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "ALACAudioTypes.h"
#include "ALACEncoder.h"

#include "fixture_format.h"

static void fail(const char *message) {
  std::fprintf(stderr, "gen_fixture: %s\n", message);
  std::exit(1);
}

static std::vector<int16_t> make_pcm() {
  std::vector<int16_t> pcm(FIXTURE_FRAMES * FIXTURE_CHANNELS);
  const size_t noise_start = (FIXTURE_PACKETS - 1) * FIXTURE_FRAMES_PER_PACKET;
  uint32_t lcg = 12345;
  for (size_t i = 0; i < FIXTURE_FRAMES; i++) {
    if (i < noise_start) {
      const double t = static_cast<double>(i) / FIXTURE_SAMPLE_RATE;
      pcm[2 * i] = static_cast<int16_t>(std::lround(26000.0 * std::sin(2.0 * M_PI * 440.0 * t)));
      pcm[2 * i + 1] = static_cast<int16_t>(std::lround(20000.0 * std::sin(2.0 * M_PI * 1000.0 * t)));
    } else {
      // Low-level noise keeps the predictor busy while the packet still fits an AirPlay UDP payload
      for (int ch = 0; ch < FIXTURE_CHANNELS; ch++) {
        lcg = lcg * 1103515245u + 12345u;
        pcm[2 * i + ch] = static_cast<int16_t>(static_cast<int32_t>(lcg >> 16) % 2048 - 1024);
      }
    }
  }
  return pcm;
}

int main(int argc, char **argv) {
  if (argc != 3) {
    fail("usage: gen_fixture <packets.bin> <pcm.bin>");
  }

  AudioFormatDescription input{};
  input.mSampleRate = FIXTURE_SAMPLE_RATE;
  input.mFormatID = kALACFormatLinearPCM;
  input.mFormatFlags = kALACFormatFlagIsSignedInteger | kALACFormatFlagIsPacked | kALACFormatFlagsNativeEndian;
  input.mBytesPerPacket = FIXTURE_CHANNELS * 2;
  input.mFramesPerPacket = 1;
  input.mBytesPerFrame = FIXTURE_CHANNELS * 2;
  input.mChannelsPerFrame = FIXTURE_CHANNELS;
  input.mBitsPerChannel = 16;

  AudioFormatDescription output{};
  output.mSampleRate = FIXTURE_SAMPLE_RATE;
  output.mFormatID = kALACFormatAppleLossless;
  output.mFormatFlags = 1;  // 16-bit source data
  output.mFramesPerPacket = FIXTURE_FRAMES_PER_PACKET;
  output.mChannelsPerFrame = FIXTURE_CHANNELS;

  ALACEncoder encoder;
  encoder.SetFrameSize(FIXTURE_FRAMES_PER_PACKET);
  if (encoder.InitializeEncoder(output) != 0) {
    fail("cannot initialise the encoder");
  }

  // The test builds its decoder from the AirPlay fmtp line, as rtp.c does, so the encoder must agree with it
  // GetConfig() returns the multi-byte fields big-endian, as they appear in the magic cookie
  ALACSpecificConfig config;
  encoder.GetConfig(config);
  if (ntohl(config.frameLength) != FIXTURE_FRAMES_PER_PACKET || config.bitDepth != 16 || config.pb != FIXTURE_PB ||
      config.mb != FIXTURE_MB || config.kb != FIXTURE_KB || config.numChannels != FIXTURE_CHANNELS ||
      ntohs(config.maxRun) != FIXTURE_MAX_RUN) {
    fail("encoder parameters differ from the AirPlay fmtp line");
  }

  std::vector<int16_t> pcm = make_pcm();
  FILE *packets = std::fopen(argv[1], "wb");
  if (packets == nullptr) {
    fail("cannot open the packet file");
  }
  std::vector<unsigned char> encoded(FIXTURE_FRAMES_PER_PACKET * FIXTURE_CHANNELS * 4 + 16);
  for (size_t p = 0; p < FIXTURE_PACKETS; p++) {
    auto *in = reinterpret_cast<unsigned char *>(&pcm[p * FIXTURE_FRAMES_PER_PACKET * FIXTURE_CHANNELS]);
    int32_t bytes = FIXTURE_FRAMES_PER_PACKET * FIXTURE_CHANNELS * 2;
    if (encoder.Encode(input, output, in, encoded.data(), &bytes) != 0) {
      fail("encoding failed");
    }
    const uint8_t len[2] = {static_cast<uint8_t>(bytes & 0xff), static_cast<uint8_t>(bytes >> 8)};
    std::fwrite(len, 1, 2, packets);
    std::fwrite(encoded.data(), 1, bytes, packets);
  }
  std::fclose(packets);

  FILE *raw = std::fopen(argv[2], "wb");
  if (raw == nullptr) {
    fail("cannot open the PCM file");
  }
  std::fwrite(pcm.data(), sizeof(int16_t), pcm.size(), raw);
  std::fclose(raw);
  return 0;
}
