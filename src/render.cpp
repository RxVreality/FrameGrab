#include "render.h"

#include <SDL.h>
#include <SDL_vulkan.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

#include "app.h"
#include "present_frag.h"  // built from src/shaders by glslangValidator (see CMakeLists.txt)
#include "present_vert.h"
#include "vksharpen.h"

namespace gpu {

namespace {
constexpr int kFrames = 2;  // pictures in flight: one being drawn while the next is prepared

struct Buffer {
  VkBuffer buf = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  void* mapped = nullptr;
  VkDeviceSize size = 0;
};

struct Image {
  VkImage img = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  uint32_t w = 0, h = 0;
  VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

struct Push {
  float box[4];
  float uiOn;
};
}  // namespace

struct Renderer::Impl {
  SDL_Window* win = nullptr;
  Device d;
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  VkPhysicalDeviceMemoryProperties mem{};

  VkSwapchainKHR swap = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_UNDEFINED;
  VkExtent2D extent{};
  VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
  std::vector<VkImage> images;
  std::vector<VkImageView> views;
  std::vector<VkFramebuffer> fbs;
  std::vector<VkSemaphore> drawn;  // one per swapchain image: "drawing finished, show it"
  bool stale = false;              // the window changed: make a new swapchain before the next present

  VkRenderPass pass = VK_NULL_HANDLE;
  VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkPipeline pipe = VK_NULL_HANDLE;
  VkDescriptorPool pool = VK_NULL_HANDLE;
  VkSampler sampler = VK_NULL_HANDLE;
  VkCommandPool cmdPool = VK_NULL_HANDLE;

  struct Frame {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    Buffer video, layer;  // upload memory for this frame
    bool videoPending = false, layerPending = false;
    bool sharpTimed = false;  // this frame's commands sharpened the video, with a stopwatch in slot (frame index)
    uint32_t vw = 0, vh = 0, lw = 0, lh = 0;
  };
  Frame f[kFrames];
  int cur = 0;

  Image video, layer, blank;
  bool haveVideo = false, layerOn = false;
  VkImageView shown = VK_NULL_HANDLE;   // showImage(): drawn in place of the video
  bool steady = false, mailboxOk = false;

  // Sharpening: r.video -> sharp (same size), which is then drawn instead of r.video.
  std::unique_ptr<SharpenPass> sharpen{new SharpenPass};  // a pointer: shutdown() resets Impl by assignment
  std::string sharpenWhy;           // why it can't run, when it can't
  fx::Sharpen sharpenWant;          // from the settings
  fx::Sharpen sharpenDone;          // what sharp holds now; off = nothing usable
  Image sharp;
  SharpenPass::Binding sharpBind;  // r.video -> sharp, made again when either image is
  double sharpenMs = -1;

  static bool same(fx::Sharpen a, fx::Sharpen b) { return a.amount == b.amount && a.noiseGuard == b.noiseGuard; }

  // The sharpened image and the pass's descriptors, matching r.video. Only called with nothing in flight using them.
  bool readySharp() {
    if (sharp.img && sharp.w == video.w && sharp.h == video.h && sharpBind.ok()) return true;
    sharpen->release(sharpBind);
    freeImage(sharp);
    if (!makeImage(sharp, video.w, video.h)) return false;
    return sharpen->bindImage(video.img, sharp.img, &sharpBind);
  }

  // ---------------------------------------------------------------- memory helpers

  int memType(uint32_t bits, VkMemoryPropertyFlags want) const {
    for (uint32_t i = 0; i < mem.memoryTypeCount; ++i)
      if ((bits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & want) == want) return int(i);
    return -1;
  }

