// Finds how each 8x8 block moved between two frames, at one level of the pyramid. Motion is measured at the moment
// halfway between the frames: the block at X came from X - v/2 in the earlier frame and goes to X + v/2 in the later
// one, so every spot of the in-between picture gets exactly one vector and there are no holes. Vectors are always in
// full-size pixels, whatever the level.
//
// Each block tries a few likely answers (no motion, the coarser level's answer and its neighbours', the last pair's
// answer), keeps the best, then steps around it in ever smaller steps. Answers far from the coarser level's cost a
// little extra, which keeps flat areas (sky, road) from picking random vectors.
//
// One workgroup per block, one thread per texel of it: each thread compares its own texel for eight answers at once,
// and the block adds them up together, so the GPU is busy with thousands of threads instead of a few hundred.
layout(local_size_x = 64) in;
layout(set = 0, binding = 0) uniform sampler2D lumA;  // earlier frame, this level
layout(set = 0, binding = 1) uniform sampler2D lumB;  // later frame, this level
layout(set = 0, binding = 6, rgba16f) uniform readonly image2D coarse;  // answers one level coarser
layout(set = 0, binding = 7, rgba16f) uniform readonly image2D before;  // the last pair's final answers
layout(set = 0, binding = 8, rgba16f) uniform writeonly image2D field;  // out: (vx, vy, cost, cost if still)
layout(set = 0, binding = 9) buffer Stats {
  uint still;   // sum of "cost if nothing moved", x 4096
  uint left;    // sum of the best cost, x 4096
  uint bad;     // blocks whose best is still bad
  uint blocks;
  uint changed; // blocks that changed at all: none means the same picture again
} stats;
layout(push_constant) uniform P {
  vec2 full;         // the full picture, pixels
  vec2 texel;        // full-size pixels per texel at this level
  vec2 coarseBlock;  // full-size pixels per block of `coarse`
  vec2 beforeBlock;  // full-size pixels per block of `before`
  int flags;         // 1 coarse is real, 2 before is real, 4 add to stats, 8 also try everything within range,
                     // 16 quick: only half-texel steps (the finest level, where the coarser one is already this close),
                     // 32 the wide search goes in steps of two texels
  int range;         // texels each way for the wide search
  float lambda;      // extra cost per full-size pixel away from the predicted motion
  float stillBias;   // taken off the cost of "didn't move", so still things stay still
  float badCost;     // a block whose best cost is above this counts as bad
  float changeCost;  // a block whose "if still" cost is above this has changed
} pc;

shared float red[8 * 64];

vec2 inv, X, pred, mine;
uint li;

// The cost of up to eight motions, the same answer on every thread of the block.
void cost8(vec2 v[8], int n, out float c[8]) {
#ifdef SUBGROUPS
  if (gl_NumSubgroups == 1u) {
    // The whole block runs as one subgroup (a GPU "wave"): it can add across its threads in one step.
    for (int k = 0; k < 8; ++k) {
      float d = 0.0;
      if (k < n) {
        d = abs(textureLod(lumA, (mine - 0.5 * v[k]) * inv, 0.0).r - textureLod(lumB, (mine + 0.5 * v[k]) * inv, 0.0).r);
      }
      c[k] = subgroupAdd(d) * (1.0 / 64.0);
    }
    return;
  }
#endif
  for (int k = 0; k < 8; ++k) {
    float d = 0.0;
    if (k < n) {
      d = abs(textureLod(lumA, (mine - 0.5 * v[k]) * inv, 0.0).r - textureLod(lumB, (mine + 0.5 * v[k]) * inv, 0.0).r);
    }
    red[k * 64 + int(li)] = d;
  }
  barrier();
  for (uint s = 32u; s > 0u; s >>= 1u) {
    if (li < s)
      for (int k = 0; k < 8; ++k) red[k * 64 + int(li)] += red[k * 64 + int(li + s)];
    barrier();
  }
  for (int k = 0; k < 8; ++k) c[k] = red[k * 64] * (1.0 / 64.0);
  barrier();
}

float total(float raw, vec2 v) {
  vec2 d = abs(v - pred);
  float c = raw + pc.lambda * (d.x + d.y);
  if (v.x == 0.0 && v.y == 0.0) c -= pc.stillBias;
  return c;
}

