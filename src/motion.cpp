#include "motion.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <vector>

// SPIR-V, compiled from src/shaders by the build (glslangValidator --vn): each is a uint32_t array.
#include "shaders/inbetween.h"
#include "shaders/search.h"
#include "shaders/search_shared.h"
#include "shaders/shrink_r16.h"
#include "shaders/shrink_rgba16.h"
#include "shaders/tidy.h"
#include "vksharpen.h"

namespace gpu {

namespace {

constexpr int kLevels = 4;  // the pyramid: half, quarter, eighth and sixteenth size
constexpr int kOut = 3;     // output images, so the one being shown is never the one being drawn
constexpr int kBlock = 8;   // texels per block side at every level (16 full-size pixels at the finest)

uint32_t up(uint32_t a, uint32_t b) { return (a + b - 1) / b; }

struct Img {
  VkImage img = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  uint32_t w = 0, h = 0;
};

struct Buf {
  VkBuffer buf = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  void* mapped = nullptr;
  VkDeviceSize size = 0;
};

// Push constants, laid out as the shaders declare them (std430: vec2 on 8 bytes).
struct SearchPC {
  float full[2], texel[2], coarseBlock[2], beforeBlock[2];
  int32_t flags, range;
  float lambda, stillBias, badCost, changeCost;
};
struct RenderPC {
  float full[2], blockPx[2];
  float t;
  int32_t mode;
  float e0, e1, zeroBias, cornerBias, aheadStill;
};
struct ShrinkPC {
  int32_t fromColour;
};

struct Bind {
  uint32_t binding;
  VkImageView view;
  VkImageLayout layout;
  VkBuffer buf;
};

}  // namespace

struct Motion::Impl {
  Device d;
  VkPhysicalDeviceMemoryProperties mem{};
  uint32_t w = 0, h = 0;
  VkFormat lumFmt = VK_FORMAT_R16_SFLOAT;

  struct Slot {
    Img pic;               // the frame, RGBA
    Img lum[kLevels];      // its brightness pyramid
    Img field;             // motion from slot `ref` to this one, per 16x16 block
    int ref = -1;
    bool picInit = false;  // pic has been written once (its layout is SHADER_READ_ONLY_OPTIMAL)
    SharpenPass::Binding sharp;  // staging -> pic, made the first time this slot is sharpened
  };
  Slot slots[kSlots];
  std::unique_ptr<SharpenPass> sharpen;  // set up by init() when the GPU can
  fx::Sharpen sharpenWant;
  double sharpenMs = -1;
  Img tmp[kLevels];  // the search's answers at each level
  Img out[kOut];
  VkImageLayout outLayout[kOut] = {VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_UNDEFINED};
  int nextOut = 0;
  Img dummy;  // bound where a shader's image isn't used this time
  Buf staging, stats, readback;

  VkSampler sampler = VK_NULL_HANDLE;
  VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
  VkPipelineLayout pl = VK_NULL_HANDLE;
  VkPipeline shrink = VK_NULL_HANDLE, search = VK_NULL_HANDLE, smooth = VK_NULL_HANDLE, render = VK_NULL_HANDLE;
  VkDescriptorPool pool = VK_NULL_HANDLE;
  VkCommandPool cmdPool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkQueryPool qp = VK_NULL_HANDLE;
  float tsPeriod = 1;
  static constexpr uint32_t kStamps = 12;
  uint32_t stamps = 0;
  std::vector<double> lastSteps;  // ms between stamps of the last submission

  int incoming = 0, newest = -1;
  bool subgroups = false;
  Tuning tune;

  int memType(uint32_t bits, VkMemoryPropertyFlags want) const {
    for (uint32_t i = 0; i < mem.memoryTypeCount; ++i)
      if ((bits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & want) == want) return int(i);
    return -1;
  }

