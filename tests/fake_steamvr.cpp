// A stand-in for SteamVR's client library (vrclient.so), so the real FrameGrab program can run on a build machine with
// no headset. OpenVR's own loader finds it the way it finds the real one, so everything from the program's first line
// down is the code that ships. tests/test_frame_run.sh drives it. Built the same way as UTMTFTM's fake SteamVR.
//
// Scenario "screen" (FAKE_STEAMVR_SCENARIO): wait for the screen to be placed, look at the message it shows with no
// capture card, open the dashboard, press the source button to get the test picture, count the frames that reach the
// screen for three seconds, press Bigger, Lights and Curved and check what the program tells SteamVR, then quit.
// Results go to FAKE_STEAMVR_LOG; pictures of the textures it really sent go to FAKE_STEAMVR_SHOTS.
//
// The interfaces are C++ classes with hundreds of methods and only a few matter, so each is a vtable where every slot
// returns zero, with the needed ones filled in. Slots come from member pointers, so they follow the headers. ARM64 only.
#include <openvr.h>

#include <cairo.h>
#include <vulkan/vulkan.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

// ---------------------------------------------------------------- results
std::mutex g_logLock;
std::atomic<int> g_failures{0};

void say(const char* fmt, ...) {
  const char* path = std::getenv("FAKE_STEAMVR_LOG");
  std::lock_guard<std::mutex> lock(g_logLock);
  FILE* f = path ? fopen(path, "a") : stderr;
  if (!f) return;
  va_list a;
  va_start(a, fmt);
  vfprintf(f, fmt, a);
  va_end(a);
  fputs("\n", f);
  if (path) fclose(f);
}

void check(bool ok, const char* what, double got = 0) {
  if (!ok) ++g_failures;
  say("%s %s (%.3f)", ok ? "ok  " : "FAIL", what, got);
}

// ---------------------------------------------------------------- what the simulated headset is doing
constexpr uint64_t kDash = 1, kThumb = 2, kFirstOther = 3;

struct Overlay {
  std::string key;
  float width = 0, curvature = 0, alpha = 1, texel = 1, color[3] = {1, 1, 1};
  bool shown = false, placed = false;
  vr::HmdMatrix34_t xf{};
  uint32_t texW = 0, texH = 0;
  int uploads = 0;
};

struct World {
  std::mutex m;
  bool dashboardVisible = false, quit = false;
  std::deque<vr::VREvent_t> dashEvents;
  std::map<uint64_t, Overlay> overlays;
  std::map<std::string, uint64_t> keys;
  uint64_t next = kFirstOther;
  bool softwareGpu = false;    // the program draws on a CPU pretending to be a GPU (the build machine): too slow to time
  int probeBar = 0;            // this many more screen textures get the test picture's moving bar measured
  std::vector<double> barX;    // where its middle was in each, in pixels
  std::string wantShot;  // overlay key whose next texture gets saved under shotName
  std::string shotName;
  // The right controller, as the scenario holds it.
  std::string actionManifest;
  std::map<std::string, uint64_t> inputHandles;
  bool handValid = false, grab = false;
  float stickX = 0, stickY = 0;
  vr::HmdMatrix34_t aim{};
  int32_t priority = -1;
  int haptics = 0;
} g;

constexpr uint64_t kLeftHand = 1, kRightHand = 2;

uint64_t inputHandle(const std::string& name) {
  uint64_t& h = g.inputHandles[name];
  if (!h) h = 100 + g.inputHandles.size();
  return h;
}

std::thread g_scenario;

Overlay* byKey(const std::string& k) {
  auto it = g.keys.find(k);
  return it == g.keys.end() ? nullptr : &g.overlays[it->second];
}

// ---------------------------------------------------------------- vtables
void* zero() { return nullptr; }

struct Interface {
  void** vtable;
  void* table[256];
  Interface() {
    vtable = table;
    for (void*& f : table) f = reinterpret_cast<void*>(zero);
  }
};

// On ARM64 a pointer to a virtual member holds its byte offset into the vtable.
template <class R, class C, class... A>
size_t slotOf(R (C::*f)(A...)) {
  struct Raw {
    uintptr_t ptr;
    ptrdiff_t adj;
  };
  Raw raw;
  static_assert(sizeof f == sizeof raw, "unexpected member pointer");
  memcpy(&raw, &f, sizeof raw);
  return raw.ptr / sizeof(void*);
}
#define FILL(iface, cls, method, fn) iface.table[slotOf(&vr::cls::method)] = reinterpret_cast<void*>(fn)

Interface g_system, g_overlay, g_apps, g_input, g_other;

// ---------------------------------------------------------------- IVRSystem
void sysPoses(void*, vr::ETrackingUniverseOrigin, float, vr::TrackedDevicePose_t* poses, uint32_t count) {
  if (!count) return;
  memset(poses, 0, sizeof(vr::TrackedDevicePose_t) * count);
  // Standing at (0.3, 1.65, 0.4), turned 90 degrees to the left.
  vr::HmdMatrix34_t& m = poses[0].mDeviceToAbsoluteTracking;
  m.m[0][2] = 1, m.m[1][1] = 1, m.m[2][0] = -1;
  m.m[0][3] = 0.3f, m.m[1][3] = 1.65f, m.m[2][3] = 0.4f;
  poses[0].bPoseIsValid = true;
  poses[0].bDeviceIsConnected = true;
  poses[0].eTrackingResult = vr::TrackingResult_Running_OK;
}
bool sysPollEvent(void*, vr::VREvent_t* ev, uint32_t) {
  std::lock_guard<std::mutex> lock(g.m);
  if (!g.quit) return false;
  g.quit = false;
  memset(ev, 0, sizeof *ev);
  ev->eventType = vr::VREvent_Quit;
  return true;
}

