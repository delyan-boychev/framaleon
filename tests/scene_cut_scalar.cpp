// SPDX-License-Identifier: GPL-3.0-or-later
#include "scene_cut_scalar.h"

#define FRAMALEON_NO_SIMD
#define framaleon framaleon_scalar   // next to the usual build in one program
#include "../src/scene_cut.cpp"

SceneCutValues scalarSceneCut(uint32_t width, uint32_t height, bool nv12, const uint8_t* anchor, const uint8_t* frame) {
    return sceneCutValues(framaleon_scalar::SceneCutEvidence(width, height, nv12), anchor, frame);
}
