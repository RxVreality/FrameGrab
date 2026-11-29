// FrameGrab: a capture card's picture on a big screen in the Steam Frame, like Meta's HDMI Link on a Quest.
//
//   framegrab              one window showing the card. Started from the Steam library, the Frame puts it on its own
//                          virtual screen, with theater mode, distance and curvature. Settings: point a Frame
//                          controller at the window and press the gear, top right.
//   framegrab --windowed   the same in a 1280x720 window instead of full screen (for a desktop)
//   framegrab --probe      no window: find the card, stream a few seconds, report the numbers, save a picture
#include <SDL.h>
#include <SDL_vulkan.h>
#include <cairo.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "app.h"
#include "audio.h"
#include "capture.h"
#include "panel.h"
#include "render.h"
#include "screen.h"
#include "sharpen.h"
#include "smooth.h"

using cap::Clock;
using namespace std::chrono_literals;

namespace {

double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

// ---------------------------------------------------------------- which card, and is it sending

enum class State { Searching, Blocked, Starting, Live, NoSignal };

class Capture {
 public:
  explicit Capture(screen::Settings& s) : settings_(s) {}
  ~Capture() { close(); }

  State state() const { return state_; }
  const std::string& problem() const { return problem_; }
  const cap::DeviceInfo* current() const { return current_ >= 0 ? &devices_[current_] : nullptr; }
  const cap::Mode& mode() const { return mode_; }
  cap::Mailbox& box() { return box_; }

  // Called often. Finds a card when there isn't one, notices when one stops or goes away.
  void tick() {
    if (src_ && !src_->alive()) {
      app::logf("capture: %s stopped", current() ? current()->name.c_str() : "?");
      close();
      problem_ = "The capture card was unplugged.";
    }
    if (!src_) {
      if (Clock::now() < nextScan_) return;
      nextScan_ = Clock::now() + 2s;
      scanAndOpen();
      return;
    }
    // A card that's plugged in but gets no HDMI picture sends nothing (or its own blue screen, which is fine).
    if (lastFrame_ > started_ && msSince(lastFrame_) < 1500) state_ = State::Live;
    else state_ = msSince(started_) < 2500 ? State::Starting : State::NoSignal;
  }

  void gotFrame() { lastFrame_ = Clock::now(); }

  // The build machine's window test has no card, so it starts FrameGrab with --test-picture to get a picture to press
  // buttons over. Nobody else sees the test picture: it's never offered, never opened by itself, never saved.
  void allowTestPicture() { allowTest_ = true; }

  // The source button: the next capture card in the list, then round again. With only the one card already showing,
  // it does nothing rather than restart it.
  void next() {
    std::string was = current() ? current()->id : "";  // before the list is read again
    std::vector<std::string> problems;
    devices_ = cap::listDevices(allowTest_, &problems);
    if (devices_.empty()) {
      nextScan_ = {};  // look again at once
      return;
    }
    int idx = 0;
    for (int i = 0; i < int(devices_.size()); ++i)
      if (devices_[i].id == was) idx = i + 1;
    idx %= int(devices_.size());
    const cap::DeviceInfo& d = devices_[idx];
    if (d.id == was && src_) return;
    if (d.backend != cap::Backend::Test) settings_.device = d.name;
    close();
    openIndex(idx);
  }

  std::string sourceLabel() const {
    if (const cap::DeviceInfo* d = current()) return d->name;
    return "Looking for a capture card";
  }

  // The Picture button: the next of the card's good modes (smooth, sharp, sharp at 30), remembered for the card.
  void nextPicture() {
    if (current_ < 0 || choices_.size() < 2) return;
    size_t at = 0;
    for (size_t k = 0; k < choices_.size(); ++k)
      if (choices_[k] == mode_) at = k;
    const cap::Mode& m = choices_[(at + 1) % choices_.size()];
    if (devices_[current_].backend == cap::Backend::Test) testMode_ = m.key();
    else settings_.mode = m.key();
    int i = current_;
    if (src_) src_->stop();
    src_.reset();
    current_ = -1;
    openIndex(i);
  }

  std::string pictureLabel() const {
    if (current_ < 0) return "Best for the card";
    return mode_.label() + (choices_.size() > 1 && mode_ == choices_[0] ? "  (smoothest)" : "");
  }

  void close() {
    if (src_) src_->stop();
    src_.reset();
    current_ = -1;
    state_ = State::Searching;
  }