// The simulated headset refreshes FAKE_STEAMVR_HZ times a second (90, like the Frame's home, unless set).
double hz() {
  static double v = [] {
    const char* e = std::getenv("FAKE_STEAMVR_HZ");
    double h = e ? atof(e) : 0;
    return h > 20 ? h : 90.0;
  }();
  return v;
}
const auto g_start = std::chrono::steady_clock::now();
bool sysVsync(void*, float* since, uint64_t* counter) {
  double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count();
  double T = 1.0 / hz(), n = std::floor(t / T);
  if (since) *since = float(t - n * T);
  if (counter) *counter = uint64_t(n);
  return true;
}
float sysFloat(void*, vr::TrackedDeviceIndex_t dev, vr::ETrackedDeviceProperty prop, vr::ETrackedPropertyError* err) {
  if (dev == vr::k_unTrackedDeviceIndex_Hmd && prop == vr::Prop_DisplayFrequency_Float) {
    if (err) *err = vr::TrackedProp_Success;
    return float(hz());
  }
  if (err) *err = vr::TrackedProp_UnknownProperty;
  return 0;
}

// ---------------------------------------------------------------- IVROverlay
vr::EVROverlayError ovFind(void*, const char* key, vr::VROverlayHandle_t* h) {
  std::lock_guard<std::mutex> lock(g.m);
  auto it = g.keys.find(key);
  if (it == g.keys.end()) return vr::VROverlayError_UnknownOverlay;
  *h = it->second;
  return vr::VROverlayError_None;
}
vr::EVROverlayError ovCreate(void*, const char* key, const char*, vr::VROverlayHandle_t* h) {
  std::lock_guard<std::mutex> lock(g.m);
  if (g.keys.count(key)) return vr::VROverlayError_KeyInUse;
  uint64_t id = g.next++;
  g.keys[key] = id;
  g.overlays[id].key = key;
  *h = id;
  return vr::VROverlayError_None;
}
vr::EVROverlayError ovDashboard(void*, const char* key, const char*, vr::VROverlayHandle_t* main,
                                vr::VROverlayHandle_t* thumb) {
  std::lock_guard<std::mutex> lock(g.m);
  g.keys[key] = kDash;
  g.overlays[kDash].key = key;
  g.overlays[kThumb].key = std::string(key) + ".thumb";
  *main = kDash;
  *thumb = kThumb;
  say("CreateDashboardOverlay %s", key);
  return vr::VROverlayError_None;
}
vr::EVROverlayError ovWidth(void*, vr::VROverlayHandle_t h, float w) {
  std::lock_guard<std::mutex> lock(g.m);
  g.overlays[h].width = w;
  return vr::VROverlayError_None;
}
vr::EVROverlayError ovCurve(void*, vr::VROverlayHandle_t h, float c) {
  std::lock_guard<std::mutex> lock(g.m);
  g.overlays[h].curvature = c;
  return vr::VROverlayError_None;
}
vr::EVROverlayError ovAlpha(void*, vr::VROverlayHandle_t h, float a) {
  std::lock_guard<std::mutex> lock(g.m);
  g.overlays[h].alpha = a;
  return vr::VROverlayError_None;
}
vr::EVROverlayError ovShow(void*, vr::VROverlayHandle_t h) {
  std::lock_guard<std::mutex> lock(g.m);
  g.overlays[h].shown = true;
  return vr::VROverlayError_None;
}
vr::EVROverlayError ovHide(void*, vr::VROverlayHandle_t h) {
  std::lock_guard<std::mutex> lock(g.m);
  g.overlays[h].shown = false;
  return vr::VROverlayError_None;
}
vr::EVROverlayError ovXf(void*, vr::VROverlayHandle_t h, vr::ETrackingUniverseOrigin u, const vr::HmdMatrix34_t* m) {
  std::lock_guard<std::mutex> lock(g.m);
  if (u != vr::TrackingUniverseStanding) say("FAIL an overlay placed in universe %d", int(u)), ++g_failures;
  g.overlays[h].xf = *m;
  g.overlays[h].placed = true;
  return vr::VROverlayError_None;
}
vr::EVROverlayError ovTexel(void*, vr::VROverlayHandle_t h, float a) {
  std::lock_guard<std::mutex> lock(g.m);
  g.overlays[h].texel = a;
  return vr::VROverlayError_None;
}
vr::EVROverlayError ovColor(void*, vr::VROverlayHandle_t h, float r, float gr, float b) {
  std::lock_guard<std::mutex> lock(g.m);
  Overlay& o = g.overlays[h];
  o.color[0] = r, o.color[1] = gr, o.color[2] = b;
  return vr::VROverlayError_None;
}
// Ray against a flat overlay: its quad is width wide and width * texH / texW / texel tall, in its own XY plane.
bool ovIntersect(void*, vr::VROverlayHandle_t h, const vr::VROverlayIntersectionParams_t* p,
                 vr::VROverlayIntersectionResults_t* res) {
  Overlay o;
  {
    std::lock_guard<std::mutex> lock(g.m);
    o = g.overlays[h];
  }
  if (!o.shown || !o.placed || !o.texW || o.curvature != 0) return false;
  const float* s = p->vSource.v;
  const float* d = p->vDirection.v;
  float rel[3] = {s[0] - o.xf.m[0][3], s[1] - o.xf.m[1][3], s[2] - o.xf.m[2][3]};
  float ls[3], ld[3];
  for (int c = 0; c < 3; ++c) {
    ls[c] = rel[0] * o.xf.m[0][c] + rel[1] * o.xf.m[1][c] + rel[2] * o.xf.m[2][c];
    ld[c] = d[0] * o.xf.m[0][c] + d[1] * o.xf.m[1][c] + d[2] * o.xf.m[2][c];
  }
  if (std::fabs(ld[2]) < 1e-6f) return false;
  float t = -ls[2] / ld[2];
  if (t <= 0) return false;
  float x = ls[0] + ld[0] * t, y = ls[1] + ld[1] * t;
  float hgt = o.width * float(o.texH) / float(o.texW) / o.texel;
  if (std::fabs(x) > o.width / 2 || std::fabs(y) > hgt / 2) return false;
  float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
  for (int c = 0; c < 3; ++c) res->vPoint.v[c] = s[c] + d[c] * t;
  res->fDistance = t * len;
  return true;
}
bool ovDashVisible(void*) {
  std::lock_guard<std::mutex> lock(g.m);
  return g.dashboardVisible;
}
bool ovVisible(void*, vr::VROverlayHandle_t h) {
  std::lock_guard<std::mutex> lock(g.m);
  return h == kDash ? g.dashboardVisible : g.overlays[h].shown;
}
void ovShowDashboard(void*, const char* key) {
  std::lock_guard<std::mutex> lock(g.m);
  g.dashboardVisible = true;
  say("ShowDashboard %s", key);
}
bool ovPollEvent(void*, vr::VROverlayHandle_t h, vr::VREvent_t* ev, uint32_t) {
  std::lock_guard<std::mutex> lock(g.m);
  if (h != kDash || g.dashEvents.empty()) return false;
  *ev = g.dashEvents.front();
  g.dashEvents.pop_front();
  return true;
}