vec2 best;
float bestCost, bestRaw;

void consider(vec2 v[8], int n) {
  float c[8];
  cost8(v, n, c);
  for (int k = 0; k < n; ++k) {
    float t = total(c[k], v[k]);
    if (t < bestCost) {
      bestCost = t;
      bestRaw = c[k];
      best = v[k];
    }
  }
}

void main() {
  ivec2 id = ivec2(gl_WorkGroupID.xy);  // dispatched exactly one group per block, so no thread returns early
  li = gl_LocalInvocationIndex;
  inv = 1.0 / pc.full;
  X = (vec2(id) * 8.0 + 4.0) * pc.texel;
  mine = X + (vec2(float(li % 8u), float(li / 8u)) - 3.5) * pc.texel;

  vec2 v[8];
  int nc = 1;
  v[0] = vec2(0.0);
  pred = vec2(0.0);
  if ((pc.flags & 1) != 0) {
    ivec2 cn = imageSize(coarse);
    ivec2 ci = clamp(ivec2(X / pc.coarseBlock), ivec2(0), cn - 1);
    pred = imageLoad(coarse, ci).xy;
    v[nc++] = pred;
    v[nc++] = imageLoad(coarse, clamp(ci + ivec2(1, 0), ivec2(0), cn - 1)).xy;
    v[nc++] = imageLoad(coarse, clamp(ci + ivec2(-1, 0), ivec2(0), cn - 1)).xy;
    v[nc++] = imageLoad(coarse, clamp(ci + ivec2(0, 1), ivec2(0), cn - 1)).xy;
    v[nc++] = imageLoad(coarse, clamp(ci + ivec2(0, -1), ivec2(0), cn - 1)).xy;
  }
  if ((pc.flags & 2) != 0) {
    ivec2 bn = imageSize(before);
    v[nc++] = imageLoad(before, clamp(ivec2(X / pc.beforeBlock), ivec2(0), bn - 1)).xy;
  }
  best = vec2(0.0);
  bestCost = 1e30;
  bestRaw = 1.0;
  float c[8];
  cost8(v, nc, c);
  float zeroRaw = c[0];
  for (int k = 0; k < nc; ++k) {
    float t = total(c[k], v[k]);
    if (t < bestCost) {
      bestCost = t;
      bestRaw = c[k];
      best = v[k];
    }
  }

  if ((pc.flags & 8) != 0) {
    int side = 2 * pc.range + 1, count = side * side;
    for (int i0 = 0; i0 < count; i0 += 8) {
      int n = min(8, count - i0);
      for (int k = 0; k < 8; ++k) {
        int i = min(i0 + k, count - 1);
        v[k] = vec2(float(i % side - pc.range), float(i / side - pc.range)) * pc.texel *
               ((pc.flags & 32) != 0 ? 2.0 : 1.0);
      }
      consider(v, n);
    }
  }

  // Step around the best: whole texels while it keeps getting better, then half and quarter texels. Quick: one round
  // of half texels.
  const vec2 dirs[8] = vec2[](vec2(1, 0), vec2(-1, 0), vec2(0, 1), vec2(0, -1), vec2(1, 1), vec2(-1, 1), vec2(1, -1),
                              vec2(-1, -1));
  bool quick = (pc.flags & 16) != 0;
  vec2 step = quick ? pc.texel * 0.5 : pc.texel;
  for (int round = quick ? 1 : 0; round < (quick ? 2 : 3); ++round) {
    int tries = round == 0 ? 3 : 1;
    for (int it = 0; it < tries; ++it) {
      vec2 from = best;
      for (int k = 0; k < 8; ++k) v[k] = from + dirs[k] * step;
      consider(v, 8);
      if (best == from) break;
    }
    step *= 0.5;
  }

  if (li == 0u) {
    imageStore(field, id, vec4(best, bestRaw, zeroRaw));
    if ((pc.flags & 4) != 0) {
      atomicAdd(stats.still, uint(zeroRaw * 4096.0));
      atomicAdd(stats.left, uint(bestRaw * 4096.0));
      if (bestRaw > pc.badCost) atomicAdd(stats.bad, 1u);
      if (zeroRaw > pc.changeCost) atomicAdd(stats.changed, 1u);
      atomicAdd(stats.blocks, 1u);
    }
  }
}
