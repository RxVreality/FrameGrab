#include "panel.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "app.h"
#include "font.h"
#include "sharpen.h"

namespace ui {

namespace {

void rounded(cairo_t* c, double x, double y, double w, double h, double r) {
  cairo_new_sub_path(c);
  cairo_arc(c, x + w - r, y + r, r, -M_PI / 2, 0);
  cairo_arc(c, x + w - r, y + h - r, r, 0, M_PI / 2);
  cairo_arc(c, x + r, y + h - r, r, M_PI / 2, M_PI);
  cairo_arc(c, x + r, y + r, r, M_PI, 3 * M_PI / 2);
  cairo_close_path(c);
}

// Text, shrunk until it fits maxW. align: -1 left, 0 centre, 1 right.
void text(cairo_t* c, const std::string& s, double x, double y, double size, bool bold, int align = -1,
          double maxW = 0) {
  cairo_set_font_face(c, font(bold));
  cairo_text_extents_t e;
  for (;;) {
    cairo_set_font_size(c, size);
    cairo_text_extents(c, s.c_str(), &e);
    if (maxW <= 0 || e.x_advance <= maxW || size < 12) break;
    size *= 0.92;
  }
  double tx = align < 0 ? x : (align == 0 ? x - e.x_advance / 2 : x - e.x_advance);
  cairo_move_to(c, tx, y);
  cairo_show_text(c, s.c_str());
}

// Splits text into lines no wider than maxW.
std::vector<std::string> wrap(cairo_t* c, const std::string& s, double size, bool bold, double maxW) {
  cairo_set_font_face(c, font(bold));
  cairo_set_font_size(c, size);
  std::vector<std::string> out;
  std::string line, word;
  auto width = [&](const std::string& t) {
    cairo_text_extents_t e;
    cairo_text_extents(c, t.c_str(), &e);
    return e.x_advance;
  };
  auto flushWord = [&] {
    if (word.empty()) return;
    std::string tryLine = line.empty() ? word : line + " " + word;
    if (!line.empty() && width(tryLine) > maxW) {
      out.push_back(line);
      line = word;
    } else {
      line = tryLine;
    }
    word.clear();
  };
  for (char ch : s) {
    if (ch == ' ') flushWord();
    else word += ch;
  }
  flushWord();
  if (!line.empty()) out.push_back(line);
  return out;
}

const double kBg[3] = {0.07, 0.08, 0.10};
const double kCard[3] = {0.13, 0.14, 0.17};
const double kAccent[3] = {0.98, 0.72, 0.20};  // warm amber: the "on air" light
const double kText[3] = {0.95, 0.95, 0.96};
const double kDim[3] = {0.66, 0.68, 0.72};

void rgb(cairo_t* c, const double* v, double a = 1) { cairo_set_source_rgba(c, v[0], v[1], v[2], a); }

}  // namespace

Canvas::Canvas(int w, int h) : w_(w), h_(h) {
  s_ = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
  cr_ = cairo_create(s_);
}

Canvas::~Canvas() {
  cairo_destroy(cr_);
  cairo_surface_destroy(s_);
}

const std::vector<uint8_t>& Canvas::rgba() {
  cairo_surface_flush(s_);
  const uint8_t* src = cairo_image_surface_get_data(s_);
  int stride = cairo_image_surface_get_stride(s_);
  rgba_.resize(size_t(w_) * h_ * 4);
  for (int y = 0; y < h_; ++y) {
    const uint8_t* s = src + size_t(y) * stride;
    uint8_t* d = rgba_.data() + size_t(y) * w_ * 4;
    for (int x = 0; x < w_; ++x, s += 4, d += 4) {
      uint8_t a = s[3];
      auto un = [a](uint8_t v) { return a ? uint8_t(std::min(255, (v * 255 + a / 2) / a)) : uint8_t(0); };
      d[0] = un(s[2]);
      d[1] = un(s[1]);
      d[2] = un(s[0]);
      d[3] = a;
    }
  }
  return rgba_;
}

bool Canvas::savePng(const std::string& path) {
  cairo_surface_flush(s_);
  return cairo_surface_write_to_png(s_, path.c_str()) == CAIRO_STATUS_SUCCESS;
}

void Panel::draw(Canvas& cv, const PanelState& st) {
  cairo_t* c = cv.cr();
  const screen::Settings& s = *st.settings;
  rgb(c, kBg);
  cairo_paint(c);

  // Header: name, and the status in big letters.
  rgb(c, kAccent);
  text(c, "FrameGrab", 48, 78, 46, true);
  rgb(c, kDim);
  text(c, std::string("HDMI on your Frame  \u00b7  v") + app::kVersion, kW - 48.0, 78, 24, false, 1);

  rounded(c, 40, 104, kW - 80.0, 176, 22);
  rgb(c, kCard);
  cairo_fill(c);
  // A lamp: amber when live, grey when not.
  cairo_arc(c, 84, 160, 14, 0, 2 * M_PI);
  if (st.live) rgb(c, kAccent);
  else rgb(c, kDim, 0.5);
  cairo_fill(c);
  rgb(c, kText);
  text(c, st.headline, 114, 172, 40, true, -1, kW - 200.0);
  rgb(c, kDim);
  text(c, st.detail, 114, 220, 27, false, -1, kW - 200.0);
  text(c, st.hint, 114, 256, 27, false, -1, kW - 200.0);

  // Buttons, laid out fresh every time so the labels say what each does right now. Moving and sizing the screen is
  // done on the screen itself (its grab bar), so only what can't be done there is here.
  buttons_.clear();
  const char* lights[] = {"Room view", "Lights dim", "Lights off"};
  double y1 = 316, y2 = 446, y3 = 576, bh = 110, gap = 20, x0 = 40, full = kW - 80.0;
  double w4 = (full - 3 * gap) / 4, w2 = (full - gap) / 2;
  buttons_.push_back({"recenter", "Recenter", x0, y1, w4, bh});
  buttons_.push_back({"curve", s.curved ? "Curved" : "Flat", x0 + (w4 + gap), y1, w4, bh, s.curved});
  buttons_.push_back({"lights", lights[s.lights], x0 + 2 * (w4 + gap), y1, w4, bh, s.lights > 0});
  buttons_.push_back({"sharpen", st.canSharpen ? fx::sharpenName(s.sharpen) : "Unavailable", x0 + 3 * (w4 + gap), y1,
                      w4, bh, st.canSharpen && s.sharpen > 0});
  buttons_.push_back({"picture", st.pictureLabel, x0, y2, w2, bh});
  buttons_.push_back({"source", st.sourceLabel, x0 + w2 + gap, y2, w2, bh});
  buttons_.push_back({"screen", st.screenShown ? "Hide screen" : "Show screen", x0, y3, w2, bh, !st.screenShown});
  buttons_.push_back({"quit", "Quit", x0 + w2 + gap, y3, w2, bh});

  for (const Button& b : buttons_) {
    bool hot = b.id == hover_, down = b.id == pressed_;
    rounded(c, b.x, b.y, b.w, b.h, 18);
    if (down) rgb(c, kAccent, 0.85);
    else if (b.lit) rgb(c, kAccent, 0.28);
    else rgb(c, kCard);
    cairo_fill_preserve(c);
    cairo_set_line_width(c, hot ? 4 : 2);
    if (hot) rgb(c, kAccent);
    else rgb(c, kText, 0.12);
    cairo_stroke(c);
    rgb(c, down ? kBg : kText);
    double ty = b.y + b.h / 2 + 12;
    if (b.id == "source" || b.id == "picture") {
      rgb(c, down ? kBg : kDim);
      text(c, b.id == "source" ? "Picture from (press for next)" : "Picture (press for sharper or smoother)", b.x + 28,
           b.y + 40, 22, false, -1, b.w - 56);
      rgb(c, down ? kBg : kText);
      text(c, b.label, b.x + 28, b.y + 82, 32, true, -1, b.w - 56);
    } else if (b.id == "sharpen") {
      // Two lines, like the source button: what it is, then how much.
      rgb(c, down ? kBg : kDim);
      text(c, "Sharpen", b.x + b.w / 2, b.y + 40, 22, false, 0);
      rgb(c, down ? kBg : kText);
      text(c, b.label, b.x + b.w / 2, b.y + 82, 32, true, 0, b.w - 24);
    } else {
      text(c, b.label, b.x + b.w / 2, ty, 32, true, 0, b.w - 24);
    }
  }
  // How to move it, since that isn't a button.
  rgb(c, kDim);
  text(c, "Move the screen: point at the bar under it and hold the trigger.", kW / 2.0, kH - 46.0, 24, false, 0);
  text(c, "While holding, the stick: up farther, down closer, right bigger, left smaller.", kW / 2.0, kH - 16.0, 24,
       false, 0);
}
std::string Panel::hit(double x, double y) const {
  for (const Button& b : buttons_)
    if (x >= b.x && x <= b.x + b.w && y >= b.y && y <= b.y + b.h) return b.id;
  return "";
}

void drawCard(Canvas& cv, const std::string& headline, const std::vector<std::string>& lines) {
  cairo_t* c = cv.cr();
  double W = cv.w(), H = cv.h();
  cairo_pattern_t* g = cairo_pattern_create_linear(0, 0, 0, H);
  cairo_pattern_add_color_stop_rgb(g, 0, 0.10, 0.11, 0.14);
  cairo_pattern_add_color_stop_rgb(g, 1, 0.04, 0.04, 0.06);
  cairo_set_source(c, g);
  cairo_paint(c);
  cairo_pattern_destroy(g);
  rgb(c, kAccent);
  text(c, "FrameGrab", W / 2, H * 0.2, H * 0.06, true, 0);
  rgb(c, kText);
  text(c, headline, W / 2, H * 0.38, H * 0.085, true, 0, W * 0.9);
  double y = H * 0.52, size = H * 0.045;
  rgb(c, kDim);
  for (const std::string& l : lines)
    for (const std::string& w : wrap(c, l, size, false, W * 0.8)) {
      text(c, w, W / 2, y, size, false, 0);
      y += size * 1.45;
    }
}

void drawGrabBar(Canvas& cv) {
  cairo_t* c = cv.cr();
  double W = cv.w(), H = cv.h();
  cairo_set_operator(c, CAIRO_OPERATOR_CLEAR);
  cairo_paint(c);
  cairo_set_operator(c, CAIRO_OPERATOR_OVER);
  // A pill in the middle third: the whole overlay can be pointed at, only this shows. White, so SetOverlayColor
  // can make it grey or amber without a second texture.
  double ph = H * 0.34, pw = W * 0.92;
  rounded(c, (W - pw) / 2, (H - ph) / 2, pw, ph, ph / 2);
  cairo_set_source_rgba(c, 1, 1, 1, 1);
  cairo_fill(c);
}

void drawLaser(Canvas& cv) {
  cairo_t* c = cv.cr();
  double W = cv.w(), H = cv.h();
  cairo_set_operator(c, CAIRO_OPERATOR_CLEAR);
  cairo_paint(c);
  cairo_set_operator(c, CAIRO_OPERATOR_OVER);
  // Solid along its length, soft at the sides; the overlay's colour makes it amber.
  cairo_pattern_t* g = cairo_pattern_create_linear(0, 0, W, 0);
  cairo_pattern_add_color_stop_rgba(g, 0, 1, 1, 1, 0);
  cairo_pattern_add_color_stop_rgba(g, 0.5, 1, 1, 1, 0.9);
  cairo_pattern_add_color_stop_rgba(g, 1, 1, 1, 1, 0);
  cairo_set_source(c, g);
  cairo_rectangle(c, 0, 0, W, H);
  cairo_fill(c);
  cairo_pattern_destroy(g);
}

void drawIcon(Canvas& cv) {
  cairo_t* c = cv.cr();
  double W = cv.w();
  cairo_set_operator(c, CAIRO_OPERATOR_CLEAR);
  cairo_paint(c);
  cairo_set_operator(c, CAIRO_OPERATOR_OVER);
  // A screen with a play-light: amber frame, dark inside, a small cable going out the bottom.
  rounded(c, W * 0.1, W * 0.18, W * 0.8, W * 0.5, W * 0.06);
  rgb(c, kAccent);
  cairo_fill(c);
  rounded(c, W * 0.16, W * 0.24, W * 0.68, W * 0.38, W * 0.03);
  rgb(c, kBg);
  cairo_fill(c);
  cairo_move_to(c, W * 0.44, W * 0.34);
  cairo_line_to(c, W * 0.44, W * 0.52);
  cairo_line_to(c, W * 0.6, W * 0.43);
  cairo_close_path(c);
  rgb(c, kAccent);
  cairo_fill(c);
  cairo_rectangle(c, W * 0.45, W * 0.68, W * 0.1, W * 0.14);
  cairo_fill(c);
  rounded(c, W * 0.38, W * 0.8, W * 0.24, W * 0.1, W * 0.03);
  cairo_fill(c);
}

}  // namespace ui