  bool makeImg(Img& m, uint32_t iw, uint32_t ih, VkFormat fmt, VkImageUsageFlags usage) {
    m.w = iw;
    m.h = ih;
    VkImageCreateInfo ic{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ic.imageType = VK_IMAGE_TYPE_2D;
    ic.format = fmt;
    ic.extent = {iw, ih, 1};
    ic.mipLevels = 1;
    ic.arrayLayers = 1;
    ic.samples = VK_SAMPLE_COUNT_1_BIT;
    ic.tiling = VK_IMAGE_TILING_OPTIMAL;
    ic.usage = usage;
    ic.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(d.device, &ic, nullptr, &m.img) != VK_SUCCESS) return false;
    VkMemoryRequirements r;
    vkGetImageMemoryRequirements(d.device, m.img, &r);
    int t = memType(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t < 0) t = memType(r.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = r.size;
    ai.memoryTypeIndex = uint32_t(t);
    if (t < 0 || vkAllocateMemory(d.device, &ai, nullptr, &m.mem) != VK_SUCCESS) return false;
    vkBindImageMemory(d.device, m.img, m.mem, 0);
    VkImageViewCreateInfo vc{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vc.image = m.img;
    vc.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vc.format = fmt;
    vc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return vkCreateImageView(d.device, &vc, nullptr, &m.view) == VK_SUCCESS;
  }

  void dropImg(Img& m) {
    if (m.view) vkDestroyImageView(d.device, m.view, nullptr);
    if (m.img) vkDestroyImage(d.device, m.img, nullptr);
    if (m.mem) vkFreeMemory(d.device, m.mem, nullptr);
    m = Img{};
  }

  bool makeBuf(Buf& b, VkDeviceSize size, VkBufferUsageFlags usage) {
    b.size = size;
    VkBufferCreateInfo bc{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bc.size = size;
    bc.usage = usage;
    bc.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(d.device, &bc, nullptr, &b.buf) != VK_SUCCESS) return false;
    VkMemoryRequirements r;
    vkGetBufferMemoryRequirements(d.device, b.buf, &r);
    int t = memType(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = r.size;
    ai.memoryTypeIndex = uint32_t(t);
    if (t < 0 || vkAllocateMemory(d.device, &ai, nullptr, &b.mem) != VK_SUCCESS) return false;
    vkBindBufferMemory(d.device, b.buf, b.mem, 0);
    return vkMapMemory(d.device, b.mem, 0, VK_WHOLE_SIZE, 0, &b.mapped) == VK_SUCCESS;
  }

  void dropBuf(Buf& b) {
    if (b.mapped) vkUnmapMemory(d.device, b.mem);
    if (b.buf) vkDestroyBuffer(d.device, b.buf, nullptr);
    if (b.mem) vkFreeMemory(d.device, b.mem, nullptr);
    b = Buf{};
  }

  VkPipeline makePipeline(const uint32_t* code, size_t bytes) {
    VkShaderModuleCreateInfo sc{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    sc.codeSize = bytes;
    sc.pCode = code;
    VkShaderModule mod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(d.device, &sc, nullptr, &mod) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkComputePipelineCreateInfo pc{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pc.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pc.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pc.stage.module = mod;
    pc.stage.pName = "main";
    pc.layout = pl;
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateComputePipelines(d.device, VK_NULL_HANDLE, 1, &pc, nullptr, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    vkDestroyShaderModule(d.device, mod, nullptr);
    return p;
  }

  bool formatOk(VkFormat f, VkFormatFeatureFlags want) const {
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(d.physical, f, &fp);
    return (fp.optimalTilingFeatures & want) == want;
  }

  // ------------------------------------------------------------ recording

  VkDescriptorSet set(std::initializer_list<Bind> binds) {
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &dsl;
    VkDescriptorSet s = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(d.device, &ai, &s) != VK_SUCCESS) return VK_NULL_HANDLE;
    std::vector<VkDescriptorImageInfo> ii(binds.size());
    std::vector<VkDescriptorBufferInfo> bi(binds.size());
    std::vector<VkWriteDescriptorSet> w;
    size_t k = 0;
    for (const Bind& b : binds) {
      VkWriteDescriptorSet x{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      x.dstSet = s;
      x.dstBinding = b.binding;
      x.descriptorCount = 1;
      if (b.buf) {
        bi[k] = {b.buf, 0, VK_WHOLE_SIZE};
        x.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        x.pBufferInfo = &bi[k];
      } else {
        ii[k] = {b.binding < 6 ? sampler : VK_NULL_HANDLE, b.view, b.layout};
        x.descriptorType = b.binding < 6 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        x.pImageInfo = &ii[k];
      }
      w.push_back(x);
      ++k;
    }
    vkUpdateDescriptorSets(d.device, uint32_t(w.size()), w.data(), 0, nullptr);
    return s;
  }

  // gx x gy threads in 8x8 groups, or (groups) exactly gx x gy workgroups.
  void dispatch(VkPipeline p, VkDescriptorSet s, const void* pc, uint32_t pcSize, uint32_t gx, uint32_t gy,
                bool groups = false) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &s, 0, nullptr);
    if (pcSize) vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, pcSize, pc);
    if (groups) vkCmdDispatch(cmd, gx, gy, 1);
    else vkCmdDispatch(cmd, up(gx, 8), up(gy, 8), 1);
  }

  // A time stamp after everything so far, for the per-step timings.
  void stamp() {
    if (qp && stamps < kStamps) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, stamps++);
  }

  // Everything before is finished and visible to everything after. Used between the small passes, where finer
  // barriers wouldn't buy anything.
  void fullBarrier() {
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT |
                      VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0,
                         nullptr, 0, nullptr);
  }

  void layout(VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.oldLayout = from;
    b.newLayout = to;
    // Waits for anything at all on the image, the window drawing an output image included (same queue).
    b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
  }

  bool begin() {
    vkResetDescriptorPool(d.device, pool, 0);
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) return false;
    if (qp) {
      vkCmdResetQueryPool(cmd, qp, 0, kStamps);
      vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
      stamps = 1;
    }
    fullBarrier();  // the last submission's work, and the window's drawing, comes first
    return true;
  }

