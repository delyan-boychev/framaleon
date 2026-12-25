// SPDX-License-Identifier: GPL-3.0-or-later
// src/scene_cut.cpp built without its SIMD code, for tests/detector_test.cpp to compare with.
#pragma once
#include <cstdint>
#include <vector>

// The evidence for a frame pair (all values but the time), then the new frame's thumbnails.
struct SceneCutValues {
    std::vector<double> evidence;
    std::vector<std::vector<uint8_t>> thumbnails;
    bool operator==(const SceneCutValues&) const = default;
};

template <class Cutter>
SceneCutValues sceneCutValues(Cutter cutter, const uint8_t* anchor, const uint8_t* frame) {
    const auto e = cutter.measure(anchor, frame);
    typename Cutter::Summary s;
    cutter.summarise(frame, s);
    return {{e.motionRatio, e.motionRatio8, e.unexplained, e.unexplainedChanged, e.unexplainedChanged8,
             e.unexplainedShare, double(e.textured), e.change, e.histogram},
            {s.t4, s.t8, s.t16, s.t32}};
}

SceneCutValues scalarSceneCut(uint32_t width, uint32_t height, bool nv12, const uint8_t* anchor, const uint8_t* frame);