// Copies the texture back out with Vulkan, the way the compositor reads it, and saves what's really in it.
void saveTexture(const vr::VRVulkanTextureData_t& t, const std::string& name) {
  const char* dir = std::getenv("FAKE_STEAMVR_SHOTS");
  if (!dir) return;
  auto dev = reinterpret_cast<VkDevice>(t.m_pDevice);
  auto queue = reinterpret_cast<VkQueue>(t.m_pQueue);
  auto pd = reinterpret_cast<VkPhysicalDevice>(t.m_pPhysicalDevice);
  const VkDeviceSize size = VkDeviceSize(t.m_nWidth) * t.m_nHeight * 4;
  VkBufferCreateInfo bc{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bc.size = size;
  bc.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  VkBuffer buf = VK_NULL_HANDLE;
  if (vkCreateBuffer(dev, &bc, nullptr, &buf) != VK_SUCCESS) return;
  VkMemoryRequirements r;
  vkGetBufferMemoryRequirements(dev, buf, &r);
  VkPhysicalDeviceMemoryProperties mem;
  vkGetPhysicalDeviceMemoryProperties(pd, &mem);
  uint32_t type = 0;
  const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  for (uint32_t i = 0; i < mem.memoryTypeCount; ++i)
    if ((r.memoryTypeBits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & want) == want) {
      type = i;
      break;
    }
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = r.size;
  ai.memoryTypeIndex = type;
  VkDeviceMemory bm = VK_NULL_HANDLE;
  vkAllocateMemory(dev, &ai, nullptr, &bm);
  vkBindBufferMemory(dev, buf, bm, 0);
  VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pc.queueFamilyIndex = t.m_nQueueFamilyIndex;
  VkCommandPool pool = VK_NULL_HANDLE;
  vkCreateCommandPool(dev, &pc, nullptr, &pool);
  VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ca.commandPool = pool;
  ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ca.commandBufferCount = 1;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  vkAllocateCommandBuffers(dev, &ca, &cmd);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  vkBeginCommandBuffer(cmd, &bi);
  VkBufferImageCopy copy{};
  copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  copy.imageExtent = {t.m_nWidth, t.m_nHeight, 1};
  vkCmdCopyImageToBuffer(cmd, reinterpret_cast<VkImage>(t.m_nImage), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &copy);
  vkEndCommandBuffer(cmd);
  VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkFence fence = VK_NULL_HANDLE;
  vkCreateFence(dev, &fc, nullptr, &fence);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  vkQueueSubmit(queue, 1, &si, fence);
  vkWaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ull);
  void* mapped = nullptr;
  vkMapMemory(dev, bm, 0, VK_WHOLE_SIZE, 0, &mapped);
  cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, int(t.m_nWidth), int(t.m_nHeight));
  cairo_surface_flush(s);
  uint8_t* dst = cairo_image_surface_get_data(s);
  const int stride = cairo_image_surface_get_stride(s);
  const uint8_t* src = static_cast<const uint8_t*>(mapped);
  for (uint32_t y = 0; y < t.m_nHeight; ++y)
    for (uint32_t x = 0; x < t.m_nWidth; ++x) {
      const uint8_t* p = src + (size_t(y) * t.m_nWidth + x) * 4;
      uint8_t* d = dst + size_t(y) * stride + x * 4;
      const unsigned a = p[3];
      d[0] = uint8_t(p[2] * a / 255), d[1] = uint8_t(p[1] * a / 255), d[2] = uint8_t(p[0] * a / 255), d[3] = uint8_t(a);
    }
  cairo_surface_mark_dirty(s);
  cairo_surface_write_to_png(s, (std::string(dir) + "/" + name + ".png").c_str());
  // Two spots of the test picture, to show it reached SteamVR the right way up and round.
  if (name.find("test-picture") != std::string::npos && t.m_nWidth == 1920) {
    const uint8_t* grey = src + (size_t(320) * 1920 + 343) * 4;
    const uint8_t* red = src + (size_t(320) * 1920 + 1373) * 4;
    check(std::abs(grey[0] - 191) < 6 && std::abs(red[0] - 191) < 6 && red[1] < 8,
          "the test picture reached SteamVR the right way up (grey bar left, red bar right)", grey[0]);
  }
  cairo_surface_destroy(s);
  say("saved %s: %ux%u", name.c_str(), t.m_nWidth, t.m_nHeight);
  vkUnmapMemory(dev, bm);
  vkDestroyFence(dev, fence, nullptr);
  vkDestroyCommandPool(dev, pool, nullptr);
  vkDestroyBuffer(dev, buf, nullptr);
  vkFreeMemory(dev, bm, nullptr);
}

