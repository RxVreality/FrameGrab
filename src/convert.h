// Turns one captured frame (whatever the capture card sends) into RGBA pixels for the screen.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace cap {

// What the capture card can send. YUYV and NV12 come raw (no decode, lowest delay). MJPEG is compressed and has to
// be decoded first, which cheap USB 2 cards need for 1080p.
enum class PixelFormat { Unknown, YUYV, UYVY, NV12, MJPEG, RGB24, BGR24 };
const char* formatName(PixelFormat f);
bool isCompressed(PixelFormat f);
// Bytes in one raw frame, or 0 for compressed formats.
size_t rawFrameBytes(PixelFormat f, uint32_t w, uint32_t h);

// How the card encoded colour. UVC's default when a card doesn't say is BT.601 with limited range (16-235).
enum class Matrix { BT601, BT709 };
enum class Range { Limited, Full };

class Converter {
 public:
  Converter();
  ~Converter();
  Converter(const Converter&) = delete;
  Converter& operator=(const Converter&) = delete;

  // Write w*h RGBA pixels (alpha 255) to dst, rows dstStride bytes apart. false and a reason in *err if the frame
  // is short or won't decode; dst is then left as it was, so the screen keeps the last good picture.
  bool toRGBA(PixelFormat f, const uint8_t* src, size_t len, uint32_t w, uint32_t h, uint8_t* dst, size_t dstStride,
              Matrix m, Range r, std::string* err);

  // Splits raw conversion across this many threads (1 = on the calling thread).
  void setThreads(int n);

 private:
  struct Impl;
  Impl* p;
};

}  // namespace cap
