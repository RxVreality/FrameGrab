// What's drawn with cairo: the controls in the SteamVR dashboard, the message card the screen shows when there's no
// picture, and the dashboard icon.
#pragma once
#include <cairo.h>

#include <cstdint>
#include <string>
#include <vector>

#include "screen.h"

namespace ui {

// A cairo picture that can be handed to SteamVR as straight-alpha RGBA.
class Canvas {
 public:
  Canvas(int w, int h);
  ~Canvas();
  Canvas(const Canvas&) = delete;
  Canvas& operator=(const Canvas&) = delete;
  cairo_t* cr() { return cr_; }
  int w() const { return w_; }
  int h() const { return h_; }
  // cairo keeps premultiplied BGRA; SteamVR wants straight RGBA.
  const std::vector<uint8_t>& rgba();
  bool savePng(const std::string& path);

 private:
  int w_, h_;
  cairo_surface_t* s_;
  cairo_t* cr_;
  std::vector<uint8_t> rgba_;
};

struct Button {
  std::string id, label;
  double x, y, w, h;
  bool lit = false;  // shown as switched on
};

struct PanelState {
  const screen::Settings* settings = nullptr;
  bool live = false;         // a picture is coming in
  std::string headline;      // "Live: ShadowCast 3" or what's wrong
  std::string detail;        // mode and numbers, or what to do
  std::string hint;          // a second line of advice
  std::string sourceLabel;   // the card or "Test picture"
  std::string smoothLabel;   // "Off", "On", "On, low delay"
  bool smoothOn = false;
  std::string pictureLabel;  // "1360x768 \u00b7 60 fps"
  bool screenShown = true;
};

class Panel {
 public:
  static constexpr int kW = 1200, kH = 760;
  void draw(Canvas& c, const PanelState& s);
  // The button under a point in panel pixels (0,0 top left), or "".
  std::string hit(double x, double y) const;
  void setHover(const std::string& id) { hover_ = id; }
  void setPressed(const std::string& id) { pressed_ = id; }

 private:
  std::vector<Button> buttons_;
  std::string hover_, pressed_;
};

// The screen's own message when there's no picture: a headline and a few lines under it.
void drawCard(Canvas& c, const std::string& headline, const std::vector<std::string>& lines);
void drawIcon(Canvas& c);
// The grab bar under the screen (white, tinted by SteamVR) and the pointer's strip. 512 x 128 and 8 x 128.
void drawGrabBar(Canvas& c);
void drawLaser(Canvas& c);

}  // namespace ui