// One row of a texture, read back the way the compositor would, as RGBA.
std::vector<uint8_t> readRow(const vr::VRVulkanTextureData_t& t, uint32_t row) {
  std::vector<uint8_t> out;
  auto dev = reinterpret_cast<VkDevice>(t.m_pDevice);
  auto queue = reinterpret_cast<VkQueue>(t.m_pQueue);
  auto pd = reinterpret_cast<VkPhysicalDevice>(t.m_pPhysicalDevice);
  VkBufferCreateInfo bc{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bc.size = VkDeviceSize(t.m_nWidth) * 4;
  bc.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  VkBuffer buf = VK_NULL_HANDLE;
  if (vkCreateBuffer(dev, &bc, nullptr, &buf) != VK_SUCCESS) return out;
  VkMemoryRequirements r;
  vkGetBufferMemoryRequirements(dev, buf, &r);
  VkPhysicalDeviceMemoryProperties mem;
  vkGetPhysicalDeviceMemoryProperties(pd, &mem);
  uint32_t type = 0;
  const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  for (uint32_t i = 0; i < mem.memoryTypeCount; ++i)
    if ((r.memoryTypeBits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & want) == want) {
      type = i;
      break;
    }
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = r.size;
  ai.memoryTypeIndex = type;
  VkDeviceMemory bm = VK_NULL_HANDLE;
  vkAllocateMemory(dev, &ai, nullptr, &bm);
  vkBindBufferMemory(dev, buf, bm, 0);
  VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pc.queueFamilyIndex = t.m_nQueueFamilyIndex;
  VkCommandPool pool = VK_NULL_HANDLE;
  vkCreateCommandPool(dev, &pc, nullptr, &pool);
  VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ca.commandPool = pool;
  ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ca.commandBufferCount = 1;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  vkAllocateCommandBuffers(dev, &ca, &cmd);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  vkBeginCommandBuffer(cmd, &bi);
  VkBufferImageCopy copy{};
  copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  copy.imageOffset = {0, int32_t(row), 0};
  copy.imageExtent = {t.m_nWidth, 1, 1};
  vkCmdCopyImageToBuffer(cmd, reinterpret_cast<VkImage>(t.m_nImage), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &copy);
  vkEndCommandBuffer(cmd);
  VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkFence fence = VK_NULL_HANDLE;
  vkCreateFence(dev, &fc, nullptr, &fence);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  vkQueueSubmit(queue, 1, &si, fence);
  vkWaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ull);
  void* mapped = nullptr;
  vkMapMemory(dev, bm, 0, VK_WHOLE_SIZE, 0, &mapped);
  out.assign(static_cast<uint8_t*>(mapped), static_cast<uint8_t*>(mapped) + size_t(t.m_nWidth) * 4);
  vkUnmapMemory(dev, bm);
  vkDestroyFence(dev, fence, nullptr);
  vkDestroyCommandPool(dev, pool, nullptr);
  vkDestroyBuffer(dev, buf, nullptr);
  vkFreeMemory(dev, bm, nullptr);
  return out;
}

// The middle of the test picture's moving bar (src/capture_test.cpp: white, 32 px wide, rows 730-779), or -1.
double barMiddle(const std::vector<uint8_t>& row) {
  int first = -1, last = -1;
  for (size_t x = 0; x * 4 < row.size(); ++x)
    if (row[x * 4] > 128 && row[x * 4 + 1] > 128 && row[x * 4 + 2] > 128) {
      if (first < 0) first = int(x);
      last = int(x);
    }
  return first < 0 ? -1 : (first + last) / 2.0;
}

vr::EVROverlayError ovTexture(void*, vr::VROverlayHandle_t h, const vr::Texture_t* tex) {
  if (tex->eType != vr::TextureType_Vulkan) {
    ++g_failures;
    say("FAIL a texture that isn't Vulkan");
    return vr::VROverlayError_InvalidTexture;
  }
  const auto& vk = *static_cast<const vr::VRVulkanTextureData_t*>(tex->handle);
  if (vk.m_nFormat != VK_FORMAT_R8G8B8A8_UNORM || !vk.m_nImage || !vk.m_pDevice || !vk.m_pQueue) {
    ++g_failures;
    say("FAIL a Vulkan texture with something missing");
  }
  std::string shot;
  bool probe = false;
  {
    std::lock_guard<std::mutex> lock(g.m);
    Overlay& o = g.overlays[h];
    o.texW = vk.m_nWidth;
    o.texH = vk.m_nHeight;
    ++o.uploads;
    if (!g.wantShot.empty() && o.key == g.wantShot) {
      shot = g.shotName;
      g.wantShot.clear();
    }
    probe = g.probeBar > 0 && o.key == "framegrab.screen" && vk.m_nWidth == 1920 && vk.m_nHeight == 1080;
    VkPhysicalDeviceProperties pp;
    vkGetPhysicalDeviceProperties(reinterpret_cast<VkPhysicalDevice>(vk.m_pPhysicalDevice), &pp);
    g.softwareGpu = pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
  }
  if (probe) {
    // Row 735: through the bar, above the words under it.
    double x = barMiddle(readRow(vk, 735));
    std::lock_guard<std::mutex> lock(g.m);
    g.barX.push_back(x);
    --g.probeBar;
  }
  if (!shot.empty()) saveTexture(vk, shot);
  return vr::VROverlayError_None;
}

// ---------------------------------------------------------------- IVRApplications
vr::EVRApplicationError appAdd(void*, const char* path, bool) {
  say("AddApplicationManifest %s", path);
  return vr::VRApplicationError_None;
}
vr::EVRApplicationError appRemove(void*, const char* path) {
  say("RemoveApplicationManifest %s", path);
  return vr::VRApplicationError_None;
}
const char* appErrorName(void*, vr::EVRApplicationError) { return "VRApplicationError_None"; }

