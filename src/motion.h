// Smooth motion on the GPU: finds how things moved between two capture frames and draws pictures in between them (or
// a little past the newest), so a 60 fps console looks like 90 or 120 fps in a 90 or 120 Hz headset. The same idea as
// a TV's motion smoothing or a VR runtime's frame generation, done with Vulkan compute shaders (src/shaders/).
//
// Per frame from the card: push() copies it to the GPU, makes a small brightness pyramid of it, and searches the
// pyramid coarse to fine for each 16x16 block's motion since the last different frame. Per picture the headset shows:
// render() draws it from the two frames and that motion. Both wait for the GPU, so nothing is in flight between calls.
#pragma once
#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "gpu_device.h"
#include "sharpen.h"

namespace gpu {

// A device of its own, for tests: the first real GPU, else a software one.
// software: it's a CPU pretending to be a GPU (the build machine), far too slow to time anything on.
bool makeHeadless(Device* d, std::string* name, std::string* err, bool* software = nullptr);
void destroyHeadless(Device& d);

class Motion {
 public:
  static constexpr int kSlots = 4;  // frames kept on the GPU: the three the screen may draw from, and the next
  enum Mode { Copy = 0, Between = 1, Ahead = 2, Blend = 3, Vectors = 4 };

  // What push() found out about the new frame.
  struct Pair {
    int slot = -1;           // where it is, for render()
    bool first = false;      // nothing to compare it with yet
    bool duplicate = false;  // the same picture as the last one (a 30 fps game on a 60 Hz signal sends each twice)
    bool cut = false;        // a different scene: drawing between them would be a muddle
    float still = 0;         // average brightness change, 0..1, if nothing had moved
    float left = 0;          // average change left after following the motion
    float bad = 0;           // share of blocks that found no good match
    float changed = 0;       // share of blocks that changed at all
    double gpuMs = 0;
  };

  Motion();
  ~Motion();
  Motion(const Motion&) = delete;
  Motion& operator=(const Motion&) = delete;

  bool init(const Device& d, uint32_t w, uint32_t h, std::string* err);
  void shutdown();
  bool ready() const;
  uint32_t width() const;
  uint32_t height() const;

  // Where the next frame goes: w*h RGBA, rows *stride bytes apart. Possibly uncached memory: write it, don't read it.
  uint8_t* staging(size_t* stride);
  // Takes the staged frame onto the GPU and finds its motion since the newest kept frame.
  bool push(Pair* out, std::string* err);
  // Sharpen each frame as push() takes it onto the GPU (src/vksharpen.h), so the motion search and every picture drawn
  // between frames see it sharpened. Off until set; can be set before init(). lastSharpenMs: GPU time of the last
  // push's sharpening, -1 if none or the GPU can't time it.
  void setSharpen(fx::Sharpen s);
  double lastSharpenMs() const;
  // The pushed frame becomes the newest kept one. A frame that isn't kept (a repeat) is simply overwritten next time.
  void keep();
  // Draws a picture into the next of three output images and returns it in `layout` (SHADER_READ_ONLY_OPTIMAL for
  // a draw pass that samples it, TRANSFER_SRC_OPTIMAL to copy it). Between/Ahead need b to have been
  // pushed right after a was kept; Copy shows a.
  VkImage render(int a, int b, Mode m, float t, double* gpuMs, std::string* err,
                 VkImageLayout layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
  // The view of an image render() returned, to sample it.
  VkImageView viewOf(VkImage img) const;
  // Copies an image render() returned back to the CPU (w*h*4 RGBA). For tests.
  bool readback(VkImage img, uint8_t* rgba, std::string* err);

  // Tuning, public so the tests can try values.
  struct Tuning {
    float lambda = 0.0004f;      // search: cost per pixel away from the predicted motion
    float stillBias = 0.002f;    // search: bonus for "didn't move"
    float badCost = 0.06f;       // search: a block matching worse than this counts as bad
    int range = 3;               // search: steps each way at the smallest level
    int wideStep = 2;            // search: texels per step there (2 covers twice as far for the same work)
    int finest = 0;              // search: the finest level searched, 0 = half size (16 px blocks), 1 = quarter
    bool noSubgroups = false;    // search: add up blocks in shared memory even where subgroup adds exist
    float e0 = 0.06f, e1 = 0.18f;  // render: lean on the nearer frame between these match errors
    float zeroBias = 0.0015f;    // render: extra cost of the spot's motion over "didn't move" (ties stay still)
    float cornerBias = 0.004f;   // render: extra cost of a neighbouring block's motion
    float aheadStill = 0.01f;    // render, guessing ahead: extra cost of "didn't move" over the measured motion
    float changeCost = 0.004f;       // search: a block changed more than this (about 1 step in 255) has changed
    float duplicateBelow = 0.0005f;  // push: a frame where no more than this share of blocks changed is a repeat
    float cutBad = 0.3f, cutLeft = 0.04f;  // push: this many bad blocks and this much left over is a scene change
  };
  Tuning& tuning();
  // GPU milliseconds of each step of the last push() (copy, pyramid, search smallest level first, tidy) or render().
  const std::vector<double>& lastSteps() const;

 private:
  struct Impl;
  Impl* p;
};

}  // namespace gpu
