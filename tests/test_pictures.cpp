// Draws everything FrameGrab shows into PNGs, for a person to look at: the window with its gear, the settings panel
// open over the picture in each state, the screen's messages, the icon, and one frame of the test picture after it
// has been through YUYV and back (so the colour conversion is in the picture). Usage: test_pictures <folder>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "app.h"
#include "capture.h"
#include "convert.h"
#include "panel.h"

namespace {

// One frame of the built-in test picture, through the real source and the real converter, as a canvas.
bool testFrame(ui::Canvas& c, std::vector<uint8_t>& rgba, cap::Mode& m) {
  cap::DeviceInfo d = cap::testDevice();
  std::string err;
  auto src = cap::openSource(d, &err);
  cap::Mailbox box;
  m = cap::pickMode(d.modes);
  src->start(m, &box, &err);
  cap::Mailbox::Frame* f = nullptr;
  for (int i = 0; i < 50 && !(box.waitFor(std::chrono::milliseconds(100)) && box.take(f)); ++i) {
  }
  if (!f) return false;
  rgba.assign(size_t(m.w) * m.h * 4, 0);
  cap::Converter conv;
  bool ok = conv.toRGBA(f->mode.fmt, f->data.data(), f->len, m.w, m.h, rgba.data(), m.w * 4, f->matrix, f->range, &err);
  box.release();
  src->stop();
  cairo_surface_t* surf = cairo_get_target(c.cr());
  cairo_surface_flush(surf);
  uint8_t* px = cairo_image_surface_get_data(surf);
  int stride = cairo_image_surface_get_stride(surf);
  for (uint32_t y = 0; y < m.h && int(y) < c.h(); ++y)
    for (uint32_t x = 0; x < m.w && int(x) < c.w(); ++x) {
      const uint8_t* p = &rgba[(size_t(y) * m.w + x) * 4];
      uint8_t* q = px + size_t(y) * stride + x * 4;
      q[0] = p[2], q[1] = p[1], q[2] = p[0], q[3] = 255;
    }
  cairo_surface_mark_dirty(surf);
  return ok;
}

// The layer over a picture, as the GPU blends it.
void over(ui::Canvas& picture, ui::Canvas& layer) {
  cairo_t* c = picture.cr();
  cairo_set_source_surface(c, cairo_get_target(layer.cr()), 0, 0);
  cairo_paint(c);
}

}  // namespace

