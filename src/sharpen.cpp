#include "sharpen.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace fx {

namespace {
const char* const kNames[kSharpenLevels] = {"Off", "Light", "Medium", "Strong"};
const char* const kKeys[kSharpenLevels] = {"off", "light", "medium", "strong"};

struct Px {
  float r, g, b;
};

inline Px load(const uint8_t* in, uint32_t w, uint32_t h, int x, int y) {
  x = std::clamp(x, 0, int(w) - 1);
  y = std::clamp(y, 0, int(h) - 1);
  const uint8_t* p = in + (size_t(y) * w + size_t(x)) * 4;
  return {p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f};
}

inline float luma2(const Px& c) { return 0.5f * c.b + 0.5f * c.r + c.g; }

inline uint8_t store(float v) { return uint8_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); }
}  // namespace

const char* sharpenName(int level) { return level >= 0 && level < kSharpenLevels ? kNames[level] : "?"; }
const char* sharpenKey(int level) { return level >= 0 && level < kSharpenLevels ? kKeys[level] : "?"; }

int sharpenFromKey(const char* key) {
  for (int i = 0; i < kSharpenLevels; ++i)
    if (!strcmp(key, kKeys[i])) return i;
  if (key[0] >= '0' && key[0] < '0' + kSharpenLevels && !key[1]) return key[0] - '0';
  return -1;
}

// Tuned on a Tide Quest frame put through MJPEG and shrunk to what the headset shows (2026-11-29): Light and Medium
// keep the noise guard; Strong drops it, which sharpens about half again as much and starts to show JPEG grain.
Sharpen sharpenFor(int level) {
  switch (level) {
    case 1: return {0.5f, true};
    case 2: return {1.0f, true};
    case 3: return {1.0f, false};
    default: return {0.0f, true};
  }
}

void sharpenCpu(const uint8_t* in, uint8_t* out, uint32_t w, uint32_t h, Sharpen s) {
  for (uint32_t y = 0; y < h; ++y)
    for (uint32_t x = 0; x < w; ++x) {
      uint8_t* o = out + (size_t(y) * w + x) * 4;
      if (!s.on()) {
        memcpy(o, in + (size_t(y) * w + x) * 4, 3);
        o[3] = 255;
        continue;
      }
      //   b
      // d e f
      //   h
      int ix = int(x), iy = int(y);
      Px b = load(in, w, h, ix, iy - 1), d = load(in, w, h, ix - 1, iy), e = load(in, w, h, ix, iy),
         f = load(in, w, h, ix + 1, iy), hh = load(in, w, h, ix, iy + 1);
      // out = (e - k*(b+d+f+h)) / (1 - 4k). The biggest k that keeps every channel inside 0..1, as in the shader.
      auto room = [](float b, float d, float e, float f, float h) {
        float mn = std::min(std::min(b, d), std::min(f, h)), mx = std::max(std::max(b, d), std::max(f, h));
        float lo = std::min(mn, e) / std::max(4.0f * mx, 1e-4f);                   // not below black
        float hi = (1.0f - std::max(mx, e)) / std::max(4.0f - 4.0f * mn, 1e-4f);  // not above white
        return std::min(lo, hi);
      };
      float k = std::min(room(b.r, d.r, e.r, f.r, hh.r), std::min(room(b.g, d.g, e.g, f.g, hh.g), room(b.b, d.b, e.b, f.b, hh.b)));
      k = std::clamp(k, 0.0f, kSharpenLimit) * s.amount;
      if (s.noiseGuard) {
        float bl = luma2(b), dl = luma2(d), el = luma2(e), fl = luma2(f), hl = luma2(hh);
        float range = std::max(std::max(std::max(bl, dl), std::max(el, fl)), hl) -
                      std::min(std::min(std::min(bl, dl), std::min(el, fl)), hl);
        float lone = std::clamp(std::fabs(0.25f * (bl + dl + fl + hl) - el) / std::max(range, 1e-4f), 0.0f, 1.0f);
        k *= 1.0f - 0.5f * lone;
      }
      float div = 1.0f - 4.0f * k;
      o[0] = store((e.r - k * (b.r + d.r + f.r + hh.r)) / div);
      o[1] = store((e.g - k * (b.g + d.g + f.g + hh.g)) / div);
      o[2] = store((e.b - k * (b.b + d.b + f.b + hh.b)) / div);
      o[3] = 255;
    }
}

}  // namespace fx
