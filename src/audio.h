// The capture card's sound, played in the headset. The Frame's kernel has USB audio built in (CONFIG_SND_USB_AUDIO=y),
// so the card's HDMI sound is already a normal input in PipeWire; this finds that input by the card's USB id and plays
// it to the default output with a short, steady delay. It stops when FrameGrab stops, so nothing is left behind.
//
// It goes through PulseAudio's library (PipeWire answers it on SteamOS), loaded when needed: without it there's no
// sound, and everything else still works.
#pragma once
#include <cstdint>
#include <string>

namespace audio {

class Loop {
 public:
  Loop();
  ~Loop();
  Loop(const Loop&) = delete;
  Loop& operator=(const Loop&) = delete;

  // Start playing the input that belongs to the USB device vid:pid (and whose name has nameHint, if the ids aren't
  // there). Returns at once; the search and start happen on the audio thread. Calling it again for another card
  // switches to that card.
  void start(uint16_t vid, uint16_t pid, const std::string& nameHint);
  void stop();

  // In words: "Sound: on (48 kHz, 2 channels)" or why there's none.
  std::string status() const;

 private:
  struct Impl;
  Impl* p;
};

}  // namespace audio
