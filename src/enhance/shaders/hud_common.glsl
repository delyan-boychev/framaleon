// SPDX-License-Identifier: GPL-3.0-or-later
// Shared by the HUD network's passes. Activations are FP32, laid out as [channel][y][x].

float sigmoid(float x) { return 1.0 / (1.0 + exp(-x)); }

float maxOf(vec3 v) { return max(v.r, max(v.g, v.b)); }

// Bilinear source position of destination index d along one axis (align_corners = false).
void linearTap(uint d, float scale, uint size, out int first, out float weight) {
    float f = (float(d) + 0.5) * scale - 0.5;
    int s = int(floor(f));
    f -= float(s);
    if (s < 0) {
        s = 0;
        f = 0.0;
    }
    if (s >= int(size) - 1) {
        s = max(int(size) - 2, 0);
        f = size > 1u ? 1.0 : 0.0;
    }
    first = s;
    weight = f;
}

// The four taps and weights of a bilinear sample.
struct Taps {
    ivec2 at[4];
    float weight[4];
};

Taps bilinear(uvec2 d, uvec2 destination, uvec2 source) {
    const vec2 scale = vec2(source) / vec2(destination);
    int x0, y0;
    float ax, ay;
    linearTap(d.x, scale.x, source.x, x0, ax);
    linearTap(d.y, scale.y, source.y, y0, ay);
    Taps taps;
    for (int j = 0; j < 4; ++j) {
        taps.at[j] = ivec2(min(x0 + (j & 1), int(source.x) - 1), min(y0 + (j >> 1), int(source.y) - 1));
        taps.weight[j] = ((j & 1) != 0 ? ax : 1.0 - ax) * ((j >> 1) != 0 ? ay : 1.0 - ay);
    }
    return taps;
}

// Rounds to the nearest 16-bit float. Vulkan leaves the rounding of image stores open, and the tracker and the weight
// feed back every frame, so this keeps all GPUs identical.
float roundHalf(float x) {
    const float a = abs(x);
    if (a < 6.103515625e-05) return sign(x) * (roundEven(a * 16777216.0) / 16777216.0);   // subnormal: steps of 2^-24
    if (a >= 65520.0) return sign(x) * uintBitsToFloat(0x7f800000u);
    uint b = floatBitsToUint(a);
    b = (b + 0xfffu + ((b >> 13) & 1u)) & ~0x1fffu;
    return uintBitsToFloat(b | (floatBitsToUint(x) & 0x80000000u));
}

vec2 roundHalf(vec2 v) { return vec2(roundHalf(v.x), roundHalf(v.y)); }
vec4 roundHalf(vec4 v) { return vec4(roundHalf(v.x), roundHalf(v.y), roundHalf(v.z), roundHalf(v.w)); }
