// Smooth motion, checked against the truth on whatever GPU this machine has (the Frame's Adreno, or a software one on
// the build machine). Each scene is drawn at any moment we like, so the in-between pictures can be compared with what
// a game running at twice the rate would really have shown. Frames go in at whole moments 0, 1, 2...; the pictures
// between them are compared with the scene drawn at 0.5, 1/3 and 2/3, and against the two cheap answers: showing the
// last frame again (what the screen does without smooth motion) and fading from one frame to the next.
//
// Usage: test_motion [folder for pictures] [--film folder]
#include <cairo.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "font.h"
#include "motion.h"

namespace {

constexpr uint32_t W = 1920, H = 1080;
int g_fail = 0, g_pass = 0;

void check(bool ok, const char* fmt, ...) {
  char b[512];
  va_list a;
  va_start(a, fmt);
  vsnprintf(b, sizeof b, fmt, a);
  va_end(a);
  printf("%s %s\n", ok ? "ok  " : "FAIL", b);
  (ok ? g_pass : g_fail)++;
}

double msSince(std::chrono::steady_clock::time_point t) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

// ---------------------------------------------------------------- a world to film

uint32_t hash(uint32_t x) {
  x ^= x >> 16;
  x *= 0x7feb352d;
  x ^= x >> 15;
  x *= 0x846ca68b;
  x ^= x >> 16;
  return x;
}

// A big wrapping picture with the kinds of things games have: soft gradients, fine detail, hard-edged shapes.
struct World {
  static constexpr int S = 2048;
  std::vector<float> px;  // RGB, 0..1
  explicit World(uint32_t seed) : px(size_t(S) * S * 3) {
    auto lattice = [&](int x, int y, int cell, int ch) {
      int n = S / cell;
      return (hash(uint32_t((x % n + n) % n) * 73856093u ^ uint32_t((y % n + n) % n) * 19349663u ^
                   uint32_t(cell * 83492791 + ch * 2654435761u) ^ seed) &
              0xffff) /
             65535.0f;
    };
    for (int y = 0; y < S; ++y)
      for (int x = 0; x < S; ++x)
        for (int ch = 0; ch < 3; ++ch) {
          float v = 0, amp = 0.5f;
          for (int cell = 256; cell >= 4; cell /= 2, amp *= 0.6f) {
            float fx = float(x) / cell, fy = float(y) / cell;
            int ix = int(std::floor(fx)), iy = int(std::floor(fy));
            float tx = fx - ix, ty = fy - iy;
            tx = tx * tx * (3 - 2 * tx);
            ty = ty * ty * (3 - 2 * ty);
            float a = lattice(ix, iy, cell, ch), b = lattice(ix + 1, iy, cell, ch);
            float c = lattice(ix, iy + 1, cell, ch), d = lattice(ix + 1, iy + 1, cell, ch);
            v += amp * ((a + (b - a) * tx) + ((c + (d - c) * tx) - (a + (b - a) * tx)) * ty);
          }
          px[(size_t(y) * S + x) * 3 + ch] = std::min(1.0f, std::max(0.0f, (v - 0.35f) * 1.6f));
        }
    // Hard-edged shapes: boxes, discs and stripes in flat colours.
    for (int i = 0; i < 260; ++i) {
      uint32_t h = hash(seed * 7919u + uint32_t(i));
      int cx = int(h % S), cy = int((h >> 11) % S), r = 12 + int((h >> 3) % 90);
      float col[3] = {float(hash(h) & 255) / 255, float(hash(h + 1) & 255) / 255, float(hash(h + 2) & 255) / 255};
      int kind = int((h >> 22) % 3);
      for (int y = cy - r; y <= cy + r; ++y)
        for (int x = cx - r; x <= cx + r; ++x) {
          int dx = x - cx, dy = y - cy;
          bool in = kind == 0 ? true : kind == 1 ? dx * dx + dy * dy <= r * r : ((x + y) / 6) % 2 == 0;
          if (!in) continue;
          float* p = &px[((size_t((y % S + S) % S)) * S + size_t((x % S + S) % S)) * 3];
          p[0] = col[0], p[1] = col[1], p[2] = col[2];
        }
    }
  }
  // Smaller and smaller copies, so far-away road is drawn blurred the way a game's mipmaps draw it, not as noise.
  std::vector<std::vector<float>> mips;
  void makeMips() {
    const std::vector<float>* src = &px;
    for (int n = S / 2; n >= 1; n /= 2) {
      std::vector<float> m(size_t(n) * n * 3);
      int sn = n * 2;
      for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x)
          for (int c = 0; c < 3; ++c) {
            auto at2 = [&](int xx, int yy) { return (*src)[(size_t(yy) * sn + xx) * 3 + c]; };
            m[(size_t(y) * n + x) * 3 + c] =
                0.25f * (at2(2 * x, 2 * y) + at2(2 * x + 1, 2 * y) + at2(2 * x, 2 * y + 1) + at2(2 * x + 1, 2 * y + 1));
          }
      mips.push_back(std::move(m));
      src = &mips.back();
    }
  }
  static void sample(const std::vector<float>& img, int n, float x, float y, float* rgb) {
    float fx = std::floor(x), fy = std::floor(y);
    float tx = x - fx, ty = y - fy;
    int x0 = ((int(fx) % n) + n) % n, y0 = ((int(fy) % n) + n) % n;
    int x1 = (x0 + 1) % n, y1 = (y0 + 1) % n;
    const float* a = &img[(size_t(y0) * n + x0) * 3];
    const float* b = &img[(size_t(y0) * n + x1) * 3];
    const float* c = &img[(size_t(y1) * n + x0) * 3];
    const float* d = &img[(size_t(y1) * n + x1) * 3];
    for (int i = 0; i < 3; ++i) rgb[i] = (a[i] + (b[i] - a[i]) * tx) * (1 - ty) + (c[i] + (d[i] - c[i]) * tx) * ty;
  }
  void at(float x, float y, float* rgb) const { sample(px, S, x, y, rgb); }
  // lod 0 is full detail, 1 is half, and so on, blended between levels.
  void atLod(float x, float y, float lod, float* rgb) const {
    lod = std::min(std::max(lod, 0.0f), float(mips.size()) - 0.01f);
    int l0 = int(lod);
    float f = lod - float(l0);
    auto level = [&](int l, float* out) {
      if (l == 0) return sample(px, S, x, y, out);
      float sc = 1.0f / float(1 << l);
      sample(mips[size_t(l - 1)], S >> l, (x + 0.5f) * sc - 0.5f, (y + 0.5f) * sc - 0.5f, out);
    };
    float a[3], b[3];
    level(l0, a);
    if (f <= 0) {
      for (int i = 0; i < 3; ++i) rgb[i] = a[i];
      return;
    }
    level(l0 + 1, b);
    for (int i = 0; i < 3; ++i) rgb[i] = a[i] + (b[i] - a[i]) * f;
  }
};

