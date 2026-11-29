// A stand-in for SteamVR's client library (vrclient.so), so the real FrameGrab program can run on a build machine with
// no headset. OpenVR's own loader finds it the way it finds the real one, so everything from the program's first line
// down is the code that ships. tests/test_frame_run.sh drives it. Built the same way as UTMTFTM's fake SteamVR.
//
// Scenario "screen" (FAKE_STEAMVR_SCENARIO): wait for the screen to be placed, look at the message it shows with no
// capture card, open the dashboard, press the source button to get the test picture, count the frames that reach the
// screen for three seconds, press Sharpen (Medium -> Strong -> Off) and check the picture's edges really were sharper
// before, press Bigger, Lights and Curved and check what the program tells SteamVR, then quit.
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
  float width = 0, curvature = 0, alpha = 1;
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
  std::string wantShot;  // overlay key whose next texture gets saved under shotName
  std::string shotName;
  std::string addedManifest, removedManifest;
  std::map<std::string, double> edges;  // saved test-picture shots: how strong their edges are (see saveTexture)
} g;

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

Interface g_system, g_overlay, g_apps, g_other;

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
    // How strong the edges are where the bars and the ramp meet the background (nothing moves there): the average
    // step between one row and the next. Sharpening makes it bigger.
    double sum = 0;
    long n = 0;
    for (uint32_t y = 590; y < 730; ++y)
      for (uint32_t x = 260; x < 1660; ++x, ++n) {
        const uint8_t* p = src + (size_t(y) * 1920 + x) * 4;
        const uint8_t* q = p + 1920 * 4;
        sum += std::abs((p[0] + p[1] + p[2]) - (q[0] + q[1] + q[2])) / 3.0;
      }
    std::lock_guard<std::mutex> lock(g.m);
    g.edges[name] = sum / n;
  }
  cairo_surface_destroy(s);
  say("saved %s: %ux%u", name.c_str(), t.m_nWidth, t.m_nHeight);
  vkUnmapMemory(dev, bm);
  vkDestroyFence(dev, fence, nullptr);
  vkDestroyCommandPool(dev, pool, nullptr);
  vkDestroyBuffer(dev, buf, nullptr);
  vkFreeMemory(dev, bm, nullptr);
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

