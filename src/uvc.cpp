// Written from the USB Video Class 1.5 spec, section 3.9 (streaming descriptors) and 2.4.3.3 (payload headers).
#include "uvc.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "app.h"

namespace uvc {

using cap::PixelFormat;

namespace {
PixelFormat fromGuid(const uint8_t* g) {
  // The first four bytes of a UVC format GUID are its FourCC.
  if (!memcmp(g, "YUY2", 4) || !memcmp(g, "YUYV", 4)) return PixelFormat::YUYV;
  if (!memcmp(g, "UYVY", 4)) return PixelFormat::UYVY;
  if (!memcmp(g, "NV12", 4)) return PixelFormat::NV12;
  if (!memcmp(g, "MJPG", 4)) return PixelFormat::MJPEG;
  return PixelFormat::Unknown;
}
}  // namespace

void parseStreamingDescriptors(const std::vector<uint8_t>& d, StreamIf& s) {
  FormatDesc* fmt = nullptr;
  for (size_t i = 0; i + 3 <= d.size();) {
    uint8_t len = d[i];
    if (len < 3 || i + len > d.size()) break;
    const uint8_t* p = &d[i];
    i += len;
    if (p[1] != kCsInterface) continue;
    switch (p[2]) {
      case VS_FORMAT_UNCOMPRESSED:
      case VS_FORMAT_FRAME_BASED:
        if (len < 21) break;
        s.formats.push_back({});
        fmt = &s.formats.back();
        fmt->index = p[3];
        fmt->fmt = fromGuid(p + 5);
        break;
      case VS_FORMAT_MJPEG:
        if (len < 11) break;
        s.formats.push_back({});
        fmt = &s.formats.back();
        fmt->index = p[3];
        fmt->fmt = PixelFormat::MJPEG;
        break;
      case VS_FRAME_UNCOMPRESSED:
      case VS_FRAME_MJPEG:
      case VS_FRAME_FRAME_BASED: {
        if (!fmt || len < 26) break;
        // Frame-based frames have no dwMaxVideoFrameBufferSize, so everything after the bit rates sits 4 bytes earlier.
        bool frameBased = p[2] == VS_FRAME_FRAME_BASED;
        FrameDesc f;
        f.index = p[3];
        f.w = le16(p + 5);
        f.h = le16(p + 7);
        f.maxBytes = frameBased ? 0 : le32(p + 17);
        uint8_t type = frameBased ? p[21] : p[25];
        if (type == 0) {
          // Continuous: min, max, step. Offer the fastest and, when they fit, 60 and 30.
          if (len >= 38) {
            uint32_t mn = le32(p + 26), mx = le32(p + 30);
            f.intervals.push_back(mn);
            for (uint32_t want : {166666u, 333333u})
              if (want > mn && want <= mx) f.intervals.push_back(want);
          }
        } else {
          for (int k = 0; k < type && 26 + 4 * k + 4 <= len; ++k) f.intervals.push_back(le32(p + 26 + 4 * k));
        }
        f.intervals.erase(std::remove(f.intervals.begin(), f.intervals.end(), 0u), f.intervals.end());
        std::sort(f.intervals.begin(), f.intervals.end());
        f.intervals.erase(std::unique(f.intervals.begin(), f.intervals.end()), f.intervals.end());
        if (f.w && f.h && !f.intervals.empty()) fmt->frames.push_back(f);
        break;
      }
      case VS_COLORFORMAT:
        // bMatrixCoefficients: 1 is BT.709; 4 (SMPTE 170M, the default) and the rest are close enough to BT.601.
        if (fmt && len >= 6) fmt->matrix = p[5] == 1 ? cap::Matrix::BT709 : cap::Matrix::BT601;
        break;
      default: break;
    }
  }
}

std::vector<cap::Mode> modesOf(const StreamIf& s) {
  std::vector<cap::Mode> out;
  for (auto& f : s.formats) {
    if (f.fmt == PixelFormat::Unknown) continue;
    for (auto& fr : f.frames)
      for (uint32_t iv : fr.intervals) out.push_back({f.fmt, fr.w, fr.h, std::round(1e9 / iv) / 100.0});
  }
  return out;
}

int probeLength(uint16_t bcdUVC) { return bcdUVC >= 0x0150 ? 48 : (bcdUVC >= 0x0110 ? 34 : 26); }

Assembler::Assembler(cap::Mailbox* out, const cap::Mode& m, size_t capacity, cap::Matrix matrix)
    : out_(out), mode_(m), capacity_(capacity), expected_(cap::rawFrameBytes(m.fmt, m.w, m.h)), matrix_(matrix) {}

void Assembler::payload(const uint8_t* p, size_t n) {
  if (n < 2) return;
  uint8_t hl = p[0], info = p[1];
  // The same test as the kernel's driver. EOH isn't checked: some cards leave it clear.
  if (hl < 2 || hl > n) {
    ++badHeaders_;
    return;
  }
  bool fid = info & 0x01, eof = info & 0x02, err = info & 0x40;
  if (haveFid_ && fid != lastFid_ && len_) finish();  // the card skipped EOF: the frame ended when FID flipped
  lastFid_ = fid;
  haveFid_ = true;
  if (err) bad_ = true;
  size_t body = n - hl;
  if (body) {
    cap::Mailbox::Frame& f = out_->writeSlot();
    if (f.data.size() < capacity_) f.data.resize(capacity_);
    if (len_ + body > f.data.size()) {
      bad_ = true;  // more than a whole frame: an end marker was lost somewhere
      body = len_ < f.data.size() ? f.data.size() - len_ : 0;
    }
    memcpy(f.data.data() + len_, p + hl, body);
    len_ += body;
  }
  if (eof) finish();
}

void Assembler::finish() {
  cap::Mailbox::Frame& f = out_->writeSlot();
  bool ok = !bad_ && len_ > 0;
  if (ok && expected_) ok = len_ >= expected_;
  if (ok && mode_.fmt == PixelFormat::MJPEG) ok = len_ > 4 && f.data[0] == 0xFF && f.data[1] == 0xD8;
  if (ok) {
    f.len = len_;
    f.mode = mode_;
    f.matrix = matrix_;
    f.range = cap::Range::Limited;
    f.arrived = cap::Clock::now();
    out_->publish();
    ++frames_;
  } else if (++broken_ % 60 == 1) {
    app::logf("usb: dropped a broken frame (%zu bytes, %llu so far)", len_, (unsigned long long)broken_);
  }
  len_ = 0;
  bad_ = false;
}

}  // namespace uvc
