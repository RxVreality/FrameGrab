// The GPU sharpening (src/shaders/sharpen.glsl, run by gpu::SharpenPass) on whatever Vulkan device this machine has:
// lavapipe on the build machine, the Adreno 750 on a Steam Frame. It checks both ways in (from the upload buffer, and
// from an image) give what the CPU copy gives, and that smooth motion's frames come out sharpened the same way (it
// sharpens each card frame as it takes it onto the GPU). Then it times it at 1080p, and at 4K to show
// what working on a 4K picture would cost. It needs no SteamVR and no capture card.
//
// Usage: test_sharpen [folder for pictures]
// On a Frame, from the unpacked frame-test-kit.tar.gz:  dist/test_sharpen /tmp
#include <cairo.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "capture.h"
#include "convert.h"
#include "motion.h"
#include "sharpen.h"
#include "vksharpen.h"

namespace {

int g_fail = 0;

void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_fail;
}

double nowMs() {
  using namespace std::chrono;
  return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

struct Gpu {
  VkInstance inst = VK_NULL_HANDLE;
  VkPhysicalDevice pd = VK_NULL_HANDLE;
  VkDevice dev = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t family = 0;
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkPhysicalDeviceMemoryProperties mem{};
  std::string name;

  bool init() {
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "FrameGrab test_sharpen";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ii.pApplicationInfo = &app;
    if (vkCreateInstance(&ii, nullptr, &inst) != VK_SUCCESS) return false;
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(inst, &n, nullptr);
    std::vector<VkPhysicalDevice> all(n);
    vkEnumeratePhysicalDevices(inst, &n, all.data());
    // A real GPU if there is one, the CPU one (lavapipe) if not.
    for (VkPhysicalDevice d : all) {
      VkPhysicalDeviceProperties p;
      vkGetPhysicalDeviceProperties(d, &p);
      if (!pd || p.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
        pd = d;
        name = p.deviceName;
      }
    }
    if (!pd) return false;
    vkGetPhysicalDeviceMemoryProperties(pd, &mem);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, nullptr);
    std::vector<VkQueueFamilyProperties> q(n);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, q.data());
    bool found = false;
    for (uint32_t i = 0; i < n && !found; ++i)
      if (q[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) family = i, found = true;  // the kind of queue FrameGrab uses
    if (!found) return false;
    float prio = 1;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = family;
    qi.queueCount = 1;
    qi.pQueuePriorities = &prio;
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    if (vkCreateDevice(pd, &di, nullptr, &dev) != VK_SUCCESS) return false;
    vkGetDeviceQueue(dev, family, 0, &queue);
    VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pc.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pc.queueFamilyIndex = family;
    vkCreateCommandPool(dev, &pc, nullptr, &pool);
    VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ca.commandPool = pool;
    ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ca.commandBufferCount = 1;
    vkAllocateCommandBuffers(dev, &ca, &cmd);
    VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vkCreateFence(dev, &fc, nullptr, &fence);
    return true;
  }

  int memType(uint32_t bits, VkMemoryPropertyFlags want) const {
    for (uint32_t i = 0; i < mem.memoryTypeCount; ++i)
      if ((bits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & want) == want) return int(i);
    return -1;
  }

  void begin() {
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
  }
  bool submitAndWait() {
    vkEndCommandBuffer(cmd);
    vkResetFences(dev, 1, &fence);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    if (vkQueueSubmit(queue, 1, &si, fence) != VK_SUCCESS) return false;
    return vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull) == VK_SUCCESS;
  }
};

