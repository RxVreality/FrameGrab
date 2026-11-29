// Pictures to SteamVR as Vulkan textures (SetOverlayTexture), the path that works on the Steam Frame. Taken from
// UTMTFTM's vkupload.cpp, which ran in the headset; changed so a video frame can be converted straight into the
// upload buffer instead of being copied there.
//
// Why not SetOverlayRaw: it hands every frame over in shared memory that SteamVR frees on its own schedule, and at
// 60 frames a second they pile up until every upload is refused (found on the Frame with UTMTFTM, 2026-11-01).
#pragma once
#include <openvr.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace gpu {

class Uploader {
 public:
  Uploader();
  ~Uploader();
  Uploader(const Uploader&) = delete;
  Uploader& operator=(const Uploader&) = delete;

  // Call after VR_Init. false = no usable GPU, with the reason in *info.
  bool init(std::string* info);
  bool ready() const;

  // Two steps for video: begin() hands out the memory for the overlay's next w*h RGBA picture (rows *stride bytes
  // apart), finish() sends it. Nothing is shown if finish() isn't called.
  uint8_t* begin(vr::VROverlayHandle_t o, uint32_t w, uint32_t h, size_t* stride);
  vr::EVROverlayError finish(vr::VROverlayHandle_t o);

  // One step, for panels drawn by cairo: rgba is straight-alpha RGBA, rows w*4 bytes.
  vr::EVROverlayError upload(vr::VROverlayHandle_t o, const uint8_t* rgba, uint32_t w, uint32_t h);

  // Valve: call VR_Shutdown BEFORE destroying textures handed to SteamVR.
  void shutdown();

 private:
  struct Impl;
  Impl* p;
};

}  // namespace gpu
