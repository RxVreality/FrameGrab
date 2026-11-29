// The Vulkan device FrameGrab draws with, handed to GPU steps that work on the video (smooth motion, sharpening) so
// their pictures can be drawn without copying them between devices.
#pragma once
#include <vulkan/vulkan.h>

#include <cstdint>

namespace gpu {

struct Device {
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t family = 0;
};

}  // namespace gpu
