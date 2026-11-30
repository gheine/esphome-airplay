#include "alac_wrapper.h"

#include "ALACBitUtilities.h"
#include "ALACDecoder.h"

struct alac_codec_s {
  ALACDecoder decoder;
  // rtp.c passes only the packet start, so the bit reader is bounded by the largest packet the stream allows
  uint32_t max_packet_bytes;
};

extern "C" struct alac_codec_s *alac_create_decoder(int magic_cookie_size, unsigned char *magic_cookie,
                                                    unsigned char *sample_size, unsigned *sample_rate,
                                                    unsigned char *channels, unsigned int *block_size) {
  auto *codec = new alac_codec_s();
  if (codec->decoder.Init(magic_cookie, magic_cookie_size) != 0) {
    delete codec;
    return nullptr;
  }

  const ALACSpecificConfig &config = codec->decoder.mConfig;
  codec->max_packet_bytes = config.maxFrameBytes != 0
                                ? config.maxFrameBytes
                                : config.frameLength * config.numChannels * (config.bitDepth / 8) +
                                      kALACMaxEscapeHeaderBytes;

  *sample_size = config.bitDepth;
  *sample_rate = config.sampleRate;
  *channels = config.numChannels;
  *block_size = config.frameLength;
  return codec;
}

extern "C" void alac_delete_decoder(struct alac_codec_s *codec) { delete codec; }

extern "C" bool alac_to_pcm(struct alac_codec_s *codec, unsigned char *input, unsigned char *output, char channels,
                            unsigned *out_frames) {
  BitBuffer bits;
  BitBufferInit(&bits, input, codec->max_packet_bytes);
  uint32_t frames = 0;
  const int32_t status =
      codec->decoder.Decode(&bits, output, codec->decoder.mConfig.frameLength, static_cast<uint32_t>(channels), &frames);
  *out_frames = status == 0 ? frames : 0;
  return status == 0;
}