// ---------------------------------------------------------------- IVRInput: one right controller
vr::EVRInputError inManifest(void*, const char* path) {
  std::lock_guard<std::mutex> lock(g.m);
  g.actionManifest = path;
  FILE* f = fopen(path, "r");
  if (!f) {
    say("FAIL the action manifest %s isn't there", path);
    ++g_failures;
    return vr::VRInputError_MismatchedActionManifest;
  }
  fclose(f);
  return vr::VRInputError_None;
}
vr::EVRInputError inHandle(void*, const char* name, uint64_t* h) {
  std::lock_guard<std::mutex> lock(g.m);
  *h = inputHandle(name);
  return vr::VRInputError_None;
}
vr::EVRInputError inSource(void*, const char* name, vr::VRInputValueHandle_t* h) {
  *h = !strcmp(name, "/user/hand/left") ? kLeftHand : (!strcmp(name, "/user/hand/right") ? kRightHand : 0);
  return vr::VRInputError_None;
}
vr::EVRInputError inUpdate(void*, vr::VRActiveActionSet_t* sets, uint32_t, uint32_t n) {
  std::lock_guard<std::mutex> lock(g.m);
  if (n) g.priority = sets[0].nPriority;
  return vr::VRInputError_None;
}
vr::EVRInputError inDigital(void*, vr::VRActionHandle_t a, vr::InputDigitalActionData_t* d, uint32_t,
                            vr::VRInputValueHandle_t src) {
  std::lock_guard<std::mutex> lock(g.m);
  memset(d, 0, sizeof *d);
  if (a == inputHandle("/actions/framegrab/in/grab") && src == kRightHand && g.handValid) {
    d->bActive = true;
    d->bState = g.grab;
  }
  return vr::VRInputError_None;
}
vr::EVRInputError inAnalog(void*, vr::VRActionHandle_t a, vr::InputAnalogActionData_t* d, uint32_t,
                           vr::VRInputValueHandle_t src) {
  std::lock_guard<std::mutex> lock(g.m);
  memset(d, 0, sizeof *d);
  if (a == inputHandle("/actions/framegrab/in/stick") && src == kRightHand && g.handValid) {
    d->bActive = true;
    d->x = g.stickX;
    d->y = g.stickY;
  }
  return vr::VRInputError_None;
}
vr::EVRInputError inPose(void*, vr::VRActionHandle_t a, vr::ETrackingUniverseOrigin, vr::InputPoseActionData_t* d,
                         uint32_t, vr::VRInputValueHandle_t src) {
  std::lock_guard<std::mutex> lock(g.m);
  memset(d, 0, sizeof *d);
  if (a == inputHandle("/actions/framegrab/in/aim") && src == kRightHand && g.handValid) {
    d->bActive = true;
    d->pose.bPoseIsValid = true;
    d->pose.bDeviceIsConnected = true;
    d->pose.mDeviceToAbsoluteTracking = g.aim;
  }
  return vr::VRInputError_None;
}
vr::EVRInputError inHaptic(void*, vr::VRActionHandle_t, float, float, float, float, vr::VRInputValueHandle_t) {
  std::lock_guard<std::mutex> lock(g.m);
  ++g.haptics;
  return vr::VRInputError_None;
}

void fillInterfaces() {
  FILL(g_system, IVRSystem, GetDeviceToAbsoluteTrackingPose, sysPoses);
  FILL(g_system, IVRSystem, PollNextEvent, sysPollEvent);
  FILL(g_system, IVRSystem, GetTimeSinceLastVsync, sysVsync);
  FILL(g_system, IVRSystem, GetFloatTrackedDeviceProperty, sysFloat);
  FILL(g_overlay, IVROverlay, FindOverlay, ovFind);
  FILL(g_overlay, IVROverlay, CreateOverlay, ovCreate);
  FILL(g_overlay, IVROverlay, CreateDashboardOverlay, ovDashboard);
  FILL(g_overlay, IVROverlay, SetOverlayWidthInMeters, ovWidth);
  FILL(g_overlay, IVROverlay, SetOverlayCurvature, ovCurve);
  FILL(g_overlay, IVROverlay, SetOverlayAlpha, ovAlpha);
  FILL(g_overlay, IVROverlay, ShowOverlay, ovShow);
  FILL(g_overlay, IVROverlay, HideOverlay, ovHide);
  FILL(g_overlay, IVROverlay, SetOverlayTransformAbsolute, ovXf);
  FILL(g_overlay, IVROverlay, IsDashboardVisible, ovDashVisible);
  FILL(g_overlay, IVROverlay, IsOverlayVisible, ovVisible);
  FILL(g_overlay, IVROverlay, ShowDashboard, ovShowDashboard);
  FILL(g_overlay, IVROverlay, PollNextOverlayEvent, ovPollEvent);
  FILL(g_overlay, IVROverlay, SetOverlayTexture, ovTexture);
  FILL(g_overlay, IVROverlay, SetOverlayTexelAspect, ovTexel);
  FILL(g_overlay, IVROverlay, SetOverlayColor, ovColor);
  FILL(g_overlay, IVROverlay, ComputeOverlayIntersection, ovIntersect);
  FILL(g_input, IVRInput, SetActionManifestPath, inManifest);
  FILL(g_input, IVRInput, GetActionSetHandle, inHandle);
  FILL(g_input, IVRInput, GetActionHandle, inHandle);
  FILL(g_input, IVRInput, GetInputSourceHandle, inSource);
  FILL(g_input, IVRInput, UpdateActionState, inUpdate);
  FILL(g_input, IVRInput, GetDigitalActionData, inDigital);
  FILL(g_input, IVRInput, GetAnalogActionData, inAnalog);
  FILL(g_input, IVRInput, GetPoseActionDataForNextFrame, inPose);
  FILL(g_input, IVRInput, TriggerHapticVibrationAction, inHaptic);
  FILL(g_apps, IVRApplications, AddApplicationManifest, appAdd);
  FILL(g_apps, IVRApplications, RemoveApplicationManifest, appRemove);
  FILL(g_apps, IVRApplications, GetApplicationsErrorNameFromEnum, appErrorName);
}

// ---------------------------------------------------------------- the scenario