int main(int argc, char** argv) {
  std::string dir = argc > 1 ? argv[1] : ".";
  int fails = 0;
  auto save = [&](ui::Canvas& c, const std::string& name) {
    bool ok = c.savePng(dir + "/" + name + ".png");
    printf("%s %s.png\n", ok ? "ok  " : "FAIL", name.c_str());
    if (!ok) ++fails;
  };

  ui::Canvas frame(1920, 1080);
  std::vector<uint8_t> rgba;
  cap::Mode m;
  bool ok = testFrame(frame, rgba, m);
  printf("%s the test picture converts\n", ok ? "ok  " : "FAIL");
  if (!ok) return 1;
  // 75% grey bar on the left, red second from the right, near the top of the bars: wrong if flipped either way.
  const uint8_t* grey = &rgba[(size_t(320) * m.w + 343) * 4];
  const uint8_t* red = &rgba[(size_t(320) * m.w + 240 + 5 * 206 + 103) * 4];
  bool bars = std::abs(grey[0] - 191) < 6 && std::abs(grey[1] - 191) < 6 && std::abs(red[0] - 191) < 6 && red[1] < 8;
  printf("%s colour bars are the right way up and round (grey %d %d %d, red %d %d %d)\n", bars ? "ok  " : "FAIL", grey[0],
         grey[1], grey[2], red[0], red[1], red[2]);
  if (!bars) ++fails;
  save(frame, "test-picture");

  std::string dot = app::kDot;
  struct Case {
    const char* name;
    bool gear, open, live;
    const char *head, *detail, *hint, *source, *picture, *sound;
    const char* hover;
    const char* smooth = "Off";
    bool plain = false;  // FrameGrab's dark background instead of the test picture
  } cases[] = {
      {"window-gear", true, false, true, "", "", "", "", "", "", "gear"},
      {"window-settings-live", true, true, true, "Live: MACROSILICON WARRKY USB 3.0", "1360x768 60 fps MJPEG  .  direct USB",
       "60 fps  .  9 ms inside FrameGrab  .  4.7 ms to unpack", "MACROSILICON WARRKY USB 3.0",
       "1360x768  .  60 fps  (smoothest)", "on (48 kHz, 2 channels)", "picture"},
      {"window-settings-smooth", true, true, true, "Live: MACROSILICON WARRKY USB 3.0",
       "1360x768 60 fps MJPEG  .  direct USB", "Smooth: 60 fps in, 120 out  .  31 ms behind  .  14% of the GPU",
       "MACROSILICON WARRKY USB 3.0", "1360x768  .  60 fps  (smoothest)", "on (48 kHz, 2 channels)", "smooth", "On"},
      {"window-settings-searching", false, true, false, "No capture card found", "Plug it into the Frame's USB-C port.",
       "The picture comes up by itself once it's plugged in.", "Looking for a capture card", "Best for the card",
       "On (the card's sound plays when there is one)", ""},
      // The README's picture of the panel: what it showed during a real game on a Frame (the numbers are from that
      // run's log), over a plain background so nothing shows through. docs/settings.png is its right half.
      {"readme-settings", false, true, true, "Live: MACROSILICON WARRKY USB 3.0", "1360x768 60 fps MJPEG  .  direct USB",
       "Smooth: 60 fps in, 90 out  .  23 ms behind  .  9% of the GPU  .  0.2 ms to sharpen",
       "MACROSILICON WARRKY USB 3.0", "1360x768  .  60 fps  (smoothest)", "on (48 kHz, 2 channels)", "",
       "On, low delay", true},
  };
  for (auto& k : cases) {
    ui::Canvas pic(1920, 1080);
    if (k.plain) cairo_set_source_rgb(pic.cr(), 11 / 255.0, 12 / 255.0, 17 / 255.0);
    else cairo_set_source_surface(pic.cr(), cairo_get_target(frame.cr()), 0, 0);
    cairo_paint(pic.cr());
    ui::Canvas layer(1920, 1080);
    ui::Layer l;
    ui::LayerState st;
    st.gear = k.gear;
    st.open = k.open;
    st.live = k.live;
    auto dots = [&](std::string s) {  // the cases spell the separator "  .  " so this file stays ASCII
      for (size_t at; (at = s.find("  .  ")) != std::string::npos;) s.replace(at, 5, dot);
      return s;
    };
    st.headline = k.head;
    st.detail = dots(k.detail);
    st.hint = dots(k.hint);
    st.sourceLabel = k.source;
    st.pictureLabel = dots(k.picture);
    st.soundLabel = k.sound;
    st.sharpenLabel = "Medium";
    st.sharpenOn = true;
    st.smoothLabel = k.smooth;
    st.smoothOn = std::string(k.smooth) != "Off";
    l.setHover(k.hover);
    l.draw(layer, st);
    over(pic, layer);
    save(pic, k.name);
    // The layer answers the pointer where it drew things.
    if (k.open) {
      bool hits = l.hit(1920 - 84, 84) == "gear" && l.hit(400, 500) == "outside" &&
                  l.hit(960 + 48 + 20, 336 + 50) == "picture";
      printf("%s %s: the close mark, the picture beside the panel and the Picture row answer the pointer\n",
             hits ? "ok  " : "FAIL", k.name);
      if (!hits) ++fails;
    }
  }

  struct CardCase {
    const char* name;
    const char* head;
    std::vector<std::string> lines;
  } cards[] = {
      {"card-searching", "Plug in your capture card",
       {"Use the Frame's USB-C port. A USB-C hub with power going in keeps the battery charged.",
        "The picture comes up by itself a moment after the card is plugged in."}},
      {"card-no-signal", "No picture from MACROSILICON WARRKY USB 3.0",
       {"Is the console on, with its HDMI cable in the card's HDMI IN port?",
        "A Switch 2 only sends a picture when it's in its dock."}},
  };
  for (auto& k : cards) {
    ui::Canvas c(1920, 1080);
    ui::drawCard(c, k.head, k.lines);
    save(c, k.name);
  }
  return fails ? 1 : 0;
}
