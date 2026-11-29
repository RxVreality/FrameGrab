// Where the screen goes and what shape it is. Pure maths, tested offline in tests/test_screen.cpp.
//
// SteamVR overlays are quads that face +Z. SetOverlayCurvature bends one into part of a cylinder: curvature is the
// share of a full circle the overlay's width covers, so width / (2 pi r) puts every column r metres from the
// cylinder's axis. Putting the overlay r metres in front of the head (r = the viewing distance) puts that axis
// through the head, so the whole picture is the same distance away, like a cinema screen.
#pragma once
#include <openvr.h>

#include <cmath>
#include <string>

namespace screen {

constexpr float kPi = 3.14159265358979f;

struct Settings {
  float distance = 2.2f;  // metres from the eyes to the middle of the screen
  float width = 2.4f;     // metres; curved at 2.2 m that's about 62 degrees, a seat in the middle of a cinema
  float height = 0.0f;    // metres above (or below) eye level
  bool curved = true;
  int lights = 0;          // 0 = see the room, 1 = dim, 2 = dark
  int sharpen = 2;         // 0 Off .. 3 Strong (fx::sharpenFor); 2 = Medium, fx::kSharpenDefault
  std::string device;      // the card picked last time (its name), so it's picked again
  bool testPicture = false;

  bool load(const std::string& path);
  bool save(const std::string& path) const;
  void clamp();
};

// The yaw of the head: which way it faces on the floor, ignoring looking up/down and tilting.
inline float yawOf(const vr::HmdMatrix34_t& m) {
  // Forward is -Z. R_y(t) * (0,0,-1) = (-sin t, 0, -cos t).
  float fx = -m.m[0][2], fz = -m.m[2][2];
  return std::atan2(-fx, -fz);
}

// A pose rotated by yaw only, at p.
inline vr::HmdMatrix34_t yawPose(float yaw, float px, float py, float pz) {
  float c = std::cos(yaw), s = std::sin(yaw);
  vr::HmdMatrix34_t m{};
  m.m[0][0] = c, m.m[0][1] = 0, m.m[0][2] = s, m.m[0][3] = px;
  m.m[1][0] = 0, m.m[1][1] = 1, m.m[1][2] = 0, m.m[1][3] = py;
  m.m[2][0] = -s, m.m[2][1] = 0, m.m[2][2] = c, m.m[2][3] = pz;
  return m;
}

// The screen straight ahead of where the head is looking, level, facing the head.
inline vr::HmdMatrix34_t screenPose(const vr::HmdMatrix34_t& head, const Settings& s) {
  float yaw = yawOf(head);
  float fx = -std::sin(yaw), fz = -std::cos(yaw);
  return yawPose(yaw, head.m[0][3] + fx * s.distance, head.m[1][3] + s.height, head.m[2][3] + fz * s.distance);
}

inline float curvature(const Settings& s) {
  if (!s.curved) return 0.0f;
  float c = s.width / (2 * kPi * s.distance);
  return c > 1.0f ? 1.0f : c;
}

// How wide the screen looks, in degrees, which is what people judge by.
inline float degreesWide(const Settings& s) {
  if (s.curved) return s.width / s.distance * 180.0f / kPi;  // arc length / radius
  return 2 * std::atan(s.width / 2 / s.distance) * 180.0f / kPi;
}

// The "lights" around the screen: a closed cylinder (curvature 1) of this radius around the head, drawn under it.
constexpr float kRoomRadius = 8.0f;
inline vr::HmdMatrix34_t roomPose(const vr::HmdMatrix34_t& head) {
  float yaw = yawOf(head);
  float fx = -std::sin(yaw), fz = -std::cos(yaw);
  return yawPose(yaw, head.m[0][3] + fx * kRoomRadius, head.m[1][3], head.m[2][3] + fz * kRoomRadius);
}
inline float roomWidth() { return 2 * kPi * kRoomRadius; }

}  // namespace screen