uint8_t q8(float v) { return uint8_t(std::lround(std::min(1.0f, std::max(0.0f, v)) * 255.0f)); }

// A still score panel and speedometer, like any racing game's, over whatever moves behind them.
void hud(uint8_t* f, double tau, bool counter) {
  auto box = [&](int x0, int y0, int w, int h, uint8_t r, uint8_t g, uint8_t b) {
    for (int y = y0; y < y0 + h; ++y)
      for (int x = x0; x < x0 + w; ++x) {
        uint8_t* p = f + (size_t(y) * W + x) * 4;
        p[0] = r, p[1] = g, p[2] = b;
      }
  };
  box(40, 40, 360, 110, 20, 24, 40);
  for (int i = 0; i < 6; ++i) box(60 + i * 54, 70, 40, 50, 240, 200, 40);  // "1st" blocks
  box(1600, 860, 260, 160, 30, 30, 34);
  box(1620, 900, 220, 16, 240, 240, 240);
  box(1620, 940, 150, 16, 240, 80, 60);
  if (counter) {
    // A lap timer whose digits change every frame.
    uint32_t n = uint32_t(std::floor(tau));
    for (int i = 0; i < 8; ++i) {
      bool on = (hash(n * 31 + uint32_t(i)) & 1) != 0;
      box(1500 + i * 46, 50, 36, 60, on ? 255 : 60, on ? 255 : 60, on ? 255 : 70);
    }
  }
}

