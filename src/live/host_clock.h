// SPDX-License-Identifier: GPL-3.0-or-later
// The one clock every time in the live app is measured with. On Linux it is CLOCK_MONOTONIC, as V4L2's timestamps are.
#pragma once

#include <chrono>
#ifdef __APPLE__
#include <time.h>
#endif

namespace framaleon::live {

using HostClock = std::chrono::steady_clock;

inline double hostSeconds() { return std::chrono::duration<double>(HostClock::now().time_since_epoch()).count(); }

// Host time minus the clock macOS stamps shown pictures and captured frames with, 0 elsewhere. That clock stops while a
// Mac sleeps, so the two can be days apart.
inline double awakeClockOffset() {
#ifdef __APPLE__
    const double before = hostSeconds();
    const double awake = double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) * 1e-9;
    return 0.5 * (before + hostSeconds()) - awake;
#else
    return 0;
#endif
}

} // namespace framaleon::live
