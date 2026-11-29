// The sharpening step on the GPU (src/shaders/sharpen.glsl). It knows nothing about SteamVR, so the tests can run it
// on any Vulkan device (tests/test_sharpen.cpp) and the smooth-motion path can call it on its own images.
//
// Cost, measured by test_sharpen: see the README. It's one small compute pass per frame, at the picture's own size.
#pragma once
#include <vulkan/vulkan.h>

#include <cstdint>
#include <string>

#include "sharpen.h"

namespace gpu {

class SharpenPass {
 public:
  SharpenPass() = default;
  ~SharpenPass() { destroy(); }
  SharpenPass(const SharpenPass&) = delete;
  SharpenPass& operator=(const SharpenPass&) = delete;

  // The images it writes (and reads, for an image source) must be VK_FORMAT_R8G8B8A8_UNORM made with
  // VK_IMAGE_USAGE_STORAGE_BIT. Buffers it reads need VK_BUFFER_USAGE_STORAGE_BUFFER_BIT. Every Vulkan GPU can do
  // that format as a storage image; this asks anyway.
  static bool supported(VkPhysicalDevice pd);
  bool init(VkPhysicalDevice pd, VkDevice dev, uint32_t queueFamily, std::string* why);
  void destroy();
  bool ready() const { return dev_ != VK_NULL_HANDLE; }

  // What one source and destination pair needs on the GPU. Make it once per pair, keep it, and release() it before
  // the buffer or images go.
  struct Binding {
    VkImageView srcView = VK_NULL_HANDLE, dstView = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    bool fromImage = false;
    bool ok() const { return set != VK_NULL_HANDLE; }
  };
  // src holds the picture as w*h RGBA8, rows w*4 bytes apart, from offset 0.
  bool bindBuffer(VkBuffer src, VkImage dst, Binding* out);
  bool bindImage(VkImage src, VkImage dst, Binding* out);
  void release(Binding& b);

  // Records the sharpening of a w x h picture into dst. dst moves from layout dstFrom (UNDEFINED is fine: it's all
  // overwritten) to dstTo, ready for anything after it to read. TRANSFER_SRC_OPTIMAL is what SteamVR wants.
  // For an image source, src must be in VK_IMAGE_LAYOUT_GENERAL; this waits for earlier transfer and compute writes
  // to it. A buffer source written by the CPU before the submit needs nothing.
  // slot picks one of kTimers stopwatches, so work in flight in several frames can each be timed (use the frame's
  // index).
  static constexpr uint32_t kTimers = 4;
  void record(VkCommandBuffer cmd, const Binding& b, VkImage src, VkImage dst, VkImageLayout dstFrom,
              VkImageLayout dstTo, uint32_t w, uint32_t h, fx::Sharpen s, uint32_t slot = 0);
  // The GPU time of the last record() into that slot, in milliseconds, once its work has finished (after its fence).
  // -1 if the GPU can't time it.
  double lastMs(uint32_t slot = 0);

 private:
  VkDevice dev_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout layout_[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};  // [0] buffer source, [1] image source
  VkPipelineLayout pipeLayout_[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  VkPipeline pipe_[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  VkDescriptorPool pool_ = VK_NULL_HANDLE;
  VkQueryPool timer_ = VK_NULL_HANDLE;
  double tickNs_ = 0;
  uint64_t tickMask_ = ~0ull;
  bool timed_[kTimers] = {};  // the last record() into each slot wrote timestamps

  VkImageView view(VkImage img);
};

}  // namespace gpu
