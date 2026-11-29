#include "panel.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "app.h"
#include "font.h"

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
  // show_text leaves the pen at the end of the text, and the next cairo_arc would draw a line from there to its start
  // (seen in the headset 2026-11-29: a stray amber line from the panel's last line to the close mark).
  cairo_new_path(c);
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

// A gear: a ring of teeth around a hole.
void gear(cairo_t* c, double cx, double cy, double r) {
  const int teeth = 8;
  cairo_new_path(c);
  for (int i = 0; i < teeth * 2; ++i) {
    double a0 = (i - 0.5) * M_PI / teeth, a1 = (i + 0.5) * M_PI / teeth;
    double rr = (i % 2 == 0) ? r : r * 0.78;
    cairo_arc(c, cx, cy, rr, a0, a1);
  }
  cairo_close_path(c);
  cairo_new_sub_path(c);
  cairo_arc_negative(c, cx, cy, r * 0.36, 2 * M_PI, 0);
  cairo_fill(c);
}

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

void Layer::draw(Canvas& cv, const LayerState& st) {
  cairo_t* c = cv.cr();
  double W = cv.w(), H = cv.h(), s = H / 1080.0;  // laid out for 1080 lines, scaled to the window
  cairo_save(c);
  cairo_set_operator(c, CAIRO_OPERATOR_CLEAR);
  cairo_paint(c);
  cairo_restore(c);
  buttons_.clear();
  open_ = st.open;
  panelX_ = W / 2;

  if (st.open) {
    // The panel: the right half, nearly opaque, so the game stays in view on the left.
    double x0 = W / 2, pw = W / 2, m = 48 * s, bw = pw - 2 * m;
    rgb(c, kBg, 0.96);
    cairo_rectangle(c, x0, 0, pw, H);
    cairo_fill(c);
    rgb(c, kText, 0.08);
    cairo_rectangle(c, x0, 0, 2 * s, H);
    cairo_fill(c);

    // Rows under a fixed header: as tall as fits (118 px at most, 96 at least), scrolled if even that doesn't fit.
    double top = 336 * s, viewBottom = H - 70 * s;
    struct Row {
      const char *id, *caption;
      std::string label;
      bool lit;
    } rows[] = {
        {"picture", "Picture (press for sharper or smoother)", st.pictureLabel, false},
        {"sharpen", "Sharpen (press for the next level)", st.sharpenLabel, st.sharpenOn},
        {"source", "Picture from (press for next)", st.sourceLabel, false},
        {"sound", "Sound (press to turn on or off)", st.soundLabel, st.soundOn},
        {"smooth", "Smooth motion (press to change)", st.smoothLabel, st.smoothOn},
        {"quit", "", "Quit FrameGrab", false},
    };
    int n = int(sizeof rows / sizeof rows[0]);
    double gap = (n > 5 ? 14 : 18) * s;
    double rowH = std::clamp((viewBottom - top) / n - gap, 96 * s, 118 * s);
    double contentBottom = top + n * (rowH + gap);
    maxScroll_ = std::max(0.0, contentBottom - viewBottom);
    scroll_ = std::clamp(scroll_, 0.0, maxScroll_);
    cairo_save(c);
    cairo_rectangle(c, x0, top - gap, pw, viewBottom - top + gap);
    cairo_clip(c);
    for (int i = 0; i < n; ++i) {
      double y = top + i * (rowH + gap) - scroll_;
      buttons_.push_back({rows[i].id, rows[i].label, rows[i].caption, x0 + m, y, bw, rowH, rows[i].lit});
    }
    for (const Button& b : buttons_) {
      bool hot = b.id == hover_, down = b.id == pressed_;
      rounded(c, b.x, b.y, b.w, b.h, 18 * s);
      if (down) rgb(c, kAccent, 0.85);
      else if (b.lit) rgb(c, kAccent, 0.28);
      else rgb(c, kCard);
      cairo_fill_preserve(c);
      cairo_set_line_width(c, (hot ? 4 : 2) * s);
      if (hot) rgb(c, kAccent);
      else rgb(c, kText, 0.12);
      cairo_stroke(c);
      if (!b.caption.empty()) {
        rgb(c, down ? kBg : kDim);
        text(c, b.caption, b.x + 28 * s, b.y + b.h * 0.36, 23 * s, false, -1, b.w - 56 * s);
        rgb(c, down ? kBg : kText);
        text(c, b.label, b.x + 28 * s, b.y + b.h * 0.75, 34 * s, true, -1, b.w - 56 * s);
      } else {
        rgb(c, down ? kBg : kText);
        text(c, b.label, b.x + b.w / 2, b.y + b.h / 2 + 12 * s, 34 * s, true, 0, b.w - 24 * s);
      }
    }
    cairo_restore(c);

    // Header: the name, and the status card, as on the old dashboard panel.
    rgb(c, kAccent);
    text(c, "FrameGrab", x0 + m, 82 * s, 46 * s, true);
    rgb(c, kDim);
    text(c, std::string("HDMI on your Frame") + app::kDot + "v" + app::kVersion, x0 + m, 118 * s, 23 * s, false);
    double cy = 140 * s;
    rounded(c, x0 + m, cy, bw, 170 * s, 22 * s);
    rgb(c, kCard);
    cairo_fill(c);
    cairo_arc(c, x0 + m + 40 * s, cy + 52 * s, 13 * s, 0, 2 * M_PI);
    if (st.live) rgb(c, kAccent);
    else rgb(c, kDim, 0.5);
    cairo_fill(c);
    rgb(c, kText);
    text(c, st.headline, x0 + m + 70 * s, cy + 64 * s, 36 * s, true, -1, bw - 100 * s);
    rgb(c, kDim);
    text(c, st.detail, x0 + m + 70 * s, cy + 108 * s, 24 * s, false, -1, bw - 100 * s);
    text(c, st.hint, x0 + m + 70 * s, cy + 144 * s, 24 * s, false, -1, bw - 100 * s);

    rgb(c, kDim);
    text(c, "Move it, size it, curve it, theater mode: the Frame's own window controls do that.", x0 + pw / 2,
         H - 30 * s, 22 * s, false, 0, bw);
  }

  // The gear, top right, or the close mark when the panel is open.
  if (st.gear || st.open) {
    double r = 46 * s, cx = W - 84 * s, cy = 84 * s;
    bool hot = hover_ == "gear";
    cairo_new_path(c);  // a circle on its own, never joined to whatever was drawn last
    cairo_arc(c, cx, cy, r, 0, 2 * M_PI);
    rgb(c, kBg, st.open ? 0.0 : 0.72);
    cairo_fill_preserve(c);
    cairo_set_line_width(c, 3 * s);
    if (hot) rgb(c, kAccent);
    else rgb(c, kText, st.open ? 0.0 : 0.25);
    cairo_stroke(c);
    if (hot) rgb(c, kAccent);
    else rgb(c, kText, 0.95);
    if (st.open) {
      cairo_set_line_width(c, 6 * s);
      cairo_set_line_cap(c, CAIRO_LINE_CAP_ROUND);
      double k = r * 0.42;
      cairo_move_to(c, cx - k, cy - k);
      cairo_line_to(c, cx + k, cy + k);
      cairo_move_to(c, cx + k, cy - k);
      cairo_line_to(c, cx - k, cy + k);
      cairo_stroke(c);
    } else {
      gear(c, cx, cy, r * 0.62);
    }
    buttons_.push_back({"gear", "", "", cx - r, cy - r, 2 * r, 2 * r});
  }
}

std::string Layer::hit(double x, double y) const {
  // The gear is drawn last and sits over the panel, so it's checked first.
  for (auto it = buttons_.rbegin(); it != buttons_.rend(); ++it)
    if (x >= it->x && x <= it->x + it->w && y >= it->y && y <= it->y + it->h) return it->id;
  if (open_) return x >= panelX_ ? "panel" : "outside";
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
