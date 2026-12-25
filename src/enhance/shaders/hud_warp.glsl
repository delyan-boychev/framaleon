// SPDX-License-Identifier: GPL-3.0-or-later
// The warp of RIFE's synthesis, and the evidence that a pixel is fixed to the screen.

float ramp(float x, float low, float high) { return clamp((x - low) / (high - low), 0.0, 1.0); }

// Keys' cubic (a = -0.75) from 5 bilinear fetches, clamped to the 2x2 nearest texels. Matches rife/synthesize.comp.
vec4 keysWeights(float t) {
    const float a = -0.75, t2 = t * t, t3 = t2 * t;
    return vec4(a * (t3 - 2.0 * t2 + t), (a + 2.0) * t3 - (a + 3.0) * t2 + 1.0,
                -(a + 2.0) * t3 + (2.0 * a + 3.0) * t2 - a * t, a * (t2 - t3));
}

// The range that the warp's result is clamped to.
void warpRange(sampler2D image, vec2 at, vec2 size, out vec3 low, out vec3 high) {
    const vec2 corner = (floor(at) + 1.0) / size;
    const vec4 r = textureGather(image, corner, 0), g = textureGather(image, corner, 1),
               bl = textureGather(image, corner, 2);
    low = vec3(min(min(r.x, r.y), min(r.z, r.w)), min(min(g.x, g.y), min(g.z, g.w)),
               min(min(bl.x, bl.y), min(bl.z, bl.w)));
    high = vec3(max(max(r.x, r.y), max(r.z, r.w)), max(max(g.x, g.y), max(g.z, g.w)),
                max(max(bl.x, bl.y), max(bl.z, bl.w)));
}

vec3 warpKeys5(sampler2D image, vec2 at, vec2 size, vec3 low, vec3 high) {
    const vec2 b = floor(at), t = at - b;
    const vec4 wx = keysWeights(t.x), wy = keysWeights(t.y);
    const vec2 w12 = vec2(wx.y + wx.z, wy.y + wy.z), at12 = b + vec2(wx.z, wy.z) / w12 + 0.5;
    const vec2 at0 = b - 0.5, at3 = b + 2.5;
    const float c0 = w12.x * wy.x, c1 = wx.x * w12.y, c2 = w12.x * w12.y, c3 = wx.w * w12.y, c4 = w12.x * wy.w;
    const vec3 sum = textureLod(image, vec2(at12.x, at0.y) / size, 0.0).rgb * c0 +
                     textureLod(image, vec2(at0.x, at12.y) / size, 0.0).rgb * c1 +
                     textureLod(image, at12 / size, 0.0).rgb * c2 +
                     textureLod(image, vec2(at3.x, at12.y) / size, 0.0).rgb * c3 +
                     textureLod(image, vec2(at12.x, at3.y) / size, 0.0).rgb * c4;
    return clamp(sum / (c0 + c1 + c2 + c3 + c4), low, high);
}

vec3 warpKeys5(sampler2D image, vec2 at, vec2 size) {
    vec3 low, high;
    warpRange(image, at, size, low, high);
    return warpKeys5(image, at, size, low, high);
}

// Updates the evidence after one real frame: x, fixed while the world moved (-1..1); y, the long-term still time
// (0..1).
vec2 advanceEvidence(vec2 e, float own, vec2 cc, float dis, float moves) {
    const float u = 1.0 - ramp(own, 0.03, 0.10), s = ramp(cc.y, 0.03, 0.10), explained = 1.0 - ramp(dis, 0.03, 0.10);
    e.x += (1.0 / 16.0) * moves * max(u * s, (1.0 - u) * explained) * ((2.0 * u - 1.0) - e.x);
    e.y = cc.x < 0.03 ? e.y + (1.0 / 32.0) * (1.0 - e.y) : cc.x >= 0.10 ? 0.0 : e.y * (7.0 / 8.0);
    return e;
}
