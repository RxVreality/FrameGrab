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
  std::string device;      // the card picked last time (its name), so it's picked again
  std::string mode;        // the Picture choice for it (Mode::key), empty for the best one
  int smooth = 0;          // smooth motion: 0 off, 1 on, 2 on with low delay (guesses ahead instead of waiting)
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

// ---------------------------------------------------------------- moving the screen by hand

// Every HDMI picture is 16:9, so the screen always is, whatever size the card sends (a 1280x1024 mode is stretched
// back with SetOverlayTexelAspect instead of being shown squashed).
constexpr float kAspect = 16.0f / 9.0f;
inline float screenHeight(const Settings& s) { return s.width / kAspect; }
inline float texelAspect(uint32_t w, uint32_t h) { return w && h ? kAspect / (float(w) / float(h)) : 1.0f; }

struct V3 {
  float x = 0, y = 0, z = 0;
};
inline V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V3 operator*(V3 a, float k) { return {a.x * k, a.y * k, a.z * k}; }
inline float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline float length(V3 a) { return std::sqrt(dot(a, a)); }
inline V3 normalize(V3 a) {
  float l = length(a);
  return l > 1e-6f ? a * (1.0f / l) : V3{0, 0, 1};
}
inline V3 position(const vr::HmdMatrix34_t& m) { return {m.m[0][3], m.m[1][3], m.m[2][3]}; }
inline V3 axis(const vr::HmdMatrix34_t& m, int c) { return {m.m[0][c], m.m[1][c], m.m[2][c]}; }
inline vr::HmdMatrix34_t fromAxes(V3 x, V3 y, V3 z, V3 p) {
  vr::HmdMatrix34_t m{};
  const V3 c[3] = {x, y, z};
  for (int i = 0; i < 3; ++i) {
    m.m[0][i] = c[i].x, m.m[1][i] = c[i].y, m.m[2][i] = c[i].z;
  }
  m.m[0][3] = p.x, m.m[1][3] = p.y, m.m[2][3] = p.z;
  return m;
}

// A pose at c, turned to face the eye (+Z at it) and kept upright: no roll, however it's carried.
inline vr::HmdMatrix34_t facing(V3 c, V3 eye) {
  V3 z = normalize(eye - c);
  V3 x = cross(V3{0, 1, 0}, z);
  x = length(x) < 1e-4f ? V3{1, 0, 0} : normalize(x);  // straight above or below: any upright x will do
  return fromAxes(x, cross(z, x), z, c);
}

// The grab bar: a pill under the middle of the screen's bottom edge, like a SteamVR or Quest window's handle. Its
// overlay is 4:1 with the pill drawn in the middle, so the part that can be pointed at is bigger than what shows.
inline float barWidth(const Settings& s) {
  float w = s.width * 0.22f;
  return w < 0.28f ? 0.28f : (w > 0.8f ? 0.8f : w);
}
constexpr float kBarGap = 0.03f;
inline float barDrop(const Settings& s) { return screenHeight(s) / 2 + kBarGap + barWidth(s) / 8; }
inline vr::HmdMatrix34_t barPose(const vr::HmdMatrix34_t& screenPose, const Settings& s) {
  V3 p = position(screenPose) - axis(screenPose, 1) * barDrop(s);
  return fromAxes(axis(screenPose, 0), axis(screenPose, 1), axis(screenPose, 2), p);
}

// Carrying it: the bar's middle follows the end of the controller's ray, and the screen above it turns to face the eye.
inline vr::HmdMatrix34_t carriedPose(V3 barPoint, V3 eye, const Settings& s) {
  // The screen's "up" depends on where the screen is, which depends on its "up": a few rounds settle it to well under
  // a millimetre (each round shrinks the error by about drop / distance).
  vr::HmdMatrix34_t r = facing(barPoint, eye);
  V3 c = barPoint;
  for (int i = 0; i < 6; ++i) {
    c = barPoint + axis(r, 1) * barDrop(s);
    r = facing(c, eye);
  }
  return r;
}

// The laser: a thin strip from the controller to where it points, turned to face the eye as much as it can.
inline vr::HmdMatrix34_t laserPose(V3 from, V3 to, V3 eye) {
  V3 y = normalize(to - from), mid = (from + to) * 0.5f;
  V3 v = eye - mid;
  V3 z = v - y * dot(v, y);
  if (length(z) < 1e-4f) z = cross(y, V3{1, 0, 0});
  z = normalize(z);
  return fromAxes(cross(y, z), y, z, mid);
}

}  // namespace screen