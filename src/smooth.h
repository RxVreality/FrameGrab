// Smooth motion: the capture card's frames in, a new picture out for every refresh of the screen.
//
// Smoother knows nothing about windows: frames go in with the time they arrived, and it says what to show at any
// refresh (the picture between the two frames around that moment, or a little past the newest in the low-delay mode),
// drawn by gpu::Motion on the GPU. Decoder unpacks the card's frames on a thread of its own (MJPEG takes a few
// milliseconds, so a picture is never late because a frame was being unpacked). PresentClock learns when each present
// reaches the screen from when present() comes back, which in steady mode is once a refresh.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "capture.h"
#include "gpu_device.h"
#include "motion.h"
#include "pacing.h"

namespace smooth {

enum class Mode { Off = 0, On = 1, Quick = 2 };

// Numbers for the settings panel and the log, rolled about once a second.
struct Stats {
  double inFps = 0;       // frames a second from the card
  double newFps = 0;      // of those, different pictures (a 30 fps game on a 60 Hz signal: half)
  double outFps = 0;      // pictures a second drawn for the screen
  double hz = 0;          // the screen's refresh rate, as presents come back
  double behindMs = 0;    // how far behind the card the picture being drawn is
  double searchMs = 0;    // GPU time to find one frame's motion
  double drawMs = 0;      // GPU time to draw one picture
  double unpackMs = 0;    // CPU time to unpack one frame
  uint64_t held = 0;      // pictures that had to show a whole frame because the next one wasn't there yet
  uint64_t cuts = 0;      // scene changes seen
  uint64_t dropped = 0;   // frames skipped because the GPU side fell behind
  // GPU time a second, as a share: what smooth motion takes away from everything else.
  double gpuShare() const { return (searchMs * inFps + drawMs * outFps) / 1000.0; }
};

class Smoother {
 public:
  ~Smoother() { release(); }
  void release() { motion_.shutdown(); }

  // A frame from the card: w*h RGBA, w*4 bytes a row, that arrived at `arrived` (seconds on the steady clock) from a
  // card sending `fps` a second. The GPU work is set up on the first frame and again if the size changes. false, with
  // the reason, when the GPU can't do it; the caller should then show frames as they come.
  bool feed(const gpu::Device& dev, const uint8_t* rgba, uint32_t w, uint32_t h, double arrived, double fps,
            std::string* err);
  // The picture for the refresh that reaches the eye at `vsync` (steady clock), refreshes being `period` apart. Left
  // in `layout`, its GPU work finished. VK_NULL_HANDLE when there's nothing new to show: keep the last one.
  VkImage picture(double vsync, double period, Mode mode, VkImageLayout layout, std::string* err);
  // Forget the frames so far (a new card, a new mode, smooth motion switched on again). The GPU work is kept.
  void restart();

  uint32_t width() const { return motion_.width(); }
  uint32_t height() const { return motion_.height(); }
  gpu::Motion& motion() { return motion_; }

  // Counters for Stats since the last call.
  void collect(Stats* s, double seconds);

 private:
  gpu::Motion motion_;
  pacing::SourceClock clock_;
  pacing::Timeline timeline_;
  pacing::Delay delay_;
  pacing::PeakHold proc_;
  double sourcePeriod_ = 0;
  Mode lastMode_ = Mode::Off;
  bool delayReset_ = true;
  int lastHeld_ = -1;  // the slot shown whole last time, so a still picture isn't drawn again and again
  int pushFails_ = 0;
  int timed_ = 0;        // frames timed so far, to see the GPU keeps up
  double slowSum_ = 0;
  int inFrames_ = 0, newFrames_ = 0, outFrames_ = 0;
  double searchSum_ = 0, drawSum_ = 0, behindSum_ = 0;
  uint64_t held_ = 0, cuts_ = 0;
};

// Unpacks the card's frames to RGBA on its own thread.
class Decoder {
 public:
  struct Frame {
    std::vector<uint8_t> rgba;
    uint32_t w = 0, h = 0;
    double arrived = 0;  // seconds, steady clock
    double fps = 0;      // the card's mode
    size_t bytes = 0;
    double unpackMs = 0;
  };

  ~Decoder() { stop(); }
  void start(cap::Mailbox* box);
  void stop();
  bool running() const { return thread_.joinable(); }
  // The oldest unpacked frame not taken yet, if any. Give it back when done, so its memory is used again.
  bool take(Frame* out);
  void giveBack(Frame&& f);
  // Frames that came in since the last call (bad ones too), and the size of the newest.
  int takeArrivals(uint32_t* w, uint32_t* h);
  uint64_t dropped();

 private:
  void loop();
  cap::Mailbox* box_ = nullptr;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::mutex m_;
  std::deque<Frame> ready_;
  std::vector<Frame> spare_;
  int arrivals_ = 0;
  uint32_t lastW_ = 0, lastH_ = 0;
  uint64_t dropped_ = 0, bad_ = 0;
};

// When pictures reach the screen. In steady mode present() comes back once a refresh, so the times it comes back,
// put on a beat, say when each next picture will show (plus a fixed delay that doesn't matter: only the spacing does).
class PresentClock {
 public:
  void reset();
  void add(double returned);  // after each present(), with the steady-clock time it came back
  double next() const { return last_ + period(); }  // when the picture about to be drawn shows
  double period() const { return clock_.period(); }
  // false while present() isn't waiting for the screen (then the caller keeps the beat itself, at the screen's rate)
  bool paced() const { return paced_; }

 private:
  pacing::SourceClock clock_;
  std::deque<double> gaps_;
  double prev_ = 0, last_ = 0, nominal_ = 0, lastLog_ = 0;
  bool paced_ = false;
};

}  // namespace smooth
