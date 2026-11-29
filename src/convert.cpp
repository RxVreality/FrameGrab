#include "convert.h"

#include <turbojpeg.h>

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace cap {

const char* formatName(PixelFormat f) {
  switch (f) {
    case PixelFormat::YUYV: return "YUYV";
    case PixelFormat::UYVY: return "UYVY";
    case PixelFormat::NV12: return "NV12";
    case PixelFormat::MJPEG: return "MJPEG";
    case PixelFormat::RGB24: return "RGB24";
    case PixelFormat::BGR24: return "BGR24";
    default: return "unknown";
  }
}

bool isCompressed(PixelFormat f) { return f == PixelFormat::MJPEG; }

size_t rawFrameBytes(PixelFormat f, uint32_t w, uint32_t h) {
  size_t px = size_t(w) * h;
  switch (f) {
    case PixelFormat::YUYV:
    case PixelFormat::UYVY: return px * 2;
    case PixelFormat::NV12: return px + px / 2;
    case PixelFormat::RGB24:
    case PixelFormat::BGR24: return px * 3;
    default: return 0;
  }
}

namespace {

// Fixed point (16 fractional bits) YCbCr -> RGB, so every row costs the same and the compiler can vectorise it.
struct Coeffs {
  int y, yOff, rv, gu, gv, bu;
};

Coeffs coeffs(Matrix m, Range r) {
  // Full-range factors for each standard; limited range stretches luma by 255/219 and chroma by 255/224.
  double kr = m == Matrix::BT709 ? 1.5748 : 1.402;
  double kgu = m == Matrix::BT709 ? 0.1873 : 0.344136;
  double kgv = m == Matrix::BT709 ? 0.4681 : 0.714136;
  double kb = m == Matrix::BT709 ? 1.8556 : 1.772;
  double ys = 1.0, cs = 1.0;
  int off = 0;
  if (r == Range::Limited) {
    ys = 255.0 / 219.0;
    cs = 255.0 / 224.0;
    off = 16;
  }
  auto q = [](double v) { return int(v * 65536.0 + 0.5); };
  return {q(ys), off, q(kr * cs), q(kgu * cs), q(kgv * cs), q(kb * cs)};
}

inline uint8_t clamp8(int v) { return uint8_t(v < 0 ? 0 : (v > 255 ? 255 : v)); }

// Two pixels sharing one chroma pair.
inline void pair(const Coeffs& c, int y0, int y1, int u, int v, uint8_t* out) {
  int d = u - 128, e = v - 128;
  int rr = c.rv * e + 32768;
  int gg = -c.gu * d - c.gv * e + 32768;
  int bb = c.bu * d + 32768;
  int a = (y0 - c.yOff) * c.y, b = (y1 - c.yOff) * c.y;
  out[0] = clamp8((a + rr) >> 16);
  out[1] = clamp8((a + gg) >> 16);
  out[2] = clamp8((a + bb) >> 16);
  out[3] = 255;
  out[4] = clamp8((b + rr) >> 16);
  out[5] = clamp8((b + gg) >> 16);
  out[6] = clamp8((b + bb) >> 16);
  out[7] = 255;
}

void rowsPacked422(const Coeffs& c, bool yFirst, const uint8_t* src, uint32_t w, uint32_t y0, uint32_t y1, uint8_t* dst,
                   size_t dstStride) {
  const int iy0 = yFirst ? 0 : 1, iu = yFirst ? 1 : 0, iy1 = yFirst ? 2 : 3, iv = yFirst ? 3 : 2;
  for (uint32_t y = y0; y < y1; ++y) {
    const uint8_t* s = src + size_t(y) * w * 2;
    uint8_t* d = dst + size_t(y) * dstStride;
    for (uint32_t x = 0; x + 1 < w; x += 2, s += 4, d += 8) pair(c, s[iy0], s[iy1], s[iu], s[iv], d);
  }
}

void rowsNV12(const Coeffs& c, const uint8_t* src, uint32_t w, uint32_t h, uint32_t y0, uint32_t y1, uint8_t* dst,
              size_t dstStride) {
  const uint8_t* uvPlane = src + size_t(w) * h;
  for (uint32_t y = y0; y < y1; ++y) {
    const uint8_t* ys = src + size_t(y) * w;
    const uint8_t* uv = uvPlane + size_t(y / 2) * w;
    uint8_t* d = dst + size_t(y) * dstStride;
    for (uint32_t x = 0; x + 1 < w; x += 2, d += 8) pair(c, ys[x], ys[x + 1], uv[x], uv[x + 1], d);
  }
}

void rowsRGB(bool bgr, const uint8_t* src, uint32_t w, uint32_t y0, uint32_t y1, uint8_t* dst, size_t dstStride) {
  for (uint32_t y = y0; y < y1; ++y) {
    const uint8_t* s = src + size_t(y) * w * 3;
    uint8_t* d = dst + size_t(y) * dstStride;
    for (uint32_t x = 0; x < w; ++x, s += 3, d += 4) {
      d[0] = bgr ? s[2] : s[0];
      d[1] = s[1];
      d[2] = bgr ? s[0] : s[2];
      d[3] = 255;
    }
  }
}

// A few threads that each take a band of rows. Waking them costs tens of microseconds, a 1080p frame takes milliseconds.
class Bands {
 public:
  ~Bands() { resize(0); }

  void resize(int helpers) {
    {
      std::lock_guard<std::mutex> l(m_);
      stop_ = true;
    }
    cv_.notify_all();
    for (auto& t : threads_) t.join();
    threads_.clear();
    stop_ = false;
    generation_ = 0;
    for (int i = 0; i < helpers; ++i) threads_.emplace_back([this, i] { loop(i + 1); });
  }

  int count() const { return int(threads_.size()) + 1; }

  // Runs job(part, parts) on every thread including this one, and returns when all are done.
  void run(const std::function<void(int, int)>& job) {
    int parts = count();
    if (parts == 1) {
      job(0, 1);
      return;
    }
    {
      std::lock_guard<std::mutex> l(m_);
      job_ = &job;
      pending_ = parts - 1;
      ++generation_;
    }
    cv_.notify_all();
    job(0, parts);
    std::unique_lock<std::mutex> l(m_);
    done_.wait(l, [&] { return pending_ == 0; });
    job_ = nullptr;
  }

 private:
  void loop(int part) {
    uint64_t seen = 0;
    for (;;) {
      const std::function<void(int, int)>* job;
      int parts;
      {
        std::unique_lock<std::mutex> l(m_);
        cv_.wait(l, [&] { return stop_ || generation_ != seen; });
        if (stop_) return;
        seen = generation_;
        job = job_;
        parts = count();
      }
      (*job)(part, parts);
      std::lock_guard<std::mutex> l(m_);
      if (--pending_ == 0) done_.notify_one();
    }
  }

  std::vector<std::thread> threads_;
  std::mutex m_;
  std::condition_variable cv_, done_;
  const std::function<void(int, int)>* job_ = nullptr;
  int pending_ = 0;
  uint64_t generation_ = 0;
  bool stop_ = false;
};

}  // namespace

struct Converter::Impl {
  tjhandle jpeg = nullptr;
  Bands bands;
};

Converter::Converter() : p(new Impl) {}
Converter::~Converter() {
  if (p->jpeg) tj3Destroy(p->jpeg);
  delete p;
}

void Converter::setThreads(int n) { p->bands.resize(std::max(0, std::min(n, 8) - 1)); }

bool Converter::toRGBA(PixelFormat f, const uint8_t* src, size_t len, uint32_t w, uint32_t h, uint8_t* dst,
                       size_t dstStride, Matrix m, Range r, std::string* err) {
  auto fail = [&](const std::string& e) {
    if (err) *err = e;
    return false;
  };
  if (!w || !h || !src || !dst) return fail("empty frame");

  if (f == PixelFormat::MJPEG) {
    if (!p->jpeg && !(p->jpeg = tj3Init(TJINIT_DECOMPRESS))) return fail("couldn't start the JPEG decoder");
    if (tj3DecompressHeader(p->jpeg, src, len) != 0) return fail(std::string("bad JPEG: ") + tj3GetErrorStr(p->jpeg));
    int jw = tj3Get(p->jpeg, TJPARAM_JPEGWIDTH), jh = tj3Get(p->jpeg, TJPARAM_JPEGHEIGHT);
    if (jw != int(w) || jh != int(h))
      return fail("JPEG is " + std::to_string(jw) + "x" + std::to_string(jh) + ", expected " + std::to_string(w) + "x" +
                  std::to_string(h));
    // A frame cut short over USB still decodes most of the way; keep it rather than flash the old one.
    tj3Set(p->jpeg, TJPARAM_STOPONWARNING, 0);
    if (tj3Decompress8(p->jpeg, src, len, dst, int(dstStride), TJPF_RGBA) != 0 &&
        tj3GetErrorCode(p->jpeg) == TJERR_FATAL)
      return fail(std::string("JPEG decode failed: ") + tj3GetErrorStr(p->jpeg));
    return true;
  }

  size_t need = rawFrameBytes(f, w, h);
  if (!need) return fail(std::string("can't show ") + formatName(f));
  if (len < need) return fail("frame is " + std::to_string(len) + " bytes, expected " + std::to_string(need));
  if ((f == PixelFormat::YUYV || f == PixelFormat::UYVY || f == PixelFormat::NV12) && (w % 2))
    return fail("odd width");

  Coeffs c = coeffs(m, r);
  p->bands.run([&](int part, int parts) {
    uint32_t y0 = uint32_t(uint64_t(h) * part / parts), y1 = uint32_t(uint64_t(h) * (part + 1) / parts);
    if (f == PixelFormat::NV12) {
      y0 &= ~1u;  // keep chroma rows whole
      if (part + 1 < parts) y1 &= ~1u;
    }
    switch (f) {
      case PixelFormat::YUYV: rowsPacked422(c, true, src, w, y0, y1, dst, dstStride); break;
      case PixelFormat::UYVY: rowsPacked422(c, false, src, w, y0, y1, dst, dstStride); break;
      case PixelFormat::NV12: rowsNV12(c, src, w, h, y0, y1, dst, dstStride); break;
      case PixelFormat::RGB24: rowsRGB(false, src, w, y0, y1, dst, dstStride); break;
      case PixelFormat::BGR24: rowsRGB(true, src, w, y0, y1, dst, dstStride); break;
      default: break;
    }
  });
  return true;
}

}  // namespace cap