void fillInterfaces() {
  FILL(g_system, IVRSystem, GetDeviceToAbsoluteTrackingPose, sysPoses);
  FILL(g_system, IVRSystem, PollNextEvent, sysPollEvent);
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

// Middles of the panel's buttons (src/panel.cpp lays them out on a 1200 x 760 panel). Rows 1 and 2 have five each:
// Recenter, Smaller, Bigger, Closer, Farther; Curved, Lights, Sharpen, Lower, Higher.
constexpr double kRow1 = 316 + 55, kRow2 = 446 + 55, kRow3 = 576 + 55;
double col5(int i) { return 40 + i * ((1120 - 80) / 5.0 + 20) + (1120 - 80) / 10.0; }

void scenarioScreen() {
  bool placed = waitFor(8000, [] {
    Overlay* s = byKey("framegrab.screen");
    return s && s->placed && s->uploads > 0;
  });
  check(placed, "the screen was placed and given a picture");
  float width0 = 0, dist = 0, side = 0, ahead = 0;
  {
    std::lock_guard<std::mutex> lock(g.m);
    if (Overlay* s = byKey("framegrab.screen")) {
      width0 = s->width;
      // The head looks down -X from (0.3, 1.65, 0.4): the screen should be straight down -X from there.
      ahead = 0.3f - s->xf.m[0][3];
      side = std::fabs(s->xf.m[2][3] - 0.4f);
      dist = ahead;
      check(s->shown, "the screen is shown");
      check(s->texW == 1920 && s->texH == 1080, "with no capture card it shows a 1920x1080 message", s->texW);
      check(s->curvature > 0.05f && s->curvature < 0.5f, "it's curved by default", s->curvature);
      check(std::fabs(s->xf.m[1][3] - 1.65f) < 0.01f, "at eye height", s->xf.m[1][3]);
    }
  }
  check(dist > 1.0f && dist < 4.0f && side < 0.01f, "straight ahead of where the head looks", dist);
  shoot("framegrab.screen", "screen-no-card");

  {
    std::lock_guard<std::mutex> lock(g.m);
    g.dashboardVisible = true;
  }
  wait(400);
  shoot("framegrab.dashboard", "panel-no-card");

  // The source button, bottom left: the test picture.
  click(315, kRow3);
  bool frames = waitFor(8000, [] {
    Overlay* s = byKey("framegrab.screen");
    return s && s->uploads > 10;
  });
  check(frames, "after the source button, frames reach the screen");
  auto fpsOver = [](int ms) {
    int before = 0, after = 0;
    {
      std::lock_guard<std::mutex> lock(g.m);
      before = byKey("framegrab.screen")->uploads;
    }
    wait(ms);
    {
      std::lock_guard<std::mutex> lock(g.m);
      after = byKey("framegrab.screen")->uploads;
    }
    return (after - before) * 1000.0 / ms;
  };
  // A saved shot's edge number is written after the shot is taken, so wait for it.
  auto edgesOf = [](const std::string& name) {
    waitFor(5000, [&] { return g.edges.count(name) > 0; });
    std::lock_guard<std::mutex> lock(g.m);
    return g.edges.count(name) ? g.edges[name] : 0.0;
  };

  // Sharpen starts at Medium. The build machine's GPU is software (lavapipe), far slower than any real one, so the
  // frame rate is only counted with sharpening off; test_sharpen times it on a real GPU.
  shoot("framegrab.screen", "screen-test-picture");
  double sharp = edgesOf("screen-test-picture");
  wait(1200);  // let the panel's numbers come in
  shoot("framegrab.dashboard", "panel-test-picture");
  say("(with Medium sharpening on this machine's software GPU: %.1f frames a second)", fpsOver(1000));
  click(col5(2), kRow2);  // Sharpen: Strong
  wait(300);
  click(col5(2), kRow2);  // Sharpen: Off
  wait(500);
  shoot("framegrab.screen", "screen-test-picture-sharpen-off");
  double plain = edgesOf("screen-test-picture-sharpen-off");
  check(sharp > 0 && plain > 0 && sharp > plain * 1.03,
        "Medium sharpening (the default) gives the picture's edges more contrast than Off",
        plain > 0 ? sharp / plain : 0);
  double fps = fpsOver(3000);
  check(fps > 50 && fps < 70, "with sharpening off, the test picture runs at about 60 frames a second", fps);

  click(col5(2), kRow1);  // Bigger
  wait(300);
  float width1 = 0;
  {
    std::lock_guard<std::mutex> lock(g.m);
    width1 = byKey("framegrab.screen")->width;
  }
  check(std::fabs(width1 - width0 / 0.85f) < 0.01f, "Bigger makes the screen wider", width1);

  click(col5(1), kRow2);  // Lights
  wait(300);
  {
    std::lock_guard<std::mutex> lock(g.m);
    Overlay* r = byKey("framegrab.room");
    check(r && r->shown && std::fabs(r->alpha - 0.65f) < 0.01f, "Lights dims the room", r ? r->alpha : -1);
    check(r && std::fabs(r->curvature - 1.0f) < 1e-4f && r->width > 40, "with a closed cylinder all round",
          r ? r->width : -1);
  }
  click(col5(1), kRow2);  // Lights again: off
  wait(300);
  {
    std::lock_guard<std::mutex> lock(g.m);
    Overlay* r = byKey("framegrab.room");
    check(r && r->shown && std::fabs(r->alpha - 1.0f) < 0.01f, "again turns the lights off", r ? r->alpha : -1);
  }
  click(col5(0), kRow2);  // Curved -> Flat
  wait(300);
  {
    std::lock_guard<std::mutex> lock(g.m);
    check(byKey("framegrab.screen")->curvature == 0, "Curved switches to flat");
  }
  shoot("framegrab.dashboard", "panel-after-clicks");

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
