#include "vksharpen.h"

#include <cstdint>
#include <vector>

// Made from src/shaders/*.comp by glslangValidator at build time (CMakeLists.txt, add_shader_file).
#include "sharpen_buf.h"
#include "sharpen_img.h"

namespace gpu {

namespace {
struct Push {
  uint32_t w, h;
  float amount;
  uint32_t noiseGuard;
};
}  // namespace

bool SharpenPass::supported(VkPhysicalDevice pd) {
  VkFormatProperties fp{};
  vkGetPhysicalDeviceFormatProperties(pd, VK_FORMAT_R8G8B8A8_UNORM, &fp);
  return (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
}

bool SharpenPass::init(VkPhysicalDevice pd, VkDevice dev, uint32_t queueFamily, std::string* why) {
  auto fail = [&](const char* e) {
    if (why) *why = e;
    destroy();
    return false;
  };
  destroy();
  if (!supported(pd)) return fail("this GPU can't write RGBA8 storage images");
  dev_ = dev;

  for (int i = 0; i < 2; ++i) {
    VkDescriptorSetLayoutBinding b[2]{};
    b[0].binding = 0;
    b[0].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    b[0].descriptorCount = 1;
    b[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    b[1] = b[0];
    b[1].binding = 1;
    b[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    VkDescriptorSetLayoutCreateInfo lc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    lc.bindingCount = 2;
    lc.pBindings = b;
    if (vkCreateDescriptorSetLayout(dev_, &lc, nullptr, &layout_[i]) != VK_SUCCESS)
      return fail("vkCreateDescriptorSetLayout failed");

    VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &layout_[i];
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &pr;
    if (vkCreatePipelineLayout(dev_, &pl, nullptr, &pipeLayout_[i]) != VK_SUCCESS)
      return fail("vkCreatePipelineLayout failed");

    VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    sm.codeSize = i == 0 ? sizeof sharpen_buf_spv : sizeof sharpen_img_spv;
    sm.pCode = i == 0 ? sharpen_buf_spv : sharpen_img_spv;
    VkShaderModule mod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(dev_, &sm, nullptr, &mod) != VK_SUCCESS) return fail("vkCreateShaderModule failed");
    VkComputePipelineCreateInfo cp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cp.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cp.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cp.stage.module = mod;
    cp.stage.pName = "main";
    cp.layout = pipeLayout_[i];
    VkResult r = vkCreateComputePipelines(dev_, VK_NULL_HANDLE, 1, &cp, nullptr, &pipe_[i]);
    vkDestroyShaderModule(dev_, mod, nullptr);
    if (r != VK_SUCCESS) return fail("vkCreateComputePipelines failed");
  }

  // Room for a few dozen pairs: FrameGrab binds three (one per image the screen cycles through).
  VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 32}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 64}};
  VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dp.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
  dp.maxSets = 32;
  dp.poolSizeCount = 2;
  dp.pPoolSizes = sizes;
  if (vkCreateDescriptorPool(dev_, &dp, nullptr, &pool_) != VK_SUCCESS) return fail("vkCreateDescriptorPool failed");

  // A stopwatch, if the queue has one.
  uint32_t n = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, nullptr);
  std::vector<VkQueueFamilyProperties> q(n);
  vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, q.data());
  VkPhysicalDeviceProperties props;
  vkGetPhysicalDeviceProperties(pd, &props);
  uint32_t bits = queueFamily < n ? q[queueFamily].timestampValidBits : 0;
  if (bits && props.limits.timestampPeriod > 0) {
    VkQueryPoolCreateInfo qp{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qp.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qp.queryCount = 2 * kTimers;
    if (vkCreateQueryPool(dev_, &qp, nullptr, &timer_) == VK_SUCCESS) {
      tickNs_ = props.limits.timestampPeriod;
      tickMask_ = bits >= 64 ? ~0ull : ((1ull << bits) - 1);
    }
  }
  return true;
}

void SharpenPass::destroy() {
  if (!dev_) return;
  if (timer_) vkDestroyQueryPool(dev_, timer_, nullptr);
  if (pool_) vkDestroyDescriptorPool(dev_, pool_, nullptr);  // frees every set made from it
  for (int i = 0; i < 2; ++i) {
    if (pipe_[i]) vkDestroyPipeline(dev_, pipe_[i], nullptr);
    if (pipeLayout_[i]) vkDestroyPipelineLayout(dev_, pipeLayout_[i], nullptr);
    if (layout_[i]) vkDestroyDescriptorSetLayout(dev_, layout_[i], nullptr);
    pipe_[i] = VK_NULL_HANDLE;
    pipeLayout_[i] = VK_NULL_HANDLE;
    layout_[i] = VK_NULL_HANDLE;
  }
  timer_ = VK_NULL_HANDLE;
  pool_ = VK_NULL_HANDLE;
  dev_ = VK_NULL_HANDLE;
  for (bool& t : timed_) t = false;
}

