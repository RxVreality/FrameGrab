// Drawing FrameGrab's one window with Vulkan: the latest video picture stretched into a 16:9 box, and the settings
// layer (drawn by cairo) blended on top. On the Frame the window is shown by gamescope, which gives it theater mode,
// distance and curvature itself.
//
// Each present: copy what changed (video, settings layer) from upload memory into images, run any extra GPU steps on
// the video (the hook for sharpening and smooth motion), draw one triangle that covers the window, present.
#pragma once
#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>
#include <string>

#include "sharpen.h"

struct SDL_Window;

namespace gpu {

struct Device {  // for GPU steps that want FrameGrab's device
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t family = 0;
};

class Renderer {
 public:
  Renderer();
  ~Renderer();
  Renderer(const Renderer&) = delete;
  Renderer& operator=(const Renderer&) = delete;

  bool init(SDL_Window* window, std::string* info);
  void shutdown();
  const Device& device() const;
  const char* presentModeName() const;

  // The next video picture: w*h straight RGBA, rows *stride bytes apart, written into the memory begin() returns.
  // finishVideo() makes it the picture the next present shows. Calling begin again before a present replaces it.
  uint8_t* beginVideo(uint32_t w, uint32_t h, size_t* stride);
  void finishVideo();

  // The settings layer, window-sized straight-alpha RGBA, or none.
  void setLayer(const uint8_t* rgba, uint32_t w, uint32_t h);
  void hideLayer();

  // Sharpening of each new video picture before it's drawn (src/vksharpen.h, RCAS). Off until set. A change shows at
  // the next present, even with no new picture.
  void setSharpen(fx::Sharpen s);
  bool canSharpen() const;
  double lastSharpenMs() const;  // GPU time of a recent sharpening, in ms; -1 if none yet or the GPU can't time it

  // Draws and presents. Picks up a changed window size by itself.
  bool present();

  // The window's size in pixels as the GPU draws it (what the settings layer should be drawn at).
  uint32_t width() const;
  uint32_t height() const;

 private:
  struct Impl;
  Impl* p;
};

}  // namespace gpu