struct Scene {
  const char* name;
  const char* about;
  std::function<void(double, uint8_t*)> draw;  // the picture at moment tau (in frames)
  int frames;
  int crop[2];         // a 640x360 spot worth looking at
  int mask[4];         // a rectangle left out of the scores (the lap timer), or zeros
  double minGain;      // smooth must beat "show the last frame again" by this many dB
  double minOverBlend; // and a cross-fade by this many
  double aheadGain;    // the low-delay guess must beat showing the newest frame by this much (0 = not checked)
};

void fill(uint8_t* f, const World& w, std::function<void(int, int, float*)> where) {
  for (uint32_t y = 0; y < H; ++y)
    for (uint32_t x = 0; x < W; ++x) {
      float rgb[3];
      where(int(x), int(y), rgb);
      (void)w;
      uint8_t* p = f + (size_t(y) * W + x) * 4;
      p[0] = q8(rgb[0]), p[1] = q8(rgb[1]), p[2] = q8(rgb[2]), p[3] = 255;
    }
}

// ---------------------------------------------------------------- scores

double psnr(const uint8_t* a, const uint8_t* b, const int* mask) {
  const int border = 48;  // what comes in from outside the frame can't be known by anyone
  double se = 0;
  size_t n = 0;
  for (uint32_t y = border; y < H - border; ++y)
    for (uint32_t x = border; x < W - border; ++x) {
      if (mask[2] && int(x) >= mask[0] && int(x) < mask[0] + mask[2] && int(y) >= mask[1] && int(y) < mask[1] + mask[3])
        continue;
      const uint8_t* p = a + (size_t(y) * W + x) * 4;
      const uint8_t* q = b + (size_t(y) * W + x) * 4;
      for (int c = 0; c < 3; ++c) {
        double d = double(p[c]) - double(q[c]);
        se += d * d;
      }
      n += 3;
    }
  double mse = se / double(n);
  return mse < 1e-9 ? 99.0 : 10 * std::log10(255.0 * 255.0 / mse);
}

int maxDiff(const uint8_t* a, const uint8_t* b) {
  int m = 0;
  for (size_t i = 0; i < size_t(W) * H * 4; ++i) m = std::max(m, std::abs(int(a[i]) - int(b[i])));
  return m;
}

void mixFrames(const uint8_t* a, const uint8_t* b, float t, uint8_t* out) {
  for (size_t i = 0; i < size_t(W) * H * 4; ++i) out[i] = uint8_t(std::lround(a[i] * (1 - t) + b[i] * t));
}

// ---------------------------------------------------------------- pictures for a person

void put(cairo_t* c, const uint8_t* rgba, int sx, int sy, int sw, int sh, double dx, double dy, double scale) {
  cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, sw, sh);
  uint8_t* d = cairo_image_surface_get_data(s);
  int stride = cairo_image_surface_get_stride(s);
  for (int y = 0; y < sh; ++y)
    for (int x = 0; x < sw; ++x) {
      const uint8_t* p = rgba + (size_t(sy + y) * W + size_t(sx + x)) * 4;
      uint8_t* q = d + size_t(y) * stride + x * 4;
      q[0] = p[2], q[1] = p[1], q[2] = p[0], q[3] = 255;
    }
  cairo_surface_mark_dirty(s);
  cairo_save(c);
  cairo_translate(c, dx, dy);
  cairo_scale(c, scale, scale);
  cairo_set_source_surface(c, s, 0, 0);
  cairo_pattern_set_filter(cairo_get_source(c), scale < 1 ? CAIRO_FILTER_GOOD : CAIRO_FILTER_NEAREST);
  cairo_paint(c);
  cairo_restore(c);
  cairo_surface_destroy(s);
}

void label(cairo_t* c, const std::string& s, double x, double y, double size) {
  cairo_set_font_face(c, ui::font(true));
  cairo_set_font_size(c, size);
  cairo_set_source_rgb(c, 0, 0, 0);
  cairo_move_to(c, x + 2, y + 2);
  cairo_show_text(c, s.c_str());
  cairo_set_source_rgb(c, 1, 1, 1);
  cairo_move_to(c, x, y);
  cairo_show_text(c, s.c_str());
}

