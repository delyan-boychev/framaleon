#pragma once

#include "frame_io.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <memory>
#include <vector>

namespace framaleon {

using FramePtr = std::shared_ptr<const Frame>;
using Clock = std::chrono::steady_clock;

struct ReplayConfig {
    int64_t fpsNumerator;
    int64_t fpsDenominator;
    double lookaheadMs;
    int maxGap;
};

enum class FrameChange { Duplicate, Motion, Cut };

using ReadFrame = std::function<bool(Frame&)>;
using CompareFrames = std::function<FrameChange(const Frame&, const Frame&, int64_t)>;
using GenerateFrames = std::function<std::vector<FramePtr>(const Frame&, const Frame&, int64_t, int, uint64_t)>;

void replay(const ReplayConfig& config, FramePtr first, const ReadFrame& read, const CompareFrames& compare,
            const GenerateFrames& generate, std::ostream& report);

} // namespace framaleon