VkImageView SharpenPass::view(VkImage img) {
  VkImageViewCreateInfo vc{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vc.image = img;
  vc.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vc.format = VK_FORMAT_R8G8B8A8_UNORM;
  vc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkImageView v = VK_NULL_HANDLE;
  if (vkCreateImageView(dev_, &vc, nullptr, &v) != VK_SUCCESS) return VK_NULL_HANDLE;
  return v;
}

bool SharpenPass::bindBuffer(VkBuffer src, VkImage dst, Binding* out) {
  *out = Binding{};
  if (!ready()) return false;
  out->dstView = view(dst);
  VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  ai.descriptorPool = pool_;
  ai.descriptorSetCount = 1;
  ai.pSetLayouts = &layout_[0];
  if (!out->dstView || vkAllocateDescriptorSets(dev_, &ai, &out->set) != VK_SUCCESS) {
    release(*out);
    return false;
  }
  VkDescriptorBufferInfo bi{src, 0, VK_WHOLE_SIZE};
  VkDescriptorImageInfo ii{VK_NULL_HANDLE, out->dstView, VK_IMAGE_LAYOUT_GENERAL};
  VkWriteDescriptorSet w[2]{};
  for (auto& x : w) {
    x.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    x.dstSet = out->set;
    x.descriptorCount = 1;
  }
  w[0].dstBinding = 0;
  w[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  w[0].pBufferInfo = &bi;
  w[1].dstBinding = 1;
  w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  w[1].pImageInfo = &ii;
  vkUpdateDescriptorSets(dev_, 2, w, 0, nullptr);
  return true;
}

bool SharpenPass::bindImage(VkImage src, VkImage dst, Binding* out) {
  *out = Binding{};
  if (!ready()) return false;
  out->fromImage = true;
  out->srcView = view(src);
  out->dstView = view(dst);
  VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  ai.descriptorPool = pool_;
  ai.descriptorSetCount = 1;
  ai.pSetLayouts = &layout_[1];
  if (!out->srcView || !out->dstView || vkAllocateDescriptorSets(dev_, &ai, &out->set) != VK_SUCCESS) {
    release(*out);
    return false;
  }
  VkDescriptorImageInfo ii[2] = {{VK_NULL_HANDLE, out->srcView, VK_IMAGE_LAYOUT_GENERAL},
                                 {VK_NULL_HANDLE, out->dstView, VK_IMAGE_LAYOUT_GENERAL}};
  VkWriteDescriptorSet w[2]{};
  for (int i = 0; i < 2; ++i) {
    w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w[i].dstSet = out->set;
    w[i].dstBinding = uint32_t(i);
    w[i].descriptorCount = 1;
    w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    w[i].pImageInfo = &ii[i];
  }
  vkUpdateDescriptorSets(dev_, 2, w, 0, nullptr);
  return true;
}

void SharpenPass::release(Binding& b) {
  if (dev_) {
    if (b.set) vkFreeDescriptorSets(dev_, pool_, 1, &b.set);
    if (b.srcView) vkDestroyImageView(dev_, b.srcView, nullptr);
    if (b.dstView) vkDestroyImageView(dev_, b.dstView, nullptr);
  }
  b = Binding{};
}

void SharpenPass::record(VkCommandBuffer cmd, const Binding& b, VkImage src, VkImage dst, VkImageLayout dstFrom,
                         VkImageLayout dstTo, uint32_t w, uint32_t h, fx::Sharpen s, uint32_t slot) {
  slot %= kTimers;
  timed_[slot] = false;
  if (!ready() || !b.ok()) return;
  if (timer_) vkCmdResetQueryPool(cmd, timer_, 2 * slot, 2);
  VkImageMemoryBarrier bar[2]{};
  for (auto& x : bar) {
    x.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    x.srcQueueFamilyIndex = x.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    x.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  }
  // dst: wait for anything still reading it (SteamVR's copy runs on the same queue), then make it writable.
  bar[0].image = dst;
  bar[0].srcAccessMask = VK_ACCESS_MEMORY_READ_BIT;
  bar[0].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  bar[0].oldLayout = dstFrom;
  bar[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
  // src image: earlier copies or compute passes into it are finished and visible.
  bar[1].image = src;
  bar[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  bar[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  bar[1].oldLayout = bar[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                       0, nullptr, b.fromImage ? 2 : 1, bar);
  // Start the stopwatch once everything before has finished, so it times the sharpening and not the wait.
  if (timer_) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timer_, 2 * slot);

  int which = b.fromImage ? 1 : 0;
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_[which]);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout_[which], 0, 1, &b.set, 0, nullptr);
  Push p{w, h, s.amount, s.noiseGuard ? 1u : 0u};
  vkCmdPushConstants(cmd, pipeLayout_[which], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
  vkCmdDispatch(cmd, (w + 7) / 8, (h + 7) / 8, 1);

  bar[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  bar[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_MEMORY_READ_BIT;
  bar[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  bar[0].newLayout = dstTo;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                       nullptr, 1, &bar[0]);
  if (timer_) {
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timer_, 2 * slot + 1);
    timed_[slot] = true;
  }
}

double SharpenPass::lastMs(uint32_t slot) {
  slot %= kTimers;
  if (!timed_[slot] || !timer_) return -1;
  uint64_t t[2] = {0, 0};
  if (vkGetQueryPoolResults(dev_, timer_, 2 * slot, 2, sizeof t, t, sizeof t[0], VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
    return -1;
  uint64_t d = (t[1] - t[0]) & tickMask_;
  return double(d) * tickNs_ / 1e6;
}

}  // namespace gpu
