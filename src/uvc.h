// The parts of the USB Video Class that don't touch USB: reading a card's descriptors into formats, and putting
// payloads back together into frames. Kept apart from capture_usb.cpp so tests/test_uvc.cpp can feed them bytes.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

#include "capture.h"

namespace uvc {

constexpr uint8_t kClassVideo = 0x0E, kSubControl = 1, kSubStreaming = 2, kCsInterface = 0x24;
enum : uint8_t {
  VC_HEADER = 0x01,
  VS_FORMAT_UNCOMPRESSED = 0x04,
  VS_FRAME_UNCOMPRESSED = 0x05,
  VS_FORMAT_MJPEG = 0x06,
  VS_FRAME_MJPEG = 0x07,
  VS_COLORFORMAT = 0x0D,
  VS_FORMAT_FRAME_BASED = 0x10,
  VS_FRAME_FRAME_BASED = 0x11,
};

inline uint16_t le16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
inline uint32_t le32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
inline void put16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v), p[1] = uint8_t(v >> 8); }
inline void put32(uint8_t* p, uint32_t v) {
  for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));
}

struct FrameDesc {
  uint8_t index = 0;
  uint16_t w = 0, h = 0;
  std::vector<uint32_t> intervals;  // 100 ns units, fastest first
  uint32_t maxBytes = 0;
};
struct FormatDesc {
  uint8_t index = 0;
  cap::PixelFormat fmt = cap::PixelFormat::Unknown;
  std::vector<FrameDesc> frames;
  cap::Matrix matrix = cap::Matrix::BT601;  // UVC's default (SMPTE 170M) when there's no colour descriptor
};
struct Alt {
  uint8_t alt = 0, ep = 0;
  uint32_t bytes = 0;  // per (micro)frame
};
struct StreamIf {
  uint8_t ifnum = 0;
  std::vector<FormatDesc> formats;
  uint8_t bulkEp = 0;  // non-zero: the card streams over bulk on alt 0
  std::vector<Alt> isoAlts;
};

// The class-specific descriptors of a VideoStreaming interface (formats, frames, colour) into s.formats.
void parseStreamingDescriptors(const std::vector<uint8_t>& d, StreamIf& s);
// Every format x size x rate the interface offers.
std::vector<cap::Mode> modesOf(const StreamIf& s);
// The probe length for a UVC version: 26 bytes for 1.0, 34 for 1.1, 48 for 1.5.
int probeLength(uint16_t bcdUVC);

// Payloads in, whole frames out to a Mailbox. A payload is a header (FID flips every frame, EOF marks the last
// payload of one, ERR marks a broken one) followed by picture bytes.
class Assembler {
 public:
  Assembler(cap::Mailbox* out, const cap::Mode& m, size_t capacity, cap::Matrix matrix);
  void payload(const uint8_t* p, size_t n);

  uint64_t frames() const { return frames_; }
  uint64_t broken() const { return broken_; }
  uint64_t badHeaders() const { return badHeaders_; }

 private:
  void finish();

  cap::Mailbox* out_;
  cap::Mode mode_;
  size_t capacity_, expected_, len_ = 0;
  cap::Matrix matrix_;
  bool haveFid_ = false, lastFid_ = false, bad_ = false;
  uint64_t frames_ = 0, broken_ = 0, badHeaders_ = 0;
};

}  // namespace uvc
