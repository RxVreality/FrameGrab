// Making the picture crisper: contrast-adaptive sharpening (RCAS, from AMD FidelityFX FSR 1, MIT licence: see
// THIRD_PARTY_NOTICES.md). Valve's Steam Deck uses the same sharpener for its FSR setting.
//
// The GPU does it to every frame (src/shaders/sharpen.glsl, src/vksharpen.cpp). This file has the same maths on the
// CPU, which the tests compare the GPU against and which draws the comparison pictures.
//
// Why sharpen rather than upscale to 4K: the Frame's screens show about 20-25 pixels per degree, and a 1080p picture
// on the default 62-degree screen already has about 31. A 4K picture would mostly be thrown away by the headset, at
// four times the memory and GPU work. Even a 1360x768 card picture on a 78-degree screen gained nothing measurable
// from a 1080p upscale over sharpening alone (simulated 2026-11-29: 67% vs 68% of a perfect picture's fine detail).
#pragma once
#include <cstdint>

namespace fx {

// The panel's Sharpen button steps through these.
constexpr int kSharpenLevels = 4;  // 0 Off, 1 Light, 2 Medium, 3 Strong
constexpr int kSharpenDefault = 2;
const char* sharpenName(int level);   // "Off", "Light", "Medium", "Strong"
const char* sharpenKey(int level);    // "off", "light", "medium", "strong": the settings file's words
int sharpenFromKey(const char* key);  // the words above or a digit; -1 when it's neither

struct Sharpen {
  float amount = 0;        // 0 = off, 1 = the most RCAS allows
  bool noiseGuard = true;  // sharpen less where one pixel stands out on its own (MJPEG speckle)
  bool on() const { return amount > 0; }
};
Sharpen sharpenFor(int level);

// How far a pixel may be pushed away from its four neighbours at most (FSR's limit). The shader has the same number.
constexpr float kSharpenLimit = 0.25f - 1.0f / 16.0f;

// in and out are w*h RGBA8 pictures with rows w*4 bytes apart, and not the same memory. Alpha comes out 255.
void sharpenCpu(const uint8_t* in, uint8_t* out, uint32_t w, uint32_t h, Sharpen s);

}  // namespace fx
