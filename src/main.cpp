// FrameGrab: a capture card's picture on a big screen in the Steam Frame, like Meta's HDMI Link on a Quest.
//
//   framegrab              the screen, as a SteamVR overlay, with its controls in the SteamVR dashboard
//   framegrab --open       the same, and open the controls (what the + menu runs)
//   framegrab --probe      no SteamVR: find the card, stream a few seconds, report the numbers, save a picture
//   framegrab --install / --uninstall   tell SteamVR about the program (install.sh runs these)
#include <openvr.h>

#include <cairo.h>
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
#include "input.h"
#include "panel.h"
#include "screen.h"
#include "smooth.h"
#include "vkupload.h"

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

  // The source button: the next card in the list, then the test picture, then round again.
  void next() {
    std::string was = current() ? current()->id : "";  // before the list is read again
    std::vector<std::string> problems;
    devices_ = cap::listDevices(true, &problems);
    int idx = 0;
    for (int i = 0; i < int(devices_.size()); ++i)
      if (devices_[i].id == was) idx = i + 1;
    idx %= int(devices_.size());
    const cap::DeviceInfo& d = devices_[idx];
    settings_.testPicture = d.backend == cap::Backend::Test;
    if (!settings_.testPicture) settings_.device = d.name;
    close();
    openIndex(idx);
  }

  std::string sourceLabel() const {
    if (const cap::DeviceInfo* d = current()) return d->name;
    return settings_.testPicture ? "Test picture" : "Looking for a capture card";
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
    devices_ = cap::listDevices(true, &problems);
    int pick = -1;
    for (int i = 0; i < int(devices_.size()); ++i) {
      const cap::DeviceInfo& d = devices_[i];
      bool test = d.backend == cap::Backend::Test;
      if (settings_.testPicture != test || !d.problem.empty()) continue;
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
  std::string testMode_;  // the test picture's Picture choice, not saved: it's only for trying things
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

// ---------------------------------------------------------------- --install / --uninstall

int installManifest(bool add) {
  vr::EVRInitError e = vr::VRInitError_None;
  vr::VR_Init(&e, vr::VRApplication_Utility);
  if (e != vr::VRInitError_None) {
    app::logf("install: SteamVR not reachable: %s", vr::VR_GetVRInitErrorAsEnglishDescription(e));
    return 2;
  }
  std::string manifest = app::exeDir() + "/framegrab.vrmanifest";
  vr::EVRApplicationError r = add ? vr::VRApplications()->AddApplicationManifest(manifest.c_str(), false)
                                  : vr::VRApplications()->RemoveApplicationManifest(manifest.c_str());
  app::logf("install: %s %s: %s", add ? "add" : "remove", manifest.c_str(),
            vr::VRApplications()->GetApplicationsErrorNameFromEnum(r));
  vr::VR_Shutdown();
  return r == vr::VRApplicationError_None ? 0 : 3;
}

// ---------------------------------------------------------------- the screen

class App {
 public:
  int run(bool openPanel) {
    vr::EVRInitError e = vr::VRInitError_None;
    vr::VR_Init(&e, vr::VRApplication_Overlay);
    if (e != vr::VRInitError_None) {
      app::logf("VR_Init: %s", vr::VR_GetVRInitErrorAsEnglishDescription(e));
      return 1;
    }
    auto O = vr::VROverlay();
    vr::VROverlayHandle_t other = vr::k_ulOverlayHandleInvalid;
    if (O->FindOverlay("framegrab.screen", &other) == vr::VROverlayError_None) {
      app::logf("already running: opening its panel");
      O->ShowDashboard("framegrab.dashboard");
      vr::VR_Shutdown();
      return 0;
    }
    std::string info;
    if (!gpu_.init(&info)) {
      app::logf("GPU: %s", info.c_str());
      vr::VR_Shutdown();
      return 1;
    }
    app::logf("GPU: %s", info.c_str());

    settingsPath_ = app::dataDir() + "/settings.txt";
    settings_.load(settingsPath_);

    O->CreateOverlay("framegrab.screen", "FrameGrab screen", &screen_);
    O->CreateOverlay("framegrab.room", "FrameGrab lights", &room_);
    O->CreateOverlay("framegrab.bar", "FrameGrab grab bar", &bar_);
    O->CreateOverlay("framegrab.laser", "FrameGrab pointer", &laser_);
    O->CreateDashboardOverlay("framegrab.dashboard", "FrameGrab", &dash_, &thumb_);
    O->SetOverlayWidthInMeters(dash_, 2.5f);
    O->SetOverlayInputMethod(dash_, vr::VROverlayInputMethod_Mouse);
    vr::HmdVector2_t sc{float(ui::Panel::kW), float(ui::Panel::kH)};
    O->SetOverlayMouseScale(dash_, &sc);
    O->SetOverlaySortOrder(room_, 0);
    O->SetOverlaySortOrder(screen_, 1);
    O->SetOverlaySortOrder(bar_, 2);
    O->SetOverlaySortOrder(laser_, 3);
    {
      ui::Canvas icon(128, 128);
      ui::drawIcon(icon);
      gpu_.upload(thumb_, icon.rgba().data(), 128, 128);
      std::vector<uint8_t> black(8 * 8 * 4, 0);
      for (size_t i = 3; i < black.size(); i += 4) black[i] = 255;
      gpu_.upload(room_, black.data(), 8, 8);
      ui::Canvas bar(512, 128);
      ui::drawGrabBar(bar);
      gpu_.upload(bar_, bar.rgba().data(), 512, 128);
      ui::Canvas laser(8, 128);
      ui::drawLaser(laser);
      gpu_.upload(laser_, laser.rgba().data(), 8, 128);
    }
    O->SetOverlayWidthInMeters(laser_, kLaserWidth);
    O->SetOverlayColor(laser_, 0.98f, 0.72f, 0.20f);
    applyShape();
    O->ShowOverlay(screen_);
    showCard();
    drawPanel();
    if (openPanel) O->ShowDashboard("framegrab.dashboard");
    conv_.setThreads(3);
    std::string err;
    if (hands_.init(app::exeDir() + "/input/actions.json", &err)) app::logf("controllers: ready");
    else app::logf("controllers: %s (the screen can still be moved with Recenter)", err.c_str());

    auto lastTick = Clock::now() - 1s, lastPanel = Clock::now(), lastLog = Clock::now();
    while (running_) {
      // Sleep until a frame comes in, but never long: SteamVR's events, the controllers and the panel need answering
      // too, and a screen being carried has to follow the hand smoothly. With smooth motion on, its own timing does
      // the waiting: a picture goes out just after every vsync.
      syncSmooth();
      if (smooth_.running()) smooth_.run(Clock::now() + (grab_ >= 0 ? 4ms : 8ms));
      else capture_.box().waitFor(grab_ >= 0 ? 4ms : (capture_.state() == State::Live ? 8ms : 12ms));
      if (!events()) break;
      if (smooth_.running()) smoothArrivals();
      else showFrame();
      interact();
      if (msSince(lastTick) > 250) {
        lastTick = Clock::now();
        capture_.tick();
        syncAudio();
        placeIfNeeded();
        if (capture_.state() != State::Live) showCard();
      }
      bool numbers = stats_.roll();
      if (smooth_.running() && smooth_.roll(&smoothStats_)) numbers = true;
      if (panelShowing() && (panelDirty_ || (numbers && msSince(lastPanel) > 900))) {
        drawPanel();
        lastPanel = Clock::now();
      }
      if (numbers && capture_.state() == State::Live && msSince(lastLog) > 10000) {
        lastLog = Clock::now();
        if (smooth_.running()) {
          const smooth::Stats& m = smoothStats_;
          app::logf("live, smooth motion %s: %s, %.1f fps in (%.1f different), %.1f out at %.0f Hz, %.0f ms behind the "
                    "card, GPU %.2f ms a frame + %.2f ms a picture, %.1f ms to unpack, %.0f KB a frame, %llu held, "
                    "%llu scene changes, %llu dropped by the GPU side; %s",
                    settings_.smooth == 2 ? "low delay" : "on", capture_.mode().text().c_str(), m.inFps, m.newFps,
                    m.outFps, m.hz, m.behindMs, m.searchMs, m.drawMs, m.unpackMs, m.kb, (unsigned long long)m.held,
                    (unsigned long long)m.cuts, (unsigned long long)m.dropped,
                    audio_.status().c_str());
        } else {
          app::logf("live: %s, %.1f fps, %.0f ms inside FrameGrab, %.1f ms to unpack, %.0f KB a frame, %llu dropped; %s",
                    capture_.mode().text().c_str(), stats_.fps, stats_.delay, stats_.convert, stats_.kb,
                    (unsigned long long)capture_.box().dropped(), audio_.status().c_str());
        }
      }
    }
    smooth_.stop();
    capture_.close();
    settings_.save(settingsPath_);
    vr::VR_Shutdown();  // before the textures go, as Valve asks
    smooth_.release();
    gpu_.shutdown();
    return 0;
  }

 private:
  bool panelShowing() const { return vr::VROverlay()->IsDashboardVisible() || vr::VROverlay()->IsOverlayVisible(dash_); }

  bool events() {
    vr::VREvent_t ev;
    while (vr::VRSystem()->PollNextEvent(&ev, sizeof ev)) {
      switch (ev.eventType) {
        case vr::VREvent_Quit:
          vr::VRSystem()->AcknowledgeQuit_Exiting();
          return false;
        case vr::VREvent_SeatedZeroPoseReset:
        case vr::VREvent_StandingZeroPoseReset:
        case vr::VREvent_ChaperoneUniverseHasChanged:
          placed_ = false;  // SteamVR moved the room: put the screen back in front
          break;
        case vr::VREvent_DashboardActivated: panelDirty_ = true; break;
        default: break;
      }
    }
    while (vr::VROverlay()->PollNextOverlayEvent(dash_, &ev, sizeof ev)) {
      double x = ev.data.mouse.x, y = ui::Panel::kH - ev.data.mouse.y;
      switch (ev.eventType) {
        case vr::VREvent_MouseMove:
          panel_.setHover(panel_.hit(x, y));
          panelDirty_ = true;
          break;
        case vr::VREvent_MouseButtonDown:
          pressed_ = panel_.hit(x, y);
          panel_.setPressed(pressed_);
          panelDirty_ = true;
          break;
        case vr::VREvent_MouseButtonUp: {
          std::string id = panel_.hit(x, y);
          panel_.setPressed("");
          if (!id.empty() && id == pressed_) click(id);
          pressed_.clear();
          panelDirty_ = true;
          break;
        }
        case vr::VREvent_FocusLeave:
          panel_.setHover("");
          panel_.setPressed("");
          panelDirty_ = true;
          break;
        case vr::VREvent_OverlayShown: panelDirty_ = true; break;
        default: break;
      }
    }
    return running_;
  }

  void click(const std::string& id) {
    app::logf("button: %s", id.c_str());
    screen::Settings& s = settings_;
    if (id == "recenter") placed_ = false;
    else if (id == "curve") s.curved = !s.curved;
    else if (id == "lights") s.lights = (s.lights + 1) % 3;
    else if (id == "picture") {
      capture_.nextPicture();
      shownCard_.clear();
    } else if (id == "source") {
      capture_.next();
      shownCard_.clear();
    } else if (id == "smooth") {
      s.smooth = (s.smooth + 1) % 3;
      smoothFailed_.clear();
      if (smooth_.running()) {
        if (s.smooth == 0) smooth_.stop();
        else smooth_.setMode(smooth::Mode(s.smooth));
      }
      app::logf("smooth motion: %s", s.smooth == 0 ? "off" : (s.smooth == 1 ? "on" : "low delay"));
    } else if (id == "screen") {
      screenShown_ = !screenShown_;
    } else if (id == "quit") {
      running_ = false;
    }
    s.clamp();
    settings_.save(settingsPath_);
    applyShape();
    placeIfNeeded();
  }

  // Everything about the screen's shape and place, sent to SteamVR. Cheap enough to call every frame while carrying it.
  void applyShape() {
    auto O = vr::VROverlay();
    O->SetOverlayWidthInMeters(screen_, settings_.width);
    O->SetOverlayCurvature(screen_, screen::curvature(settings_));
    O->SetOverlayTexelAspect(screen_, screen::texelAspect(texW_, texH_));
    O->SetOverlayWidthInMeters(room_, screen::roomWidth());
    O->SetOverlayCurvature(room_, 1.0f);
    O->SetOverlayAlpha(room_, settings_.lights == 2 ? 1.0f : 0.65f);
    O->SetOverlayWidthInMeters(bar_, screen::barWidth(settings_));
    if (screenShown_) O->ShowOverlay(screen_);
    else O->HideOverlay(screen_);
    if (screenShown_ && placed_) O->ShowOverlay(bar_);
    else O->HideOverlay(bar_);
    if (settings_.lights > 0 && screenShown_) O->ShowOverlay(room_);
    else O->HideOverlay(room_);
    if (placed_) {
      O->SetOverlayTransformAbsolute(screen_, vr::TrackingUniverseStanding, &screenXf_);
      vr::HmdMatrix34_t b = screen::barPose(screenXf_, settings_);
      O->SetOverlayTransformAbsolute(bar_, vr::TrackingUniverseStanding, &b);
      vr::HmdMatrix34_t r = screen::roomPose(anchor_);
      O->SetOverlayTransformAbsolute(room_, vr::TrackingUniverseStanding, &r);
    }
    showBar();
  }

  // The bar: faint while nothing points at it, amber when a controller does or is carrying the screen.
  void showBar() {
    bool lit = hover_ >= 0 || grab_ >= 0;
    if (lit == barLit_ && barStyled_) return;
    barLit_ = lit;
    barStyled_ = true;
    auto O = vr::VROverlay();
    if (lit) O->SetOverlayColor(bar_, 0.98f, 0.72f, 0.20f);
    else O->SetOverlayColor(bar_, 0.85f, 0.86f, 0.90f);
    O->SetOverlayAlpha(bar_, lit ? 1.0f : 0.45f);
  }

  vr::TrackedDevicePose_t head() const {
    vr::TrackedDevicePose_t pose{};
    vr::VRSystem()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0, &pose, 1);
    return pose;
  }

  // Pointing at the bar and carrying the screen, like a SteamVR or Quest window. Trigger or grip on the bar picks it
  // up; the screen then hangs above the end of the controller's ray, facing the eye. While held, the stick pushes it
  // away or pulls it in (up/down) and makes it bigger or smaller (right/left).
  void interact() {
    auto O = vr::VROverlay();
    double dt = std::min(0.05, std::chrono::duration<double>(Clock::now() - lastInteract_).count());
    lastInteract_ = Clock::now();
    // While the dashboard is open its own laser owns the controllers.
    bool can = placed_ && screenShown_ && !O->IsDashboardVisible();
    hands_.poll(can && (hover_ >= 0 || grab_ >= 0));
    if (!can) {
      if (grab_ >= 0) endGrab();
      setHover(-1);
      O->HideOverlay(laser_);
      return;
    }
    vr::TrackedDevicePose_t hp = head();
    screen::V3 eye = screen::position(hp.mDeviceToAbsoluteTracking);

    if (grab_ >= 0) {
      const input::Hand& h = hands_.hand[grab_];
      if (!h.grab || !h.valid) {
        endGrab();
      } else {
        screen::V3 o = screen::position(h.aim), d = screen::axis(h.aim, 2) * -1.0f;
        auto dead = [](float v) { return std::fabs(v) < 0.25f ? 0.0f : (v - std::copysign(0.25f, v)) / 0.75f; };
        grabDist_ = std::clamp(grabDist_ * float(std::exp(dead(h.stickY) * dt * 1.2)), 0.4f, 12.0f);
        settings_.width = std::clamp(settings_.width * float(std::exp(dead(h.stickX) * dt * 0.9)), 0.4f, 12.0f);
        screen::V3 tip = o + d * grabDist_;
        vr::HmdMatrix34_t r = screen::facing(tip, eye);
        screen::V3 barMid = tip + screen::axis(r, 0) * grabOffX_ + screen::axis(r, 1) * grabOffY_;
        screenXf_ = screen::carriedPose(barMid, eye, settings_);
        settings_.distance = std::clamp(screen::length(screen::position(screenXf_) - eye), 0.6f, 12.0f);
        settings_.height = screen::position(screenXf_).y - eye.y;
        applyShape();
        showLaser(o, tip, eye);
      }
      return;
    }

    // Which hand points at the bar, if any. The one already pointing keeps it.
    int pointing = -1;
    float dist = 0;
    screen::V3 at{};
    for (int k = 0; k < 2; ++k) {
      int i = hover_ >= 0 ? (k == 0 ? hover_ : 1 - hover_) : k;
      const input::Hand& h = hands_.hand[i];
      if (!h.valid) continue;
      vr::VROverlayIntersectionParams_t p{};
      p.vSource = {{h.aim.m[0][3], h.aim.m[1][3], h.aim.m[2][3]}};
      p.vDirection = {{-h.aim.m[0][2], -h.aim.m[1][2], -h.aim.m[2][2]}};
      p.eOrigin = vr::TrackingUniverseStanding;
      vr::VROverlayIntersectionResults_t r{};
      if (O->ComputeOverlayIntersection(bar_, &p, &r) && r.fDistance > 0.05f) {
        pointing = i;
        dist = r.fDistance;
        at = {r.vPoint.v[0], r.vPoint.v[1], r.vPoint.v[2]};
        break;
      }
    }
    setHover(pointing);
    if (pointing < 0) {
      O->HideOverlay(laser_);
      return;
    }
    const input::Hand& h = hands_.hand[pointing];
    showLaser(screen::position(h.aim), at, eye);
    if (h.grabEdge) {
      grab_ = pointing;
      // Remember where on the bar the ray touched, so the screen doesn't jump to centre itself on the ray.
      grabDist_ = dist;
      vr::HmdMatrix34_t b = screen::barPose(screenXf_, settings_);
      screen::V3 toMid = screen::position(b) - at;
      grabOffX_ = screen::dot(toMid, screen::axis(b, 0));
      grabOffY_ = screen::dot(toMid, screen::axis(b, 1));
      hands_.buzz(grab_, 0.6f, 0.03f);
      app::logf("grab: picked up with the %s hand (%s pose), %.2f m along the ray", grab_ ? "right" : "left",
                h.poseName, dist);
      showBar();
    }
  }

  void setHover(int hand) {
    if (hand == hover_) return;
    if (hand >= 0) hands_.buzz(hand, 0.25f, 0.01f);  // a tick when the ray finds the bar
    hover_ = hand;
    showBar();
  }

  void endGrab() {
    app::logf("grab: put down %.2f m away, %.2f m wide, %.2f m above the eyes", settings_.distance, settings_.width,
              settings_.height);
    grab_ = -1;
    settings_.clamp();
    settings_.save(settingsPath_);
    vr::VROverlay()->HideOverlay(laser_);
    showBar();
  }

  void showLaser(screen::V3 from, screen::V3 to, screen::V3 eye) {
    float len = screen::length(to - from);
    if (len < 0.02f) return;
    auto O = vr::VROverlay();
    vr::HmdMatrix34_t m = screen::laserPose(from, to, eye);
    // The strip's texture is 8 x 128; texel aspect stretches it to the ray's length at kLaserWidth wide.
    O->SetOverlayTexelAspect(laser_, kLaserWidth * 128.0f / (8.0f * len));
    O->SetOverlayTransformAbsolute(laser_, vr::TrackingUniverseStanding, &m);
    O->ShowOverlay(laser_);
  }

  // The card's sound follows the card: on for a real one, off for the test picture or none.
  void syncAudio() {
    const cap::DeviceInfo* d = capture_.current();
    std::string want = d && d->backend != cap::Backend::Test ? d->id : "";
    if (want == audioFor_) return;
    audioFor_ = want;
    if (want.empty()) audio_.stop();
    else audio_.start(d->vid, d->pid, d->name);
    panelDirty_ = true;
  }

  // The screen goes in front of the head once the headset is tracking, and again on Recenter.
  void placeIfNeeded() {
    if (placed_) return;
    vr::TrackedDevicePose_t pose{};
    vr::VRSystem()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0, &pose, 1);
    if (!pose.bPoseIsValid) return;
    anchor_ = pose.mDeviceToAbsoluteTracking;
    screenXf_ = screen::screenPose(anchor_, settings_);
    placed_ = true;
    applyShape();
    app::logf("screen placed: %.2f m away, %.2f m wide, %.0f degrees, curvature %.3f", settings_.distance,
              settings_.width, screen::degreesWide(settings_), screen::curvature(settings_));
  }

  void showFrame() {
    cap::Mailbox::Frame* f = nullptr;
    if (!capture_.box().take(f)) return;
    capture_.gotFrame();
    size_t stride = 0;
    auto c0 = Clock::now();
    uint8_t* dst = gpu_.begin(screen_, f->mode.w, f->mode.h, &stride);
    std::string err;
    bool ok = dst && conv_.toRGBA(f->mode.fmt, f->data.data(), f->len, f->mode.w, f->mode.h, dst, stride, f->matrix,
                                  f->range, &err);
    double convertMs = msSince(c0);
    auto arrived = f->arrived;
    size_t bytes = f->len;
    uint32_t w = f->mode.w, h = f->mode.h;
    capture_.box().release();
    if (!ok) {
      if (++badFrames_ % 60 == 1) app::logf("frame not shown: %s", dst ? err.c_str() : "no GPU memory");
      return;
    }
    vr::EVROverlayError e = gpu_.finish(screen_);
    if (e != vr::VROverlayError_None && ++badFrames_ % 60 == 1) app::logf("SetOverlayTexture: %d", int(e));
    stats_.add(msSince(arrived), convertMs, bytes);
    setTextureSize(w, h);
    if (!shownCard_.empty()) {
      shownCard_.clear();
      panelDirty_ = true;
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
        head = "The capture card needs one setup step";
        lines = {capture_.problem(),
                 "In Desktop Mode, open Konsole and type:  sh ~/.local/share/FrameGrab/app/allow-usb.sh"};
        break;
      case State::Searching:
        head = capture_.problem().empty() ? "Plug in your capture card" : capture_.problem();
        lines = {"Use the Frame's USB-C port. A USB-C hub with power going in keeps the battery charged.",
                 "No card? Open the SteamVR dashboard, pick FrameGrab, and press the source button for a test picture."};
        break;
    }
    std::string key = head;
    for (auto& l : lines) key += "\n" + l;
    if (key == shownCard_) return;
    shownCard_ = key;
    ui::Canvas c(1920, 1080);
    ui::drawCard(c, head, lines);
    gpu_.upload(screen_, c.rgba().data(), 1920, 1080);
    setTextureSize(1920, 1080);
    panelDirty_ = true;
  }

  // A card sending 1280x1024 still makes a 16:9 screen: the texels are stretched instead of the screen changing shape.
  void setTextureSize(uint32_t w, uint32_t h) {
    if (w == texW_ && h == texH_) return;
    texW_ = w;
    texH_ = h;
    vr::VROverlay()->SetOverlayTexelAspect(screen_, screen::texelAspect(w, h));
    app::logf("screen: picture is %ux%u, shown at 16:9 (texel aspect %.3f)", w, h, screen::texelAspect(w, h));
  }

  // Smooth motion runs while a card is live and it's switched on, and stops for messages, a new card or "off".
  void syncSmooth() {
    bool want = settings_.smooth != 0 && capture_.state() == State::Live && smoothFailed_.empty();
    if (want && !smooth_.running()) {
      smooth_.start(&gpu_, screen_, &capture_.box(), smooth::Mode(settings_.smooth));
      smoothStats_ = smooth::Stats{};
      app::logf("smooth motion: started (%s)", settings_.smooth == 1 ? "on" : "low delay");
      panelDirty_ = true;
    } else if (!want && smooth_.running()) {
      smooth_.stop();
      panelDirty_ = true;
    }
    if (smooth_.running() && !smooth_.failed().empty()) {
      smoothFailed_ = smooth_.failed();
      smooth_.stop();
      panelDirty_ = true;
    }
  }

  // What the frames smooth motion took mean for the rest: the card is live, and the picture's size.
  void smoothArrivals() {
    uint32_t w = 0, h = 0;
    if (smooth_.takeArrivals(&w, &h) <= 0) return;
    capture_.gotFrame();
    setTextureSize(w, h);
    if (!shownCard_.empty()) {
      shownCard_.clear();
      panelDirty_ = true;
    }
  }

  std::string smoothLabel() const {
    if (!smoothFailed_.empty()) return "Not available";
    if (settings_.smooth == 0) return "Off";
    if (settings_.smooth == 1) return "On";
    return "On, low delay";
  }

  void drawPanel() {
    ui::PanelState st;
    st.settings = &settings_;
    st.screenShown = screenShown_;
    st.sourceLabel = capture_.sourceLabel();
    st.pictureLabel = capture_.pictureLabel();
    st.smoothLabel = smoothLabel();
    st.smoothOn = settings_.smooth != 0 && smoothFailed_.empty();
    const cap::DeviceInfo* d = capture_.current();
    char b[256];
    switch (capture_.state()) {
      case State::Live:
        st.live = true;
        st.headline = "Live: " + (d ? d->name : std::string("?"));
        snprintf(b, sizeof b, "%s%s%s%s%s", capture_.mode().text().c_str(), app::kDot,
                 d ? cap::backendName(d->backend) : "", app::kDot,
                 d && d->backend != cap::Backend::Test ? audio_.status().c_str() : "no sound");
        st.detail = b;
        if (smooth_.running()) {
          const smooth::Stats& m = smoothStats_;
          // GPU share: milliseconds of GPU work per second, over 10, is a percentage.
          snprintf(b, sizeof b, "Smooth: %.0f fps from the card, %.0f in the headset%s%.0f ms behind%s%.0f%% of the GPU",
                   m.newFps, m.outFps, app::kDot, m.behindMs, app::kDot, (m.searchMs * m.inFps + m.drawMs * m.outFps) / 10.0);
        } else if (!smoothFailed_.empty()) {
          snprintf(b, sizeof b, "Smooth motion isn't available: %s", smoothFailed_.c_str());
        } else {
          snprintf(b, sizeof b, "%.0f fps on screen%s%.0f ms inside FrameGrab%s%.1f ms to unpack", stats_.fps, app::kDot,
                   stats_.delay, app::kDot, stats_.convert);
        }
        st.hint = b;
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
        st.headline = "One setup step needed";
        st.detail = capture_.problem();
        st.hint = "Desktop Mode, Konsole:  sh ~/.local/share/FrameGrab/app/allow-usb.sh";
        break;
      case State::Searching:
        st.headline = capture_.problem().empty() ? "No capture card found" : capture_.problem();
        st.detail = "Plug it into the Frame's USB-C port.";
        st.hint = "Or press the source button below for the test picture.";
        break;
    }
    ui::Canvas c(ui::Panel::kW, ui::Panel::kH);
    panel_.draw(c, st);
    gpu_.upload(dash_, c.rgba().data(), ui::Panel::kW, ui::Panel::kH);
    panelDirty_ = false;
  }

  screen::Settings settings_;
  std::string settingsPath_;
  Capture capture_{settings_};
  gpu::Uploader gpu_;
  cap::Converter conv_;
  ui::Panel panel_;
  audio::Loop audio_;
  std::string audioFor_;
  Rolling stats_;
  smooth::Screen smooth_;
  smooth::Stats smoothStats_;
  std::string smoothFailed_;  // why the GPU can't do smooth motion, once it has said so
  vr::VROverlayHandle_t screen_ = 0, room_ = 0, bar_ = 0, laser_ = 0, dash_ = 0, thumb_ = 0;
  static constexpr float kLaserWidth = 0.006f;
  vr::HmdMatrix34_t anchor_{};    // the head when the screen was last recentred (the lights circle it)
  vr::HmdMatrix34_t screenXf_{};  // where the screen is now
  uint32_t texW_ = 0, texH_ = 0;
  input::Controllers hands_;
  int hover_ = -1, grab_ = -1;    // which hand points at the bar, and which is carrying the screen
  float grabDist_ = 0, grabOffX_ = 0, grabOffY_ = 0;
  bool barLit_ = false, barStyled_ = false;
  Clock::time_point lastInteract_ = Clock::now();
  bool placed_ = false, running_ = true, panelDirty_ = true, screenShown_ = true;
  std::string pressed_, shownCard_;
  uint64_t badFrames_ = 0;
};

}  // namespace

int main(int argc, char** argv) {
  std::string mode = argc > 1 ? argv[1] : "";
  if (mode == "--version") {
    printf("FrameGrab %s\n", app::kVersion);
    return 0;
  }
  if (mode == "--probe") return probe(argc, argv);
  if (mode == "--write-icon" && argc > 2) {
    ui::Canvas c(256, 256);
    ui::drawIcon(c);
    return c.savePng(argv[2]) ? 0 : 1;
  }
  app::setLogFile(app::dataDir() + "/framegrab.log");
  app::logf("FrameGrab %s %s", app::kVersion, mode.c_str());
  if (mode == "--install") return installManifest(true);
  if (mode == "--uninstall") return installManifest(false);
  App a;
  return a.run(mode == "--open");
}