  bool finish(double* gpuMs, std::string* err) {
    stamp();
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
      if (err) *err = "vkEndCommandBuffer failed";
      return false;
    }
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    if (vkQueueSubmit(d.queue, 1, &si, fence) != VK_SUCCESS) {
      if (err) *err = "vkQueueSubmit failed";
      return false;
    }
    VkResult r = vkWaitForFences(d.device, 1, &fence, VK_TRUE, 60000000000ull);
    if (r == VK_TIMEOUT) {
      // Never leave work running on what the next call will reuse (its commands, descriptors, images): wait it out.
      vkQueueWaitIdle(d.queue);
      vkResetFences(d.device, 1, &fence);
      if (err) *err = "the GPU took over a minute";
      return false;
    }
    vkResetFences(d.device, 1, &fence);
    if (r != VK_SUCCESS) {
      if (err) *err = "the GPU stopped (" + std::to_string(int(r)) + ")";
      return false;
    }
    lastSteps.clear();
    double total = 0;
    uint64_t ts[kStamps] = {};
    if (qp && stamps >= 2 &&
        vkGetQueryPoolResults(d.device, qp, 0, stamps, sizeof ts, ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) ==
            VK_SUCCESS) {
      for (uint32_t i = 1; i < stamps; ++i) lastSteps.push_back(double(ts[i] - ts[i - 1]) * tsPeriod / 1e6);
      total = double(ts[stamps - 1] - ts[0]) * tsPeriod / 1e6;
    }
    if (gpuMs) *gpuMs = total;
    return true;
  }

  void dropAll() {
    if (!d.device) return;
    vkDeviceWaitIdle(d.device);
    for (Slot& s : slots)
      if (sharpen) sharpen->release(s.sharp);
    sharpen.reset();
    for (Slot& s : slots) {
      dropImg(s.pic);
      for (Img& m : s.lum) dropImg(m);
      dropImg(s.field);
      s = Slot{};
    }
    for (Img& m : tmp) dropImg(m);
    for (Img& m : out) dropImg(m);
    dropImg(dummy);
    dropBuf(staging);
    dropBuf(stats);
    dropBuf(readback);
    for (VkPipeline* p : {&shrink, &search, &smooth, &render})
      if (*p) vkDestroyPipeline(d.device, *p, nullptr), *p = VK_NULL_HANDLE;
    if (pl) vkDestroyPipelineLayout(d.device, pl, nullptr);
    if (dsl) vkDestroyDescriptorSetLayout(d.device, dsl, nullptr);
    if (pool) vkDestroyDescriptorPool(d.device, pool, nullptr);
    if (sampler) vkDestroySampler(d.device, sampler, nullptr);
    if (qp) vkDestroyQueryPool(d.device, qp, nullptr);
    if (fence) vkDestroyFence(d.device, fence, nullptr);
    if (cmdPool) vkDestroyCommandPool(d.device, cmdPool, nullptr);
    pl = VK_NULL_HANDLE;
    dsl = VK_NULL_HANDLE;
    pool = VK_NULL_HANDLE;
    sampler = VK_NULL_HANDLE;
    qp = VK_NULL_HANDLE;
    fence = VK_NULL_HANDLE;
    cmdPool = VK_NULL_HANDLE;
    cmd = VK_NULL_HANDLE;
    for (VkImageLayout& l : outLayout) l = VK_IMAGE_LAYOUT_UNDEFINED;
    nextOut = 0;
    incoming = 0;
    newest = -1;
    w = h = 0;
    d = Device{};
  }