  bool makeBuffer(Buffer& b, VkDeviceSize size) {
    VkBufferCreateInfo bc{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bc.size = size;
    // STORAGE_BUFFER too, so a GPU step can read the upload straight from here.
    bc.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (vkCreateBuffer(d.device, &bc, nullptr, &b.buf) != VK_SUCCESS) return false;
    VkMemoryRequirements r;
    vkGetBufferMemoryRequirements(d.device, b.buf, &r);
    // May be uncached on the Frame: the converter and the JPEG decoder only ever write it, row after row.
    int t = memType(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = r.size;
    ai.memoryTypeIndex = uint32_t(t);
    if (t < 0 || vkAllocateMemory(d.device, &ai, nullptr, &b.mem) != VK_SUCCESS) return false;
    vkBindBufferMemory(d.device, b.buf, b.mem, 0);
    b.size = size;
    return vkMapMemory(d.device, b.mem, 0, VK_WHOLE_SIZE, 0, &b.mapped) == VK_SUCCESS;
  }

  void freeBuffer(Buffer& b) {
    if (b.mapped) vkUnmapMemory(d.device, b.mem);
    if (b.buf) vkDestroyBuffer(d.device, b.buf, nullptr);
    if (b.mem) vkFreeMemory(d.device, b.mem, nullptr);
    b = Buffer{};
  }

  bool makeImage(Image& im, uint32_t w, uint32_t h) {
    VkImageCreateInfo ic{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ic.imageType = VK_IMAGE_TYPE_2D;
    ic.format = VK_FORMAT_R8G8B8A8_UNORM;
    ic.extent = {w, h, 1};
    ic.mipLevels = 1;
    ic.arrayLayers = 1;
    ic.samples = VK_SAMPLE_COUNT_1_BIT;
    ic.tiling = VK_IMAGE_TILING_OPTIMAL;
    // STORAGE so GPU steps (sharpening) can work on it in place.
    ic.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    ic.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(d.device, &ic, nullptr, &im.img) != VK_SUCCESS) return false;
    VkMemoryRequirements r;
    vkGetImageMemoryRequirements(d.device, im.img, &r);
    int t = memType(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t < 0) t = memType(r.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = r.size;
    ai.memoryTypeIndex = uint32_t(t);
    if (t < 0 || vkAllocateMemory(d.device, &ai, nullptr, &im.mem) != VK_SUCCESS) return false;
    vkBindImageMemory(d.device, im.img, im.mem, 0);
    VkImageViewCreateInfo vc{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vc.image = im.img;
    vc.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vc.format = VK_FORMAT_R8G8B8A8_UNORM;
    vc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(d.device, &vc, nullptr, &im.view) != VK_SUCCESS) return false;
    im.w = w;
    im.h = h;
    im.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return true;
  }

  void freeImage(Image& im) {
    if (im.view) vkDestroyImageView(d.device, im.view, nullptr);
    if (im.img) vkDestroyImage(d.device, im.img, nullptr);
    if (im.mem) vkFreeMemory(d.device, im.mem, nullptr);
    im = Image{};
  }

  void barrier(VkCommandBuffer c, Image& im, VkImageLayout to, VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
               VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = srcAccess;
    b.dstAccessMask = dstAccess;
    b.oldLayout = im.layout;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = im.img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(c, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
    im.layout = to;
  }

  // Upload memory -> image, leaving it ready to be sampled. The first barrier also waits for any earlier present
  // still sampling the image, since everything runs on one queue in order.
  void upload(VkCommandBuffer c, const Buffer& from, Image& to) {
    barrier(c, to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy r{};
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {to.w, to.h, 1};
    vkCmdCopyBufferToImage(c, from.buf, to.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    barrier(c, to, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT);
  }

  // ---------------------------------------------------------------- swapchain

  void dropSwapchainParts() {
    for (auto fb : fbs) vkDestroyFramebuffer(d.device, fb, nullptr);
    for (auto v : views) vkDestroyImageView(d.device, v, nullptr);
    for (auto s : drawn) vkDestroySemaphore(d.device, s, nullptr);
    fbs.clear();
    views.clear();
    drawn.clear();
    images.clear();
  }

  bool makeSwapchain(std::string* err) {
    vkDeviceWaitIdle(d.device);
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(d.physical, surface, &caps);
    int dw = 0, dh = 0;
    SDL_Vulkan_GetDrawableSize(win, &dw, &dh);
    VkExtent2D e = caps.currentExtent;
    if (e.width == 0xFFFFFFFFu) e = {uint32_t(std::max(dw, 1)), uint32_t(std::max(dh, 1))};
    e.width = std::clamp(e.width, caps.minImageExtent.width, std::max(caps.minImageExtent.width, caps.maxImageExtent.width));
    e.height =
        std::clamp(e.height, caps.minImageExtent.height, std::max(caps.minImageExtent.height, caps.maxImageExtent.height));
    if (e.width == 0 || e.height == 0) return false;  // minimised

    if (format == VK_FORMAT_UNDEFINED) {
      uint32_t n = 0;
      vkGetPhysicalDeviceSurfaceFormatsKHR(d.physical, surface, &n, nullptr);
      std::vector<VkSurfaceFormatKHR> fs(n);
      vkGetPhysicalDeviceSurfaceFormatsKHR(d.physical, surface, &n, fs.data());
      if (fs.empty()) {
        if (err) *err = "the window offers no picture formats";
        return false;
      }
      // Plain UNORM: the video's bytes go to the screen as they are, no extra sRGB conversion.
      format = fs[0].format;
      for (auto& f : fs)
        if ((f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) &&
            f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
          format = f.format;
      // Lowest delay that still never tears: MAILBOX shows the newest picture at the next refresh; FIFO is the fallback.
      uint32_t m = 0;
      vkGetPhysicalDeviceSurfacePresentModesKHR(d.physical, surface, &m, nullptr);
      std::vector<VkPresentModeKHR> ms(m);
      vkGetPhysicalDeviceSurfacePresentModesKHR(d.physical, surface, &m, ms.data());
      for (auto pm : ms)
        if (pm == VK_PRESENT_MODE_MAILBOX_KHR) mailboxOk = true;
    }
    presentMode = mailboxOk && !steady ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR;

    VkSwapchainCreateInfoKHR sc{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    sc.surface = surface;
    sc.minImageCount = caps.minImageCount + 1;
    if (caps.maxImageCount && sc.minImageCount > caps.maxImageCount) sc.minImageCount = caps.maxImageCount;
    sc.imageFormat = format;
    sc.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    sc.imageExtent = e;
    sc.imageArrayLayers = 1;
    sc.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sc.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sc.preTransform = caps.currentTransform;
    sc.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR))
      for (VkCompositeAlphaFlagBitsKHR a : {VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                                            VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR})
        if (caps.supportedCompositeAlpha & a) {
          sc.compositeAlpha = a;
          break;
        }
    sc.presentMode = presentMode;
    sc.clipped = VK_TRUE;
    sc.oldSwapchain = swap;
    VkSwapchainKHR next = VK_NULL_HANDLE;
    if (vkCreateSwapchainKHR(d.device, &sc, nullptr, &next) != VK_SUCCESS) {
      if (err) *err = "vkCreateSwapchainKHR failed";
      return false;
    }
    dropSwapchainParts();
    if (swap) vkDestroySwapchainKHR(d.device, swap, nullptr);
    swap = next;
    extent = e;

    uint32_t n = 0;
    vkGetSwapchainImagesKHR(d.device, swap, &n, nullptr);
    images.resize(n);
    vkGetSwapchainImagesKHR(d.device, swap, &n, images.data());

    if (!pass && !makePipeline(err)) return false;
    for (VkImage im : images) {
      VkImageViewCreateInfo vc{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      vc.image = im;
      vc.viewType = VK_IMAGE_VIEW_TYPE_2D;
      vc.format = format;
      vc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      VkImageView v;
      vkCreateImageView(d.device, &vc, nullptr, &v);
      views.push_back(v);
      VkFramebufferCreateInfo fc{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
      fc.renderPass = pass;
      fc.attachmentCount = 1;
      fc.pAttachments = &v;
      fc.width = e.width;
      fc.height = e.height;
      fc.layers = 1;
      VkFramebuffer fb;
      vkCreateFramebuffer(d.device, &fc, nullptr, &fb);
      fbs.push_back(fb);
      VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      VkSemaphore s;
      vkCreateSemaphore(d.device, &si, nullptr, &s);
      drawn.push_back(s);
    }
    stale = false;
    app::logf("window: %ux%u, %u pictures, %s", e.width, e.height, n,
              presentMode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox" : "fifo");
    return true;
  }

  // ---------------------------------------------------------------- the one draw

  bool makeShader(const uint32_t* code, size_t bytes, VkShaderModule* out) {
    VkShaderModuleCreateInfo mc{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mc.codeSize = bytes;
    mc.pCode = code;
    return vkCreateShaderModule(d.device, &mc, nullptr, out) == VK_SUCCESS;
  }

  bool makePipeline(std::string* err) {
    VkAttachmentDescription a{};
    a.format = format;
    a.samples = VK_SAMPLE_COUNT_1_BIT;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;  // every pixel is drawn
    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    a.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rp.attachmentCount = 1;
    rp.pAttachments = &a;
    rp.subpassCount = 1;
    rp.pSubpasses = &sub;
    rp.dependencyCount = 1;
    rp.pDependencies = &dep;
    if (vkCreateRenderPass(d.device, &rp, nullptr, &pass) != VK_SUCCESS) {
      if (err) *err = "vkCreateRenderPass failed";
      return false;
    }

    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    if (!makeShader(present_vert_spv, sizeof present_vert_spv, &vs) ||
        !makeShader(present_frag_spv, sizeof present_frag_spv, &fs)) {
      if (err) *err = "the shaders wouldn't load";
      return false;
    }
    VkPipelineShaderStageCreateInfo st[2]{};
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = vs;
    st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = fs;
    st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;

    VkDescriptorSetLayoutBinding bind[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
      bind[i].binding = i;
      bind[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      bind[i].descriptorCount = 1;
      bind[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dl.bindingCount = 2;
    dl.pBindings = bind;
    vkCreateDescriptorSetLayout(d.device, &dl, nullptr, &dsl);
    VkPushConstantRange pr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &dsl;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &pr;
    vkCreatePipelineLayout(d.device, &pl, nullptr, &layout);

    VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gp.stageCount = 2;
    gp.pStages = st;
    gp.pVertexInputState = &vi;
    gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vp;
    gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms;
    gp.pColorBlendState = &cb;
    gp.pDynamicState = &ds;
    gp.layout = layout;
    gp.renderPass = pass;
    VkResult r = vkCreateGraphicsPipelines(d.device, VK_NULL_HANDLE, 1, &gp, nullptr, &pipe);
    vkDestroyShaderModule(d.device, vs, nullptr);
    vkDestroyShaderModule(d.device, fs, nullptr);
    if (r != VK_SUCCESS) {
      if (err) *err = "vkCreateGraphicsPipelines failed";
      return false;
    }

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0;
    vkCreateSampler(d.device, &sci, nullptr, &sampler);

    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * kFrames};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.maxSets = kFrames;
    dp.poolSizeCount = 1;
    dp.pPoolSizes = &ps;
    vkCreateDescriptorPool(d.device, &dp, nullptr, &pool);
    for (auto& fr : f) {
      VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      da.descriptorPool = pool;
      da.descriptorSetCount = 1;
      da.pSetLayouts = &dsl;
      vkAllocateDescriptorSets(d.device, &da, &fr.set);
    }
    return true;
  }

  // A 1x1 transparent black picture for "no video yet" and "no settings layer".
  bool makeBlank() {
    if (!makeImage(blank, 1, 1)) return false;
    VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ca.commandPool = cmdPool;
    ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ca.commandBufferCount = 1;
    VkCommandBuffer c;
    vkAllocateCommandBuffers(d.device, &ca, &c);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(c, &bi);
    barrier(c, blank, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkClearColorValue clear{};
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(c, blank.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
    barrier(c, blank, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    vkEndCommandBuffer(c);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &c;
    vkQueueSubmit(d.queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(d.queue);
    vkFreeCommandBuffers(d.device, cmdPool, 1, &c);
    return true;
  }

  void waitFrame(Frame& fr) { vkWaitForFences(d.device, 1, &fr.fence, VK_TRUE, 2000000000ull); }

  bool ensureBuffer(Buffer& b, VkDeviceSize size) {
    if (b.size >= size) return true;
    freeBuffer(b);
    return makeBuffer(b, size);
  }
};

Renderer::Renderer() : p(new Impl) {}
Renderer::~Renderer() {
  shutdown();
  delete p;
}

const Device& Renderer::device() const { return p->d; }

void Renderer::showImage(VkImageView view) { p->shown = view; }

void Renderer::setSteady(bool on) {
  if (on == p->steady) return;
  p->steady = on;
  if (p->mailboxOk) p->stale = true;  // a new swapchain with the other present mode, before the next present
}
uint32_t Renderer::width() const { return p->extent.width; }
uint32_t Renderer::height() const { return p->extent.height; }
const char* Renderer::presentModeName() const {
  return p->presentMode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox" : "fifo";
}

bool Renderer::init(SDL_Window* window, std::string* info) {
  auto fail = [&](const std::string& e) {
    if (info) *info = e;
    shutdown();
    return false;
  };
  p->win = window;
  unsigned n = 0;
  if (!SDL_Vulkan_GetInstanceExtensions(window, &n, nullptr)) return fail(std::string("SDL: ") + SDL_GetError());
  std::vector<const char*> ext(n);
  SDL_Vulkan_GetInstanceExtensions(window, &n, ext.data());
  VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  ai.pApplicationName = "FrameGrab";
  ai.apiVersion = VK_API_VERSION_1_1;
  VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ii.pApplicationInfo = &ai;
  ii.enabledExtensionCount = n;
  ii.ppEnabledExtensionNames = ext.data();
  if (vkCreateInstance(&ii, nullptr, &p->d.instance) != VK_SUCCESS) return fail("vkCreateInstance failed");
  if (!SDL_Vulkan_CreateSurface(window, p->d.instance, &p->surface))
    return fail(std::string("no window surface: ") + SDL_GetError());

  // A GPU that can draw into this window. A real one before a software one (lavapipe, on the build machine).
  uint32_t c = 0;
  vkEnumeratePhysicalDevices(p->d.instance, &c, nullptr);
  std::vector<VkPhysicalDevice> pds(c);
  vkEnumeratePhysicalDevices(p->d.instance, &c, pds.data());
  int bestScore = -1;
  for (auto pd : pds) {
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qs(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qs.data());
    for (uint32_t q = 0; q < qn; ++q) {
      VkBool32 present = VK_FALSE;
      vkGetPhysicalDeviceSurfaceSupportKHR(pd, q, p->surface, &present);
      if (!(qs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !(qs[q].queueFlags & VK_QUEUE_COMPUTE_BIT) || !present)
        continue;
      VkPhysicalDeviceProperties pp;
      vkGetPhysicalDeviceProperties(pd, &pp);
      int score = pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? 0 : 1;
      if (score > bestScore) {
        bestScore = score;
        p->d.physical = pd;
        p->d.family = q;
      }
      break;
    }
  }
  if (!p->d.physical) return fail("no GPU can draw into this window");
  VkPhysicalDeviceProperties props;
  vkGetPhysicalDeviceProperties(p->d.physical, &props);
  vkGetPhysicalDeviceMemoryProperties(p->d.physical, &p->mem);

  float prio = 1.0f;
  VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qi.queueFamilyIndex = p->d.family;
  qi.queueCount = 1;
  qi.pQueuePriorities = &prio;
  const char* devExt[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
  VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  di.queueCreateInfoCount = 1;
  di.pQueueCreateInfos = &qi;
  di.enabledExtensionCount = 1;
  di.ppEnabledExtensionNames = devExt;
  if (vkCreateDevice(p->d.physical, &di, nullptr, &p->d.device) != VK_SUCCESS) return fail("vkCreateDevice failed");
  vkGetDeviceQueue(p->d.device, p->d.family, 0, &p->d.queue);

  VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pc.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pc.queueFamilyIndex = p->d.family;
  vkCreateCommandPool(p->d.device, &pc, nullptr, &p->cmdPool);
  for (auto& fr : p->f) {
    VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ca.commandPool = p->cmdPool;
    ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ca.commandBufferCount = 1;
    vkAllocateCommandBuffers(p->d.device, &ca, &fr.cmd);
    VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fc.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    vkCreateFence(p->d.device, &fc, nullptr, &fr.fence);
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    vkCreateSemaphore(p->d.device, &si, nullptr, &fr.acquired);
  }
  std::string err;
  if (!p->makeSwapchain(&err)) return fail(err.empty() ? "no swapchain" : err);
  if (!p->makeBlank()) return fail("couldn't make the blank picture");
  // Sharpening is extra: without it the picture still shows, just not sharpened.
  std::string why;
  if (!p->sharpen->init(p->d.physical, p->d.device, p->d.family, &why)) p->sharpenWhy = why;
  if (info) {
    *info = props.deviceName;
    *info += p->sharpen->ready() ? " (sharpening ready)" : " (no sharpening: " + p->sharpenWhy + ")";
  }
  return true;
}

void Renderer::shutdown() {
  if (p->d.device) {
    vkDeviceWaitIdle(p->d.device);
    for (auto& fr : p->f) {
      p->freeBuffer(fr.video);
      p->freeBuffer(fr.layer);
      if (fr.fence) vkDestroyFence(p->d.device, fr.fence, nullptr);
      if (fr.acquired) vkDestroySemaphore(p->d.device, fr.acquired, nullptr);
      fr = Impl::Frame{};
    }
    p->sharpen->release(p->sharpBind);
    p->sharpen->destroy();
    p->freeImage(p->sharp);
    p->freeImage(p->video);
    p->freeImage(p->layer);
    p->freeImage(p->blank);
    p->dropSwapchainParts();
    if (p->swap) vkDestroySwapchainKHR(p->d.device, p->swap, nullptr);
    if (p->pipe) vkDestroyPipeline(p->d.device, p->pipe, nullptr);
    if (p->layout) vkDestroyPipelineLayout(p->d.device, p->layout, nullptr);
    if (p->dsl) vkDestroyDescriptorSetLayout(p->d.device, p->dsl, nullptr);
    if (p->pool) vkDestroyDescriptorPool(p->d.device, p->pool, nullptr);
    if (p->sampler) vkDestroySampler(p->d.device, p->sampler, nullptr);
    if (p->pass) vkDestroyRenderPass(p->d.device, p->pass, nullptr);
    if (p->cmdPool) vkDestroyCommandPool(p->d.device, p->cmdPool, nullptr);
    vkDestroyDevice(p->d.device, nullptr);
  }
  if (p->surface) vkDestroySurfaceKHR(p->d.instance, p->surface, nullptr);
  if (p->d.instance) vkDestroyInstance(p->d.instance, nullptr);
  SDL_Window* w = p->win;
  *p = Impl{};
  p->win = w;
}

uint8_t* Renderer::beginVideo(uint32_t w, uint32_t h, size_t* stride) {
  if (!p->d.device || !w || !h) return nullptr;
  Impl::Frame& fr = p->f[p->cur];
  p->waitFrame(fr);  // its upload memory may still be being copied from
  if (!p->ensureBuffer(fr.video, VkDeviceSize(w) * h * 4)) return nullptr;
  fr.vw = w;
  fr.vh = h;
  if (stride) *stride = size_t(w) * 4;
  return static_cast<uint8_t*>(fr.video.mapped);
}

void Renderer::finishVideo() { p->f[p->cur].videoPending = true; }

void Renderer::setLayer(const uint8_t* rgba, uint32_t w, uint32_t h) {
  if (!p->d.device || !w || !h) return;
  Impl::Frame& fr = p->f[p->cur];
  p->waitFrame(fr);
  if (!p->ensureBuffer(fr.layer, VkDeviceSize(w) * h * 4)) return;
  memcpy(fr.layer.mapped, rgba, size_t(w) * h * 4);
  fr.lw = w;
  fr.lh = h;
  fr.layerPending = true;
  p->layerOn = true;
}

void Renderer::hideLayer() { p->layerOn = false; }

void Renderer::setSharpen(fx::Sharpen s) { p->sharpenWant = s; }
bool Renderer::canSharpen() const { return p->sharpen->ready(); }
double Renderer::lastSharpenMs() const { return p->sharpenMs; }

bool Renderer::present() {
  Impl& r = *p;
  if (!r.d.device) return false;
  int dw = 0, dh = 0;
  SDL_Vulkan_GetDrawableSize(r.win, &dw, &dh);
  if (r.stale || uint32_t(dw) != r.extent.width || uint32_t(dh) != r.extent.height) {
    std::string err;
    if (!r.makeSwapchain(&err)) return false;
  }
  Impl::Frame& fr = r.f[r.cur];
  r.waitFrame(fr);
  if (fr.sharpTimed) {  // this frame's last sharpening has finished: read its stopwatch
    double ms = r.sharpen->lastMs(uint32_t(r.cur));
    if (ms >= 0) r.sharpenMs = ms;
    fr.sharpTimed = false;
  }

  // New sizes need new images; nothing may be using the old ones.
  if (fr.videoPending && (r.video.w != fr.vw || r.video.h != fr.vh)) {
    vkDeviceWaitIdle(r.d.device);
    r.sharpen->release(r.sharpBind);  // it points at the old image
    r.sharpenDone = {};
    r.freeImage(r.video);
    if (!r.makeImage(r.video, fr.vw, fr.vh)) return false;
  }
  // Sharpen when there's a new picture, or the setting changed since the last one was sharpened.
  // Not while smooth motion draws its own picture: it sharpens the card frames it's given instead (gpu::Motion).
  bool sharpOn = r.sharpenWant.on() && r.sharpen->ready() && !r.shown && (r.haveVideo || fr.videoPending);
  bool sharpNow = sharpOn && (fr.videoPending || !Impl::same(r.sharpenDone, r.sharpenWant));
  if (sharpNow && !(r.sharp.img && r.sharp.w == r.video.w && r.sharp.h == r.video.h && r.sharpBind.ok())) {
    vkDeviceWaitIdle(r.d.device);
    if (!r.readySharp()) sharpNow = sharpOn = false;
  }
  if (fr.layerPending && (r.layer.w != fr.lw || r.layer.h != fr.lh)) {
    vkDeviceWaitIdle(r.d.device);
    r.freeImage(r.layer);
    if (!r.makeImage(r.layer, fr.lw, fr.lh)) return false;
  }

  uint32_t idx = 0;
  VkResult a = vkAcquireNextImageKHR(r.d.device, r.swap, 1000000000ull, fr.acquired, VK_NULL_HANDLE, &idx);
  if (a == VK_ERROR_OUT_OF_DATE_KHR) {
    r.stale = true;
    return true;
  }
  if (a != VK_SUCCESS && a != VK_SUBOPTIMAL_KHR) return a == VK_TIMEOUT;
  if (a == VK_SUBOPTIMAL_KHR) r.stale = true;

  VkCommandBuffer c = fr.cmd;
  vkResetCommandBuffer(c, 0);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(c, &bi);
  if (fr.videoPending) {
    r.upload(c, fr.video, r.video);
    r.haveVideo = true;
  }
  if (fr.layerPending) r.upload(c, fr.layer, r.layer);
  // HOOK for GPU steps on the video (sharpening, smooth motion): record them here into c, reading r.video, and draw
  // their output by pointing binding 0 below at it.
  if (sharpNow) {
    // The pass reads r.video as a storage image, which wants GENERAL. Earlier draws sampling it finish first.
    r.barrier(c, r.video, VK_IMAGE_LAYOUT_GENERAL,
              VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
              VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
              VK_ACCESS_SHADER_READ_BIT);
    r.sharpen->record(c, r.sharpBind, r.video.img, r.sharp.img, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, r.video.w, r.video.h, r.sharpenWant, uint32_t(r.cur));
    r.sharp.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    r.sharpenDone = r.sharpenWant;
    fr.sharpTimed = true;
  } else if (fr.videoPending) {
    r.sharpenDone = {};  // a new picture that wasn't sharpened: the old sharpened one is out of date
  }
  // The picture to draw: the sharpened one when it's up to date, the plain one otherwise (sampled in whatever layout
  // it was left in: SHADER_READ_ONLY after an upload, GENERAL after sharpening read it).
  bool useSharp = sharpOn && r.sharpenDone.on() && r.sharp.view;
  const Image& drawn = useSharp ? r.sharp : r.video;

  VkDescriptorImageInfo img[2]{};
  img[0] = {r.sampler, r.shown ? r.shown : (r.haveVideo ? drawn.view : r.blank.view),
            r.shown || !r.haveVideo ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : drawn.layout};
  bool layer = r.layerOn && r.layer.view;
  img[1] = {r.sampler, layer ? r.layer.view : r.blank.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkWriteDescriptorSet wr[2]{};
  for (uint32_t i = 0; i < 2; ++i) {
    wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wr[i].dstSet = fr.set;
    wr[i].dstBinding = i;
    wr[i].descriptorCount = 1;
    wr[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr[i].pImageInfo = &img[i];
  }
  vkUpdateDescriptorSets(r.d.device, 2, wr, 0, nullptr);

  VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  rb.renderPass = r.pass;
  rb.framebuffer = r.fbs[idx];
  rb.renderArea = {{0, 0}, r.extent};
  vkCmdBeginRenderPass(c, &rb, VK_SUBPASS_CONTENTS_INLINE);
  VkViewport vp{0, 0, float(r.extent.width), float(r.extent.height), 0, 1};
  VkRect2D sc{{0, 0}, r.extent};
  vkCmdSetViewport(c, 0, 1, &vp);
  vkCmdSetScissor(c, 0, 1, &sc);
  vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, r.pipe);
  vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, r.layout, 0, 1, &fr.set, 0, nullptr);
  // The video's 16:9 box: as big as fits, centred.
  Push push{};
  float W = float(r.extent.width), H = float(r.extent.height), want = 16.0f / 9.0f;
  if (W / H > want) {
    float bw = H * want / W;
    push.box[0] = (1 - bw) / 2, push.box[1] = 0, push.box[2] = (1 + bw) / 2, push.box[3] = 1;
  } else {
    float bh = W / want / H;
    push.box[0] = 0, push.box[1] = (1 - bh) / 2, push.box[2] = 1, push.box[3] = (1 + bh) / 2;
  }
  push.uiOn = layer ? 1.0f : 0.0f;
  vkCmdPushConstants(c, r.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, &push);
  vkCmdDraw(c, 3, 1, 0, 0);
  vkCmdEndRenderPass(c);
  vkEndCommandBuffer(c);

  VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.waitSemaphoreCount = 1;
  si.pWaitSemaphores = &fr.acquired;
  si.pWaitDstStageMask = &waitStage;
  si.commandBufferCount = 1;
  si.pCommandBuffers = &c;
  si.signalSemaphoreCount = 1;
  si.pSignalSemaphores = &r.drawn[idx];
  vkResetFences(r.d.device, 1, &fr.fence);
  if (vkQueueSubmit(r.d.queue, 1, &si, fr.fence) != VK_SUCCESS) return false;
  VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
  pi.waitSemaphoreCount = 1;
  pi.pWaitSemaphores = &r.drawn[idx];
  pi.swapchainCount = 1;
  pi.pSwapchains = &r.swap;
  pi.pImageIndices = &idx;
  VkResult pr = vkQueuePresentKHR(r.d.queue, &pi);
  if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR) r.stale = true;
  fr.videoPending = fr.layerPending = false;
  r.cur = (r.cur + 1) % kFrames;
  return true;
}

}  // namespace gpu
