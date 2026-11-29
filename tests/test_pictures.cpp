// Draws everything FrameGrab shows into PNGs, for a person to look at: the dashboard panel in each state, the screen's
// messages, the icon, and one frame of the test picture after it has been through YUYV and back (so the colour
// conversion is in the picture). Usage: test_pictures <folder>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "capture.h"
#include "convert.h"
#include "panel.h"
#include "screen.h"

int main(int argc, char** argv) {
  std::string dir = argc > 1 ? argv[1] : ".";
  int fails = 0;
  auto save = [&](ui::Canvas& c, const std::string& name) {
    bool ok = c.savePng(dir + "/" + name + ".png");
    printf("%s %s.png\n", ok ? "ok  " : "FAIL", name.c_str());
    if (!ok) ++fails;
  };

  screen::Settings s;
  struct Case {
    const char* name;
    bool live;
    const char *head, *detail, *hint, *source;
  } cases[] = {
      {"panel-live", true, "Live: ShadowCast 3", "1920x1080 60 fps MJPEG  ·  direct USB",
       "60 fps on screen  ·  9 ms inside FrameGrab  ·  4.1 ms to unpack", "ShadowCast 3"},
      {"panel-searching", false, "No capture card found", "Plug it into the Frame's USB-C port.",
       "Or press the source button below for the test picture.", "Looking for a capture card"},
      {"panel-blocked", false, "One setup step needed", "USB Video 534d:2109 has no permission yet (the one-time USB setup fixes that)",
       "Desktop Mode, Konsole:  sh ~/.local/share/FrameGrab/app/allow-usb.sh", "Looking for a capture card"},
  };
  for (auto& k : cases) {
    ui::Canvas c(ui::Panel::kW, ui::Panel::kH);
    ui::Panel p;
    ui::PanelState st;
    st.settings = &s;
    st.live = k.live;
    st.headline = k.head;
    st.detail = k.detail;
    st.hint = k.hint;
    st.sourceLabel = k.source;
    st.pictureLabel = k.live ? "1360x768  \u00b7  60 fps  (smoothest)" : "Best for the card";
    if (k.live) p.setHover("picture");
    p.draw(c, st);
    save(c, k.name);
  }
  {
    screen::Settings t = s;
    t.lights = 2;
    t.curved = false;
    ui::Canvas c(ui::Panel::kW, ui::Panel::kH);
    ui::Panel p;
    ui::PanelState st;
    st.settings = &t;
    st.live = true;
    st.headline = "Live: Test picture";
    st.detail = "1920x1080 60 fps YUYV  ·  test";
    st.hint = "60 fps on screen";
    st.sourceLabel = "Test picture";
    st.pictureLabel = "1920x1080  \u00b7  30 fps";
    st.screenShown = false;
    p.setPressed("lights");
    p.draw(c, st);
    save(c, "panel-lights-off-flat-hidden");
  }

  struct CardCase {
    const char* name;
    const char* head;
    std::vector<std::string> lines;
  } cards[] = {
      {"card-searching", "Plug in your capture card",
       {"Use the Frame's USB-C port. A USB-C hub with power going in keeps the battery charged.",
        "No card? Open the SteamVR dashboard, pick FrameGrab, and press the source button for a test picture."}},
      {"card-no-signal", "No picture from ShadowCast 3",
       {"Is the console on, with its HDMI cable in the card's HDMI IN port?",
        "A Switch 2 only sends a picture when it's in its dock."}},
      {"card-blocked", "The capture card needs one setup step",
       {"USB Video 534d:2109 has no permission yet (the one-time USB setup fixes that)",
        "In Desktop Mode, open Konsole and type:  sh ~/.local/share/FrameGrab/app/allow-usb.sh"}},
  };
  for (auto& k : cards) {
    ui::Canvas c(1920, 1080);
    ui::drawCard(c, k.head, k.lines);
    save(c, k.name);
  }
  {
    ui::Canvas c(256, 256);
    ui::drawIcon(c);
    save(c, "icon");
    ui::Canvas bar(512, 128);
    ui::drawGrabBar(bar);
    save(bar, "grab-bar");
  }

  // One frame of the test picture, through the real source and the real converter.
  cap::DeviceInfo d = cap::testDevice();
  std::string err;
  auto src = cap::openSource(d, &err);
  cap::Mailbox box;
  cap::Mode m = cap::pickMode(d.modes);
  src->start(m, &box, &err);
  cap::Mailbox::Frame* f = nullptr;
  for (int i = 0; i < 50 && !(box.waitFor(std::chrono::milliseconds(100)) && box.take(f)); ++i) {
  }
  if (!f) {
    printf("FAIL the test picture sent nothing\n");
    return 1;
  }
  ui::Canvas c(int(m.w), int(m.h));
  cairo_surface_t* surf = cairo_get_target(c.cr());
  cairo_surface_flush(surf);
  uint8_t* px = cairo_image_surface_get_data(surf);
  int stride = cairo_image_surface_get_stride(surf);
  std::vector<uint8_t> rgba(size_t(m.w) * m.h * 4);
  cap::Converter conv;
  bool ok = conv.toRGBA(f->mode.fmt, f->data.data(), f->len, m.w, m.h, rgba.data(), m.w * 4, f->matrix, f->range, &err);
  box.release();
  src->stop();
  for (uint32_t y = 0; y < m.h; ++y)
    for (uint32_t x = 0; x < m.w; ++x) {
      const uint8_t* p = &rgba[(size_t(y) * m.w + x) * 4];
      uint8_t* q = px + size_t(y) * stride + x * 4;
      q[0] = p[2], q[1] = p[1], q[2] = p[0], q[3] = 255;
    }
  cairo_surface_mark_dirty(surf);
  printf("%s the test picture converts\n", ok ? "ok  " : "FAIL");
  if (!ok) ++fails;
  // 75% grey bar on the left, red second from the right, near the top of the bars: wrong if flipped either way.
  const uint8_t* grey = &rgba[(size_t(320) * m.w + 343) * 4];
  const uint8_t* red = &rgba[(size_t(320) * m.w + 240 + 5 * 206 + 103) * 4];
  bool bars = std::abs(grey[0] - 191) < 6 && std::abs(grey[1] - 191) < 6 && std::abs(red[0] - 191) < 6 && red[1] < 8;
  printf("%s colour bars are the right way up and round (grey %d %d %d, red %d %d %d)\n", bars ? "ok  " : "FAIL", grey[0],
         grey[1], grey[2], red[0], red[1], red[2]);
  if (!bars) ++fails;
  save(c, "test-picture");
  return fails ? 1 : 0;
}