 private:
  void scanAndOpen() {
    std::vector<std::string> problems;
    devices_ = cap::listDevices(false, &problems);
    int pick = -1;
    for (int i = 0; i < int(devices_.size()); ++i) {
      const cap::DeviceInfo& d = devices_[i];
      if (!d.problem.empty()) continue;
      if (pick < 0 || (!settings_.device.empty() && d.name == settings_.device)) pick = i;
    }
    if (pick >= 0) {
      openIndex(pick);
      return;
    }
    // Nothing usable: say why. A card we can see but can't open is the thing to fix first.
    state_ = State::Searching;
    for (const cap::DeviceInfo& d : devices_)
      if (!d.problem.empty()) {
        state_ = State::Blocked;
        problem_ = d.name + " " + d.problem;
        blockedName_ = d.name;
        return;
      }
    if (problem_.empty() || problem_.find("unplugged") == std::string::npos) problem_.clear();
  }

  void openIndex(int i) {
    const cap::DeviceInfo& d = devices_[i];
    std::string err;
    choices_ = cap::pictureChoices(d.modes);
    mode_ = choices_.empty() ? cap::pickMode(d.modes) : choices_[0];
    const std::string& want = d.backend == cap::Backend::Test ? testMode_ : settings_.mode;
    for (const cap::Mode& m : choices_)
      if (m.key() == want) mode_ = m;
    app::logf("capture: opening %s (%s), %s", d.name.c_str(), cap::backendName(d.backend), mode_.text().c_str());
    auto s = cap::openSource(d, &err);
    if (s && s->start(mode_, &box_, &err)) {
      src_ = std::move(s);
      current_ = i;
      started_ = Clock::now();
      lastFrame_ = {};
      state_ = State::Starting;  // until the first frame comes
      problem_.clear();
      return;
    }
    if (s) s->stop();
    state_ = State::Blocked;
    problem_ = d.name + " " + err;
    blockedName_ = d.name;
    app::logf("capture: %s", problem_.c_str());
  }

