#include "capture.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <set>
#include <tuple>

namespace cap {

std::string Mode::text() const {
  char b[96];
  snprintf(b, sizeof b, "%ux%u %.0f fps %s", w, h, fps, formatName(fmt));
  return b;
}

std::string Mode::key() const {
  char b[64];
  snprintf(b, sizeof b, "%ux%u %g %s", w, h, fps, formatName(fmt));
  return b;
}

std::string Mode::label() const {
  char b[64];
  snprintf(b, sizeof b, "%ux%u  \u00b7  %.0f fps", w, h, fps);
  return b;
}

bool Mode::wide() const { return h && std::fabs(double(w) / h / (16.0 / 9.0) - 1.0) < 0.01; }

const char* backendName(Backend b) {
  switch (b) {
    case Backend::V4L2: return "kernel";
    case Backend::USB: return "direct USB";
    default: return "test";
  }
}

Mailbox::Frame& Mailbox::writeSlot() {
  std::lock_guard<std::mutex> l(m_);
  return slots_[write_];
}

void Mailbox::publish() {
  std::lock_guard<std::mutex> l(m_);
  slots_[write_].seq = ++seq_;
  if (ready_ >= 0) ++dropped_;  // the screen never took the previous one
  // The written slot becomes the ready one; write next into whichever slot is neither ready nor being read.
  int old = ready_;
  ready_ = write_;
  int next = old;
  if (next < 0 || next == reading_) {
    for (int i = 0; i < 3; ++i)
      if (i != ready_ && i != reading_) next = i;
  }
  write_ = next;
  ++published_;
  cv_.notify_one();
}

bool Mailbox::waitFor(std::chrono::microseconds timeout) {
  std::unique_lock<std::mutex> l(m_);
  return cv_.wait_for(l, timeout, [&] { return ready_ >= 0; });
}

bool Mailbox::take(Frame*& out) {
  std::lock_guard<std::mutex> l(m_);
  if (ready_ < 0) return false;
  reading_ = ready_;
  ready_ = -1;
  out = &slots_[reading_];
  return true;
}

void Mailbox::release() {
  std::lock_guard<std::mutex> l(m_);
  reading_ = -1;
}

Mode pickMode(const std::vector<Mode>& modes, uint32_t maxH) {
  Mode best;
  auto score = [&](const Mode& m) {
    // Lexicographic: smooth first (a 60 fps game at 30 is the worst outcome), then sharp, then no decode.
    double smooth = std::min(m.fps, 60.0) >= 59.0 ? 2 : (m.fps >= 29.0 ? 1 : 0);
    double wide = m.wide() ? 1 : 0;
    double px = double(m.w) * m.h;
    double raw = isCompressed(m.fmt) ? 0 : 1;
    double fpsTie = std::min(m.fps, 120.0);
    return std::make_tuple(smooth, wide, px, raw, fpsTie);
  };
  bool have = false;
  for (const Mode& m : modes) {
    if (m.h > maxH || m.fmt == PixelFormat::Unknown || m.fps <= 0) continue;
    if (!have || score(m) > score(best)) {
      best = m;
      have = true;
    }
  }
  if (!have && !modes.empty()) {
    // Everything was over the size cap: take the smallest of those.
    best = *std::min_element(modes.begin(), modes.end(), [](const Mode& a, const Mode& b) { return a.h < b.h; });
  }
  return best;
}

std::vector<Mode> pictureChoices(const std::vector<Mode>& modes, uint32_t maxH) {
  std::vector<Mode> out;
  auto add = [&](const Mode& m) {
    if (m.fmt == PixelFormat::Unknown) return;
    for (auto& o : out)
      if (o == m) return;
    out.push_back(m);
  };
  add(pickMode(modes, maxH));
  // Sharpest 16:9, at the best rate it has (up to 60), raw before compressed.
  auto sharpest = [&](double minFps, double maxFps) {
    Mode best;
    auto score = [](const Mode& m) {
      return std::make_tuple(double(m.w) * m.h, std::min(m.fps, 60.0), isCompressed(m.fmt) ? 0.0 : 1.0);
    };
    for (const Mode& m : modes)
      if (m.wide() && m.h <= maxH && m.fps >= minFps && m.fps <= maxFps && m.fmt != PixelFormat::Unknown &&
          (best.fmt == PixelFormat::Unknown || score(m) > score(best)))
        best = m;
    return best;
  };
  add(sharpest(20, 1000));
  add(sharpest(29, 31));
  return out;
}

std::vector<DeviceInfo> listDevices(bool includeTest, std::vector<std::string>* problems) {
  std::vector<DeviceInfo> out = listV4L2(problems);
  // A card the kernel already drives can't be claimed over USB too; skip it there.
  std::set<std::pair<uint16_t, uint16_t>> kernel;
  for (auto& d : out) kernel.insert({d.vid, d.pid});
  for (auto& d : listUSB(problems))
    if (!kernel.count({d.vid, d.pid})) out.push_back(d);
  // Cards that can't be opened go last, so a working one is always picked first.
  std::stable_sort(out.begin(), out.end(), [](const DeviceInfo& a, const DeviceInfo& b) {
    return a.problem.empty() && !b.problem.empty();
  });
  if (includeTest) out.push_back(testDevice());
  return out;
}

std::unique_ptr<Source> openSource(const DeviceInfo& d, std::string* err) {
  switch (d.backend) {
    case Backend::V4L2: return openV4L2(d, err);
    case Backend::USB: return openUSB(d, err);
    default: return openTest(d, err);
  }
}

}  // namespace cap
