// Where pictures come from: a capture card through the kernel (V4L2, when SteamOS has the UVC driver), the same card
// straight over USB with this program's own UVC code (capture_usb.cpp, no kernel driver needed), or a built-in test
// picture.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "convert.h"

namespace cap {

using Clock = std::chrono::steady_clock;

struct Mode {
  PixelFormat fmt = PixelFormat::Unknown;
  uint32_t w = 0, h = 0;
  double fps = 0;  // frames per second
  std::string text() const;
  std::string key() const;    // "1360x768 60 MJPEG": how a chosen mode is saved in the settings
  std::string label() const;  // "1360x768 \u00b7 60 fps": what the panel shows
  bool wide() const;          // 16:9 (within 1%), the shape of every HDMI console picture
  bool operator==(const Mode& o) const { return fmt == o.fmt && w == o.w && h == o.h && fps == o.fps; }
};

enum class Backend { V4L2, USB, Test };
const char* backendName(Backend b);

struct DeviceInfo {
  Backend backend = Backend::Test;
  std::string id;    // /dev/video0, a USB bus/address, or "test"
  std::string name;  // what the card calls itself
  uint16_t vid = 0, pid = 0;
  std::vector<Mode> modes;
  Matrix matrix = Matrix::BT601;  // from the card's colour descriptor when it has one
  Range range = Range::Limited;
  std::string problem;  // set when the card was seen but can't be opened, in words for the person
};

// The newest captured frame, handed from the capture thread to the screen. Old frames are dropped, never queued:
// a queue would only add delay.
class Mailbox {
 public:
  struct Frame {
    std::vector<uint8_t> data;
    size_t len = 0;
    Mode mode;
    Matrix matrix = Matrix::BT601;
    Range range = Range::Limited;
    uint64_t seq = 0;
    Clock::time_point arrived;  // when the last byte came off USB
  };

  // Capture side: fill the frame returned by writeSlot(), then publish().
  Frame& writeSlot();
  void publish();

  // Screen side: true and a frame newer than the last one taken, or false if nothing new came in.
  bool take(Frame*& out);
  void release();
  // Sleeps until a new frame is ready or the time is up, so a frame is shown the moment it arrives.
  bool waitFor(std::chrono::microseconds timeout);

  uint64_t published() const { return published_.load(); }
  uint64_t dropped() const { return dropped_.load(); }

 private:
  std::mutex m_;
  std::condition_variable cv_;
  Frame slots_[3];
  int write_ = 0, ready_ = -1, reading_ = -1;
  std::atomic<uint64_t> published_{0}, dropped_{0};
  uint64_t seq_ = 0;
};

class Source {
 public:
  virtual ~Source() = default;
  // Starts streaming into out on the source's own thread.
  virtual bool start(const Mode& m, Mailbox* out, std::string* err) = 0;
  virtual void stop() = 0;
  // Still streaming? false after the card was unplugged or stopped sending.
  virtual bool alive() const = 0;
};

// Every capture device that can be seen, best first. problems lists what got in the way, in plain words.
std::vector<DeviceInfo> listDevices(bool includeTest, std::vector<std::string>* problems);
std::unique_ptr<Source> openSource(const DeviceInfo& d, std::string* err);

// The mode to use: 60 fps or more first, then 16:9 (a 5:4 mode squashes the picture), then the most pixels up to
// maxH lines, then raw over compressed (no decode).
Mode pickMode(const std::vector<Mode>& modes, uint32_t maxH = 1080);
// What the Picture button steps through, best first: the smooth one (pickMode), the sharpest 16:9 at its best rate,
// and the sharpest 16:9 at 30 fps (for 30 fps games). No repeats.
std::vector<Mode> pictureChoices(const std::vector<Mode>& modes, uint32_t maxH = 1080);

// Backends, each in its own file.
std::vector<DeviceInfo> listV4L2(std::vector<std::string>* problems);
std::unique_ptr<Source> openV4L2(const DeviceInfo& d, std::string* err);
std::vector<DeviceInfo> listUSB(std::vector<std::string>* problems);
std::unique_ptr<Source> openUSB(const DeviceInfo& d, std::string* err);
DeviceInfo testDevice();
std::unique_ptr<Source> openTest(const DeviceInfo& d, std::string* err);

}  // namespace cap