  screen::Settings& settings_;
  std::vector<cap::DeviceInfo> devices_;
  int current_ = -1;
  std::unique_ptr<cap::Source> src_;
  cap::Mailbox box_;
  cap::Mode mode_;
  std::vector<cap::Mode> choices_;
  std::string testMode_;  // the test picture's Picture choice, not saved: it's only for the window test
  bool allowTest_ = false;
  State state_ = State::Searching;
  std::string problem_, blockedName_;
  Clock::time_point nextScan_{}, started_{}, lastFrame_{};
};

// ---------------------------------------------------------------- numbers for the panel

struct Rolling {
  int frames = 0;
  double delaySum = 0, convertSum = 0, bytesSum = 0, fps = 0, delay = 0, convert = 0, kb = 0;
  Clock::time_point since = Clock::now();
  void add(double delayMs, double convertMs, size_t bytes) {
    ++frames;
    delaySum += delayMs;
    convertSum += convertMs;
    bytesSum += double(bytes);
  }
  // Once a second: true when the numbers changed.
  bool roll() {
    double s = std::chrono::duration<double>(Clock::now() - since).count();
    if (s < 1.0) return false;
    fps = frames / s;
    delay = frames ? delaySum / frames : 0;
    convert = frames ? convertSum / frames : 0;
    kb = frames ? bytesSum / frames / 1024 : 0;
    frames = 0;
    delaySum = convertSum = bytesSum = 0;
    since = Clock::now();
    return true;
  }
};

// ---------------------------------------------------------------- --probe

int probe(int argc, char** argv) {
  double seconds = 5;
  std::string png, want;
  for (int i = 2; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--seconds" && i + 1 < argc) seconds = atof(argv[++i]);
    else if (a == "--png" && i + 1 < argc) png = argv[++i];
    else if (a == "--device" && i + 1 < argc) want = argv[++i];
  }
  std::vector<std::string> problems;
  auto devs = cap::listDevices(want == "test", &problems);
  printf("FrameGrab %s probe\n", app::kVersion);
  for (auto& d : devs) {
    printf("- %s [%s %s] %04x:%04x%s%s\n", d.name.c_str(), cap::backendName(d.backend), d.id.c_str(), d.vid, d.pid,
           d.problem.empty() ? "" : " PROBLEM: ", d.problem.c_str());
    for (auto& m : d.modes) printf("    %s\n", m.text().c_str());
  }
  for (auto& p : problems) printf("problem: %s\n", p.c_str());
  const cap::DeviceInfo* pick = nullptr;
  for (auto& d : devs) {
    if (!d.problem.empty() || pick) continue;
    bool isTest = d.backend == cap::Backend::Test;
    if (want.empty() ? !isTest : (want == "test" ? isTest : d.name.find(want) != std::string::npos)) pick = &d;
  }
  if (!pick) {
    bool blocked = false;
    for (auto& d : devs) blocked |= !d.problem.empty();
    printf("result: %s\n", blocked ? "BLOCKED" : "NO_DEVICE");
    return blocked ? 4 : 3;
  }
  cap::Mode m = cap::pickMode(pick->modes);
  printf("using: %s, %s\n", pick->name.c_str(), m.text().c_str());
  std::string err;
  auto src = cap::openSource(*pick, &err);
  cap::Mailbox box;
  if (!src || !src->start(m, &box, &err)) {
    printf("result: START_FAILED %s\n", err.c_str());
    return 5;
  }
  cap::Converter conv;
  conv.setThreads(3);
  std::vector<uint8_t> rgba(size_t(m.w) * m.h * 4);
  int frames = 0, bad = 0;
  double convSum = 0, convMax = 0, gapMax = 0;
  Clock::time_point t0 = Clock::now(), lastArrived{};
  while (std::chrono::duration<double>(Clock::now() - t0).count() < seconds && src->alive()) {
    if (!box.waitFor(200ms)) continue;
    cap::Mailbox::Frame* f = nullptr;
    if (!box.take(f)) continue;
    auto c0 = Clock::now();
    bool ok = conv.toRGBA(f->mode.fmt, f->data.data(), f->len, f->mode.w, f->mode.h, rgba.data(), size_t(m.w) * 4,
                          f->matrix, f->range, &err);
    double ms = msSince(c0);
    if (lastArrived.time_since_epoch().count())
      gapMax = std::max(gapMax, std::chrono::duration<double, std::milli>(f->arrived - lastArrived).count());
    lastArrived = f->arrived;
    box.release();
    if (!ok) {
      if (++bad < 4) printf("bad frame: %s\n", err.c_str());
      continue;
    }
    ++frames;
    convSum += ms;
    convMax = std::max(convMax, ms);
  }
  double secs = std::chrono::duration<double>(Clock::now() - t0).count();
  src->stop();
  printf("frames: %d shown, %d bad, %llu dropped by the screen side, in %.1f s = %.1f fps\n", frames, bad,
         (unsigned long long)box.dropped(), secs, frames / secs);
  printf("convert: %.2f ms average, %.2f ms worst; longest gap between frames %.1f ms\n", frames ? convSum / frames : 0,
         convMax, gapMax);
  if (!png.empty() && frames) {
    cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, int(m.w), int(m.h));
    uint8_t* d = cairo_image_surface_get_data(s);
    int stride = cairo_image_surface_get_stride(s);
    for (uint32_t y = 0; y < m.h; ++y)
      for (uint32_t x = 0; x < m.w; ++x) {
        const uint8_t* p = &rgba[(size_t(y) * m.w + x) * 4];
        uint8_t* q = d + size_t(y) * stride + x * 4;
        q[0] = p[2], q[1] = p[1], q[2] = p[0], q[3] = 255;
      }
    cairo_surface_mark_dirty(s);
    cairo_surface_write_to_png(s, png.c_str());
    cairo_surface_destroy(s);
    printf("picture: %s\n", png.c_str());
  }
  printf("result: %s\n", frames ? "OK" : "NO_FRAMES");
  return frames ? 0 : 6;
}


// ---------------------------------------------------------------- the window

// The window's own icon (X11's _NET_WM_ICON, set by SDL). On the Frame, gamescope shows it as FrameGrab's picture in
// the SteamVR dashboard's bar; a window without one gets a question mark there. framegrab.png sits beside the program.
void setWindowIcon(SDL_Window* win) {
  std::string path = app::exeDir() + "/framegrab.png";
  cairo_surface_t* png = cairo_image_surface_create_from_png(path.c_str());
  if (cairo_surface_status(png) != CAIRO_STATUS_SUCCESS || cairo_image_surface_get_format(png) != CAIRO_FORMAT_ARGB32) {
    app::logf("window icon: can't read %s", path.c_str());
    cairo_surface_destroy(png);
    return;
  }
  int w = cairo_image_surface_get_width(png), h = cairo_image_surface_get_height(png);
  int stride = cairo_image_surface_get_stride(png);
  const unsigned char* data = cairo_image_surface_get_data(png);
  // cairo keeps colour multiplied by alpha; a window icon wants it plain.
  std::vector<uint32_t> px((size_t)w * h);
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      uint32_t p;
      memcpy(&p, data + (size_t)y * stride + (size_t)x * 4, 4);
      uint32_t a = p >> 24, c[3] = {(p >> 16) & 255, (p >> 8) & 255, p & 255};
      if (a > 0 && a < 255)
        for (uint32_t& v : c) v = std::min<uint32_t>(255, (v * 255 + a / 2) / a);
      px[(size_t)y * w + x] = a << 24 | c[0] << 16 | c[1] << 8 | c[2];
    }
  cairo_surface_destroy(png);
  SDL_Surface* s = SDL_CreateRGBSurfaceWithFormatFrom(px.data(), w, h, 32, w * 4, SDL_PIXELFORMAT_ARGB8888);
  if (!s) {
    app::logf("window icon: %s", SDL_GetError());
    return;
  }
  SDL_SetWindowIcon(win, s);
  SDL_FreeSurface(s);
  app::logf("window icon: %dx%d", w, h);
}

