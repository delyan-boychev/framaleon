// SPDX-License-Identifier: GPL-3.0-or-later
// When each picture was shown, on MoltenVK. Its present wait returns when the GPU is done, so the presenter asks
// VK_GOOGLE_display_timing instead, and predicts the refreshes in between.
#include "live/presenter.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>

namespace framaleon::live {

// MoltenVK reports the current time for a picture that was never shown, so a time must be new and on the refresh grid.
bool Presenter::believable(double time) const {
    if (lastActual_ < 0) return true;
    const double p = countPeriod();
    if (time < lastActual_ + 0.5 * p) return false;
    if (sync_ != Sync::Refresh) return true;   // VRR has no grid
    const bool settled = fit_.valid() && fit_.count() >= 30;
    const double at = settled ? fit_.indexAt(time) : (time - lastActual_) / p;
    return std::abs(at - std::round(at)) * p < (settled ? 0.0005 : 0.001);
}

void Presenter::readTimes() {
    if (!swapchain_ || unshown_.empty()) return;
    VkPastPresentationTimingGOOGLE times[60];   // all that MoltenVK keeps
    uint32_t count = 60;
    const VkResult result = pastTiming_(device_, swapchain_, &count, times);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) return;
    const double offset = awakeClockOffset();
    const bool covered = SDL_GetWindowFlags(window_) & (SDL_WINDOW_OCCLUDED | SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN);
    for (uint32_t i = 0; i < count; ++i) {
        const auto found = std::find_if(unshown_.begin(), unshown_.end(),
                                        [&](uint64_t id) { return uint32_t(id) == times[i].presentID; });
        if (found == unshown_.end()) continue;
        const uint64_t id = *found;
        unshown_.erase(found);
        const double time = double(times[i].actualPresentTime) * 1e-9 + offset;
        // Covered, or sooner than the screen can show it: never shown.
        const auto row = rows_.find(id);
        const bool possible = !covered && row != rows_.end() &&
                              time > row->second.handedOver + 0.9 * double(ahead()) * period();
        bool good = possible && believable(time);
        if (good || !possible) {
            candidates_ = 0;
        } else {
            // Many in a row that agree with each other: the grid itself moved (another screen).
            const double steps = (time - candidate_) / countPeriod();
            const bool agrees = steps > 0.5 && std::abs(steps - std::round(steps)) * countPeriod() < 0.0005;
            candidates_ = agrees ? candidates_ + 1 : 1;
            candidate_ = time;
            if (candidates_ >= 30) {
                lastActual_ = -1;
                resetFit();
                candidates_ = 0;
                good = true;
            }
        }
        shown(id, good ? time : -1, 0);
    }
}

// Waits until there is room for one more present. The times come about 2 ms after the refresh and may stall, so the
// refreshes are predicted. When a present misses its refresh, one is skipped to empty the queue, never more at once.
void Presenter::waitForRoom() {
    constexpr double kReport = 0.0015, kReportMax = 0.004, kLost = 0.25;
    const double started = hostSeconds(), p = countPeriod();
    const size_t limit = size_t(options_.queued + ahead());
    bool skipped = false;
    readTimes();
    while (unshown_.size() >= limit) {
        const auto front = rows_.find(unshown_.front());
        const double now = hostSeconds();
        if (front == rows_.end() || now > front->second.target + kLost) {
            shown(unshown_.front(), -1, 0);
            unshown_.pop_front();
            continue;
        }
        const double expected = front->second.expected;
        if (now >= expected + kReportMax) {
            if (skipped) break;
            skipped = true;
            for (uint64_t id : unshown_) rows_[id].expected += p;
            continue;
        }
        const double wake = std::max(expected + kReport, now + 0.0003);
        sleepFor(wake - now);
        readTimes();
    }
    // At most one present per refresh, also when no times come.
    const double early = previousTarget_ - double(ahead()) * p - hostSeconds();
    if (sync_ == Sync::Refresh) sleepFor(early);
    waitMs_ += (hostSeconds() - started) * 1e3;
}

} // namespace framaleon::live
