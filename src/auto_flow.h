// SPDX-License-Identifier: GPL-3.0-or-later
// --motion-detail auto: times the flow presets at startup and picks the largest that fits the frame budget.
#pragma once
#include "enhance/hud_net.h"
#include "rife/interpolator.h"
#include "vk/context.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace framaleon {

struct AutoFlow {
    struct Candidate {
        std::string preset;
        rife::FlowSize size;
        double gpuMs = -1;   // median per pair, or -1 when not measured
    };
    std::vector<Candidate> candidates;   // the presets that fit the frame, smallest first
    size_t chosen = 0;                   // index into candidates
    bool fits = false;                   // false: even the smallest is over the limit (it is chosen anyway)
    double budgetMs = 0, limitMs = 0;    // the pair's time, and the share of it the measured work may take
    // One log line with the budget, the measured presets and the choice.
    std::string describe() const;
};

// Measures presets from the smallest up and stops at the first that is too slow. outputWork records what each output
// frame needs after frame generation. Throws std::runtime_error when a component cannot be set up.
using OutputWork = std::function<void(const ImageRes& frame)>;
AutoFlow chooseAutoFlow(VkContext& context, const std::shared_ptr<const rife::Weights>& weights, uint32_t width,
                        uint32_t height, double outputFps, bool hudNet, const OutputWork& outputWork = {},
                        double share = 0.75);

} // namespace framaleon
