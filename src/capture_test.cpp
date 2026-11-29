// A built-in test picture, sent through exactly the same path as a capture card's frames (as YUYV, so the colour
// conversion runs too). It answers the questions a headset test needs without a console: which way is up (corner
// labels), are colours and black level right (bars and a ramp), is it sharp (one-pixel lines), is it round (circle),
// and is motion smooth (a bar that moves 16 pixels every frame, and the frame number in binary along the bottom).
#include <cairo.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <thread>

#include "app.h"
#include "capture.h"
#include "font.h"

namespace cap {

namespace {

constexpr uint32_t kW = 1920, kH = 1080;

void label(cairo_t* c, const char* text, double x, double y, double size, int align) {
  cairo_set_font_face(c, ui::font(true));
  cairo_set_font_size(c, size);
  cairo_text_extents_t e;
  cairo_text_extents(c, text, &e);
  double tx = align < 0 ? x : (align == 0 ? x - e.width / 2 - e.x_bearing : x - e.width - e.x_bearing);
  cairo_move_to(c, tx, y);
  cairo_show_text(c, text);
}

// RGBA -> YUYV with BT.709 limited range, what an HD capture card usually sends.
void toYUYV(const uint8_t* bgra, uint32_t stride, uint8_t* out) {
  for (uint32_t y = 0; y < kH; ++y) {
    const uint8_t* s = bgra + size_t(y) * stride;
    uint8_t* d = out + size_t(y) * kW * 2;
    for (uint32_t x = 0; x < kW; x += 2, s += 8, d += 4) {
      double r0 = s[2], g0 = s[1], b0 = s[0], r1 = s[6], g1 = s[5], b1 = s[4];
      auto Y = [](double r, double g, double b) { return 16 + (0.2126 * r + 0.7152 * g + 0.0722 * b) * 219.0 / 255.0; };
      double r = (r0 + r1) / 2, g = (g0 + g1) / 2, b = (b0 + b1) / 2;
      double yy = 0.2126 * r + 0.7152 * g + 0.0722 * b;
      double u = 128 + (b - yy) / 1.8556 * 224.0 / 255.0;
      double v = 128 + (r - yy) / 1.5748 * 224.0 / 255.0;
      auto q = [](double x) { return uint8_t(x < 0 ? 0 : x > 255 ? 255 : std::lround(x)); };
      d[0] = q(Y(r0, g0, b0));
      d[1] = q(u);
      d[2] = q(Y(r1, g1, b1));
      d[3] = q(v);
    }
  }
}

std::vector<uint8_t> drawBase() {
  cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, kW, kH);
  cairo_t* c = cairo_create(s);
  cairo_set_source_rgb(c, 0.08, 0.08, 0.1);
  cairo_paint(c);

  // 75% colour bars across the middle.
  const double bars[7][3] = {{.75, .75, .75}, {.75, .75, 0}, {0, .75, .75}, {0, .75, 0}, {.75, 0, .75}, {.75, 0, 0}, {0, 0, .75}};
  for (int i = 0; i < 7; ++i) {
    cairo_set_source_rgb(c, bars[i][0], bars[i][1], bars[i][2]);
    cairo_rectangle(c, 240 + i * 206, 300, 206, 300);
    cairo_fill(c);
  }
  // Black-to-white ramp: the left end should be truly black, the right end white, with no banding steps.
  for (int x = 0; x < 1440; ++x) {
    double v = x / 1439.0;
    cairo_set_source_rgb(c, v, v, v);
    cairo_rectangle(c, 240 + x, 620, 1, 90);
    cairo_fill(c);
  }
  // One-pixel lines: sharp when they're crisp, soft when they turn grey.
  cairo_set_source_rgb(c, 1, 1, 1);
  for (int x = 0; x < 200; x += 2) {
    cairo_rectangle(c, 1460 + x, 140, 1, 120);
    cairo_fill(c);
  }
  for (int y = 0; y < 120; y += 2) {
    cairo_rectangle(c, 1680, 140 + y, 200, 1);
    cairo_fill(c);
  }
  // A circle stays round when the screen's shape is right.
  cairo_set_line_width(c, 6);
  cairo_arc(c, 960, 160, 110, 0, 2 * M_PI);
  cairo_stroke(c);

