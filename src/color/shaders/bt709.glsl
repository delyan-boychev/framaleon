// SPDX-License-Identifier: GPL-3.0-or-later
// BT.709 Y'CbCr in 8-bit limited range (Kr = 0.2126, Kg = 0.7152, Kb = 0.0722):
//   Y = 16 + 219 Y'    Cb = 128 + 224 (B' - Y') / (2 (1 - Kb))    Cr = 128 + 224 (R' - Y') / (2 (1 - Kr))

const vec3 kBt709Luma = vec3(0.2126, 0.7152, 0.0722);
const float kCrToR = 1.5748;    // 2 (1 - Kr)
const float kCbToB = 1.8556;    // 2 (1 - Kb)
const float kCbToG = 0.18732;   // 2 Kb (1 - Kb) / Kg
const float kCrToG = 0.46812;   // 2 Kr (1 - Kr) / Kg

float lumaFromCode(float code) { return (code * 255.0 - 16.0) / 219.0; }
vec2 chromaFromCode(vec2 code) { return (code * 255.0 - 128.0) / 224.0; }

vec3 rgbFromYCbCr(float y, vec2 c) {
    return vec3(y + kCrToR * c.y, y - kCbToG * c.x - kCrToG * c.y, y + kCbToB * c.x);
}

float lumaCode(vec3 rgb) { return (16.0 + 219.0 * dot(rgb, kBt709Luma)) / 255.0; }
vec2 chromaCode(vec3 rgb) {
    const float y = dot(rgb, kBt709Luma);
    return (128.0 + 224.0 * vec2((rgb.b - y) / kCbToB, (rgb.r - y) / kCrToR)) / 255.0;
}