struct Buffer {
  VkBuffer buf = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  uint8_t* map = nullptr;
  bool make(Gpu& g, VkDeviceSize size, VkBufferUsageFlags usage) {
    VkBufferCreateInfo bc{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bc.size = size;
    bc.usage = usage;
    if (vkCreateBuffer(g.dev, &bc, nullptr, &buf) != VK_SUCCESS) return false;
    VkMemoryRequirements r;
    vkGetBufferMemoryRequirements(g.dev, buf, &r);
    int t = g.memType(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = r.size;
    ai.memoryTypeIndex = uint32_t(t);
    if (t < 0 || vkAllocateMemory(g.dev, &ai, nullptr, &mem) != VK_SUCCESS) return false;
    vkBindBufferMemory(g.dev, buf, mem, 0);
    void* p = nullptr;
    vkMapMemory(g.dev, mem, 0, VK_WHOLE_SIZE, 0, &p);
    map = static_cast<uint8_t*>(p);
    return map != nullptr;
  }
  void free(Gpu& g) {
    if (map) vkUnmapMemory(g.dev, mem);
    if (buf) vkDestroyBuffer(g.dev, buf, nullptr);
    if (mem) vkFreeMemory(g.dev, mem, nullptr);
    *this = Buffer{};
  }
};

struct Image {
  VkImage img = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  bool make(Gpu& g, uint32_t w, uint32_t h, VkImageUsageFlags usage) {
    VkImageCreateInfo ic{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ic.imageType = VK_IMAGE_TYPE_2D;
    ic.format = VK_FORMAT_R8G8B8A8_UNORM;
    ic.extent = {w, h, 1};
    ic.mipLevels = ic.arrayLayers = 1;
    ic.samples = VK_SAMPLE_COUNT_1_BIT;
    ic.tiling = VK_IMAGE_TILING_OPTIMAL;
    ic.usage = usage;
    ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(g.dev, &ic, nullptr, &img) != VK_SUCCESS) return false;
    VkMemoryRequirements r;
    vkGetImageMemoryRequirements(g.dev, img, &r);
    int t = g.memType(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t < 0) t = g.memType(r.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = r.size;
    ai.memoryTypeIndex = uint32_t(t);
    if (t < 0 || vkAllocateMemory(g.dev, &ai, nullptr, &mem) != VK_SUCCESS) return false;
    vkBindImageMemory(g.dev, img, mem, 0);
    return true;
  }
  void free(Gpu& g) {
    if (img) vkDestroyImage(g.dev, img, nullptr);
    if (mem) vkFreeMemory(g.dev, mem, nullptr);
    *this = Image{};
  }
};

void barrier(VkCommandBuffer cmd, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags src,
             VkAccessFlags dst, VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  b.oldLayout = from;
  b.newLayout = to;
  b.srcAccessMask = src;
  b.dstAccessMask = dst;
  vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

// dst image (TRANSFER_SRC_OPTIMAL) -> readback buffer, visible to the CPU after the fence.
void readBack(Gpu& g, VkImage img, Buffer& rb, uint32_t w, uint32_t h) {
  VkBufferImageCopy r{};
  r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  r.imageExtent = {w, h, 1};
  vkCmdCopyImageToBuffer(g.cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.buf, 1, &r);
  VkBufferMemoryBarrier bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
  bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  bb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
  bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  bb.buffer = rb.buf;
  bb.size = VK_WHOLE_SIZE;
  vkCmdPipelineBarrier(g.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &bb, 0,
                       nullptr);
}

// How far the GPU's picture is from the CPU's: the biggest difference in any channel, and how many differ by more
// than one step (rounding can put the two a step apart).
void compare(const uint8_t* gpu, const std::vector<uint8_t>& cpu, int* worst, size_t* overOne) {
  *worst = 0;
  *overOne = 0;
  for (size_t i = 0; i < cpu.size(); ++i) {
    int d = std::abs(int(gpu[i]) - int(cpu[i]));
    *worst = std::max(*worst, d);
    if (d > 1) ++*overOne;
  }
}

bool savePng(const std::string& path, const uint8_t* rgba, uint32_t w, uint32_t h) {
  cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, int(w), int(h));
  cairo_surface_flush(s);
  uint8_t* d = cairo_image_surface_get_data(s);
  int stride = cairo_image_surface_get_stride(s);
  for (uint32_t y = 0; y < h; ++y)
    for (uint32_t x = 0; x < w; ++x) {
      const uint8_t* p = rgba + (size_t(y) * w + x) * 4;
      uint8_t* q = d + size_t(y) * stride + x * 4;
      q[0] = p[2], q[1] = p[1], q[2] = p[0], q[3] = 255;
    }
  cairo_surface_mark_dirty(s);
  bool ok = cairo_surface_write_to_png(s, path.c_str()) == CAIRO_STATUS_SUCCESS;
  cairo_surface_destroy(s);
  return ok;
}

// One frame of the built-in test picture as RGBA, through the real converter, with a strip of noise along the bottom
// (MJPEG-like speckle, so the noise guard has something to do) and a colour ramp.
std::vector<uint8_t> testFrame(uint32_t* w, uint32_t* h) {
  cap::DeviceInfo d = cap::testDevice();
  std::string err;
  auto src = cap::openSource(d, &err);
  cap::Mailbox box;
  cap::Mode m = cap::pickMode(d.modes);
  *w = m.w;
  *h = m.h;
  std::vector<uint8_t> rgba(size_t(m.w) * m.h * 4);
  if (!src || !src->start(m, &box, &err)) return {};
  cap::Mailbox::Frame* f = nullptr;
  for (int i = 0; i < 50 && !(box.waitFor(std::chrono::milliseconds(100)) && box.take(f)); ++i) {
  }
  if (!f) return {};
  cap::Converter conv;
  bool ok = conv.toRGBA(f->mode.fmt, f->data.data(), f->len, m.w, m.h, rgba.data(), m.w * 4, f->matrix, f->range, &err);
  box.release();
  src->stop();
  if (!ok) return {};
  uint32_t seed = 12345;
  for (uint32_t y = m.h - 60; y < m.h; ++y)
    for (uint32_t x = 0; x < m.w; ++x) {
      uint8_t* p = &rgba[(size_t(y) * m.w + x) * 4];
      seed = seed * 1664525u + 1013904223u;
      int n = int((seed >> 24) % 41) - 20;
      p[0] = uint8_t(std::clamp(int(x * 255 / m.w) + n, 0, 255));
      p[1] = uint8_t(std::clamp(128 + n, 0, 255));
      p[2] = uint8_t(std::clamp(255 - int(x * 255 / m.w) + n, 0, 255));
    }
  return rgba;
}

}  // namespace

int main(int argc, char** argv) {
  std::string dir = argc > 1 ? argv[1] : "";
  Gpu g;
  if (!g.init()) {
    printf("FAIL no Vulkan device to run on\n");
    return 1;
  }
  printf("GPU: %s\n", g.name.c_str());
  check(gpu::SharpenPass::supported(g.pd), "the GPU can write RGBA8 storage images");
  gpu::SharpenPass pass;
  std::string why;
  bool ready = pass.init(g.pd, g.dev, g.family, &why);
  check(ready, ("the sharpening pipelines build" + (ready ? std::string() : ": " + why)).c_str());
  if (!ready) return 1;

  uint32_t w = 0, h = 0;
  std::vector<uint8_t> pic = testFrame(&w, &h);
  check(!pic.empty(), "the test picture converts");
  if (pic.empty()) return 1;
  const VkDeviceSize bytes = VkDeviceSize(w) * h * 4;

  Buffer up, rb;
  Image a, b;
  bool made = up.make(g, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT) &&
              rb.make(g, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT) &&
              a.make(g, w, h, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
              b.make(g, w, h,
                     VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
  check(made, "buffers and images for a 1080p frame");
  if (!made) return 1;
  memcpy(up.map, pic.data(), bytes);

  gpu::SharpenPass::Binding fromBuf, fromImg;
  check(pass.bindBuffer(up.buf, b.img, &fromBuf), "bind: upload buffer -> image");
  check(pass.bindImage(a.img, b.img, &fromImg), "bind: image -> image");

  // ------------------------------------------------ the GPU gives what the CPU gives
  std::vector<uint8_t> cpu(bytes);
  char line[512];
  for (int lv = 1; lv < fx::kSharpenLevels; ++lv) {
    fx::Sharpen s = fx::sharpenFor(lv);
    fx::sharpenCpu(pic.data(), cpu.data(), w, h, s);
    for (int way = 0; way < 2; ++way) {
      memset(rb.map, 0, bytes);
      g.begin();
      if (way == 0) {
        pass.record(g.cmd, fromBuf, VK_NULL_HANDLE, b.img, VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, w, h, s);
      } else {
        // The smooth-motion path's way: the frame is in an image first.
        barrier(g.cmd, a.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy r{};
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.imageExtent = {w, h, 1};
        vkCmdCopyBufferToImage(g.cmd, up.buf, a.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        barrier(g.cmd, a.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        pass.record(g.cmd, fromImg, a.img, b.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, w,
                    h, s);
      }
      readBack(g, b.img, rb, w, h);
      bool ran = g.submitAndWait();
      int worst = 0;
      size_t overOne = 0;
      compare(rb.map, cpu, &worst, &overOne);
      snprintf(line, sizeof line, "%s from the %s: GPU matches the CPU (biggest difference %d, %zu values off by more than 1)",
               fx::sharpenName(lv), way == 0 ? "upload buffer" : "image", worst, overOne);
      check(ran && worst <= 2 && overOne * 10000 < cpu.size(), line);
      if (!dir.empty() && way == 0 && lv == fx::kSharpenDefault)
        savePng(dir + "/gpu-sharpen-" + fx::sharpenKey(lv) + ".png", rb.map, w, h);
    }
  }
  if (!dir.empty()) savePng(dir + "/gpu-sharpen-off.png", pic.data(), w, h);

  // ------------------------------------------------ smooth motion's way in
  // gpu::Motion sharpens each frame as push() takes it onto the GPU; drawing that frame as it is (Copy) shows it.
  {
    gpu::Device dev;
    dev.instance = g.inst, dev.physical = g.pd, dev.device = g.dev, dev.queue = g.queue, dev.family = g.family;
    gpu::Motion mo;
    std::string err;
    bool ok = mo.init(dev, w, h, &err);
    check(ok, ("smooth motion sets up on this GPU" + (ok ? std::string() : ": " + err)).c_str());
    auto pushAndShow = [&](fx::Sharpen sh, std::vector<uint8_t>* out) {
      mo.setSharpen(sh);
      size_t stride = 0;
      uint8_t* dst = mo.staging(&stride);
      for (uint32_t y = 0; y < h; ++y) memcpy(dst + y * stride, &pic[size_t(y) * w * 4], size_t(w) * 4);
      gpu::Motion::Pair pr;
      if (!mo.push(&pr, &err)) return false;
      mo.keep();
      VkImage img = mo.render(pr.slot, -1, gpu::Motion::Copy, 0, nullptr, &err);
      return img && mo.readback(img, out->data(), &err);
    };
    std::vector<uint8_t> got(bytes);
    for (int lv : {fx::kSharpenDefault, 0}) {
      fx::Sharpen sh = fx::sharpenFor(lv);
      fx::sharpenCpu(pic.data(), cpu.data(), w, h, sh);
      bool ran = ok && pushAndShow(sh, &got);
      int worst = 0;
      size_t overOne = 0;
      if (ran) compare(got.data(), cpu, &worst, &overOne);
      snprintf(line, sizeof line, "smooth motion's frame with Sharpen %s matches the CPU (biggest difference %d, %zu off by more than 1)%s%s",
               fx::sharpenName(lv), worst, overOne, ran ? "" : ": ", ran ? "" : err.c_str());
      check(ran && worst <= 2 && overOne * 10000 < cpu.size(), line);
      if (ran && lv > 0)
        printf("     smooth motion's sharpening took %.2f ms on the GPU\n", mo.lastSharpenMs());
    }
    mo.shutdown();
  }

  // ------------------------------------------------ how long it takes
  // finish() in FrameGrab waits for the GPU, so what matters is the whole submit-and-wait, with and without sharpening.
  auto timeIt = [&](uint32_t tw, uint32_t th, VkBuffer src, VkImage dst, const gpu::SharpenPass::Binding& bind,
                    double* gpuMs, double* waitSharp, double* waitCopy) {
    std::vector<double> gm, ws, wc;
    for (int i = 0; i < 60; ++i) {
      g.begin();
      pass.record(g.cmd, bind, VK_NULL_HANDLE, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, tw,
                  th, fx::sharpenFor(fx::kSharpenDefault));
      double t0 = nowMs();
      g.submitAndWait();
      ws.push_back(nowMs() - t0);
      double m = pass.lastMs();
      if (m >= 0) gm.push_back(m);
      // The plain copy FrameGrab does when sharpening is off.
      g.begin();
      barrier(g.cmd, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
              VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
      VkBufferImageCopy r{};
      r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      r.imageExtent = {tw, th, 1};
      vkCmdCopyBufferToImage(g.cmd, src, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
      barrier(g.cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
              VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
      t0 = nowMs();
      g.submitAndWait();
      wc.push_back(nowMs() - t0);
    }
    auto median = [](std::vector<double> v) {
      if (v.empty()) return -1.0;
      std::sort(v.begin(), v.end());
      return v[v.size() / 2];
    };
    *gpuMs = median(gm);
    *waitSharp = median(ws);
    *waitCopy = median(wc);
  };
  double gms, wsh, wcp;
  timeIt(w, h, up.buf, b.img, fromBuf, &gms, &wsh, &wcp);
  printf("time 1920x1080: sharpening %.2f ms on the GPU; a frame takes %.2f ms sharpened vs %.2f ms copied plain "
         "(medians of 60)\n", gms, wsh, wcp);

  // The same at 4K, for comparison: four times the pixels, before any upscaling work is even counted.
  const uint32_t W4 = w * 2, H4 = h * 2;
  Buffer up4;
  Image b4;
  if (up4.make(g, VkDeviceSize(W4) * H4 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT) &&
      b4.make(g, W4, H4, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
    for (uint32_t y = 0; y < H4; ++y)
      for (uint32_t x = 0; x < W4; ++x) memcpy(up4.map + (size_t(y) * W4 + x) * 4, &pic[(size_t(y / 2) * w + x / 2) * 4], 4);
    gpu::SharpenPass::Binding bind4;
    if (pass.bindBuffer(up4.buf, b4.img, &bind4)) {
      timeIt(W4, H4, up4.buf, b4.img, bind4, &gms, &wsh, &wcp);
      printf("time 3840x2160: sharpening %.2f ms on the GPU; a frame takes %.2f ms sharpened vs %.2f ms copied plain "
             "(medians of 60)\n", gms, wsh, wcp);
      pass.release(bind4);
    }
  }
  b4.free(g);
  up4.free(g);

  pass.release(fromBuf);
  pass.release(fromImg);
  pass.destroy();
  a.free(g);
  b.free(g);
  up.free(g);
  rb.free(g);
  vkDestroyFence(g.dev, g.fence, nullptr);
  vkDestroyCommandPool(g.dev, g.pool, nullptr);
  vkDestroyDevice(g.dev, nullptr);
  vkDestroyInstance(g.inst, nullptr);
  printf("%s\n", g_fail ? "FAILED" : "PASSED");
  return g_fail ? 1 : 0;
}
