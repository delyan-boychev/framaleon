// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors (https://github.com/DosukaSOL/PushFPS).
//
// The HUD tracker: how long each pixel has stayed the same (x, 0..1) and its contrast with its neighbours (y).
// The network was trained on this exact output, so its arithmetic must not change.
//
// History: ported into Veyra on 2026-11-19 from PushFPS shaders/PushHudLockUpdate.hlsl (commit 3be641ca), into VeyAmux
// for Linux on 2026-11-20, and to GLSL for Framaleon from VeyAmux shaders/LxHudUpdate.hlsl
// (https://github.com/8BiTw0LF/VeyAmux, commit 5294e54c).
// Changes in Framaleon, for compressed sources: stillness also compares 3x3 averages and patterns, compression noise
// halves the still time instead of resetting it, the still time rises faster, and the update runs on shared-memory
// tiles.

const float kRise = 0.18;    // 12 frames (0.4 s at 30 FPS) to reach 0.9 from zero
const float kStill = 0.03;   // largest change of a 3x3 average still counted as the same pixel
const float kMoved = 0.10;   // above this the pixel has moved; in between (noise or a small change) x halves
const float kFade = 0.97;    // held contrast fades about 3 % per frame
const float kPattern = 0.9;  // correlation above which the 3x3 pattern counts as the same (in place)
const float kTexture = 0.03; // the least standard deviation of a 3x3 luma patch with a pattern to compare

const int kTile = 16, kMargin = 2, kSide = kTile + 2 * kMargin;   // the workgroup's tile and margin, in shared memory
shared vec3 change_[kSide][kSide];   // current - previous
shared float currentLuma_[kSide][kSide], previousLuma_[kSide][kSide];

float luma(vec3 v) { return dot(v, vec3(0.2126, 0.7152, 0.0722)); }

// Stores one pixel of the tile in shared memory.
void storeTrackTexel(ivec2 t, vec3 current, vec3 previous) {
    change_[t.y][t.x] = current - previous;
    currentLuma_[t.y][t.x] = luma(current);
    previousLuma_[t.y][t.x] = luma(previous);
}

// A 3x3 luma patch: its values, sum and sum of squares.
struct Patch {
    float a[9];
    float sum, squares;
};

Patch patchOf(ivec2 t) {
    Patch result;
    result.sum = 0.0;
    result.squares = 0.0;
    for (int j = -1; j <= 1; ++j) {
        for (int i = -1; i <= 1; ++i) {
            const float a = currentLuma_[t.y + j][t.x + i];
            result.a[(j + 1) * 3 + i + 1] = a;
            result.sum += a;
            result.squares += a * a;
        }
    }
    return result;
}

// Normalised correlation with the previous frame's patch at t + shift, or -1 when either patch is flat.
float pattern(Patch current, ivec2 t, ivec2 shift) {
    float sb = 0.0, sbb = 0.0, sab = 0.0;
    for (int j = -1; j <= 1; ++j) {
        for (int i = -1; i <= 1; ++i) {
            const float a = current.a[(j + 1) * 3 + i + 1], b = previousLuma_[t.y + shift.y + j][t.x + shift.x + i];
            sb += b; sbb += b * b; sab += a * b;
        }
    }
    const float sa = current.sum, saa = current.squares;
    const float va = saa / 9.0 - sa * sa / 81.0, vb = sbb / 9.0 - sb * sb / 81.0;
    if (min(va, vb) <= kTexture * kTexture) return -1.0;
    return (sab / 9.0 - sa * sb / 81.0) / sqrt(va * vb);
}

// Needs the tile in shared memory. t is at least kMargin from the tile's edge.
vec2 changeAndContrast(ivec2 t) {
    // Use the smaller change of the pixel and of its 3x3 average. The average cancels compression noise; the pixel
    // itself keeps thin strokes still next to moving scenery.
    const vec3 own = abs(change_[t.y][t.x]);
    float change = max(own.r, max(own.g, own.b));
    if (change >= kStill) {
        vec3 d = vec3(0.0);
        for (int j = -1; j <= 1; ++j)
            for (int i = -1; i <= 1; ++i) d += change_[t.y + j][t.x + i];
        d = abs(d) / 9.0;
        change = min(max(d.r, max(d.g, d.b)), change);
    }
    // The same pattern in the same place also counts as still, so pulsing or fading HUD elements are kept. It must
    // match best unshifted, which rules out slowly drifting scenery.
    if (change >= kStill) {
        const Patch here_ = patchOf(t);
        const float here = pattern(here_, t, ivec2(0));
        if (here > kPattern && here > pattern(here_, t, ivec2(1, 0)) && here > pattern(here_, t, ivec2(-1, 0)) &&
            here > pattern(here_, t, ivec2(0, 1)) && here > pattern(here_, t, ivec2(0, -1))) {
            change = 0.0;
        }
    }
    const float l = currentLuma_[t.y][t.x];
    const float contrast = max(max(abs(l - currentLuma_[t.y][t.x + 1]), abs(l - currentLuma_[t.y][t.x - 1])),
                               max(abs(l - currentLuma_[t.y + 1][t.x]), abs(l - currentLuma_[t.y - 1][t.x])));
    return vec2(change, contrast);
}

vec2 advanceState(vec2 cc, vec2 s) {
    const float change = cc.x, contrast = cc.y;
    s.x = change < kStill ? s.x + (1.0 - s.x) * kRise : change < kMoved ? 0.5 * s.x : 0.0;
    s.y = change < kStill ? max(contrast, s.y * kFade) : contrast;
    return s;
}

vec2 trackedState(ivec2 t, vec2 s) { return advanceState(changeAndContrast(t), s); }
