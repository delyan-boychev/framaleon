// Shared by the RIFE shaders. Activations are FP16, four channels per element, laid out as [channel / 4][y][x].

vec4 unpackTexel(uvec2 packed) { return vec4(unpackHalf2x16(packed.x), unpackHalf2x16(packed.y)); }

uvec2 packTexel(vec4 value) { return uvec2(packHalf2x16(value.xy), packHalf2x16(value.zw)); }

vec4 leaky(vec4 x) { return max(x, 0.2 * x); }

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

float sigmoid(float x) { return 1.0 / (1.0 + exp(-x)); }
