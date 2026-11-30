// Parses hand-built DMAP messages of the kind AirPlay senders POST with SET_PARAMETER, including malformed ones.

#include "dmap_parser.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

struct Track {
  std::string title, artist, album;
};

void on_string(void *ctx, const char *code, const char *name, const char *buf, size_t len) {
  auto *track = static_cast<Track *>(ctx);
  if (!std::strcmp(code, "minm")) {
    track->title.assign(buf, len);
  } else if (!std::strcmp(code, "asar")) {
    track->artist.assign(buf, len);
  } else if (!std::strcmp(code, "asal")) {
    track->album.assign(buf, len);
  }
}

std::string field(const char *code, uint32_t length, const std::string &payload) {
  std::string out(code, 4);
  for (int shift = 24; shift >= 0; shift -= 8) {
    out += static_cast<char>((length >> shift) & 0xff);
  }
  return out + payload;
}

std::string field(const char *code, const std::string &payload) {
  return field(code, static_cast<uint32_t>(payload.size()), payload);
}

int parse(const std::string &message, Track &track) {
  dmap_settings settings{};
  settings.on_string = on_string;
  settings.ctx = &track;
  // A heap copy of exactly the message size, so AddressSanitizer catches any read past its end
  auto *buffer = new char[message.size()];
  std::memcpy(buffer, message.data(), message.size());
  const int result = dmap_parse(&settings, buffer, message.size());
  delete[] buffer;
  return result;
}

int failures = 0;

void check(bool condition, const char *what) {
  std::printf("%s: %s\n", condition ? "PASS" : "FAIL", what);
  failures += condition ? 0 : 1;
}

}  // namespace

int main() {
  // mper (an 8-byte id) is not in the reduced field table, so the parser has to skip it
  const std::string item = field("mper", std::string(8, '\x01')) + field("asal", "Album") +
                           field("asar", "Artist \xc3\xa9") + field("minm", "Title");
  const std::string message = field("mlit", item);

  Track track;
  check(parse(message, track) == 0, "well-formed message parses");
  check(track.title == "Title" && track.artist == "Artist \xc3\xa9" && track.album == "Album",
        "title, artist and album are extracted");

  Track truncated;
  check(parse(message.substr(0, message.size() - 3), truncated) != 0, "message cut short is rejected");

  Track overlong;
  check(parse(field("mlit", static_cast<uint32_t>(item.size() + 1), item), overlong) != 0,
        "length one past the end is rejected");

  // On a 32-bit target, start + 0xfffffff8 wraps around below the end of the buffer
  Track wrapping;
  check(parse(field("minm", 0xfffffff8u, "Title"), wrapping) != 0 && wrapping.title.empty(),
        "length that wraps the address space is rejected");

  Track trailing;
  check(parse(message + "abc", trailing) != 0, "trailing bytes shorter than a header are rejected");

  std::string nested = field("minm", "Deep");
  for (int i = 0; i < 64; i++) {
    nested = field("mlit", nested);
  }
  Track deep;
  check(parse(nested, deep) != 0 && deep.title.empty(), "nesting beyond the depth limit is rejected");

  Track empty;
  check(parse(std::string(), empty) == 0, "empty body parses to nothing");

  return failures == 0 ? 0 : 1;
}
