#version 450
// The window: the video stretched into its 16:9 box (black bars around it if the window isn't 16:9, and a 1280x1024
// card mode is stretched back to 16:9), then the settings layer on top with its own transparency.
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 0) uniform sampler2D video;
layout(set = 0, binding = 1) uniform sampler2D ui;

layout(push_constant) uniform Push {
  vec4 box;    // where the video goes, in window uv: x0, y0, x1, y1
  float uiOn;  // 1 when the settings layer is showing
} pc;

void main() {
  vec3 c = vec3(0.0);
  if (uv.x >= pc.box.x && uv.x <= pc.box.z && uv.y >= pc.box.y && uv.y <= pc.box.w)
    c = texture(video, (uv - pc.box.xy) / (pc.box.zw - pc.box.xy)).rgb;
  if (pc.uiOn > 0.5) {
    vec4 u = texture(ui, uv);
    c = mix(c, u.rgb, u.a);
  }
  color = vec4(c, 1.0);
}