  float texelX(int level) const { return float(w) / float(slots[0].lum[level].w); }
  int finest() const { return std::min(std::max(tune.finest, 0), kLevels - 1); }
  float texelY(int level) const { return float(h) / float(slots[0].lum[level].h); }
};

Motion::Motion() : p(new Impl) {}
Motion::~Motion() {
  shutdown();
  delete p;
}
bool Motion::ready() const { return p->w != 0; }
uint32_t Motion::width() const { return p->w; }
uint32_t Motion::height() const { return p->h; }
Motion::Tuning& Motion::tuning() { return p->tune; }
const std::vector<double>& Motion::lastSteps() const { return p->lastSteps; }
void Motion::shutdown() { p->dropAll(); }
void Motion::setSharpen(fx::Sharpen s) { p->sharpenWant = s; }
double Motion::lastSharpenMs() const { return p->sharpenMs; }

bool Motion::init(const Device& d, uint32_t w, uint32_t h, std::string* err) {
  shutdown();
  Impl& m = *p;
  auto fail = [&](const std::string& e) {
    if (err) *err = e;
    m.dropAll();
    return false;
  };
  if (!d.device || !w || !h) return fail("no GPU");
  m.d = d;
  vkGetPhysicalDeviceMemoryProperties(d.physical, &m.mem);

  const VkFormatFeatureFlags lumNeeds = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
  if (m.formatOk(VK_FORMAT_R16_SFLOAT, lumNeeds)) m.lumFmt = VK_FORMAT_R16_SFLOAT;
  else if (m.formatOk(VK_FORMAT_R16G16B16A16_SFLOAT, lumNeeds)) m.lumFmt = VK_FORMAT_R16G16B16A16_SFLOAT;
  else return fail("the GPU can't filter half-float images");
  if (!m.formatOk(VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) ||
      !m.formatOk(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
    return fail("the GPU lacks a storage image format smooth motion needs");

  VkSamplerCreateInfo sc{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sc.magFilter = sc.minFilter = VK_FILTER_LINEAR;
  sc.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
  sc.addressModeU = sc.addressModeV = sc.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sc.maxLod = 0;
  if (vkCreateSampler(d.device, &sc, nullptr, &m.sampler) != VK_SUCCESS) return fail("vkCreateSampler failed");

  // One layout for every pass: six sampled images, three storage images, one buffer. Each shader uses some of them.
  VkDescriptorSetLayoutBinding lb[10] = {};
  for (uint32_t i = 0; i < 10; ++i) {
    lb[i].binding = i;
    lb[i].descriptorCount = 1;
    lb[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    lb[i].descriptorType = i < 6 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                 : (i < 9 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
  }
  VkDescriptorSetLayoutCreateInfo lc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  lc.bindingCount = 10;
  lc.pBindings = lb;
  if (vkCreateDescriptorSetLayout(d.device, &lc, nullptr, &m.dsl) != VK_SUCCESS) return fail("descriptor layout failed");
  VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 64};
  VkPipelineLayoutCreateInfo plc{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  plc.setLayoutCount = 1;
  plc.pSetLayouts = &m.dsl;
  plc.pushConstantRangeCount = 1;
  plc.pPushConstantRanges = &pr;
  if (vkCreatePipelineLayout(d.device, &plc, nullptr, &m.pl) != VK_SUCCESS) return fail("pipeline layout failed");
  m.shrink = m.lumFmt == VK_FORMAT_R16_SFLOAT ? m.makePipeline(shrink_r16_spv, sizeof shrink_r16_spv)
                                              : m.makePipeline(shrink_rgba16_spv, sizeof shrink_rgba16_spv);
  // The search adds up each block with subgroup operations where the GPU has them for compute shaders.
  VkPhysicalDeviceSubgroupProperties sub{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
  VkPhysicalDeviceProperties2 props2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
  props2.pNext = &sub;
  vkGetPhysicalDeviceProperties2(d.physical, &props2);
  const VkSubgroupFeatureFlags needOps = VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_ARITHMETIC_BIT;
  m.subgroups = (sub.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT) && (sub.supportedOperations & needOps) == needOps;
  if (m.tune.noSubgroups) m.subgroups = false;
  m.search = m.subgroups ? m.makePipeline(search_spv, sizeof search_spv)
                         : m.makePipeline(search_shared_spv, sizeof search_shared_spv);
  m.smooth = m.makePipeline(tidy_spv, sizeof tidy_spv);
  m.render = m.makePipeline(inbetween_spv, sizeof inbetween_spv);
  if (!m.shrink || !m.search || !m.smooth || !m.render) return fail("a smooth-motion shader didn't compile on this GPU");

  VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 6 * 24},
                                {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3 * 24},
                                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 24}};
  VkDescriptorPoolCreateInfo pc{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pc.maxSets = 24;
  pc.poolSizeCount = 3;
  pc.pPoolSizes = ps;
  if (vkCreateDescriptorPool(d.device, &pc, nullptr, &m.pool) != VK_SUCCESS) return fail("descriptor pool failed");

  const VkImageUsageFlags storage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  uint32_t lw[kLevels], lh[kLevels];
  for (int l = 0; l < kLevels; ++l) {
    lw[l] = up(l ? lw[l - 1] : w, 2);
    lh[l] = up(l ? lh[l - 1] : h, 2);
  }
  for (Impl::Slot& s : m.slots) {
    if (!m.makeImg(s.pic, w, h, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT))
      return fail("out of GPU memory");
    for (int l = 0; l < kLevels; ++l)
      if (!m.makeImg(s.lum[l], lw[l], lh[l], m.lumFmt, storage)) return fail("out of GPU memory");
    int f = m.finest();
    if (!m.makeImg(s.field, up(lw[f], kBlock), up(lh[f], kBlock), VK_FORMAT_R16G16B16A16_SFLOAT, storage))
      return fail("out of GPU memory");
  }
  for (int l = 0; l < kLevels; ++l)
    if (!m.makeImg(m.tmp[l], up(lw[l], kBlock), up(lh[l], kBlock), VK_FORMAT_R16G16B16A16_SFLOAT, storage))
      return fail("out of GPU memory");
  for (Img& o : m.out)
    if (!m.makeImg(o, w, h, VK_FORMAT_R8G8B8A8_UNORM, storage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
      return fail("out of GPU memory");
  if (!m.makeImg(m.dummy, 1, 1, VK_FORMAT_R16G16B16A16_SFLOAT, storage)) return fail("out of GPU memory");
  if (!m.makeBuf(m.staging, VkDeviceSize(w) * h * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) ||
      !m.makeBuf(m.stats, 20, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT))
    return fail("out of memory for the upload buffer");

  VkCommandPoolCreateInfo cpc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  cpc.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  cpc.queueFamilyIndex = d.family;
  if (vkCreateCommandPool(d.device, &cpc, nullptr, &m.cmdPool) != VK_SUCCESS) return fail("command pool failed");
  VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ca.commandPool = m.cmdPool;
  ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ca.commandBufferCount = 1;
  if (vkAllocateCommandBuffers(d.device, &ca, &m.cmd) != VK_SUCCESS) return fail("command buffer failed");
  VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  if (vkCreateFence(d.device, &fc, nullptr, &m.fence) != VK_SUCCESS) return fail("fence failed");

  // GPU timing, where the queue can stamp times.
  uint32_t qc = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(d.physical, &qc, nullptr);
  std::vector<VkQueueFamilyProperties> qf(qc);
  vkGetPhysicalDeviceQueueFamilyProperties(d.physical, &qc, qf.data());
  VkPhysicalDeviceProperties props;
  vkGetPhysicalDeviceProperties(d.physical, &props);
  if (d.family < qc && qf[d.family].timestampValidBits > 0 && props.limits.timestampPeriod > 0) {
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = Impl::kStamps;
    if (vkCreateQueryPool(d.device, &qi, nullptr, &m.qp) != VK_SUCCESS) m.qp = VK_NULL_HANDLE;
    m.tsPeriod = props.limits.timestampPeriod;
  }

  // Everything the shaders write lives in GENERAL from here on.
  if (!m.begin()) return fail("vkBeginCommandBuffer failed");
  for (Impl::Slot& s : m.slots) {
    for (Img& l : s.lum) m.layout(l.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    m.layout(s.field.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
  }
  for (Img& t : m.tmp) m.layout(t.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
  m.layout(m.dummy.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
  std::string e;
  if (!m.finish(nullptr, &e)) return fail(e);
  m.w = w;
  m.h = h;
  // Sharpening each frame as it arrives is extra: without it smooth motion still works, just unsharpened.
  m.sharpen.reset(new SharpenPass);
  if (!m.sharpen->init(d.physical, d.device, d.family, nullptr)) m.sharpen.reset();
  return true;
}

uint8_t* Motion::staging(size_t* stride) {
  if (!ready()) return nullptr;
  if (stride) *stride = size_t(p->w) * 4;
  return static_cast<uint8_t*>(p->staging.mapped);
}

bool Motion::push(Pair* out, std::string* err) {
  Impl& m = *p;
  if (!ready()) {
    if (err) *err = "smooth motion isn't set up";
    return false;
  }
  Impl::Slot& s = m.slots[m.incoming];
  if (!m.begin()) {
    if (err) *err = "vkBeginCommandBuffer failed";
    return false;
  }
  // Sharpened: one compute pass reads the staging buffer and writes the frame, in place of the plain copy.
  bool sharpened = false;
  if (m.sharpenWant.on() && m.sharpen) {
    if (!s.sharp.ok()) m.sharpen->bindBuffer(m.staging.buf, s.pic.img, &s.sharp);
    if (s.sharp.ok()) {
      m.sharpen->record(m.cmd, s.sharp, VK_NULL_HANDLE, s.pic.img,
                        s.picInit ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, m.w, m.h, m.sharpenWant);
      sharpened = true;
    }
  }
  if (!sharpened) {
    m.layout(s.pic.img, s.picInit ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy r{};
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {m.w, m.h, 1};
    vkCmdCopyBufferToImage(m.cmd, m.staging.buf, s.pic.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    m.layout(s.pic.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  }
  s.picInit = true;
  m.stamp();  // 1: copied

  // The pyramid.
  for (int l = 0; l < kLevels; ++l) {
    ShrinkPC pc{l == 0 ? 1 : 0};
    VkDescriptorSet ds =
        l == 0 ? m.set({{0, s.pic.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_NULL_HANDLE},
                        {6, s.lum[0].view, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE}})
               : m.set({{0, s.lum[l - 1].view, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE},
                        {6, s.lum[l].view, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE}});
    m.dispatch(m.shrink, ds, &pc, sizeof pc, s.lum[l].w, s.lum[l].h);
    m.fullBarrier();
  }
  m.stamp();  // 2: pyramid

  bool compare = m.newest >= 0 && m.newest != m.incoming;
  if (compare) {
    Impl::Slot& ref = m.slots[m.newest];
    vkCmdFillBuffer(m.cmd, m.stats.buf, 0, 20, 0);
    m.fullBarrier();
    bool haveBefore = ref.ref >= 0;
    const int f = m.finest();
    for (int l = kLevels - 1; l >= f; --l) {
      bool haveCoarse = l + 1 < kLevels;
      SearchPC pc{};
      pc.full[0] = float(m.w);
      pc.full[1] = float(m.h);
      pc.texel[0] = m.texelX(l);
      pc.texel[1] = m.texelY(l);
      if (haveCoarse) {
        pc.coarseBlock[0] = kBlock * m.texelX(l + 1);
        pc.coarseBlock[1] = kBlock * m.texelY(l + 1);
      }
      pc.beforeBlock[0] = kBlock * m.texelX(f);
      pc.beforeBlock[1] = kBlock * m.texelY(f);
      pc.flags = (haveCoarse ? 1 : 0) | (haveBefore ? 2 : 0) | (l == f ? 4 : 0) | (l == 0 ? 16 : 0) |
                 (l == kLevels - 1 ? 8 : 0);
      if (l == kLevels - 1 && m.tune.wideStep > 1) pc.flags |= 32;
      pc.range = m.tune.range;
      pc.lambda = m.tune.lambda;
      pc.stillBias = m.tune.stillBias;
      pc.badCost = m.tune.badCost;
      pc.changeCost = m.tune.changeCost;
      VkDescriptorSet ds = m.set({{0, ref.lum[l].view, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE},
                                  {1, s.lum[l].view, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE},
                                  {6, haveCoarse ? m.tmp[l + 1].view : m.dummy.view, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE},
                                  {7, haveBefore ? ref.field.view : m.dummy.view, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE},
                                  {8, m.tmp[l].view, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE},
                                  {9, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, m.stats.buf}});
      m.dispatch(m.search, ds, &pc, sizeof pc, m.tmp[l].w, m.tmp[l].h, true);
      m.fullBarrier();
      m.stamp();  // 3-6: each level, smallest first
    }
    VkDescriptorSet ds = m.set({{6, m.tmp[f].view, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE},
                                {8, s.field.view, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE}});
    m.dispatch(m.smooth, ds, nullptr, 0, s.field.w, s.field.h);
    m.fullBarrier();
  }

  Pair r2;
  if (!m.finish(&r2.gpuMs, err)) return false;
  if (sharpened) m.sharpenMs = m.sharpen->lastMs();
  r2.slot = m.incoming;
  r2.first = !compare;
  s.ref = compare ? m.newest : -1;
  if (compare) {
    const uint32_t* st = static_cast<const uint32_t*>(m.stats.mapped);
    double blocks = st[3] ? double(st[3]) : 1.0;
    r2.still = float(st[0] / 4096.0 / blocks);
    r2.left = float(st[1] / 4096.0 / blocks);
    r2.bad = float(st[2] / blocks);
    r2.changed = float(st[4] / blocks);
    // A repeat changes nothing anywhere. A small change (a moving bar, a ticking timer) is still a new picture.
    r2.duplicate = r2.changed <= m.tune.duplicateBelow;
    r2.cut = !r2.duplicate && r2.bad > m.tune.cutBad && r2.left > m.tune.cutLeft;
  }
  if (out) *out = r2;
  return true;
}

void Motion::keep() {
  if (!ready()) return;
  p->newest = p->incoming;
  p->incoming = (p->incoming + 1) % kSlots;
}

VkImage Motion::render(int a, int b, Mode mode, float t, double* gpuMs, std::string* err, VkImageLayout layout) {
  Impl& m = *p;
  if (!ready() || a < 0 || a >= kSlots || !m.slots[a].picInit) {
    if (err) *err = "nothing to draw yet";
    return VK_NULL_HANDLE;
  }
  bool pair = b >= 0 && b < kSlots && m.slots[b].picInit && m.slots[b].ref == a;
  if ((mode == Between || mode == Ahead || mode == Vectors) && !pair) {
    // The two aren't a measured pair (shouldn't happen): show the nearer one whole.
    if (b >= 0 && b < kSlots && m.slots[b].picInit && (mode == Ahead || t >= 0.5f)) a = b;
    mode = Copy;
  }
  if (mode == Blend && !(b >= 0 && b < kSlots && m.slots[b].picInit)) mode = Copy;
  int bb = mode == Copy ? a : b;
  Impl::Slot& A = m.slots[a];
  Impl::Slot& B = m.slots[bb];
  int oi = m.nextOut;
  Img& o = m.out[oi];
  if (!m.begin()) {
    if (err) *err = "vkBeginCommandBuffer failed";
    return VK_NULL_HANDLE;
  }
  m.layout(o.img, m.outLayout[oi], VK_IMAGE_LAYOUT_GENERAL);
  RenderPC pc{};
  pc.full[0] = float(m.w);
  pc.full[1] = float(m.h);
  pc.blockPx[0] = kBlock * m.texelX(m.finest());
  pc.blockPx[1] = kBlock * m.texelY(m.finest());
  pc.t = t;
  pc.mode = int32_t(mode);
  pc.e0 = m.tune.e0;
  pc.e1 = m.tune.e1;
  pc.zeroBias = m.tune.zeroBias;
  pc.cornerBias = m.tune.cornerBias;
  pc.aheadStill = m.tune.aheadStill;
  VkDescriptorSet ds = m.set({{0, A.pic.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_NULL_HANDLE},
                              {1, B.pic.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_NULL_HANDLE},
                              {2, A.lum[0].view, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE},
                              {3, B.lum[0].view, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE},
                              {4, A.lum[1].view, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE},
                              {5, B.lum[1].view, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE},
                              {6, mode == Copy || mode == Blend ? m.dummy.view : B.field.view, VK_IMAGE_LAYOUT_GENERAL,
                               VK_NULL_HANDLE},
                              {8, o.view, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE}});
  m.dispatch(m.render, ds, &pc, sizeof pc, up(m.w, 2), up(m.h, 2));  // a thread per 2x2 pixels
  m.layout(o.img, VK_IMAGE_LAYOUT_GENERAL, layout);
  if (!m.finish(gpuMs, err)) return VK_NULL_HANDLE;
  m.outLayout[oi] = layout;
  m.nextOut = (oi + 1) % kOut;
  return o.img;
}

VkImageView Motion::viewOf(VkImage img) const {
  for (const Img& o : p->out)
    if (o.img == img) return o.view;
  return VK_NULL_HANDLE;
}

bool Motion::readback(VkImage img, uint8_t* rgba, std::string* err) {
  Impl& m = *p;
  if (!ready()) return false;
  if (!m.readback.buf && !m.makeBuf(m.readback, VkDeviceSize(m.w) * m.h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
    if (err) *err = "out of memory for the readback buffer";
    return false;
  }
  int oi = -1;
  for (int i = 0; i < kOut; ++i)
    if (m.out[i].img == img) oi = i;
  if (oi < 0 || m.outLayout[oi] == VK_IMAGE_LAYOUT_UNDEFINED) {
    if (err) *err = "not an image render() returned";
    return false;
  }
  if (!m.begin()) return false;
  m.layout(img, m.outLayout[oi], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
  VkBufferImageCopy r{};
  r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  r.imageExtent = {m.w, m.h, 1};
  vkCmdCopyImageToBuffer(m.cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m.readback.buf, 1, &r);
  m.layout(img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m.outLayout[oi]);
  if (!m.finish(nullptr, err)) return false;
  memcpy(rgba, m.readback.mapped, size_t(m.w) * m.h * 4);
  return true;
}

// ---------------------------------------------------------------- a device of its own, for tests

bool makeHeadless(Device* d, std::string* name, std::string* err, bool* software) {
  auto fail = [&](const std::string& e) {
    if (err) *err = e;
    destroyHeadless(*d);
    return false;
  };
  *d = Device{};
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "FrameGrab";
  app.apiVersion = VK_API_VERSION_1_1;
  VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ii.pApplicationInfo = &app;
  if (vkCreateInstance(&ii, nullptr, &d->instance) != VK_SUCCESS) return fail("vkCreateInstance failed");
  uint32_t n = 0;
  vkEnumeratePhysicalDevices(d->instance, &n, nullptr);
  std::vector<VkPhysicalDevice> pds(n);
  vkEnumeratePhysicalDevices(d->instance, &n, pds.data());
  if (pds.empty()) return fail("no Vulkan device");
  d->physical = pds[0];
  for (VkPhysicalDevice pd : pds) {
    VkPhysicalDeviceProperties pp;
    vkGetPhysicalDeviceProperties(pd, &pp);
    if (pp.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
      d->physical = pd;
      break;
    }
  }
  VkPhysicalDeviceProperties pp;
  vkGetPhysicalDeviceProperties(d->physical, &pp);
  if (name) *name = pp.deviceName;
  if (software) *software = pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
  uint32_t qc = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(d->physical, &qc, nullptr);
  std::vector<VkQueueFamilyProperties> q(qc);
  vkGetPhysicalDeviceQueueFamilyProperties(d->physical, &qc, q.data());
  bool found = false;
  for (uint32_t i = 0; i < qc && !found; ++i)
    if ((q[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && (q[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
      d->family = i;
      found = true;
    }
  if (!found) return fail("no queue that can compute");
  float prio = 1.0f;
  VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qi.queueFamilyIndex = d->family;
  qi.queueCount = 1;
  qi.pQueuePriorities = &prio;
  VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  di.queueCreateInfoCount = 1;
  di.pQueueCreateInfos = &qi;
  if (vkCreateDevice(d->physical, &di, nullptr, &d->device) != VK_SUCCESS) return fail("vkCreateDevice failed");
  vkGetDeviceQueue(d->device, d->family, 0, &d->queue);
  return true;
}

void destroyHeadless(Device& d) {
  if (d.device) {
    vkDeviceWaitIdle(d.device);
    vkDestroyDevice(d.device, nullptr);
  }
  if (d.instance) vkDestroyInstance(d.instance, nullptr);
  d = Device{};
}

}  // namespace gpu
