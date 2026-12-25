// SPDX-License-Identifier: GPL-3.0-or-later
// The network's inputs, pooled to 4x4 cells, and the guard's terms for hud_keep.comp. Also updates the HUD tracker.
//   features: colour, change, stillness, contrast, still edge, previous weight, warp disagreement, evidence (averages),
//             three of them again as maxima, and RIFE's motion per cell
//   evidence: whether the pixel stayed fixed while the world around it moved
// Pooling uses subgroup shuffles in blocks of 32 lanes, or shared memory (SHARED), with identical results.
layout(local_size_x = 256) in;
#include "hud_common.glsl"
#include "hud_track.glsl"
#include "hud_warp.glsl"

layout(std430, set = 0, binding = 0) readonly buffer Flow { vec4 flow[]; };        // [netHeight][netWidth]
layout(std430, set = 0, binding = 1) readonly buffer Logit { float logit[]; };     // [netHeight][netWidth]
layout(std430, set = 0, binding = 2) writeonly buffer Pooled { float pooled[]; };  // [4][pooledHeight][pooledWidth][4]
layout(std430, set = 0, binding = 2) writeonly buffer Pooled4 { vec4 pooled4[]; };  // the same, a plane's vec4s
layout(set = 0, binding = 6) uniform sampler2D old;
layout(set = 0, binding = 7) uniform sampler2D newest;
layout(set = 0, binding = 8) uniform sampler2D around;     // the surrounding motion per 4x4 cell (hud_around.comp)
layout(set = 0, binding = 9) uniform sampler2D previous;   // the previous pair's weight (R)
layout(set = 0, binding = 12) uniform writeonly image2D guardTerms;   // RGBA16F
layout(set = 0, binding = 13, rg16f) uniform image2D evidence;        // F, L
layout(set = 0, binding = 14, rg16f) uniform image2D state;   // the tracker's state, updated here with newest
layout(push_constant) uniform Params { uint width, height, netWidth, netHeight, pooledWidth, pooledHeight; } p;

const uint POOL = 4u;
const int kFeatures = 11, kPooled = 14, kSlots = 16;

float stillOf(vec2 s) { return smoothstep(0.80, 0.95, s.x); }
float edgeOf(vec2 s) { return smoothstep(0.04, 0.10, s.y); }
// The first kFeatures channels are averaged, the rest are maxima.
float combine(uint channel, float a, float b) { return channel < uint(kFeatures) ? a + b : max(a, b); }

vec2 motionAt(uvec2 cell) {
    const Taps taps = bilinear(cell, uvec2(p.pooledWidth, p.pooledHeight), uvec2(p.netWidth, p.netHeight));
    const float to1080p = 1080.0 / float(p.netHeight);   // network pixels -> 1080p pixels
    vec2 v = vec2(0.0);
    for (int j = 0; j < 4; ++j) {
        const uint k = uint(taps.at[j].y) * p.netWidth + uint(taps.at[j].x);
        const vec4 f = flow[k];
        v += taps.weight[j] * vec2(log(1.0 + max(length(f.xy), length(f.zw)) * to1080p), sigmoid(logit[k]));
    }
    return v;
}

#if SHARED
shared vec4 part_[256];
vec4 combine4(uint c4, vec4 a, vec4 b) {
    vec4 result;
    for (uint k = 0u; k < 4u; ++k) result[k] = combine(4u * c4 + k, a[k], b[k]);
    return result;
}
#endif

