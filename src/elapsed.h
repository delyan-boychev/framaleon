// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <chrono>

namespace framaleon {

using Clock = std::chrono::steady_clock;

inline double elapsedMs(Clock::time_point started) {
    return std::chrono::duration<double, std::milli>(Clock::now() - started).count();
}

} // namespace framaleon
