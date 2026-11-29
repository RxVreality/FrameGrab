#include "smooth.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "app.h"

namespace smooth {

namespace {

double secs(cap::Clock::time_point t) { return std::chrono::duration<double>(t.time_since_epoch()).count(); }
double nowSec() { return secs(cap::Clock::now()); }
cap::Clock::time_point when(double s) {
  return cap::Clock::time_point(std::chrono::duration_cast<cap::Clock::duration>(std::chrono::duration<double>(s)));
}
double msSince(cap::Clock::time_point t) {
  return std::chrono::duration<double, std::milli>(cap::Clock::now() - t).count();
}

// Extra time allowed for a frame to reach the GPU, on top of the slowest lately.
constexpr double kMargin = 0.002;
// The overlay draws each picture this far into the refresh before the one it's for: early enough to be ready, late
// enough that a frame that came in just after the vsync still counts.
constexpr double kPhase = 0.2;

}  // namespace

// ---------------------------------------------------------------- Smoother

void Smoother::restart() {
  sourcePeriod_ = 0;
  lastHeld_ = -1;
  delayReset_ = true;
}

bool Smoother::feed(const gpu::Device& dev, const uint8_t* rgba, uint32_t w, uint32_t h, double arrived, double fps,
                    std::string* err) {
  double period = fps > 1 ? 1.0 / fps : 1 / 60.0;
  if (!motion_.ready() || motion_.width() != w || motion_.height() != h) {
    if (!motion_.init(dev, w, h, err)) return false;
    app::logf("smooth motion: ready for %ux%u on the GPU", w, h);
    sourcePeriod_ = 0;
  }
  if (std::fabs(period - sourcePeriod_) > 1e-6) {
    sourcePeriod_ = period;
    clock_.reset(period);
    timeline_.clear(period);
    lastHeld_ = -1;
    delayReset_ = true;
  }
  size_t stride = 0;
  uint8_t* dst = motion_.staging(&stride);
  if (stride == size_t(w) * 4) memcpy(dst, rgba, size_t(w) * h * 4);
  else
    for (uint32_t y = 0; y < h; ++y) memcpy(dst + y * stride, rgba + size_t(y) * w * 4, size_t(w) * 4);
  gpu::Motion::Pair pr;
  std::string e;
  if (!motion_.push(&pr, &e)) {
    // Once may be a hiccup; three in a row and the GPU isn't coming back.
    if (++pushFails_ >= 3) {
      if (err) *err = e;
      return false;
    }
    return true;
  }
  pushFails_ = 0;
  double t = clock_.add(arrived);
  ++inFrames_;
  searchSum_ += pr.gpuMs;
  if (pr.duplicate) return true;  // the same picture again: nothing new to draw towards
  motion_.keep();
  bool cut = pr.cut && !pr.first;
  timeline_.add(pr.slot, t, cut);
  if (cut) ++cuts_;
  ++newFrames_;
  if (!pr.first) proc_.add(nowSec() - t);  // the first frame also waited for the GPU work to be set up
  return true;
}

VkImage Smoother::picture(double vsync, double period, Mode mode, VkImageLayout layout, std::string* err) {
  if (!motion_.ready() || timeline_.empty()) return VK_NULL_HANDLE;
  if (mode != lastMode_) {
    lastMode_ = mode;
    delayReset_ = true;  // one jump to the new delay, rather than a long drift
    lastHeld_ = -1;
  }
  // How far behind the card to run: smooth needs the next frame in hand, so one gap more than low delay.
  double target = (mode == Mode::On ? timeline_.gap() : 0.0) + proc_.value() + period + kMargin;
  if (delayReset_) {
    delay_.reset(target);
    delayReset_ = false;
  }
  double c = vsync - delay_.step(target);
  pacing::Shot s = timeline_.at(c, mode == Mode::Quick);
  if (s.kind == pacing::Shot::Nothing) return VK_NULL_HANDLE;
  if (mode == Mode::On && s.kind == pacing::Shot::Hold && c >= timeline_.newest()) ++held_;
  if (s.kind == pacing::Shot::Hold && s.a == lastHeld_) return VK_NULL_HANDLE;  // that whole frame is showing already
  gpu::Motion::Mode gm = s.kind == pacing::Shot::Between ? gpu::Motion::Between
                         : s.kind == pacing::Shot::Ahead ? gpu::Motion::Ahead
                                                         : gpu::Motion::Copy;
  double ms = 0;
  VkImage img = motion_.render(s.a, s.b, gm, s.t, &ms, err, layout);
  if (!img) return VK_NULL_HANDLE;
  lastHeld_ = s.kind == pacing::Shot::Hold ? s.a : -1;
  ++outFrames_;
  drawSum_ += ms;
  behindSum_ += (nowSec() - c) * 1000.0;
  return img;
}

void Smoother::collect(Stats* s, double seconds) {
  s->inFps = inFrames_ / seconds;
  s->newFps = newFrames_ / seconds;
  s->outFps = outFrames_ / seconds;
  s->searchMs = inFrames_ ? searchSum_ / inFrames_ : 0;
  s->drawMs = outFrames_ ? drawSum_ / outFrames_ : 0;
  s->behindMs = outFrames_ ? behindSum_ / outFrames_ : 0;
  s->held = held_;
  s->cuts = cuts_;
  inFrames_ = newFrames_ = outFrames_ = 0;
  searchSum_ = drawSum_ = behindSum_ = 0;
}

// ---------------------------------------------------------------- Screen: the SteamVR overlay's use

Screen::~Screen() { release(); }

void Screen::release() {
  stop();
  smoother_.release();
}

void Screen::start(gpu::Uploader* up, vr::VROverlayHandle_t overlay, cap::Mailbox* box, Mode mode) {
  if (running()) return;
  up_ = up;
  overlay_ = overlay;
  box_ = box;
  mode_ = mode;
  failed_.clear();
  stop_ = false;
  {
    std::lock_guard<std::mutex> l(m_);
    ready_.clear();
    arrivals_ = 0;
  }
  smoother_.restart();
  nextOut_ = 0;
  since_ = cap::Clock::now();
  thread_ = std::thread([this] { decodeLoop(); });
}

void Screen::stop() {
  if (!thread_.joinable()) return;
  stop_ = true;
  cv_.notify_all();
  thread_.join();
  std::lock_guard<std::mutex> l(m_);
  for (Decoded& d : ready_) spare_.push_back(std::move(d));
  ready_.clear();
}

void Screen::decodeLoop() {
  cap::Converter conv;
  conv.setThreads(3);
  while (!stop_) {
    if (!box_->waitFor(std::chrono::milliseconds(50))) continue;
    cap::Mailbox::Frame* f = nullptr;
    if (!box_->take(f)) continue;
    Decoded d;
    {
      std::lock_guard<std::mutex> l(m_);
      if (!spare_.empty()) {
        d = std::move(spare_.back());
        spare_.pop_back();
      }
    }
    d.w = f->mode.w;
    d.h = f->mode.h;
    d.fps = f->mode.fps;
    d.bytes = f->len;
    d.arrived = secs(f->arrived);
    d.rgba.resize(size_t(d.w) * d.h * 4);
    auto t0 = cap::Clock::now();
    std::string err;
    bool ok = conv.toRGBA(f->mode.fmt, f->data.data(), f->len, d.w, d.h, d.rgba.data(), size_t(d.w) * 4, f->matrix,
                          f->range, &err);
    d.unpackMs = msSince(t0);
    box_->release();
    std::lock_guard<std::mutex> l(m_);
    ++arrivals_;
    lastW_ = d.w;
    lastH_ = d.h;
    if (!ok) {
      if (++badFrames_ % 60 == 1) app::logf("smooth motion: frame not shown: %s", err.c_str());
      spare_.push_back(std::move(d));
      continue;
    }
    // The GPU side fell behind (it shouldn't): the oldest waiting frame goes, the beat covers the gap.
    while (ready_.size() >= 3) {
      spare_.push_back(std::move(ready_.front()));
      ready_.pop_front();
      ++dropped_;
    }
    ready_.push_back(std::move(d));
    cv_.notify_all();
  }
}

int Screen::takeArrivals(uint32_t* w, uint32_t* h) {
  std::lock_guard<std::mutex> l(m_);
  int n = arrivals_;
  arrivals_ = 0;
  if (w) *w = lastW_;
  if (h) *h = lastH_;
  return n;
}

void Screen::run(cap::Clock::time_point until) {
  const double untilS = secs(until);
  for (;;) {
    double now = nowSec();
    readRate(now);
    // Frames to the GPU, oldest first.
    for (;;) {
      Decoded d;
      {
        std::lock_guard<std::mutex> l(m_);
        if (ready_.empty()) break;
        d = std::move(ready_.front());
        ready_.pop_front();
      }
      gpu::Device dev;
      std::string err;
      if (!up_->device(&dev)) err = "no GPU";
      else if (smoother_.feed(dev, d.rgba.data(), d.w, d.h, d.arrived, d.fps, &err)) err.clear();
      else if (err.empty()) err = "the GPU said no";
      unpackSum_ += d.unpackMs;
      bytesSum_ += double(d.bytes);
      ++unpackN_;
      {
        std::lock_guard<std::mutex> l(m_);
        spare_.push_back(std::move(d));
      }
      if (!err.empty()) {
        failed_ = err;
        app::logf("smooth motion: stopped: %s", err.c_str());
        return;
      }
    }
    now = nowSec();
    if (nextOut_ == 0) nextOut_ = nextWake(now, &target_);
    if (now >= nextOut_) {
      std::string err;
      VkImage img = smoother_.picture(target_, 1.0 / hz_, mode_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, &err);
      if (img) {
        vr::EVROverlayError e = up_->show(overlay_, img, smoother_.width(), smoother_.height());
        if (e != vr::VROverlayError_None && ++badFrames_ % 60 == 1)
          app::logf("smooth motion: SetOverlayTexture: %d", int(e));
      } else if (!err.empty() && ++badFrames_ % 60 == 1) {
        app::logf("smooth motion: picture not drawn: %s", err.c_str());
      }
      now = nowSec();
      nextOut_ = nextWake(now, &target_);
    }
    if (now >= untilS) return;
    std::unique_lock<std::mutex> l(m_);
    if (ready_.empty()) cv_.wait_until(l, when(std::min(untilS, nextOut_)), [&] { return !ready_.empty() || stop_; });
    if (stop_) return;
  }
}

void Screen::readRate(double now) {
  if (now - lastRateRead_ < 1.0) return;
  lastRateRead_ = now;
  vr::ETrackedPropertyError e = vr::TrackedProp_Success;
  float hz = vr::VRSystem()->GetFloatTrackedDeviceProperty(vr::k_unTrackedDeviceIndex_Hmd,
                                                            vr::Prop_DisplayFrequency_Float, &e);
  if (e != vr::TrackedProp_Success || hz < 20 || hz > 500) return;
  if (std::fabs(hz - hz_) > 0.5) app::logf("smooth motion: the headset refreshes %.0f times a second", hz);
  hz_ = hz;
}

// When to draw the next picture, and (in *vsync) the refresh it's for.
double Screen::nextWake(double now, double* vsync) {
  const double T = 1.0 / hz_;
  double last;
  float since = 0;
  uint64_t counter = 0;
  if (vr::VRSystem()->GetTimeSinceLastVsync(&since, &counter) && since >= 0 && since < 1) {
    last = now - since;
    if (!haveVsync_) app::logf("smooth motion: timed to the headset's vsync");
    haveVsync_ = true;
    gridVsync_ = last;
  } else {
    // No vsync from SteamVR: a steady beat of its own at the headset's rate.
    if (gridVsync_ == 0) gridVsync_ = now;
    last = gridVsync_ + std::floor((now - gridVsync_) / T) * T;
  }
  double wake = last + kPhase * T;
  while (wake <= now + 0.0002) wake += T;
  *vsync = wake - kPhase * T + T;
  return wake;
}

bool Screen::roll(Stats* out) {
  double s = std::chrono::duration<double>(cap::Clock::now() - since_).count();
  if (s < 1.0) return false;
  Stats st;
  smoother_.collect(&st, s);
  st.hz = hz_;
  st.unpackMs = unpackN_ ? unpackSum_ / unpackN_ : 0;
  st.kb = unpackN_ ? bytesSum_ / unpackN_ / 1024 : 0;
  {
    std::lock_guard<std::mutex> l(m_);
    st.dropped = dropped_;
  }
  unpackSum_ = bytesSum_ = 0;
  unpackN_ = 0;
  since_ = cap::Clock::now();
  if (out) *out = st;
  return true;
}

}  // namespace smooth