void wait(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

template <class F>
bool waitFor(int ms, F f) {
  for (int t = 0; t < ms; t += 20) {
    {
      std::lock_guard<std::mutex> lock(g.m);
      if (f()) return true;
    }
    wait(20);
  }
  return false;
}

void shoot(const std::string& key, const std::string& name) {
  {
    std::lock_guard<std::mutex> lock(g.m);
    g.wantShot = key;
    g.shotName = name;
  }
  if (!waitFor(3000, [] { return g.wantShot.empty(); })) {
    say("(no new picture on %s within 3 s, so no %s.png)", key.c_str(), name.c_str());
    std::lock_guard<std::mutex> lock(g.m);
    g.wantShot.clear();
  }
}

// A laser click at panel pixels (x, y), y from the top. SteamVR's mouse has y going up.
void click(double x, double y) {
  vr::VREvent_t e{};
  e.data.mouse.x = float(x);
  e.data.mouse.y = float(760 - y);
  std::lock_guard<std::mutex> lock(g.m);
  for (auto t : {vr::VREvent_MouseMove, vr::VREvent_MouseButtonDown, vr::VREvent_MouseButtonUp}) {
    e.eventType = t;
    g.dashEvents.push_back(e);
  }
}

// Middles of the panel's buttons (src/panel.cpp lays them out on a 1200 x 760 panel).
constexpr double kRow1 = 316 + 55, kRow2 = 446 + 55, kRow3 = 576 + 55;
double col3(int i) { return 40 + i * ((1120 - 40) / 3.0 + 20) + (1120 - 40) / 6.0; }
double col2(int i) { return 40 + i * ((1120 - 20) / 2.0 + 20) + (1120 - 20) / 4.0; }

int uploadsOf(const char* key) {
  std::lock_guard<std::mutex> lock(g.m);
  Overlay* o = byKey(key);
  return o ? o->uploads : 0;
}

double fpsOver(int ms) {
  int a = uploadsOf("framegrab.screen");
  wait(ms);
  return (uploadsOf("framegrab.screen") - a) * 1000.0 / ms;
}

struct P3 {
  float x, y, z;
};
P3 pos(const vr::HmdMatrix34_t& m) { return {m.m[0][3], m.m[1][3], m.m[2][3]}; }
float dist(P3 a, P3 b) { return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z)); }

// The right controller at p, pointing at t (its -Z towards t), upright.
void aimAt(P3 p, P3 t) {
  float z[3] = {p.x - t.x, p.y - t.y, p.z - t.z};
  float l = std::sqrt(z[0] * z[0] + z[1] * z[1] + z[2] * z[2]);
  for (float& v : z) v /= l;
  float x[3] = {z[2], 0, -z[0]};  // up x z
  float lx = std::sqrt(x[0] * x[0] + x[2] * x[2]);
  x[0] /= lx, x[2] /= lx;
  float y[3] = {z[1] * x[2] - z[2] * x[1], z[2] * x[0] - z[0] * x[2], z[0] * x[1] - z[1] * x[0]};
  std::lock_guard<std::mutex> lock(g.m);
  for (int r = 0; r < 3; ++r) g.aim.m[r][0] = x[r], g.aim.m[r][1] = y[r], g.aim.m[r][2] = z[r];
  g.aim.m[0][3] = p.x, g.aim.m[1][3] = p.y, g.aim.m[2][3] = p.z;
  g.handValid = true;
}

// Presses Smooth motion, then checks what reaches SteamVR: as many pictures as the headset has refreshes, and the test
// picture's bar (16 pixels a frame at 60 fps) moving the same small step in every picture, 16 x 60 / 90 = 10.7 pixels
// at 90 Hz, instead of 16 in two pictures out of three and 0 in the third.
void smoothCheck(const char* which, int press) {
  (void)press;
  click(col3(0), kRow3);
  wait(2500);  // started, and the delay settled
  double fps = fpsOver(2000);
  bool soft;
  {
    std::lock_guard<std::mutex> lock(g.m);
    soft = g.softwareGpu;
  }
  char what[160];
  if (soft) {
    // A software GPU takes far longer than a refresh per picture, so only check smooth motion runs and draws between.
    say("     (a software GPU: %.0f pictures a second, so the timing isn't checked here, only on a real GPU)", fps);
    check(fps > 2, "smooth motion runs on a software GPU", fps);
  } else {
    snprintf(what, sizeof what, "smooth motion %s: a picture for each of the headset's %.0f refreshes a second", which,
             hz());
    check(fps > hz() * 0.9 && fps < hz() * 1.1, what, fps);
  }
  {
    std::lock_guard<std::mutex> lock(g.m);
    g.barX.clear();
    g.probeBar = soft ? 12 : 45;
  }
  waitFor(soft ? 20000 : 4000, [] { return g.probeBar <= 0; });
  std::vector<double> xs;
  {
    std::lock_guard<std::mutex> lock(g.m);
    xs = g.barX;
    g.probeBar = 0;
  }
  const double step = 16.0 * 60.0 / hz();
  int steps = 0, even = 0, between = 0, found = 0;
  double sum = 0;
  std::string list;
  for (size_t i = 0; i < xs.size(); ++i) {
    char b[16];
    snprintf(b, sizeof b, " %.0f", xs[i]);
    list += b;
    if (xs[i] < 0) continue;
    ++found;
    double phase = std::fmod(xs[i] - 16.0, 16.0);  // 0 where a frame puts it
    if (phase > 2.0 && phase < 14.0) ++between;
    if (i == 0 || xs[i - 1] < 0) continue;
    double d = xs[i] - xs[i - 1];
    if (d < -100) continue;  // the bar went back to the left edge
    ++steps;
    sum += d;
    // A few pixels either way at the bar's flat edges; a repeated or skipped picture is 0 or 16+ and fails.
    if (std::fabs(d - step) < 4.5) ++even;
  }
  say("     bar middles:%s", list.c_str());
  snprintf(what, sizeof what, "smooth motion %s: the bar is in %d of %zu pictures", which, found, xs.size());
  check(found >= int(xs.size()) - 2 && xs.size() >= (soft ? 8u : 40u), what, found);
  snprintf(what, sizeof what, "smooth motion %s: %d pictures put it between two frames' places", which, between);
  check(between >= (soft ? 1 : found / 2), what, between);
  if (soft) return;  // even steps need a picture every refresh
  snprintf(what, sizeof what, "smooth motion %s: it moves the same %.1f pixels a picture in %d of %d steps", which, step,
           even, steps);
  check(steps > 0 && even >= steps * 0.85, what, steps ? double(even) / steps : 0);
  snprintf(what, sizeof what, "smooth motion %s: and %.1f pixels a picture on average", which, steps ? sum / steps : 0.0);
  check(steps > 0 && std::fabs(sum / steps - step) < 0.6, what, steps ? sum / steps : 0);
}