void main() {
#if SHARED
    const uint index = gl_LocalInvocationIndex;
    const uvec2 local = uvec2(index & 15u, index >> 4);
#else
    // Lane bits 0-2: x in the block, bits 3-4: y. Block bit 0: left or right half of the workgroup, bits 1-2: row.
    const uint v = gl_SubgroupID * gl_SubgroupSize + gl_SubgroupInvocationID;
    const uint lane = v & 31u, block = v >> 5;
    const uvec2 local = uvec2((block & 1u) * 8u + (lane & 7u), (block >> 1) * 4u + (lane >> 3));
#endif
    const ivec2 q = ivec2(gl_WorkGroupID.xy * 16u + local);
    const uvec2 cell = uvec2(q) / POOL;
    const bool inside = q.x < int(p.width) && q.y < int(p.height);
    const ivec2 last = ivec2(p.width, p.height) - 1, origin = ivec2(gl_WorkGroupID.xy) * kTile - kMargin;
    for (int i = int(gl_LocalInvocationIndex); i < kSide * kSide; i += 256) {
        const ivec2 t = ivec2(i % kSide, i / kSide), at = clamp(origin + t, ivec2(0), last);
        storeTrackTexel(t, texelFetch(newest, at, 0).rgb, texelFetch(old, at, 0).rgb);
    }
    barrier();
    float values[kSlots];
    for (int c = 0; c < kSlots; ++c) values[c] = c < kFeatures ? 0.0 : -3.0e38;
    if (inside) {
        const vec3 n = texelFetch(newest, q, 0).rgb, o = texelFetch(old, q, 0).rgb;
        const float change = maxOf(abs(n - o));
        const vec2 cc = changeAndContrast(q - origin);
        const vec2 s = roundHalf(advanceState(cc, imageLoad(state, q).xy));  // rounded as the image stores it
        imageStore(state, q, vec4(s, 0.0, 0.0));
        const float still = stillOf(s), stillEdge = still * edgeOf(s);
        const float previousWeight = textureLod(previous, (vec2(q) + 0.5) / vec2(p.width, p.height), 0.0).r;   // 2x2 mean

        const Taps taps = bilinear(uvec2(q), uvec2(p.width, p.height), uvec2(p.netWidth, p.netHeight));
        vec4 f = vec4(0.0);
        float m = 0.0;
        for (int t = 0; t < 4; ++t) {
            const uint k = uint(taps.at[t].y) * p.netWidth + uint(taps.at[t].x);
            f += taps.weight[t] * flow[k];
            m += taps.weight[t] * sigmoid(logit[k]);
        }
        const vec2 size = vec2(p.width, p.height), toFrame = size / vec2(p.netWidth, p.netHeight);
        f *= vec4(toFrame, toFrame);
        const vec3 w0 = warpKeys5(old, vec2(q) + f.xy, size), w1 = warpKeys5(newest, vec2(q) + f.zw, size);
        const vec3 plain = w0 * m + w1 * (1.0 - m);
        const float disagreement = maxOf(abs(w0 - w1));
        const vec3 held = 0.5 * (o + n);
        const float sure = max(maxOf(abs(plain - held)) - disagreement, 0.0);
        const float excess = max(change - disagreement, 0.0);
        const float moves = ramp(textureLod(around, (vec2(q) + 0.5) / size, 0.0).r, 1.0, 4.0);
        const vec2 e = roundHalf(advanceEvidence(imageLoad(evidence, q).xy, change, cc, disagreement, moves));
        imageStore(evidence, q, vec4(e, 0.0, 0.0));
        imageStore(guardTerms, q, vec4(sure, excess, change, moves));
        values = float[](n.r, n.g, n.b, change, still, s.y, stillEdge, previousWeight, disagreement, e.x, e.y,
                         change, s.y, disagreement, 0.0, 0.0);
    }
    const uint plane = p.pooledWidth * p.pooledHeight;
#if SHARED
    // Combine pixels in the same order as the shuffles, so both paths round the same.
    const uint cellsPerSide = 16u / POOL;
    for (uint c4 = 0u; c4 < uint(kPooled + 3) / 4u; ++c4) {
        part_[index] = vec4(values[4u * c4], values[4u * c4 + 1u], values[4u * c4 + 2u], values[4u * c4 + 3u]);
        barrier();
        if (index < cellsPerSide * cellsPerSide) {
            const uvec2 c = uvec2(index % cellsPerSide, index / cellsPerSide);
            const uvec2 mine = gl_WorkGroupID.xy * cellsPerSide + c;
            vec4 rows[4];
            for (uint y = 0u; y < POOL; ++y) {
                const uint at = (c.y * POOL + y) * 16u + c.x * POOL;
                rows[y] = combine4(c4, combine4(c4, part_[at], part_[at + 1u]),
                                   combine4(c4, part_[at + 2u], part_[at + 3u]));
            }
            const vec4 result4 = combine4(c4, combine4(c4, rows[0], rows[1]), combine4(c4, rows[2], rows[3]));
            if (mine.x < p.pooledWidth && mine.y < p.pooledHeight) {
                const uvec2 corner = mine * POOL;
                const float count = float(min(p.width - corner.x, POOL) * min(p.height - corner.y, POOL));
                vec4 result = result4;
                for (uint k = 0u; k < 4u; ++k) {
                    if (4u * c4 + k < uint(kFeatures)) result[k] /= count;
                }
                if (c4 == 3u) result.zw = motionAt(mine);
                pooled4[c4 * plane + mine.y * p.pooledWidth + mine.x] = result;
            }
        }
        barrier();
    }
#else
    // Reduce-scatter: at each step a lane keeps half of its channels and trades the other half with its partner.
    const uint bit0 = lane & 1u, bit1 = (lane >> 1) & 1u, bit3 = (lane >> 3) & 1u, bit4 = (lane >> 4) & 1u;
    uint channel = 0u;
    for (int c = 0; c < 8; ++c) {
        const float other = subgroupShuffleXor(bit0 != 0u ? values[c] : values[c + 8], 1u);
        values[c] = combine(channel + bit0 * 8u + uint(c), bit0 != 0u ? values[c + 8] : values[c], other);
    }
    channel += bit0 * 8u;
    for (int c = 0; c < 4; ++c) {
        const float other = subgroupShuffleXor(bit1 != 0u ? values[c] : values[c + 4], 2u);
        values[c] = combine(channel + bit1 * 4u + uint(c), bit1 != 0u ? values[c + 4] : values[c], other);
    }
    channel += bit1 * 4u;
    for (int c = 0; c < 2; ++c) {
        const float other = subgroupShuffleXor(bit3 != 0u ? values[c] : values[c + 2], 8u);
        values[c] = combine(channel + bit3 * 2u + uint(c), bit3 != 0u ? values[c + 2] : values[c], other);
    }
    channel += bit3 * 2u;
    {
        const float other = subgroupShuffleXor(bit4 != 0u ? values[0] : values[1], 16u);
        values[0] = combine(channel + bit4, bit4 != 0u ? values[1] : values[0], other);
    }
    channel += bit4;

    if (cell.x >= p.pooledWidth || cell.y >= p.pooledHeight) return;
    const uint at = cell.y * p.pooledWidth + cell.x;
    float result = values[0];
    if (channel >= uint(kPooled)) {   // a spare slot: the cell's motion (14, 15) or a zero
        result = channel < uint(kPooled) + 2u ? motionAt(cell)[channel - uint(kPooled)] : 0.0;
    } else if (channel < uint(kFeatures)) {
        const uvec2 corner = cell * POOL;   // the cell's pixels inside the frame
        result /= float(min(p.width - corner.x, POOL) * min(p.height - corner.y, POOL));
    }
    pooled[((channel >> 2) * plane + at) * 4u + (channel & 3u)] = result;
#endif
}