// Four crops side by side: the earlier frame, smooth motion's picture, the truth, the later frame.
void sheet(const std::string& path, const Scene& sc, const uint8_t* a, const uint8_t* mid, const uint8_t* truth,
           const uint8_t* b, const std::string& title) {
  const int cw = 640, ch = 360;
  cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, cw * 2 + 10, ch * 2 + 10 + 60);
  cairo_t* c = cairo_create(s);
  cairo_set_source_rgb(c, 0.1, 0.1, 0.12);
  cairo_paint(c);
  label(c, title, 12, 40, 28);
  const uint8_t* pics[4] = {a, mid, truth, b};
  const char* names[4] = {"frame before", "smooth motion's in-between", "what it should be", "frame after"};
  for (int i = 0; i < 4; ++i) {
    double x = (i % 2) * (cw + 10), y = 60 + (i / 2) * (ch + 10);
    put(c, pics[i], sc.crop[0], sc.crop[1], cw, ch, x, y, 1.0);
    label(c, names[i], x + 12, y + 34, 24);
  }
  cairo_surface_write_to_png(s, path.c_str());
  cairo_destroy(c);
  cairo_surface_destroy(s);
}

void whole(const std::string& path, const uint8_t* rgba) {
  cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, W, H);
  cairo_t* c = cairo_create(s);
  put(c, rgba, 0, 0, W, H, 0, 0, 1.0);
  cairo_surface_write_to_png(s, path.c_str());
  cairo_destroy(c);
  cairo_surface_destroy(s);
}

// ---------------------------------------------------------------- running a scene

struct Run {
  gpu::Motion& m;
  std::vector<uint8_t> a, b, out, truth, tmp;
  std::vector<double> pushMs, renderMs;
  explicit Run(gpu::Motion& mm)
      : m(mm), a(W * H * 4), b(W * H * 4), out(W * H * 4), truth(W * H * 4), tmp(W * H * 4) {}

  bool push(const std::vector<uint8_t>& f, gpu::Motion::Pair* pr) {
    size_t stride = 0;
    uint8_t* dst = m.staging(&stride);
    for (uint32_t y = 0; y < H; ++y) memcpy(dst + y * stride, f.data() + size_t(y) * W * 4, W * 4);
    std::string err;
    if (!m.push(pr, &err)) {
      printf("push failed: %s\n", err.c_str());
      return false;
    }
    pushMs.push_back(pr->gpuMs);
    return true;
  }
  bool render(int sa, int sb, gpu::Motion::Mode mode, float t, std::vector<uint8_t>& dst) {
    std::string err;
    double ms = 0;
    VkImage img = m.render(sa, sb, mode, t, &ms, &err);
    if (!img || !m.readback(img, dst.data(), &err)) {
      printf("render failed: %s\n", err.c_str());
      return false;
    }
    if (mode == gpu::Motion::Between || mode == gpu::Motion::Ahead) renderMs.push_back(ms);
    return true;
  }
};

double median(std::vector<double> v) {
  if (v.empty()) return 0;
  std::sort(v.begin(), v.end());
  return v[v.size() / 2];
}

