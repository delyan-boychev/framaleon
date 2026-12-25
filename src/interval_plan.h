// SPDX-License-Identifier: GPL-3.0-or-later
// What to do with an interval between two real frames. Shared by the worker and the live app.
#pragma once
#include <cstdint>
#include <string_view>

namespace framaleon {

constexpr int kMaxGenerated = 3;   // frames between two real ones at most

struct IntervalPlan {
    std::string_view action;   // passthrough, cut_hold, long_gap_hold, repeat or interpolate (the cadence CSV's)
    int generated = 0;         // frames RIFE generates between the two (gap - 1 when interpolating)
};

// Cuts are ignored with a fixed cadence. Gaps longer than maxGap are held.
constexpr IntervalPlan planInterval(int64_t gap, bool cut, bool fixedCadence, int maxGap, bool interpolate) {
    if (gap <= 1) return {"passthrough", 0};
    if (!fixedCadence && cut) return {"cut_hold", 0};
    if (gap > maxGap) return {"long_gap_hold", 0};
    if (!interpolate) return {"repeat", 0};
    return {"interpolate", int(gap - 1)};
}

// The same decision when the display shows `multiple` output ticks per source tick (120 fps output). An interval that
// would need more than maxGenerated frames is filled on a coarser grid, with each frame shown for `step` ticks.
struct OutputPlan {
    std::string_view action;
    int generated = 0;     // frames generated, at t = k / (generated + 1), k = 1..generated
    int step = 1;          // output ticks from one frame of the interval to the next (each shown for step ticks)
    int64_t ticks = 1;     // the interval's output ticks (gap * multiple)
    int lead = 0;          // output ticks that hold the left frame first, because their frames would be late
    int64_t held() const { return ticks - generated - 1; }   // output ticks that repeat a frame
};

constexpr OutputPlan planOutputInterval(int64_t gap, bool cut, bool fixedCadence, int maxGap, bool interpolate,
                                        int multiple, int maxGenerated) {
    const int64_t ticks = gap * multiple;
    if (ticks <= 1) return {"passthrough", 0, 1, ticks};
    if (gap <= 1) {
        if (!interpolate) return {"passthrough", 0, 1, ticks};
        if (!fixedCadence && cut) return {"cut_hold", 0, 1, ticks};
    } else {
        const IntervalPlan plan = planInterval(gap, cut, fixedCadence, maxGap, interpolate);
        if (plan.action != "interpolate") return {plan.action, 0, 1, ticks};
    }
    // The finest step that needs no more than maxGenerated frames.
    for (int step = 1; step < ticks; ++step) {
        if (ticks % step == 0 && ticks / step - 1 <= maxGenerated) {
            return {"interpolate", int(ticks / step - 1), step, ticks};
        }
    }
    return {"long_gap_hold", 0, 1, ticks};
}

} // namespace framaleon