class WindowApp {
 public:
  int run(bool windowed, bool testPicture) {
    if (testPicture) capture_.allowTestPicture();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
      app::logf("SDL: %s", SDL_GetError());
      return 1;
    }
    // Made hidden and shown once it has its icon, so gamescope sees the icon from the window's first moment.
    Uint32 flags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN |
                   (windowed ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
    win_ = SDL_CreateWindow("FrameGrab", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, windowed ? 1280 : 1920,
                            windowed ? 720 : 1080, flags);
    if (!win_) {
      app::logf("SDL window: %s", SDL_GetError());
      SDL_Quit();
      return 1;
    }
    setWindowIcon(win_);
    SDL_ShowWindow(win_);
    std::string info;
    if (!gpu_.init(win_, &info)) {
      app::logf("GPU: %s", info.c_str());
      SDL_DestroyWindow(win_);
      SDL_Quit();
      return 1;
    }
    app::logf("GPU: %s, window %ux%u, %s, SDL video driver %s", info.c_str(), gpu_.width(), gpu_.height(),
              gpu_.presentModeName(), SDL_GetCurrentVideoDriver());

    settingsPath_ = app::dataDir() + "/settings.txt";
    settings_.load(settingsPath_);
    applySharpen();
    conv_.setThreads(3);
    lastMouse_ = Clock::now();  // the gear shows for a few seconds at the start, so it can be found
    showCard();

    auto lastTick = Clock::now() - 1s, lastLog = Clock::now();
    while (running_) {
      // Sleep until a frame comes in, but not long: the pointer and the window need answering too. With smooth motion
      // on, present() keeps the beat instead: it comes back once a refresh.
      syncSmooth();
      if (smoothOn_) smoothFrames();
      else capture_.box().waitFor(dirty_ ? 0ms : 4ms);
      events();
      if (!smoothOn_) showFrame();
      if (msSince(lastTick) > 250) {
        lastTick = Clock::now();
        capture_.tick();
        syncAudio();
        if (capture_.state() != State::Live) showCard();
      }
      bool numbers = smoothOn_ ? rollSmooth() : stats_.roll();
      bool gear = msSince(lastMouse_) < 3000;
      if (gear != gearShown_) {
        gearShown_ = gear;
        layerDirty_ = true;
      }
      if (open_ && numbers) layerDirty_ = true;
      if (layerDirty_) drawLayer();
      if (smoothOn_) {
        smoothPresent();
      } else if (dirty_) {
        dirty_ = false;
        ++presents_;
        if (!gpu_.present() && ++badPresents_ % 60 == 1) app::logf("present failed");
      }
      if (numbers && capture_.state() == State::Live && msSince(lastLog) > 10000) {
        lastLog = Clock::now();
        if (smoothOn_) {
          const smooth::Stats& m = smoothStats_;
          app::logf("live, smooth motion %s: %s, %.1f fps in (%.1f different), %.1f pictures out at %.0f Hz, %.0f ms "
                    "behind the card, GPU %.2f ms a frame + %.2f ms a picture (%.0f%%), %.1f ms to unpack, %llu held, "
                    "%llu scene changes, %llu dropped; %s; sharpen %s (%.1f ms)",
                    settings_.smooth == 2 ? "low delay" : "on", capture_.mode().text().c_str(), m.inFps, m.newFps,
                    m.outFps, m.hz, m.behindMs, m.searchMs, m.drawMs, m.gpuShare() * 100, m.unpackMs,
                    (unsigned long long)m.held, (unsigned long long)m.cuts, (unsigned long long)m.dropped,
                    audio_.status().c_str(), fx::sharpenName(settings_.sharpen), sharpenMs());
        } else {
          app::logf("live: %s, %.1f fps, %.0f ms inside FrameGrab, %.1f ms to unpack, %.0f KB a frame, %llu dropped; %s; "
                    "sharpen %s (%.1f ms)",
                    capture_.mode().text().c_str(), stats_.fps, stats_.delay, stats_.convert, stats_.kb,
                    (unsigned long long)capture_.box().dropped(), audio_.status().c_str(),
                    fx::sharpenName(settings_.sharpen), sharpenMs());
        }
      }
    }
    app::logf("closing after %llu presents", (unsigned long long)presents_);
    decoder_.stop();
    capture_.close();
    audio_.stop();
    settings_.save(settingsPath_);
    smoother_.release();  // its images are on the renderer's device
    gpu_.shutdown();
    SDL_DestroyWindow(win_);
    SDL_Quit();
    return 0;
  }

