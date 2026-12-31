// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/pacing.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>

namespace framaleon::live {

namespace {
std::string format(const char* fmt, double a, double b = 0, double c = 0) {
    char buffer[256];
    std::snprintf(buffer, sizeof buffer, fmt, a, b, c);
    return buffer;
}
} // namespace

VblankTarget nextVblank(double lastShown, int64_t lastIndex, int queued, double now, double period, const LineFit* fit) {
    VblankTarget target;
    target.index = lastIndex + queued + 1;
    target.time = lastShown + period * double(queued + 1);
    if (target.time < now) {
        const double behind = std::ceil((now - target.time) / period);
        target.time += period * behind;
        target.index += int64_t(behind);
    }
    if (fit && fit->valid() && fit->count() >= 30) {
        const double fitted = fit->timeAt(double(target.index));
        if (std::abs(fitted - target.time) < 0.5 * period) {
            target.time = fitted;
            target.fitted = true;
        }
    }
    return target;
}

int64_t holdShortFrame(double position, int64_t shownTick, int shownCount, int refreshesPerFrame, double hysteresis) {
    const int64_t due = int64_t(std::floor(position + 1e-3));
    if (refreshesPerFrame > 1 && shownTick >= 0 && due == shownTick + 1 && shownCount < refreshesPerFrame &&
        position - double(due) < hysteresis) {
        return shownTick;
    }
    return due;
}

int64_t followFrames(double position, int64_t shownTick, double hysteresis) {
    const int64_t due = int64_t(std::floor(position + 1e-3)), next = shownTick + 1;
    if (due == next - 1 && position > double(next) - hysteresis) return next;
    if (due == next + 1 && position < double(next + 1) + hysteresis) return next;
    return due;
}

RefreshFit fitRefresh(double refreshHz, double outputFps, double tolerance) {
    RefreshFit fit;
    fit.refreshHz = refreshHz;
    fit.outputFps = outputFps;
    if (!(refreshHz > 0) || !(outputFps > 0)) return fit;
    fit.ratio = refreshHz / outputFps;
    fit.whole = std::max(1, int(std::lround(fit.ratio)));
    fit.even = fit.ratio > 0.5 && std::abs(fit.ratio - fit.whole) <= tolerance * fit.whole;
    return fit;
}

std::vector<int> refreshCadence(double refreshHz, double outputFps, int frames, double phase) {
    std::vector<int> counts;
    if (!(refreshHz > 0) || !(outputFps > 0) || frames <= 0) return counts;
    // The newest frame due, with a small tolerance for one due just after the vblank.
    const auto shown = [&](int64_t j) {
        return int64_t(std::floor((double(j) / refreshHz - phase) * outputFps + 1e-6));
    };
    int64_t j = 0;
    while (shown(j) < 0) ++j;
    int64_t frame = shown(j), run = 0;
    for (; int(counts.size()) < frames; ++j) {
        const int64_t now = shown(j);
        if (now != frame) {
            counts.push_back(int(run));
            // These frames fall between two vblanks and are never shown.
            for (int64_t skipped = frame + 1; skipped < now && int(counts.size()) < frames; ++skipped) counts.push_back(0);
            frame = now;
            run = 0;
        }
        ++run;
    }
    return counts;
}

const char* syncModeName(SyncMode mode) {
    switch (mode) {
    case SyncMode::Refresh: return "refresh";
    case SyncMode::Vrr: return "vrr";
    default: return "auto";
    }
}

bool parseSyncMode(const std::string& text, SyncMode& mode) {
    for (SyncMode candidate : {SyncMode::Auto, SyncMode::Refresh, SyncMode::Vrr}) {
        if (text == syncModeName(candidate)) {
            mode = candidate;
            return true;
        }
    }
    return false;
}

VrrState detectVrr(const std::vector<double>& intervalsMs, double outputFps, double refreshHz, size_t minSamples) {
    if (intervalsMs.size() < minSamples || !(outputFps > 0) || !(refreshHz > 0)) return VrrState::Unknown;
    if (fitRefresh(refreshHz, outputFps).even) return VrrState::Unknown;   // the same times either way
    const double frameMs = 1000.0 / outputFps, refreshMs = 1000.0 / refreshHz;
    const double tolerance = std::min(1.5, 0.1 * frameMs);
    size_t onFrame = 0, onRefresh = 0;
    for (double interval : intervalsMs) {
        if (std::abs(interval - frameMs) <= tolerance) ++onFrame;
        const double multiple = std::max(1.0, std::round(interval / refreshMs));
        if (std::abs(interval - multiple * refreshMs) <= std::min(0.5, 0.15 * refreshMs)) ++onRefresh;
    }
    const double n = double(intervalsMs.size());
    if (double(onFrame) >= 0.9 * n) return VrrState::Active;
    if (double(onRefresh) >= 0.6 * n) return VrrState::Inactive;
    return VrrState::Unknown;
}

Sync chooseSync(SyncMode mode, const RefreshFit& fit, VrrState vrr) {
    switch (mode) {
    case SyncMode::Refresh: return Sync::Refresh;
    case SyncMode::Vrr: return vrr != VrrState::Inactive ? Sync::Frame : Sync::Refresh;
    default:
        // Pace by frames only where it can help and VRR has not been ruled out.
        return !fit.even && vrr != VrrState::Inactive ? Sync::Frame : Sync::Refresh;
    }
}

double slipSeconds(double refreshHz, double outputFps) {
    constexpr double kVisibleMs = 10, kRareSec = 60;
    const RefreshFit fit = fitRefresh(refreshHz, outputFps);
    if (!fit.even || 1e3 / refreshHz < kVisibleMs) return 0;
    const double perSecond = std::abs(refreshHz - fit.whole * outputFps);
    return perSecond * kRareSec > 1 ? 1 / perSecond : 0;
}

std::string adviseSlip(double refreshHz, double outputFps, double setHz, const std::vector<double>& offeredHz) {
    const double seconds = slipSeconds(refreshHz, outputFps);
    if (!(seconds > 0)) return {};
    double best = 0;
    for (const double hz : offeredHz) {
        const bool better = fitRefresh(hz, outputFps).even && slipSeconds(hz, outputFps) == 0 && std::abs(hz - setHz) > 0.01;
        if (better && (best == 0 || std::abs(hz - setHz) < std::abs(best - setHz))) best = hz;
    }
    if (best == 0) return {};
    return format("The console sends %.2f frames a second, so ", outputFps) +
           (refreshHz > outputFps ? "one is shown twice" : "one is left out") +
           format(" every %.0f seconds. For smoother motion, set the screen to %.2f Hz in your system's settings.", seconds, best);
}

double evenRefreshBelow(double refreshHz, double outputFps) {
    if (!(refreshHz > 0) || !(outputFps > 0)) return 0;
    const double n = std::floor(refreshHz / outputFps * 1.01);
    return n >= 1 ? n * outputFps : 0;
}

bool outputFitsDisplay(double refreshHz, double outputFps, VrrState vrr) {
    if (fitRefresh(refreshHz, outputFps).even) return true;
    return vrr == VrrState::Active && refreshHz >= outputFps * 0.99;
}

std::string screenNeeded(double refreshHz, double outputFps) {
    const double wanted = std::round(outputFps / 10) * 10;
    return refreshHz < outputFps * 0.99 ? format("needs a %.0f Hz screen", wanted)
                                        : format("needs VRR in fullscreen, or the screen set to %.0f Hz", wanted);
}

DisplayAdvice adviseDisplay(double refreshHz, double outputFps, Sync sync, VrrState vrr) {
    DisplayAdvice out;
    const RefreshFit fit = fitRefresh(refreshHz, outputFps);
    if (!(refreshHz > 0)) {
        out.summary = "Refresh rate unknown";
        return out;
    }
    if (sync == Sync::Frame && vrr == VrrState::Active) {
        out.smooth = true;
        out.summary = format("Smooth: the screen follows the %.0f fps (VRR).", outputFps);
        return out;
    }
    if (fit.even) {
        out.smooth = true;
        out.summary = format("Smooth: %.0f fps suits this %.0f Hz screen.", outputFps, refreshHz);
        return out;
    }
    if (fit.ratio < 1) {
        out.summary = format("Uneven: this %.0f Hz screen cannot show all of the %.0f fps.", refreshHz, outputFps);
        out.advice = format("Choose a lower output rate, or set the screen to %.0f Hz or more.", outputFps);
        return out;
    }
    out.summary = format("Uneven: %.0f fps does not divide into this screen's %.0f Hz.", outputFps, refreshHz);
    if (sync == Sync::Frame && vrr == VrrState::Unknown) out.summary = "Looking for VRR...";
    const double even = evenRefreshBelow(refreshHz, outputFps);
    const std::string vrrHint = vrr == VrrState::Inactive ? "VRR is off: turn on G-Sync or FreeSync, and use fullscreen"
                                                          : "Turn on VRR (G-Sync or FreeSync) and use fullscreen";
    out.advice = even > 0 ? vrrHint + format(", or set the screen to %.0f Hz.", even)
                          : vrrHint + ".";
    return out;
}

FrameRect letterbox(uint32_t frameWidth, uint32_t frameHeight, uint32_t windowWidth, uint32_t windowHeight) {
    FrameRect rect{0, 0, int(frameWidth), int(frameHeight)};
    // A frame made for this window (upscaledSize) is shown pixel for pixel.
    const bool made = frameWidth <= windowWidth && frameHeight <= windowHeight &&
                      (frameWidth == windowWidth || frameHeight == windowHeight);
    if (!made) {
        const double scale = std::min(double(windowWidth) / frameWidth, double(windowHeight) / frameHeight);
        rect.width = std::max(1, int(std::lround(frameWidth * scale)));
        rect.height = std::max(1, int(std::lround(frameHeight * scale)));
    }
    rect.x = (int(windowWidth) - rect.width) / 2;
    rect.y = (int(windowHeight) - rect.height) / 2;
    return rect;
}

OutputSize upscaledSize(uint32_t frameWidth, uint32_t frameHeight, uint32_t windowWidth, uint32_t windowHeight) {
    const FrameRect rect = letterbox(frameWidth, frameHeight, windowWidth, windowHeight);
    if (rect.width <= int(frameWidth) || rect.height <= int(frameHeight)) return {frameWidth, frameHeight};
    if (rect.width >= int(2 * frameWidth) || rect.height >= int(2 * frameHeight)) return {2 * frameWidth, 2 * frameHeight};
    return {uint32_t(rect.width), uint32_t(rect.height)};
}

IntervalBudget intervalBudget(double sourceFps, int64_t gapTicks, double firstOffsetTicks, double lookaheadMs,
                              double latchMs, double rightMs) {
    IntervalBudget budget;
    if (!(sourceFps > 0)) return budget;
    const double tickMs = 1000.0 / sourceFps;
    budget.throughputMs = double(gapTicks) * tickMs - rightMs;
    budget.latencyMs = lookaheadMs - (double(gapTicks) - firstOffsetTicks) * tickMs - latchMs;
    return budget;
}

bool AutoDetail::add(double needMs, double allowedMs) {
    late_ += needMs > allowedMs;
    if (++seen_ < kWindow) return false;
    const bool late = double(late_) > kMaxLate * double(kWindow);
    seen_ = late_ = 0;
    const bool lower = late && wasLate_;
    wasLate_ = late && !lower;
    return lower;
}

void AutoDelay::restart() { *this = AutoDelay(); }

// After an increase. If going down did not last, it waits longer the next time.
void AutoDelay::waitLonger() { wait_ = sinceDown_ < 2 * kCalm ? std::min(2 * wait_, kMaxCalm) : kCalm; }

double AutoDelay::add(double needMs, double delayMs, bool generated) {
    needs_.push_back(needMs);
    made_ += generated;
    if (before_ > delayMs && made_ * 10 > kWindow) {
        // The game goes on: at once back to its delay, which is still to be measured if the menu came first.
        needs_.clear();
        settled_ = measured_;
        made_ = 0;
        calm_ = 0;
        waitLonger();
        return std::exchange(before_, 0);
    }
    if (needs_.size() < kWindow) return delayMs;
    std::sort(needs_.begin(), needs_.end());
    const double enough = std::clamp(std::ceil(needs_[kWindow * 98 / 100] + kSpareMs), kMinMs, kMaxMs);
    const bool late = needs_[kWindow * 95 / 100] > delayMs;
    needs_.clear();
    // Frames shown as they come need little, which says nothing about the ones still to be made.
    const bool plain = std::exchange(made_, 0) * 50 < kWindow;
    if (!settled_) {
        if (plain && ++calm_ < kCalm) return delayMs;
        calm_ = 0;
        settled_ = true;
        measured_ = !plain;
        if (plain) before_ = delayMs;
        return enough < delayMs && enough > delayMs - 2 ? delayMs : enough;   // not worth a jump
    }
    sinceDown_ = std::min(sinceDown_ + 1, kMaxCalm);
    if (late) {
        calm_ = 0;
        // One late window can be a hiccup.
        if (!std::exchange(wasLate_, true)) return delayMs;
        wasLate_ = false;
        waitLonger();
        return std::max(delayMs, enough);
    }
    wasLate_ = false;
    if (enough > delayMs - kWorthMs) {
        calm_ = 0;
        return delayMs;
    }
    calmMs_ = calm_ ? std::max(calmMs_, enough) : enough;
    if (++calm_ < wait_) return delayMs;
    calm_ = sinceDown_ = 0;
    if (plain) before_ = delayMs;
    return calmMs_;
}

void EarlyGuard::add(bool late, double now) {
    if (!allowed(now)) return;   // from before the pause
    recent_.push_back(late);
    if (recent_.size() > kWindow) recent_.pop_front();
    if (size_t(std::count(recent_.begin(), recent_.end(), true)) < kMaxLate) return;
    pause_ = pause_ > 0 && now - until_ < kGoodSec ? std::min(2 * pause_, kMaxPauseSec) : kPauseSec;
    until_ = now + pause_;
    recent_.clear();
}

double waitForDraw(double now, double drawn, double refresh, bool ready) {
    constexpr double kLate = 0.0015;   // a draw later than this is not waited for
    if (drawn <= 0 || refresh <= 0 || !ready) return now;
    const double next = drawn + refresh;
    return next - now <= kDrawSoonMs / 1e3 ? std::max(now, next + kLate) : now;
}

OutputPlan fitOutputPlan(const OutputPlan& plan, int64_t gap, int64_t usualGap, int multiple, double sourceFps,
                         double frameMs, double fixedMs, double lookaheadMs, double latchMs, double rightMs) {
    if (multiple <= 1 || plan.action != "interpolate" || gap <= usualGap || gap < 2 || !(frameMs > 0) ||
        plan.generated <= gap - 1) {
        return plan;
    }
    const double cost = std::max(0.0, fixedMs) + plan.generated * frameMs;
    const double first = double(plan.step) / multiple;
    const double budget = intervalBudget(sourceFps, gap, first, lookaheadMs, latchMs, rightMs).binding();
    if (cost <= budget * (1 - kRefuseHeadroom)) return plan;
    return OutputPlan{"interpolate", int(gap - 1), multiple, plan.ticks};
}

namespace {
// How much slower the GPU is at the moment than when frameMs and fixedMs were measured.
double slowdown(double oneMs, double frameMs, double fixedMs) {
    return oneMs > 0 ? oneMs / (std::max(0.0, fixedMs) + frameMs) : 1;
}
} // namespace

bool longGapFits(int generated, double oneMs, double needMs, double frameMs, double fixedMs, double usualMs,
                 double allowedMs) {
    if (generated <= 1 || !(frameMs > 0)) return true;
    const double one = std::max(0.0, fixedMs) + frameMs;
    const double slower = slowdown(oneMs, frameMs, fixedMs);
    const double behind = std::max(0.0, (one + (generated - 1) * frameMs) * slower - usualMs);
    return behind + needMs <= allowedMs;
}

LongGap planLongGap(int generated, double oneMs, double needMs, double frameMs, double sharedMs, double fixedMs,
                    double usualMs, double delayMs, double allowedMs) {
    constexpr double kSpareMs = 4;   // the second frame's own submission
    const bool fits = longGapFits(generated, oneMs, needMs, frameMs, fixedMs, usualMs, allowedMs);
    const bool can = generated == 2 && frameMs > 0 && sharedMs > 0 && sharedMs < frameMs;
    const double secondMs = needMs + frameMs * slowdown(oneMs, frameMs, fixedMs) + kSpareMs;
    if (fits && (!can || secondMs <= delayMs)) return LongGap::Fill;
    // The first frame costs as much as ever.
    if (can && longGapFits(generated, oneMs, needMs, sharedMs, fixedMs + frameMs - sharedMs, usualMs, allowedMs)) {
        return LongGap::Share;
    }
    return LongGap::Leave;
}

int framesToLeaveOut(int generated, double firstNeedMs, double tickMs, const WorkStart& start, double delayMs,
                     double longestMs) {
    constexpr double kBehindMs = 4, kSureMs = 5;   // an estimate can be a little off
    const bool behind = start.behind >= kBehindMs && start.behind + start.run > start.usual;
    if (!behind && !start.longGap) return 0;
    const double most = behind ? delayMs : longestMs + kSureMs;
    int left = 0;
    while (left < generated - (behind ? 0 : 1) && firstNeedMs - left * tickMs > most) ++left;
    return left;
}

} // namespace framaleon::live
