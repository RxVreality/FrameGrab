// Contrast-adaptive sharpening of FrameGrab's picture: RCAS, from AMD FidelityFX FSR 1 (MIT licence, see
// THIRD_PARTY_NOTICES.md). src/sharpen.cpp has the same maths on the CPU, and tests/test_sharpen.cpp checks the two
// agree on a real GPU.
//
// Each pixel is pushed away from the average of its four neighbours, by as much as keeps every colour channel inside
// black..white, so edges get crisper without bright or dark halos. Included by sharpen_buf.comp (reads the RGBA8
// frame the CPU unpacked into the upload buffer, one uint per pixel) and sharpen_img.comp (reads an RGBA8 storage
// image). Both write an RGBA8 storage image.
layout(local_size_x = 8, local_size_y = 8) in;

#ifdef FROM_IMAGE
layout(rgba8, binding = 0) uniform readonly image2D srcImg;
#else
layout(std430, binding = 0) readonly buffer Src { uint px[]; } src;
#endif
layout(rgba8, binding = 1) uniform writeonly image2D dst;

layout(push_constant) uniform Params {
  uint w;
  uint h;
  float amount;     // 0..1
  uint noiseGuard;  // 1 = sharpen less where one pixel stands out on its own
} pc;

const float kLimit = 0.25 - 1.0 / 16.0;  // fx::kSharpenLimit

vec3 at(int x, int y) {
  x = clamp(x, 0, int(pc.w) - 1);
  y = clamp(y, 0, int(pc.h) - 1);
#ifdef FROM_IMAGE
  return imageLoad(srcImg, ivec2(x, y)).rgb;
#else
  return unpackUnorm4x8(src.px[uint(y) * pc.w + uint(x)]).rgb;
#endif
}

float luma2(vec3 c) { return 0.5 * c.b + 0.5 * c.r + c.g; }  // about twice the luma

void main() {
  ivec2 p = ivec2(gl_GlobalInvocationID.xy);
  if (p.x >= int(pc.w) || p.y >= int(pc.h)) return;
  //   b
  // d e f
  //   h
  vec3 b = at(p.x, p.y - 1);
  vec3 d = at(p.x - 1, p.y);
  vec3 e = at(p.x, p.y);
  vec3 f = at(p.x + 1, p.y);
  vec3 h = at(p.x, p.y + 1);
  vec3 mn = min(min(b, d), min(f, h));
  vec3 mx = max(max(b, d), max(f, h));
  // out = (e - k*(b+d+f+h)) / (1 - 4k). The biggest k that keeps every channel inside 0..1:
  vec3 lo = min(mn, e) / max(4.0 * mx, 1e-4);                // not below black
  vec3 hi = (1.0 - max(mx, e)) / max(4.0 - 4.0 * mn, 1e-4);  // not above white
  vec3 room = min(lo, hi);
  float k = clamp(min(room.r, min(room.g, room.b)), 0.0, kLimit) * pc.amount;
  if (pc.noiseGuard != 0u) {
    float bl = luma2(b), dl = luma2(d), el = luma2(e), fl = luma2(f), hl = luma2(h);
    float range = max(max(max(bl, dl), max(el, fl)), hl) - min(min(min(bl, dl), min(el, fl)), hl);
    float lone = clamp(abs(0.25 * (bl + dl + fl + hl) - el) / max(range, 1e-4), 0.0, 1.0);
    k *= 1.0 - 0.5 * lone;
  }
  vec3 o = (e - k * (b + d + f + h)) / (1.0 - 4.0 * k);
  imageStore(dst, p, vec4(clamp(o, 0.0, 1.0), 1.0));
}
