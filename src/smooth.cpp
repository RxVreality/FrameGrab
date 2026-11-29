#include "smooth.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "app.h"

namespace smooth {

namespace {

double secs(cap::Clock::time_point t) { return std::chrono::duration<double>(t.time_since_epoch()).count(); }
double nowSec() { return secs(cap::Clock::now()); }
double msSince(cap::Clock::time_point t) {
  return std::chrono::duration<double, std::milli>(cap::Clock::now() - t).count();
}

// Extra time allowed for a frame to reach the GPU, on top of the slowest lately.
constexpr double kMargin = 0.002;

}  // namespace

// ---------------------------------------------------------------- Smoother

void Smoother::restart() {
  timed_ = 0;
  slowSum_ = 0;
  sourcePeriod_ = 0;
  lastHeld_ = -1;
  delayReset_ = true;
}

bool Smoother::feed(const gpu::Device& dev, const uint8_t* rgba, uint32_t w, uint32_t h, double arrived, double fps,
                    std::string* err) {
  double period = fps > 1 ? 1.0 / fps : 1 / 60.0;
  if (!motion_.ready() || motion_.width() != w || motion_.height() != h) {
    // A CPU pretending to be a GPU takes seconds a frame: it could never keep up, so say so rather than freeze.
    VkPhysicalDeviceProperties pp;
    vkGetPhysicalDeviceProperties(dev.physical, &pp);
    if (pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) {
      if (err) *err = std::string("it needs a real GPU, and this one is software (") + pp.deviceName + ")";
      return false;
    }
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
  // A GPU too slow to find a frame's motion well inside a frame can't keep up either.
  if (++timed_ <= 10) slowSum_ += pr.gpuMs;
  if (timed_ == 10 && slowSum_ / 10 > 1000.0 * period * 0.6) {
    if (err) *err = "this GPU is too slow for it (" + std::to_string(int(slowSum_ / 10)) + " ms a frame)";
    return false;
  }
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

// ---------------------------------------------------------------- Decoder

void Decoder::start(cap::Mailbox* box) {
  if (running()) return;
  box_ = box;
  stop_ = false;
  {
    std::lock_guard<std::mutex> l(m_);
    for (Frame& f : ready_) spare_.push_back(std::move(f));
    ready_.clear();
    arrivals_ = 0;
  }
  thread_ = std::thread([this] { loop(); });
}

void Decoder::stop() {
  if (!thread_.joinable()) return;
  stop_ = true;
  thread_.join();
  std::lock_guard<std::mutex> l(m_);
  for (Frame& f : ready_) spare_.push_back(std::move(f));
  ready_.clear();
}

void Decoder::loop() {
  cap::Converter conv;
  conv.setThreads(3);
  while (!stop_) {
    if (!box_->waitFor(std::chrono::milliseconds(50))) continue;
    cap::Mailbox::Frame* f = nullptr;
    if (!box_->take(f)) continue;
    Frame d;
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
      if (++bad_ % 60 == 1) app::logf("smooth motion: frame not shown: %s", err.c_str());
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
  }
}

bool Decoder::take(Frame* out) {
  std::lock_guard<std::mutex> l(m_);
  if (ready_.empty()) return false;
  std::swap(*out, ready_.front());
  ready_.pop_front();
  return true;
}

void Decoder::giveBack(Frame&& f) {
  std::lock_guard<std::mutex> l(m_);
  spare_.push_back(std::move(f));
}

int Decoder::takeArrivals(uint32_t* w, uint32_t* h) {
  std::lock_guard<std::mutex> l(m_);
  int n = arrivals_;
  arrivals_ = 0;
  if (w) *w = lastW_;
  if (h) *h = lastH_;
  return n;
}

uint64_t Decoder::dropped() {
  std::lock_guard<std::mutex> l(m_);
  return dropped_;
}

// ---------------------------------------------------------------- PresentClock

void PresentClock::reset() {
  gaps_.clear();
  prev_ = last_ = nominal_ = lastLog_ = 0;
  paced_ = false;
}

void PresentClock::add(double t) {
  if (prev_ > 0) {
    double g = t - prev_;
    if (g > 0 && g < 0.1) {
      gaps_.push_back(g);
      if (gaps_.size() > 31) gaps_.pop_front();
    }
  }
  prev_ = t;
  if (gaps_.size() >= 5) {
    // The average gap, not the middle one: some windows come back in an uneven rhythm (4 ms, 13 ms, 4 ms...), and
    // the average is how often pictures really go out.
    double mean = 0;
    for (double g : gaps_) mean += g;
    mean /= double(gaps_.size());
    // Coming back at least 4 ms apart: waiting for refreshes (250 Hz at most). The beat is relearnt if it changes by
    // more than a tenth, and said in the log at most every 10 s.
    paced_ = mean > 0.004;
    if (paced_ && (nominal_ == 0 || std::fabs(mean - nominal_) > 0.1 * nominal_)) {
      nominal_ = mean;
      clock_.reset(mean);
      if (t - lastLog_ > 10) {
        lastLog_ = t;
        app::logf("smooth motion: the screen shows %.0f pictures a second", 1.0 / mean);
      }
    }
  }
  last_ = paced_ ? clock_.add(t) : t;
}

}  // namespace smooth