void scenarioScreen() {
  const P3 eye{0.3f, 1.65f, 0.4f};  // sysPoses: standing here, looking down -X
  bool placed = waitFor(8000, [] {
    Overlay* s = byKey("framegrab.screen");
    return s && s->placed && s->uploads > 0;
  });
  check(placed, "the screen was placed and given a picture");
  {
    std::lock_guard<std::mutex> lock(g.m);
    if (Overlay* s = byKey("framegrab.screen")) {
      float ahead = 0.3f - s->xf.m[0][3], side = std::fabs(s->xf.m[2][3] - 0.4f);
      check(s->shown, "the screen is shown");
      check(s->texW == 1920 && s->texH == 1080, "with no capture card it shows a 1920x1080 message", s->texW);
      check(s->curvature > 0.05f && s->curvature < 0.5f, "it's curved by default", s->curvature);
      check(std::fabs(s->xf.m[1][3] - 1.65f) < 0.01f, "at eye height", s->xf.m[1][3]);
      check(ahead > 1.0f && ahead < 4.0f && side < 0.01f, "straight ahead of where the head looks", ahead);
      check(std::fabs(s->texel - 1) < 1e-4f, "a 1920x1080 picture needs no stretching", s->texel);
    }
    Overlay* b = byKey("framegrab.bar");
    Overlay* s = byKey("framegrab.screen");
    check(b && b->shown && b->placed && s && b->xf.m[1][3] < s->xf.m[1][3] - s->width * 9 / 16 / 2,
          "the grab bar sits under the screen", b ? b->xf.m[1][3] : -1);
    check(b && b->alpha < 0.6f, "and is faint while nothing points at it", b ? b->alpha : -1);
  }
  shoot("framegrab.screen", "screen-no-card");

  {
    std::lock_guard<std::mutex> lock(g.m);
    g.dashboardVisible = true;
  }
  wait(400);
  shoot("framegrab.dashboard", "panel-no-card");

  // Source: the test picture.
  click(col2(1), kRow2);
  bool frames = waitFor(5000, [] {
    Overlay* s = byKey("framegrab.screen");
    return s && s->uploads > 30;
  });
  check(frames, "after the source button, frames reach the screen");
  double fps = fpsOver(3000);
  check(fps > 50 && fps < 70, "the test picture runs at about 60 frames a second on the screen", fps);
  shoot("framegrab.screen", "screen-test-picture");
  wait(1200);  // let the panel's numbers come in
  shoot("framegrab.dashboard", "panel-test-picture");

  // Picture: the next choice is 30 fps, then back to 60.
  click(col2(0), kRow2);
  wait(1500);
  fps = fpsOver(2000);
  check(fps > 25 && fps < 35, "Picture switches the test picture to 30 frames a second", fps);
  shoot("framegrab.dashboard", "panel-picture-30");
  click(col2(0), kRow2);
  wait(1500);
  fps = fpsOver(2000);
  check(fps > 50 && fps < 70, "and again goes back to 60", fps);

  // Smooth motion (row 3, left): a picture for every refresh, with the bar between the places frames put it.
  smoothCheck("on", 0);
  shoot("framegrab.screen", "screen-smooth");
  shoot("framegrab.dashboard", "panel-smooth");
  smoothCheck("low delay", 1);
  click(col3(0), kRow3);  // and off again
  wait(1500);
  fps = fpsOver(2000);
  check(fps > 50 && fps < 70, "smooth motion off: back to the card's 60 frames a second", fps);

  click(col3(2), kRow1);  // Lights
  wait(300);
  {
    std::lock_guard<std::mutex> lock(g.m);
    Overlay* r = byKey("framegrab.room");
    check(r && r->shown && std::fabs(r->alpha - 0.65f) < 0.01f, "Lights dims the room", r ? r->alpha : -1);
    check(r && std::fabs(r->curvature - 1.0f) < 1e-4f && r->width > 40, "with a closed cylinder all round",
          r ? r->width : -1);
  }
  click(col3(2), kRow1);  // Lights again: off
  wait(300);
  {
    std::lock_guard<std::mutex> lock(g.m);
    Overlay* r = byKey("framegrab.room");
    check(r && r->shown && std::fabs(r->alpha - 1.0f) < 0.01f, "again turns the lights off", r ? r->alpha : -1);
  }
  click(col3(1), kRow1);  // Curved -> Flat
  wait(300);
  {
    std::lock_guard<std::mutex> lock(g.m);
    check(byKey("framegrab.screen")->curvature == 0, "Curved switches to flat");
  }
  shoot("framegrab.dashboard", "panel-after-clicks");

  // ---- Carrying the screen by its bar, with the dashboard shut.
  {
    std::lock_guard<std::mutex> lock(g.m);
    g.dashboardVisible = false;
  }
  P3 barMid, screen0;
  float width0 = 0;
  {
    std::lock_guard<std::mutex> lock(g.m);
    barMid = pos(byKey("framegrab.bar")->xf);
    screen0 = pos(byKey("framegrab.screen")->xf);
    width0 = byKey("framegrab.screen")->width;
  }
  const P3 hand{0.3f, 1.25f, 0.55f};
  P3 target{barMid.x, barMid.y, barMid.z - 0.05f};  // a little off the middle: the screen mustn't jump to the ray
  aimAt(hand, target);
  wait(400);
  {
    std::lock_guard<std::mutex> lock(g.m);
    Overlay* b = byKey("framegrab.bar");
    Overlay* l = byKey("framegrab.laser");
    check(b->alpha > 0.99f && b->color[0] > 0.95f && b->color[2] < 0.3f, "pointing at the bar lights it amber", b->alpha);
    check(l && l->shown, "and shows the pointer");
    check(g.priority == vr::k_nActionSetOverlayGlobalPriorityMin, "and the trigger and stick are FrameGrab's alone");
    check(g.haptics > 0, "with a buzz", g.haptics);
  }
  {
    std::lock_guard<std::mutex> lock(g.m);
    g.grab = true;
  }
  wait(200);
  {
    std::lock_guard<std::mutex> lock(g.m);
    P3 s = pos(byKey("framegrab.screen")->xf);
    check(dist(s, screen0) < 0.02f, "picking it up doesn't make it jump", dist(s, screen0));
  }
  // Swing the controller 20 degrees to the right (the head looks down -X, so right is -Z).
  P3 dir{target.x - hand.x, target.y - hand.y, target.z - hand.z};
  for (int i = 1; i <= 10; ++i) {
    float a = -0.349f * i / 10, c = std::cos(a), s = std::sin(a);
    P3 d{dir.x * c + dir.z * s, dir.y, -dir.x * s + dir.z * c};
    aimAt(hand, {hand.x + d.x, hand.y + d.y, hand.z + d.z});
    wait(40);
  }
  wait(200);
  {
    std::lock_guard<std::mutex> lock(g.m);
    Overlay* s = byKey("framegrab.screen");
    P3 p = pos(s->xf);
    float facing = (s->xf.m[0][2] * (eye.x - p.x) + s->xf.m[1][2] * (eye.y - p.y) + s->xf.m[2][2] * (eye.z - p.z)) /
                   dist(eye, p);
    check(p.z < screen0.z - 0.4f, "swinging right carries the screen right", screen0.z - p.z);
    check(facing > 0.999f && std::fabs(s->xf.m[1][0]) < 1e-3f, "still upright and facing the eye", facing);
  }
  float d0 = 0;
  {
    std::lock_guard<std::mutex> lock(g.m);
    d0 = dist(pos(byKey("framegrab.screen")->xf), eye);
    g.stickY = 1;
  }
  wait(1000);
  float d1 = 0;
  {
    std::lock_guard<std::mutex> lock(g.m);
    g.stickY = 0;
    d1 = dist(pos(byKey("framegrab.screen")->xf), eye);
    check(d1 > d0 * 1.3f, "stick up pushes it farther away", d1 / d0);
    check(byKey("framegrab.screen")->curvature == 0, "and flat stays flat");
    g.stickX = 1;
  }
  wait(800);
  {
    std::lock_guard<std::mutex> lock(g.m);
    g.stickX = 0;
    float w1 = byKey("framegrab.screen")->width;
    check(w1 > width0 * 1.3f, "stick right makes it bigger", w1 / width0);
    g.grab = false;
  }
  wait(300);
  P3 dropped;
  {
    std::lock_guard<std::mutex> lock(g.m);
    dropped = pos(byKey("framegrab.screen")->xf);
    g.handValid = false;  // the controller is put down
  }
  wait(400);
  {
    std::lock_guard<std::mutex> lock(g.m);
    check(dist(pos(byKey("framegrab.screen")->xf), dropped) < 1e-3f, "let go, it stays where it was put");
    check(!byKey("framegrab.laser")->shown, "the pointer goes away");
    check(byKey("framegrab.bar")->alpha < 0.6f, "the bar goes faint again");
    check(g.priority == 0, "and the controls go back to everything else", g.priority);
  }

  {
    std::lock_guard<std::mutex> lock(g.m);
    g.quit = true;
  }
  wait(500);
  say(g_failures ? "RESULT FAIL" : "RESULT PASS");
}