 private:
  // Window coordinates to the pixels the layer is drawn in (they differ on high-DPI screens).
  void toPixels(double& x, double& y) const {
    int ww = 1, wh = 1, dw = 1, dh = 1;
    SDL_GetWindowSize(win_, &ww, &wh);
    SDL_Vulkan_GetDrawableSize(win_, &dw, &dh);
    x *= double(dw) / std::max(ww, 1);
    y *= double(dh) / std::max(wh, 1);
  }

  void events() {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
      switch (e.type) {
        case SDL_QUIT: running_ = false; break;
        case SDL_WINDOWEVENT:
          if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED || e.window.event == SDL_WINDOWEVENT_EXPOSED ||
              e.window.event == SDL_WINDOWEVENT_RESTORED)
            dirty_ = layerDirty_ = true;
          if (e.window.event == SDL_WINDOWEVENT_LEAVE) {
            layer_.setHover("");
            layerDirty_ = true;
          }
          break;
        case SDL_MOUSEMOTION: {
          lastMouse_ = Clock::now();
          double x = e.motion.x, y = e.motion.y;
          toPixels(x, y);
          std::string id = layer_.hit(x, y);
          if (id != layer_.hover()) {
            layer_.setHover(id);
            layerDirty_ = true;
          }
          break;
        }
        case SDL_MOUSEBUTTONDOWN:
          if (e.button.button == SDL_BUTTON_LEFT) {
            lastMouse_ = Clock::now();
            double x = e.button.x, y = e.button.y;
            toPixels(x, y);
            pressed_ = layer_.hit(x, y);
            layer_.setPressed(pressed_);
            layerDirty_ = true;
          }
          break;
        case SDL_MOUSEBUTTONUP:
          if (e.button.button == SDL_BUTTON_LEFT) {
            double x = e.button.x, y = e.button.y;
            toPixels(x, y);
            std::string id = layer_.hit(x, y);
            layer_.setPressed("");
            if (!id.empty() && id == pressed_) click(id);
            pressed_.clear();
            layerDirty_ = true;
          }
          break;
        case SDL_MOUSEWHEEL:
          lastMouse_ = Clock::now();
          if (open_) {
            int dh = 0;
            SDL_Vulkan_GetDrawableSize(win_, nullptr, &dh);
            layer_.scroll(-e.wheel.y * 60.0 * dh / 1080.0);
            layerDirty_ = true;
          }
          break;
        case SDL_KEYDOWN:
          if (e.key.keysym.sym == SDLK_ESCAPE && open_) {
            open_ = false;
            layerDirty_ = true;
          }
          break;
        default: break;
      }
    }
  }

  void click(const std::string& id) {
    app::logf("button: %s", id.c_str());
    if (id == "gear") open_ = !open_;
    else if (id == "outside") open_ = false;  // a press on the picture beside the panel closes it
    else if (id == "picture") {
      capture_.nextPicture();
      shownCard_.clear();
    } else if (id == "source") {
      capture_.next();
      shownCard_.clear();
    } else if (id == "sharpen") {
      settings_.sharpen = (settings_.sharpen + 1) % fx::kSharpenLevels;
      app::logf("sharpen: %s", fx::sharpenName(settings_.sharpen));
      applySharpen();
      dirty_ = true;  // show the change even when no new picture is coming
    } else if (id == "sound") {
      settings_.sound = !settings_.sound;
      audioFor_ = "?";  // makes syncAudio look again
      syncAudio();
    } else if (id == "smooth") {
      settings_.smooth = (settings_.smooth + 1) % 3;
      smoothFailed_.clear();
      app::logf("smooth motion: %s", settings_.smooth == 0 ? "off" : (settings_.smooth == 1 ? "on" : "low delay"));
    } else if (id == "quit") {
      running_ = false;
    }
    settings_.save(settingsPath_);
    layerDirty_ = true;
  }

  // ---------------------------------------------------------------- smooth motion

  // On while a card is live and it's switched on; off for messages, a new card, or "off". While on, frames are unpacked
  // on the decoder's thread, the window presents once a refresh, and each present draws smooth motion's picture.
  void syncSmooth() {
    bool want = settings_.smooth != 0 && capture_.state() == State::Live && smoothFailed_.empty();
    if (want == smoothOn_) return;
    smoothOn_ = want;
    if (want) {
      smoother_.restart();
      clock_.reset();
      smoothStats_ = smooth::Stats{};
      smoothSince_ = Clock::now();
      decoder_.start(&capture_.box());
      gpu_.setSteady(true);
      app::logf("smooth motion: started (%s)", settings_.smooth == 1 ? "on" : "low delay");
    } else {
      decoder_.stop();
      gpu_.showImage(VK_NULL_HANDLE);
      gpu_.setSteady(false);
      app::logf("smooth motion: stopped");
      dirty_ = true;
    }
    layerDirty_ = true;
  }

  // Unpacked frames to the GPU (smooth motion finds their motion there), oldest first.
  void smoothFrames() {
    uint32_t w = 0, h = 0;
    if (decoder_.takeArrivals(&w, &h) > 0) {
      capture_.gotFrame();
      if (!shownCard_.empty()) {
        shownCard_.clear();
        layerDirty_ = true;
      }
    }
    while (decoder_.take(&frame_)) {
      std::string err;
      bool ok = smoother_.feed(gpu_.device(), frame_.rgba.data(), frame_.w, frame_.h, frame_.arrived, frame_.fps, &err);
      unpackSum_ += frame_.unpackMs;
      ++unpackN_;
      decoder_.giveBack(std::move(frame_));
      frame_ = smooth::Decoder::Frame{};
      if (!ok) {
        smoothFailed_ = err.empty() ? "the GPU said no" : err;
        app::logf("smooth motion: can't run: %s", smoothFailed_.c_str());
        syncSmooth();  // back to showing frames as they come
        return;
      }
    }
  }

  // One picture a refresh. present() waits for the refresh in steady mode; where it doesn't, keep the beat here.
  void smoothPresent() {
    double now = secsNow();
    if (!clock_.paced() && lastPresent_ > 0) {
      SDL_DisplayMode dm{};
      int hz = SDL_GetWindowDisplayMode(win_, &dm) == 0 && dm.refresh_rate > 0 ? dm.refresh_rate : 60;
      double wake = lastPresent_ + 1.0 / hz;
      if (wake > now) std::this_thread::sleep_for(std::chrono::duration<double>(wake - now));
    }
    std::string err;
    VkImage img = smoother_.picture(clock_.next(), clock_.period(), smooth::Mode(settings_.smooth),
                                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, &err);
    if (img) gpu_.showImage(smoother_.motion().viewOf(img));
    else if (!err.empty() && ++badFrames_ % 60 == 1) app::logf("smooth motion: picture not drawn: %s", err.c_str());
    dirty_ = false;
    ++presents_;
    if (!gpu_.present() && ++badPresents_ % 60 == 1) app::logf("present failed");
    lastPresent_ = secsNow();
    clock_.add(lastPresent_);
  }

  bool rollSmooth() {
    double s = std::chrono::duration<double>(Clock::now() - smoothSince_).count();
    if (s < 1.0) return false;
    smoother_.collect(&smoothStats_, s);
    smoothStats_.hz = 1.0 / clock_.period();
    smoothStats_.unpackMs = unpackN_ ? unpackSum_ / unpackN_ : 0;
    smoothStats_.dropped = decoder_.dropped();
    unpackSum_ = 0;
    unpackN_ = 0;
    smoothSince_ = Clock::now();
    return true;
  }

  static double secsNow() { return std::chrono::duration<double>(Clock::now().time_since_epoch()).count(); }

  // Sharpening runs in two places: the renderer sharpens each picture when frames are shown as they come, and smooth
  // motion sharpens each card frame before it draws pictures between them.
  void applySharpen() {
    fx::Sharpen s = fx::sharpenFor(settings_.sharpen);
    gpu_.setSharpen(s);
    smoother_.motion().setSharpen(s);
  }
  double sharpenMs() { return smoothOn_ ? smoother_.motion().lastSharpenMs() : gpu_.lastSharpenMs(); }

  std::string smoothLabel() const {
    if (!smoothFailed_.empty()) return "Not available on this GPU";
    if (settings_.smooth == 0) return "Off";
    if (settings_.smooth == 1) return "On";
    return "On, low delay";
  }

  // The card's sound follows the card: on for a real card (unless turned off), off otherwise.
  void syncAudio() {
    const cap::DeviceInfo* d = capture_.current();
    std::string want = d && d->backend != cap::Backend::Test && settings_.sound ? d->id : "";
    if (want == audioFor_) return;
    audioFor_ = want;
    if (want.empty()) audio_.stop();
    else audio_.start(d->vid, d->pid, d->name);
    layerDirty_ = true;
  }

  void showFrame() {
    cap::Mailbox::Frame* f = nullptr;
    if (!capture_.box().take(f)) return;
    capture_.gotFrame();
    size_t stride = 0;
    auto c0 = Clock::now();
    uint8_t* dst = gpu_.beginVideo(f->mode.w, f->mode.h, &stride);
    std::string err;
    bool ok = dst && conv_.toRGBA(f->mode.fmt, f->data.data(), f->len, f->mode.w, f->mode.h, dst, stride, f->matrix,
                                  f->range, &err);
    double convertMs = msSince(c0);
    auto arrived = f->arrived;
    size_t bytes = f->len;
    capture_.box().release();
    if (!ok) {
      if (++badFrames_ % 60 == 1) app::logf("frame not shown: %s", dst ? err.c_str() : "no GPU memory");
      return;
    }
    gpu_.finishVideo();
    dirty_ = true;
    stats_.add(msSince(arrived), convertMs, bytes);
    if (!shownCard_.empty()) {
      shownCard_.clear();
      layerDirty_ = true;
    }
  }

  // The screen's message when no picture is coming in. Only redrawn when the message changes.
  void showCard() {
    std::string head;
    std::vector<std::string> lines;
    const cap::DeviceInfo* d = capture_.current();
    switch (capture_.state()) {
      case State::Live: return;
      case State::Starting:
        head = "Starting " + (d ? d->name : std::string("the capture card"));
        lines = {capture_.mode().text()};
        break;
      case State::NoSignal:
        head = "No picture from " + (d ? d->name : std::string("the card"));
        lines = {"Is the console on, with its HDMI cable in the card's HDMI IN port?",
                 "A Switch 2 only sends a picture when it's in its dock."};
        break;
      case State::Blocked:
        head = "The capture card can't be opened";
        lines = {capture_.problem(), "Unplug it and plug it back in. If that doesn't help, restart FrameGrab."};
        break;
      case State::Searching:
        head = capture_.problem().empty() ? "Plug in your capture card" : capture_.problem();
        lines = {"Use the Frame's USB-C port. A USB-C hub with power going in keeps the battery charged.",
                 "The picture comes up by itself a moment after the card is plugged in."};
        break;
    }
    std::string key = head;
    for (auto& l : lines) key += "\n" + l;
    if (key == shownCard_) return;
    shownCard_ = key;
    ui::Canvas c(1920, 1080);
    ui::drawCard(c, head, lines);
    size_t stride = 0;
    if (uint8_t* dst = gpu_.beginVideo(1920, 1080, &stride)) {
      memcpy(dst, c.rgba().data(), size_t(1920) * 1080 * 4);
      gpu_.finishVideo();
      dirty_ = true;
    }
    layerDirty_ = true;
  }

  ui::LayerState layerState() {
    ui::LayerState st;
    st.gear = gearShown_;
    st.open = open_;
    st.sourceLabel = capture_.sourceLabel();
    st.pictureLabel = capture_.pictureLabel();
    const cap::DeviceInfo* d = capture_.current();
    bool realCard = d && d->backend != cap::Backend::Test;
    st.soundOn = settings_.sound;
    st.sharpenOn = gpu_.canSharpen() && settings_.sharpen > 0;
    st.sharpenLabel = gpu_.canSharpen() ? fx::sharpenName(settings_.sharpen) : "Not on this GPU";
    st.smoothLabel = smoothLabel();
    st.smoothOn = settings_.smooth != 0 && smoothFailed_.empty();
    std::string snd = audio_.status();
    if (snd.rfind("Sound: ", 0) == 0) snd = snd.substr(7);
    st.soundLabel = !settings_.sound ? "Off" : (realCard ? snd : "On (the card's sound plays when there is one)");
    char b[256];
    switch (capture_.state()) {
      case State::Live:
        st.live = true;
        st.headline = "Live: " + (d ? d->name : std::string("?"));
        snprintf(b, sizeof b, "%s%s%s", capture_.mode().text().c_str(), app::kDot,
                 d ? cap::backendName(d->backend) : "");
        st.detail = b;
        if (smoothOn_) {
          const smooth::Stats& m = smoothStats_;
          snprintf(b, sizeof b, "Smooth: %.0f fps in, %.0f out%s%.0f ms behind%s%.0f%% of the GPU", m.newFps, m.outFps,
                   app::kDot, m.behindMs, app::kDot, m.gpuShare() * 100);
        } else if (!smoothFailed_.empty()) {
          snprintf(b, sizeof b, "Smooth motion can't run: %s", smoothFailed_.c_str());
        } else {
          snprintf(b, sizeof b, "%.0f fps%s%.0f ms inside FrameGrab%s%.1f ms to unpack", stats_.fps, app::kDot,
                   stats_.delay, app::kDot, stats_.convert);
        }
        st.hint = b;
        if (settings_.sharpen > 0 && sharpenMs() >= 0) {
          snprintf(b, sizeof b, "%s%.1f ms to sharpen", app::kDot, sharpenMs());
          st.hint += b;
        }
        break;
      case State::Starting:
        st.headline = "Starting " + (d ? d->name : std::string("the capture card"));
        st.detail = capture_.mode().text();
        st.hint = d ? cap::backendName(d->backend) : "";
        break;
      case State::NoSignal:
        st.headline = "No picture from " + (d ? d->name : std::string("the card"));
        st.detail = "Check the console is on and its HDMI cable is in the card.";
        st.hint = capture_.mode().text();
        break;
      case State::Blocked:
        st.headline = "The card can't be opened";
        st.detail = capture_.problem();
        st.hint = "Unplug it and plug it back in.";
        break;
      case State::Searching:
        st.headline = capture_.problem().empty() ? "No capture card found" : capture_.problem();
        st.detail = "Plug it into the Frame's USB-C port.";
        st.hint = "The picture comes up by itself once it's plugged in.";
        break;
    }
    return st;
  }

  void drawLayer() {
    layerDirty_ = false;
    dirty_ = true;
    if (!open_ && !gearShown_) {
      gpu_.hideLayer();
      return;
    }
    int dw = 0, dh = 0;
    SDL_Vulkan_GetDrawableSize(win_, &dw, &dh);
    if (dw <= 0 || dh <= 0) return;
    if (!canvas_ || canvas_->w() != dw || canvas_->h() != dh) canvas_ = std::make_unique<ui::Canvas>(dw, dh);
    layer_.draw(*canvas_, layerState());
    gpu_.setLayer(canvas_->rgba().data(), uint32_t(dw), uint32_t(dh));
  }

  SDL_Window* win_ = nullptr;
  screen::Settings settings_;
  std::string settingsPath_;
  Capture capture_{settings_};
  gpu::Renderer gpu_;
  cap::Converter conv_;
  audio::Loop audio_;
  std::string audioFor_;
  Rolling stats_;
  ui::Layer layer_;
  std::unique_ptr<ui::Canvas> canvas_;
  Clock::time_point lastMouse_{};
  bool running_ = true, dirty_ = true, layerDirty_ = true, open_ = false, gearShown_ = false;
  std::string pressed_, shownCard_;
  uint64_t badFrames_ = 0, presents_ = 0, badPresents_ = 0;

  // Smooth motion.
  smooth::Smoother smoother_;
  smooth::Decoder decoder_;
  smooth::Decoder::Frame frame_;
  smooth::PresentClock clock_;
  smooth::Stats smoothStats_;
  std::string smoothFailed_;  // why the GPU can't do it, once it has said so
  bool smoothOn_ = false;
  double lastPresent_ = 0, unpackSum_ = 0;
  int unpackN_ = 0;
  Clock::time_point smoothSince_ = Clock::now();
};

// Only one FrameGrab at a time: two would fight over the capture card.
bool firstCopy() {
  static int fd = -1;
  std::string path = app::dataDir() + "/framegrab.lock";
  fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  return fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0;
}

}  // namespace

int main(int argc, char** argv) {
  std::string mode = argc > 1 ? argv[1] : "";
  if (mode == "--version") {
    printf("FrameGrab %s\n", app::kVersion);
    return 0;
  }
  if (mode == "--probe") return probe(argc, argv);
  if (!firstCopy()) {
    fprintf(stderr, "FrameGrab is already running.\n");
    return 0;
  }
  app::setLogFile(app::dataDir() + "/framegrab.log");
  app::logf("FrameGrab %s %s", app::kVersion, mode.c_str());
  bool windowed = false, testPicture = false;
  for (int i = 1; i < argc; ++i) {
    windowed |= std::string(argv[i]) == "--windowed";
    testPicture |= std::string(argv[i]) == "--test-picture";  // only for tests/test_frame_run.sh
  }
  WindowApp a;
  return a.run(windowed, testPicture);
}
