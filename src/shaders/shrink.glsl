// One level of a picture's pyramid: the picture (or the level above) shrunk to half size, brightness only. Motion is
// found on these small copies first, then refined on bigger ones, so big movements cost no more than small ones.
// LUMA_FORMAT comes from shrink_r16.comp (r16f) or shrink_rgba16.comp (rgba16f, for a GPU that lacks r16f).
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D src;
layout(set = 0, binding = 6, LUMA_FORMAT) uniform writeonly image2D dst;
layout(push_constant) uniform P {
  int fromColour;  // 1: src is the RGBA picture; 0: src is a brightness level
} pc;

void main() {
  ivec2 p = ivec2(gl_GlobalInvocationID.xy);
  ivec2 n = imageSize(dst);
  if (p.x >= n.x || p.y >= n.y) return;
  // The middle of this texel is the corner of four texels above it, so linear filtering averages all four.
  vec2 uv = (vec2(p) + 0.5) / vec2(n);
  vec4 c = textureLod(src, uv, 0.0);
  float y = pc.fromColour != 0 ? dot(c.rgb, vec3(0.299, 0.587, 0.114)) : c.r;
  imageStore(dst, p, vec4(y));
}