// ---------------------------------------------------------------- the library OpenVR's loader asks for
class ClientCore {
 public:
  virtual vr::EVRInitError Init(vr::EVRApplicationType type, const char*) {
    say("Init, application type %d", int(type));
    fillInterfaces();
    const char* sc = std::getenv("FAKE_STEAMVR_SCENARIO");
    if (type == vr::VRApplication_Overlay && sc && !strcmp(sc, "screen")) g_scenario = std::thread(scenarioScreen);
    return vr::VRInitError_None;
  }
  virtual void Cleanup() {
    if (g_scenario.joinable()) g_scenario.join();
    say("Cleanup");
  }
  virtual vr::EVRInitError IsInterfaceVersionValid(const char*) { return vr::VRInitError_None; }
  virtual void* GetGenericInterface(const char* name, vr::EVRInitError* err) {
    if (err) *err = vr::VRInitError_None;
    if (!strncmp(name, "IVRSystem_", 10)) return &g_system;
    if (!strncmp(name, "IVROverlay_", 11)) return &g_overlay;
    if (!strncmp(name, "IVRApplications_", 16)) return &g_apps;
    if (!strncmp(name, "IVRInput_", 9)) return &g_input;
    return &g_other;
  }
  virtual bool BIsHmdPresent() { return true; }
  virtual const char* GetEnglishStringForHmdError(vr::EVRInitError) { return "an error from the simulated SteamVR"; }
  virtual const char* GetIDForVRInitError(vr::EVRInitError) { return "VRInitError_Simulated"; }
};

ClientCore g_core;

}  // namespace

extern "C" __attribute__((visibility("default"))) void* VRClientCoreFactory(const char* name, int* code) {
  if (!strcmp(name, "IVRClientCore_003")) return &g_core;
  if (code) *code = vr::VRInitError_Init_InterfaceNotFound;
  return nullptr;
}
