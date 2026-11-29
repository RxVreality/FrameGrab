// Smooth motion on the screen: the capture card's frames in, a new picture out for every refresh of the headset.
//
// Two parts. Smoother knows nothing about how pictures reach the eye: frames go in with the time they arrived, and it
// says what to show at any refresh (the picture between the two frames around that moment, or a little past the
// newest in the low-delay mode). Screen is the SteamVR overlay's use of it: a thread of its own unpacks each frame as it
// comes (MJPEG takes a few milliseconds, so the picture going out is never late because of it), and just after each
// vsync it asks Smoother for the next picture and hands it to SteamVR. A window that presents on its own can use
// Smoother directly: feed() each converted frame, picture() at each present.
#pragma once
#include <openvr.h>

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
#include "convert.h"
#include "motion.h"
#include "pacing.h"
#include "vkupload.h"

namespace smooth {

enum class Mode { Off = 0, On = 1, Quick = 2 };

// Numbers for the panel and the log, rolled about once a second.
struct Stats {
  double inFps = 0;       // frames a second from the card
  double newFps = 0;      // of those, different pictures (a 30 fps game on a 60 Hz signal: half)
  double outFps = 0;      // pictures a second sent to the headset
  double hz = 0;          // the headset's refresh rate
  double behindMs = 0;    // how far behind the card the picture being sent is
  double searchMs = 0;    // GPU time to find one frame's motion
  double drawMs = 0;      // GPU time to draw one picture
  double unpackMs = 0;    // CPU time to unpack one frame
  double kb = 0;          // average frame size off USB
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
  // Forget the frames so far (a new card, a new mode). The GPU work is kept.
  void restart();

  uint32_t width() const { return motion_.width(); }
  uint32_t height() const { return motion_.height(); }
  gpu::Motion& motion() { return motion_; }

  // Counters for Stats, since the last call.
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
  int inFrames_ = 0, newFrames_ = 0, outFrames_ = 0;
  double searchSum_ = 0, drawSum_ = 0, behindSum_ = 0;
  uint64_t held_ = 0, cuts_ = 0;
};

// The SteamVR overlay's smooth motion: its own unpacking thread, and pictures timed to the headset's vsync.
class Screen {
 public:
  Screen() = default;
  ~Screen();
  Screen(const Screen&) = delete;
  Screen& operator=(const Screen&) = delete;

  // Starts taking frames from box. The GPU work is set up on the first frame, at its size.
  void start(gpu::Uploader* up, vr::VROverlayHandle_t overlay, cap::Mailbox* box, Mode mode);
  void stop();
  // stop(), and free the GPU work too. Before the device goes, after VR_Shutdown.
  void release();
  bool running() const { return thread_.joinable(); }
  void setMode(Mode m) { mode_ = m; }
  Mode mode() const { return mode_; }
  // Set when the GPU can't do it, with the reason; the caller goes back to showing frames as they come.
  const std::string& failed() const { return failed_; }

  // Does what's due until `until`: unpacked frames to the GPU, and a picture just after each vsync.
  void run(cap::Clock::time_point until);
  // Frames that came in since the last call, and the size of the newest.
  int takeArrivals(uint32_t* w, uint32_t* h);
  // Once a second: true when the numbers changed.
  bool roll(Stats* out);

 private:
  struct Decoded {
    std::vector<uint8_t> rgba;
    uint32_t w = 0, h = 0;
    double arrived = 0;  // seconds, steady clock
    double fps = 0;      // the card's mode
    size_t bytes = 0;
    double unpackMs = 0;
  };

  void decodeLoop();
  void readRate(double now);
  double nextWake(double now, double* vsync);

  gpu::Uploader* up_ = nullptr;
  vr::VROverlayHandle_t overlay_ = 0;
  cap::Mailbox* box_ = nullptr;
  std::atomic<Mode> mode_{Mode::On};
  std::string failed_;
  Smoother smoother_;

  // The unpacking thread and what it hands over.
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::mutex m_;
  std::condition_variable cv_;
  std::deque<Decoded> ready_;  // unpacked, waiting for the GPU (newest last)
  std::vector<Decoded> spare_;  // buffers to reuse
  int arrivals_ = 0;
  uint32_t lastW_ = 0, lastH_ = 0;
  uint64_t dropped_ = 0;
  std::atomic<uint64_t> badFrames_{0};  // both threads count here

  // Main thread only.
  double hz_ = 90, lastRateRead_ = -1, nextOut_ = 0, target_ = 0, gridVsync_ = 0;
  bool haveVsync_ = false;
  double unpackSum_ = 0, bytesSum_ = 0;
  int unpackN_ = 0;
  cap::Clock::time_point since_ = cap::Clock::now();
};

}  // namespace smooth