void runScene(gpu::Motion& m, const Scene& sc, const std::string& dir) {
  printf("--- %s: %s\n", sc.name, sc.about);
  Run r(m);
  double sm[3] = {0, 0, 0}, rep[3] = {0, 0, 0}, bl[3] = {0, 0, 0}, ah = 0, ahRep = 0;
  int n = 0, nAhead = 0;
  const float ts[3] = {0.5f, 1 / 3.0f, 2 / 3.0f};
  int prevSlot = -1;
  bool savedSheet = false;
  for (int k = 0; k < sc.frames; ++k) {
    r.a.swap(r.b);  // a = frame k-1
    sc.draw(double(k), r.b.data());
    gpu::Motion::Pair pr;
    if (!r.push(r.b, &pr)) {
      check(false, "%s: frame %d reaches the GPU", sc.name, k);
      return;
    }
    m.keep();
    if (k == 0) {
      prevSlot = pr.slot;
      continue;
    }
    if (k >= 2) {
      for (int i = 0; i < 3; ++i) {
        sc.draw(k - 1 + ts[i], r.truth.data());
        if (!r.render(prevSlot, pr.slot, gpu::Motion::Between, ts[i], r.out)) return;
        sm[i] += psnr(r.out.data(), r.truth.data(), sc.mask);
        rep[i] += psnr(ts[i] < 0.5f ? r.a.data() : (ts[i] > 0.5f ? r.b.data() : r.a.data()), r.truth.data(), sc.mask);
        mixFrames(r.a.data(), r.b.data(), ts[i], r.tmp.data());
        bl[i] += psnr(r.tmp.data(), r.truth.data(), sc.mask);
        if (i == 0 && !savedSheet && k == sc.frames / 2 && !dir.empty()) {
          char t[160];
          snprintf(t, sizeof t, "%s, halfway: smooth %.1f dB, frame repeated %.1f dB, cross-fade %.1f dB", sc.name,
                   psnr(r.out.data(), r.truth.data(), sc.mask), psnr(r.a.data(), r.truth.data(), sc.mask),
                   psnr(r.tmp.data(), r.truth.data(), sc.mask));
          sheet(dir + "/motion-" + sc.name + ".png", sc, r.a.data(), r.out.data(), r.truth.data(), r.b.data(), t);
          whole(dir + "/motion-" + sc.name + "-whole.png", r.out.data());
          r.render(prevSlot, pr.slot, gpu::Motion::Vectors, 0.5f, r.tmp);
          whole(dir + "/motion-" + sc.name + "-vectors.png", r.tmp.data());
          savedSheet = true;
        }
      }
      ++n;
      if (sc.aheadGain > 0) {
        sc.draw(k + 0.5, r.truth.data());
        if (!r.render(prevSlot, pr.slot, gpu::Motion::Ahead, 0.5f, r.out)) return;
        ah += psnr(r.out.data(), r.truth.data(), sc.mask);
        ahRep += psnr(r.b.data(), r.truth.data(), sc.mask);
        ++nAhead;
      }
      if (k == sc.frames / 2) {
        printf("     frame %d: still %.4f, left %.4f, bad %.2f; GPU", k, pr.still, pr.left, pr.bad);
        for (double v : m.lastSteps()) printf(" %.2f", v);
        printf(" ms (copy, pyramid, search 1/16 1/8 1/4 1/2, tidy)\n");
      }
      if (pr.duplicate || pr.cut)
        check(false, "%s frame %d: taken as a %s (still %.4f, left %.4f, bad %.2f)", sc.name, k,
              pr.duplicate ? "repeat" : "scene change", pr.still, pr.left, pr.bad);
    }
    prevSlot = pr.slot;
  }
  for (int i = 0; i < 3; ++i) sm[i] /= n, rep[i] /= n, bl[i] /= n;
  printf("     halfway: smooth %.1f dB, last frame again %.1f dB, cross-fade %.1f dB\n", sm[0], rep[0], bl[0]);
  printf("     a third/two thirds: smooth %.1f / %.1f dB, last frame again %.1f / %.1f, cross-fade %.1f / %.1f\n", sm[1],
         sm[2], rep[1], rep[2], bl[1], bl[2]);
  check(sm[0] >= rep[0] + sc.minGain, "%s: halfway pictures beat repeating the last frame by %.1f dB (need %.1f)",
        sc.name, sm[0] - rep[0], sc.minGain);
  check(sm[0] >= bl[0] + sc.minOverBlend, "%s: and beat a cross-fade by %.1f dB (need %.1f)", sc.name, sm[0] - bl[0],
        sc.minOverBlend);
  check(sm[1] >= rep[1] + sc.minGain * 0.6 && sm[2] >= rep[2] + sc.minGain * 0.6,
        "%s: a third and two thirds of the way also beat repeating (%.1f, %.1f dB)", sc.name, sm[1] - rep[1],
        sm[2] - rep[2]);
  if (sc.aheadGain > 0) {
    ah /= nAhead, ahRep /= nAhead;
    printf("     guessing half a frame ahead: %.1f dB, newest frame again %.1f dB\n", ah, ahRep);
    check(ah >= ahRep + sc.aheadGain, "%s: the low-delay guess beats holding the newest frame by %.1f dB (need %.1f)",
          sc.name, ah - ahRep, sc.aheadGain);
  }
}

}  // namespace

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);  // if a GPU driver crashes, what was printed so far still shows
  std::string dir, film;
  gpu::Motion::Tuning want;
  for (int i = 1; i < argc; ++i) {
    std::string s = argv[i];
    if (s == "--film" && i + 1 < argc) film = argv[++i];
    else if (s == "--finest" && i + 1 < argc) want.finest = atoi(argv[++i]);
    else if (s == "--range" && i + 1 < argc) want.range = atoi(argv[++i]);
    else if (s == "--wide-step" && i + 1 < argc) want.wideStep = atoi(argv[++i]);
    else if (s == "--shared") want.noSubgroups = true;
    else dir = s;
  }
  gpu::Device dev;
  std::string name, err;
  bool software = false;
  if (!gpu::makeHeadless(&dev, &name, &err, &software)) {
    printf("FAIL no Vulkan device: %s\n", err.c_str());
    return 1;
  }
  printf("GPU: %s\n", name.c_str());
  gpu::Motion m;
  m.tuning() = want;
  if (!m.init(dev, W, H, &err)) {
    printf("FAIL smooth motion didn't start: %s\n", err.c_str());
    return 1;
  }
  check(true, "smooth motion starts on %s at %ux%u", name.c_str(), W, H);

  auto t0 = std::chrono::steady_clock::now();
  World world(1), other(2);
  world.makeMips();
  printf("(drew the test worlds in %.0f ms)\n", msSince(t0));

  std::vector<Scene> scenes;
  scenes.push_back({"pan", "the whole view sliding, like turning the camera, under a still score panel",
                    [&](double tau, uint8_t* f) {
                      fill(f, world, [&](int x, int y, float* c) { world.at(x + 23.5f * float(tau) + 300, y + 6.25f * float(tau) + 200, c); });
                      hud(f, tau, false);
                    },
                    8, {200, 120}, {0, 0, 0, 0}, 8, 5, 3});
  scenes.push_back({"object", "a patterned ball flying across a still background",
                    [&](double tau, uint8_t* f) {
                      double cx = 500 + 37 * tau, cy = 700 - 18 * tau, r = 150;
                      fill(f, world, [&](int x, int y, float* c) {
                        double dx = x - cx, dy = y - cy;
                        if (dx * dx + dy * dy <= r * r) other.at(float(dx + 1000), float(dy + 1000), c);
                        else world.at(float(x + 100), float(y + 100), c);
                      });
                      hud(f, tau, false);
                    },
                    8, {420, 300}, {0, 0, 0, 0}, 3, 2, 0});
  scenes.push_back({"kart", "a road rushing towards you, sky sliding, a kart swaying, a still panel, a ticking timer",
                    [&](double tau, uint8_t* f) {
                      // The road: a point z ahead is drawn K / z below the horizon, and the kart moves 50 a frame,
                      // so the road passes 50 pixels a frame at the bottom of the screen and slower further off.
                      const double horizon = 360, K = 518400, speed = 50;
                      double kx = 960 + 60 * std::sin(tau * 0.35), ky = 880;
                      fill(f, world, [&](int x, int y, float* c) {
                        double dx = x - kx, dy = y - ky;
                        if (std::fabs(dx) < 130 && std::fabs(dy) < 70) {
                          other.at(float(dx + 300), float(dy + 300), c);  // the kart
                        } else if (y < horizon + 60) {
                          world.at(float(x + 9 * tau), float(y + 1300), c);  // sky and hills
                        } else {
                          double h = y - horizon, z = K / h;
                          double u = (x - 960) * z / 720 + 1024, v = z - speed * tau;
                          double foot = std::max(K / (h * h), z / 720);  // road per pixel: how blurred it must be
                          world.atLod(float(u), float(v), float(std::log2(std::max(1.0, foot))), c);
                        }
                      });
                      hud(f, tau, true);
                    },
                    8, {640, 600}, {1490, 40, 380, 80}, 3, 1.5, 1});
  // A software GPU (the build machine) takes seconds a frame: the same checks on fewer frames.
  if (software) {
    printf("(a software GPU: fewer frames per scene, and no timing worth reading)\n");
    for (auto& s : scenes) s.frames = 4;
  }
  for (auto& s : scenes) runScene(m, s, dir);

  // Nothing moving: the in-between must be the frame itself, exactly.
  {
    printf("--- still\n");
    Run r(m);
    auto draw = [&](uint8_t* f) {
      fill(f, world, [&](int x, int y, float* c) { world.at(float(x), float(y), c); });
      hud(f, 0, false);
    };
    draw(r.a.data());
    gpu::Motion::Pair p1, p2;
    r.push(r.a, &p1);
    m.keep();
    r.push(r.a, &p2);
    check(p2.duplicate, "an identical frame is taken as a repeat (%.4f of it changed)", p2.changed);
    // One small thing moving in an otherwise still picture is a new picture, not a repeat (the test picture's bar).
    std::vector<uint8_t> bar1 = r.a, bar2 = r.a;
    for (int y = 500; y < 550; ++y)
      for (int x = 0; x < 32; ++x)
        for (int c = 0; c < 3; ++c) {
          bar1[(size_t(y) * W + 900 + x) * 4 + c] = 255;
          bar2[(size_t(y) * W + 916 + x) * 4 + c] = 255;
        }
    gpu::Motion::Pair p3;
    r.push(bar1, &p3);
    m.keep();
    r.push(bar2, &p3);
    check(!p3.duplicate, "but one small bar moving in a still picture is a new picture (%.4f changed)", p3.changed);
    m.keep();
    r.push(r.a, &p1);  // back to the still picture for what follows
    m.keep();
    r.push(r.a, &p2);
    m.keep();
    r.render(p1.slot, p2.slot, gpu::Motion::Between, 0.5f, r.out);
    int d = maxDiff(r.out.data(), r.a.data());
    check(d <= 1, "and the in-between of two identical frames is that frame (worst pixel off by %d)", d);
    if (d > 1) {
      for (size_t i = 0; i < size_t(W) * H * 4; ++i)
        if (std::abs(int(r.out[i]) - int(r.a[i])) == d) {
          printf("     worst at x %zu y %zu\n", (i / 4) % W, (i / 4) / W);
          break;
        }
      if (!dir.empty()) whole(dir + "/motion-still-wrong.png", r.out.data());
    }
    r.render(p2.slot, -1, gpu::Motion::Copy, 0, r.out);
    d = maxDiff(r.out.data(), r.a.data());
    check(d <= 0, "showing a frame as it is changes no pixel (worst off by %d)", d);
  }

  // A scene change: flagged, so the screen switches instead of drawing a muddle between the two.
  {
    printf("--- cut\n");
    Run r(m);
    gpu::Motion::Pair p;
    for (int k = 0; k < 5; ++k) {
      const World& w = k < 4 ? world : other;
      fill(r.b.data(), w, [&](int x, int y, float* c) { w.at(x + 20.0f * k + (k < 4 ? 0 : 777), float(y), c); });
      r.push(r.b, &p);
      m.keep();
      if (k >= 1 && k < 4) check(!p.cut && !p.duplicate, "frame %d of one scene isn't a scene change (bad %.2f, left %.3f)", k, p.bad, p.left);
    }
    check(p.cut, "a different scene is taken as a scene change (bad %.2f, left %.3f)", p.bad, p.left);
  }

  // A 30 fps game on a 60 Hz signal: every picture comes twice.
  {
    printf("--- 30 fps game\n");
    Run r(m);
    auto pan = [&](double tau, uint8_t* f) {
      fill(f, world, [&](int x, int y, float* c) { world.at(x + 23.5f * float(tau) + 300, y + 6.25f * float(tau) + 200, c); });
      hud(f, tau, false);
    };
    int dups = 0, slotPrev = -1;
    double sm = 0, rep = 0;
    int n = 0;
    std::vector<uint8_t> last(W * H * 4);
    for (int k = 0; k < 9; ++k) {
      pan(double(k / 2 * 2), r.b.data());
      gpu::Motion::Pair p;
      r.push(r.b, &p);
      if (p.duplicate) {
        ++dups;
        continue;  // not kept: the next different picture is compared with the last kept one
      }
      m.keep();
      if (slotPrev >= 0 && k >= 4) {
        // Between pictures at k-2 and k, halfway is the moment k-1.
        pan(k - 1.0, r.truth.data());
        r.render(slotPrev, p.slot, gpu::Motion::Between, 0.5f, r.out);
        const int none[4] = {0, 0, 0, 0};
        sm += psnr(r.out.data(), r.truth.data(), none);
        rep += psnr(last.data(), r.truth.data(), none);
        ++n;
      }
      last = r.b;
      slotPrev = p.slot;
    }
    check(dups == 4, "each repeated picture is spotted (%d of 4)", dups);
    sm /= n, rep /= n;
    check(sm >= rep + 6, "and the in-betweens span the real gap: %.1f dB against %.1f for repeating", sm, rep);
  }

  // Speed on this GPU, the way the screen uses it: a search 60 times a second and two pictures each. The GPU's clock
  // only goes up under steady load, so three seconds run and the last second is timed.
  {
    Run r(m);
    fill(r.a.data(), world, [&](int x, int y, float* c) { world.at(float(x), float(y), c); });
    fill(r.b.data(), world, [&](int x, int y, float* c) { world.at(x + 30.0f, y + 5.0f, c); });
    gpu::Motion::Pair p1, p2;
    r.push(r.a, &p1);
    m.keep();
    std::vector<double> push, draw, steps(8, 0.0);
    size_t nSteps = 0;
    auto t0 = std::chrono::steady_clock::now();
    int n = 0;
    for (int i = 0; msSince(t0) < 3000; ++i) {
      auto f0 = std::chrono::steady_clock::now();
      r.push(i % 2 ? r.a : r.b, &p2);
      m.keep();
      bool timed = msSince(t0) > 2000;
      if (timed) {
        push.push_back(p2.gpuMs);
        nSteps = m.lastSteps().size();
        for (size_t k = 0; k < nSteps && k < steps.size(); ++k) steps[k] += m.lastSteps()[k];
        ++n;
      }
      for (int h = 0; h < 2; ++h) {
        std::string e;
        double ms = 0;
        m.render(p1.slot, p2.slot, gpu::Motion::Between, 0.5f, &ms, &e);
        if (timed) draw.push_back(ms);
      }
      p1 = p2;
      double left = 1000.0 / 60 - msSince(f0);
      if (left > 0) std::this_thread::sleep_for(std::chrono::microseconds(int64_t(left * 1000)));
    }
    printf("GPU time on %s, under steady use: finding the motion %.2f ms a frame, drawing a picture %.2f ms\n",
           name.c_str(), median(push), median(draw));
    printf("     steps of the search:");
    for (size_t k = 0; k < nSteps && k < steps.size(); ++k) printf(" %.2f", n ? steps[k] / n : 0.0);
    printf(" ms (copy, pyramid, search 1/16 1/8 1/4 1/2, tidy)\n");
    double busy = (median(push) * 60 + median(draw) * 120) / 10.0;
    printf("     at 60 frames in and 120 pictures out a second that's %.0f%% of this GPU\n", busy);
  }

  // A film for a person: the kart scene at 120 pictures a second, without and with smooth motion, side by side.
  if (!film.empty() && !software) {
    printf("--- film into %s\n", film.c_str());
    Run r(m);
    const Scene& kart = scenes[2];
    int prev = -1, outN = 0;
    std::vector<uint8_t> prevPic(W * H * 4);
    for (int k = 0; k < 121; ++k) {
      kart.draw(double(k), r.b.data());
      gpu::Motion::Pair p;
      r.push(r.b, &p);
      m.keep();
      if (prev >= 0) {
        for (int half = 0; half < 2; ++half) {
          r.render(prev, p.slot, gpu::Motion::Between, half * 0.5f, r.out);
          cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 1920, 600);
          cairo_t* c = cairo_create(s);
          cairo_set_source_rgb(c, 0.1, 0.1, 0.12);
          cairo_paint(c);
          put(c, prevPic.data(), 0, 0, W, H, 0, 60, 0.5);
          put(c, r.out.data(), 0, 0, W, H, 960, 60, 0.5);
          label(c, "Smooth motion off (each frame twice)", 20, 42, 30);
          label(c, "Smooth motion on (a new picture every time)", 980, 42, 30);
          char fn[512];
          snprintf(fn, sizeof fn, "%s/f%04d.png", film.c_str(), outN++);
          cairo_surface_write_to_png(s, fn);
          cairo_destroy(c);
          cairo_surface_destroy(s);
        }
      }
      prevPic = r.b;
      prev = p.slot;
    }
    printf("film: %d pictures\n", outN);
  }

  m.shutdown();
  gpu::destroyHeadless(dev);
  printf("%d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