  cairo_set_source_rgb(c, 1, 1, 1);
  label(c, "TOP LEFT", 40, 90, 64, -1);
  label(c, "TOP RIGHT", kW - 40.0, 90, 64, 1);
  label(c, "BOTTOM LEFT", 40, kH - 130.0, 64, -1);
  label(c, "BOTTOM RIGHT", kW - 40.0, kH - 130.0, 64, 1);
  label(c, "FrameGrab test picture", 960, 800, 72, 0);
  label(c, "No capture card needed: this checks the screen itself.", 960, 870, 40, 0);
  cairo_surface_flush(s);

  std::vector<uint8_t> yuyv(size_t(kW) * kH * 2);
  toYUYV(cairo_image_surface_get_data(s), uint32_t(cairo_image_surface_get_stride(s)), yuyv.data());
  cairo_destroy(c);
  cairo_surface_destroy(s);
  return yuyv;
}

void fillY(uint8_t* f, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, uint8_t Y) {
  for (uint32_t y = y0; y < y0 + h && y < kH; ++y)
    for (uint32_t x = x0 & ~1u; x < x0 + w && x < kW; x += 2) {
      uint8_t* p = f + (size_t(y) * kW + x) * 2;
      p[0] = Y, p[1] = 128, p[2] = Y, p[3] = 128;
    }
}

class TestSource : public Source {
 public:
  ~TestSource() override { stop(); }

  bool start(const Mode& m, Mailbox* out, std::string*) override {
    out_ = out;
    mode_ = m;
    base_ = drawBase();
    running_ = true;
    thread_ = std::thread([this] { loop(); });
    return true;
  }
  void stop() override {
    running_ = false;
    if (thread_.joinable()) thread_.join();
  }
  bool alive() const override { return true; }

 private:
  void loop() {
    auto t0 = Clock::now();
    auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / mode_.fps));
    for (uint64_t n = 0; running_; ++n) {
      std::this_thread::sleep_until(t0 + period * int64_t(n));
      Mailbox::Frame& f = out_->writeSlot();
      f.data.resize(base_.size());
      memcpy(f.data.data(), base_.data(), base_.size());
      // Moving bar: 16 px a frame, so any frame shown twice or skipped is a visible jump.
      uint32_t x = uint32_t((n * 16) % (kW - 32));
      fillY(f.data.data(), x, 730, 32, 50, 235);
      // Frame number, 20 bits, most significant on the left.
      for (int b = 0; b < 20; ++b) fillY(f.data.data(), 360 + b * 60, kH - 60, 50, 40, (n >> (19 - b)) & 1 ? 235 : 16);
      f.len = base_.size();
      f.mode = mode_;
      f.matrix = Matrix::BT709;
      f.range = Range::Limited;
      f.arrived = Clock::now();
      out_->publish();
    }
  }

  std::vector<uint8_t> base_;
  std::thread thread_;
  std::atomic<bool> running_{false};
  Mailbox* out_ = nullptr;
  Mode mode_;
};

}  // namespace

DeviceInfo testDevice() {
  DeviceInfo d;
  d.backend = Backend::Test;
  d.id = "test";
  d.name = "Test picture";
  d.modes = {{PixelFormat::YUYV, kW, kH, 60}, {PixelFormat::YUYV, kW, kH, 30}};
  d.matrix = Matrix::BT709;
  return d;
}

std::unique_ptr<Source> openTest(const DeviceInfo&, std::string*) { return std::make_unique<TestSource>(); }

}  // namespace cap
