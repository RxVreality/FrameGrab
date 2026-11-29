// The controllers, through SteamVR Input (input/actions.json), the way UTMTFTM reads them on the Frame: where each
// hand points, whether it's grabbing (trigger or grip), and its thumbstick.
#pragma once
#include <openvr.h>

#include <string>

namespace input {

struct Hand {
  bool valid = false;
  vr::HmdMatrix34_t aim{};  // -Z is the way the controller points
  bool grab = false;        // trigger or grip held
  bool grabEdge = false;    // ... and only just pressed
  float stickX = 0, stickY = 0;
  const char* poseName = "";  // which pose it came from (aim, tip or raw), for the log
};

class Controllers {
 public:
  bool init(const std::string& manifestPath, std::string* err);
  // exclusive: while the screen is being pointed at or moved, the trigger and stick belong to FrameGrab, and nothing
  // under it (a game, the home) sees them.
  void poll(bool exclusive);
  void buzz(int hand, float amplitude, float seconds);
  Hand hand[2];

 private:
  bool ok_ = false;
  vr::VRActionSetHandle_t set_ = 0;
  vr::VRActionHandle_t grab_ = 0, stick_ = 0, aim_ = 0, tip_ = 0, raw_ = 0, haptic_ = 0;
  vr::VRInputValueHandle_t src_[2] = {0, 0};
};

}  // namespace input
