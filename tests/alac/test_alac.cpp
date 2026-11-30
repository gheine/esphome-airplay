// Decodes the committed fixture through alac_wrapper, set up the way rtp.c sets it up, and checks the
// result is bit-exact against the PCM the encoder was given. Also feeds it a crafted packet first.

#include <arpa/inet.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "alac_wrapper.h"
#include "fixture_format.h"

static std::vector<uint8_t> read_file(const char *path) {
  std::vector<uint8_t> data;
  FILE *file = std::fopen(path, "rb");
  if (file == nullptr) {
    return data;
  }
  uint8_t chunk[4096];
  size_t n;
  while ((n = std::fread(chunk, 1, sizeof(chunk), file)) > 0) {
    data.insert(data.end(), chunk, chunk + n);
  }
  std::fclose(file);
  return data;
}

// Same layout and byte order as alac_init() in rtp.c
static struct alac_codec_s *create_decoder_like_rtp() {
  struct {
    uint32_t frameLength;
    uint8_t compatibleVersion;
    uint8_t bitDepth;
    uint8_t pb;
    uint8_t mb;
    uint8_t kb;
    uint8_t numChannels;
    uint16_t maxRun;
    uint32_t maxFrameBytes;
    uint32_t avgBitRate;
    uint32_t sampleRate;
  } config;
  const int *fmtp = FIXTURE_FMTP;
  config.frameLength = htonl(fmtp[1]);
  config.compatibleVersion = fmtp[2];
  config.bitDepth = fmtp[3];
  config.pb = fmtp[4];
  config.mb = fmtp[5];
  config.kb = fmtp[6];
  config.numChannels = fmtp[7];
  config.maxRun = htons(fmtp[8]);
  config.maxFrameBytes = htonl(fmtp[9]);
  config.avgBitRate = htonl(fmtp[10]);
  config.sampleRate = htonl(fmtp[11]);

  unsigned char sample_size, channels;
  unsigned sample_rate, block_size;
  struct alac_codec_s *codec = alac_create_decoder(sizeof(config), reinterpret_cast<unsigned char *>(&config),
                                                   &sample_size, &sample_rate, &channels, &block_size);
  if (codec != nullptr && (sample_size != 16 || sample_rate != FIXTURE_SAMPLE_RATE ||
                           channels != FIXTURE_CHANNELS || block_size != FIXTURE_FRAMES_PER_PACKET)) {
    std::fprintf(stderr, "decoder reports %u bit, %u Hz, %u channels, %u frames\n", sample_size, sample_rate,
                 channels, block_size);
    alac_delete_decoder(codec);
    return nullptr;
  }
  return codec;
}

// Writes bits most significant first, the order the ALAC bit reader uses
class BitWriter {
 public:
  explicit BitWriter(std::vector<uint8_t> &out) : out_(out) {}
  void put(uint32_t value, unsigned bits) {
    while (bits-- > 0) {
      if (this->bit_ % 8 == 0) {
        this->out_.at(this->bit_ / 8) = 0;
      }
      this->out_.at(this->bit_ / 8) |= ((value >> bits) & 1) << (7 - this->bit_ % 8);
      this->bit_++;
    }
  }

 private:
  std::vector<uint8_t> &out_;
  size_t bit_{0};
};

// A stereo element whose partial-frame header claims more samples than a frame holds must be refused before the
// decoder writes past its buffers
static bool rejects_oversized_partial_frame(struct alac_codec_s *codec) {
  std::vector<uint8_t> packet(1408, 0);
  BitWriter bits(packet);
  bits.put(1, 3);   // ID_CPE
  bits.put(0, 4);   // element instance tag
  bits.put(0, 12);  // unused header
  bits.put(0b1001, 4);  // partial frame, no shift, escape (uncompressed samples)
  bits.put(FIXTURE_FRAMES_PER_PACKET * 4, 32);

  constexpr uint8_t GUARD = 0xA5;
  const size_t frame_bytes = FIXTURE_FRAMES_PER_PACKET * FIXTURE_CHANNELS * 2;
  std::vector<uint8_t> pcm(frame_bytes + 64, GUARD);
  unsigned frames = 1;
  const bool decoded = alac_to_pcm(codec, packet.data(), pcm.data(), FIXTURE_CHANNELS, &frames);
  const bool guard_intact = std::all_of(pcm.begin() + frame_bytes, pcm.end(), [](uint8_t b) { return b == GUARD; });
  if (decoded || frames != 0 || !guard_intact) {
    std::fprintf(stderr, "FAIL: oversized partial frame %s, %u frames, guard %s\n", decoded ? "decoded" : "refused",
                 frames, guard_intact ? "intact" : "overwritten");
    return false;
  }
  return true;
}

int main(int argc, char **argv) {
  if (argc != 3) {
    std::fprintf(stderr, "usage: test_alac <packets.bin> <pcm.bin>\n");
    return 2;
  }
  const std::vector<uint8_t> packets = read_file(argv[1]);
  const std::vector<uint8_t> expected = read_file(argv[2]);
  if (packets.empty() || expected.size() != FIXTURE_FRAMES * FIXTURE_CHANNELS * 2) {
    std::fprintf(stderr, "FAIL: missing or truncated fixture\n");
    return 1;
  }

  struct alac_codec_s *codec = create_decoder_like_rtp();
  if (codec == nullptr) {
    std::fprintf(stderr, "FAIL: cannot create the decoder\n");
    return 1;
  }
  if (!rejects_oversized_partial_frame(codec)) {
    return 1;
  }

  // rtp.c decodes from a packet-sized buffer, so each packet gets its own copy with slack behind it
  std::vector<uint8_t> packet(1408);
  std::vector<uint8_t> decoded;
  std::vector<uint8_t> pcm(FIXTURE_FRAMES_PER_PACKET * FIXTURE_CHANNELS * 2);
  size_t offset = 0;
  size_t count = 0;
  while (offset + 2 <= packets.size()) {
    const size_t len = packets[offset] | (packets[offset + 1] << 8);
    offset += 2;
    if (len > packet.size() || offset + len > packets.size()) {
      std::fprintf(stderr, "FAIL: packet %zu has a bad length %zu\n", count, len);
      return 1;
    }
    std::fill(packet.begin(), packet.end(), 0);
    std::memcpy(packet.data(), &packets[offset], len);
    offset += len;

    unsigned frames = 0;
    if (!alac_to_pcm(codec, packet.data(), pcm.data(), FIXTURE_CHANNELS, &frames) ||
        frames != FIXTURE_FRAMES_PER_PACKET) {
      std::fprintf(stderr, "FAIL: packet %zu decoded to %u frames\n", count, frames);
      return 1;
    }
    decoded.insert(decoded.end(), pcm.begin(), pcm.end());
    count++;
  }
  alac_delete_decoder(codec);

  if (count != FIXTURE_PACKETS || decoded != expected) {
    std::fprintf(stderr, "FAIL: %zu packets decoded, output %s the encoder input\n", count,
                 decoded == expected ? "matches" : "differs from");
    return 1;
  }
  std::printf("PASS: oversized partial frame refused; %zu packets, %zu frames bit-exact\n", count, FIXTURE_FRAMES);
  return 0;
}
