// What's drawn with cairo: the settings layer over the video (a gear top right, and the settings panel over the right
// half when it's open), the message the screen shows when there's no picture, and the icon.
#pragma once
#include <cairo.h>

#include <cstdint>
#include <string>
#include <vector>

namespace ui {

// A cairo picture that can be handed to the GPU as straight-alpha RGBA.
class Canvas {
 public:
  Canvas(int w, int h);
  ~Canvas();
  Canvas(const Canvas&) = delete;
  Canvas& operator=(const Canvas&) = delete;
  cairo_t* cr() { return cr_; }
  int w() const { return w_; }
  int h() const { return h_; }
  // cairo keeps premultiplied BGRA; the GPU wants straight RGBA.
  const std::vector<uint8_t>& rgba();
  bool savePng(const std::string& path);

 private:
  int w_, h_;
  cairo_surface_t* s_;
  cairo_t* cr_;
  std::vector<uint8_t> rgba_;
};

struct Button {
  std::string id, label, caption;  // caption: the small line above a two-line button
  double x, y, w, h;
  bool lit = false;  // shown as switched on
};

struct LayerState {
  bool gear = false;  // show the gear: the pointer moved over the window lately
  bool open = false;  // the settings panel is open
  bool live = false;  // a picture is coming in
  std::string headline, detail, hint;
  std::string pictureLabel, sourceLabel, soundLabel, smoothLabel, sharpenLabel;
  bool soundOn = true, smoothOn = false, sharpenOn = false;
};

class Layer {
 public:
  // Draws the whole layer, transparent where there's nothing, into a canvas the size of the window.
  void draw(Canvas& c, const LayerState& s);
  // The button at a window pixel, "" for none; "panel" for the panel's background, "outside" for the video beside it.
  std::string hit(double x, double y) const;
  void setHover(const std::string& id) { hover_ = id; }
  void setPressed(const std::string& id) { pressed_ = id; }
  const std::string& hover() const { return hover_; }
  void scroll(double by) { scroll_ += by; }

 private:
  std::vector<Button> buttons_;
  std::string hover_, pressed_;
  double scroll_ = 0, maxScroll_ = 0;
  double panelX_ = 0;
  bool open_ = false;
};

// The screen's own message when there's no picture: a headline and a few lines under it.
void drawCard(Canvas& c, const std::string& headline, const std::vector<std::string>& lines);
void drawIcon(Canvas& c);

}  // namespace ui
