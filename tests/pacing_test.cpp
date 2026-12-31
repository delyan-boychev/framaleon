// SPDX-License-Identifier: GPL-3.0-or-later
// Which frames the live app generates at 60 and 120 fps output, and when it shows them. Prints each check.
#include "interval_plan.h"
#include "live/clock_model.h"
#include "live/pacing.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <numeric>
#include <random>
#include <string>
#include <vector>

using namespace framaleon;
using namespace framaleon::live;

namespace {

int failures = 0, checks = 0;

void check(bool ok, const std::string& what, double value = 0) {
    ++checks;
    if (!ok) ++failures;
    std::printf("%s %-78s %g\n", ok ? "ok  " : "FAIL", what.c_str(), value);
}

// At 60 fps output (multiple 1) the plan is the worker's, for every input.
void planAtOneIsTheWorkers() {
    int differences = 0, cases = 0;
    for (int64_t gap = 0; gap <= 9; ++gap) {
        for (int maxGap = 2; maxGap <= 4; ++maxGap) {
            for (int bits = 0; bits < 8; ++bits) {
                const bool cut = bits & 1, fixed = bits & 2, rife = bits & 4;
                const IntervalPlan worker = planInterval(gap, cut, fixed, maxGap, rife);
                const OutputPlan live = planOutputInterval(gap, cut, fixed, maxGap, rife, 1, kMaxGenerated);
                ++cases;
                differences += worker.action != live.action || worker.generated != live.generated || live.step != 1 ||
                               live.ticks != gap;
            }
        }
    }
    check(differences == 0, "plan: multiple 1 equals the worker's planInterval (" + std::to_string(cases) + " cases)",
          differences);
}

// At 120 fps output: the frames, their timesteps and their output ticks.
void planAtTwo() {
    struct Case {
        int64_t gap;
        bool cut, rife;
        int maxGap;
        const char* action;
        int generated, step;
    };
    const Case cases[] = {
        {1, false, true, 2, "interpolate", 1, 1},   // 60 fps source: t = 1/2
        {2, false, true, 2, "interpolate", 3, 1},   // 30 fps: t = 1/4, 1/2, 3/4
        {3, false, true, 2, "long_gap_hold", 0, 1}, // a drop to 20 fps at the default max gap: held, as at 60 fps
        {3, false, true, 3, "interpolate", 2, 2},   // with --max-gap 3: 60 fps output's frames (t = 1/3, 2/3), 2 ticks each
        {4, false, true, 4, "interpolate", 3, 2},   // 15 fps with --max-gap 4: t = 1/4, 1/2, 3/4, 2 ticks each
        {1, true, true, 2, "cut_hold", 0, 1},       // a cut is never interpolated across
        {2, true, true, 2, "cut_hold", 0, 1},
        {1, false, false, 2, "passthrough", 0, 1},  // RIFE off: each real frame for two ticks
        {2, false, false, 2, "repeat", 0, 1},
    };
    for (const Case& c : cases) {
        const OutputPlan plan = planOutputInterval(c.gap, c.cut, false, c.maxGap, c.rife, 2, kMaxGenerated);
        const bool ok = plan.action == c.action && plan.generated == c.generated && plan.step == c.step &&
                        plan.ticks == 2 * c.gap && plan.held() == plan.ticks - plan.generated - 1;
        check(ok, "plan x2: gap " + std::to_string(c.gap) + (c.cut ? " cut" : "") + (c.rife ? "" : " no RIFE") +
                      " max " + std::to_string(c.maxGap) + " -> " + std::string(plan.action) + " " +
                      std::to_string(plan.generated) + " step " + std::to_string(plan.step),
              plan.generated);
    }
    // Every plan generates its frames for the exact times of the output ticks that show them.
    int bad = 0, plans = 0;
    for (int multiple = 1; multiple <= 2; ++multiple) {
        for (int64_t gap = 1; gap <= 8; ++gap) {
            for (int maxGap = 2; maxGap <= 4; ++maxGap) {
                const OutputPlan plan = planOutputInterval(gap, false, false, maxGap, true, multiple, kMaxGenerated);
                if (plan.action != "interpolate") continue;
                ++plans;
                bad += plan.generated > kMaxGenerated || plan.generated < 1;
                bad += (plan.generated + 1) * plan.step != plan.ticks;
                for (int k = 1; k <= plan.generated; ++k) {
                    const double t = double(k) / (plan.generated + 1);
                    const double position = double(k * plan.step) / double(plan.ticks);
                    bad += std::abs(t - position) > 1e-12;
                }
            }
        }
    }
    check(bad == 0, "plan: <= 3 frames, each at its output tick's exact timestep (" + std::to_string(plans) + " plans)",
          bad);
}

// The refreshes per frame at each display rate (fixed refresh, every vblank shows the newest frame due).
void cadences() {
    struct Rate {
        double refresh, fps;
        bool even;
        int low, high;
        double mean;
    };
    const Rate rates[] = {
        {60, 60, true, 1, 1, 1},       {120, 60, true, 2, 2, 2},       {180, 60, true, 3, 3, 3},
        {240, 60, true, 4, 4, 4},      {120, 120, true, 1, 1, 1},      {240, 120, true, 2, 2, 2},
        {75, 60, false, 1, 2, 1.25},   {100, 60, false, 1, 2, 5.0 / 3}, {144, 60, false, 2, 3, 2.4},
        {165, 60, false, 2, 3, 2.75},  {144, 120, false, 1, 2, 1.2},   {165, 120, false, 1, 2, 1.375},
        {180, 120, false, 1, 2, 1.5},
    };
    std::mt19937_64 random(5);
    std::uniform_real_distribution<double> phase(0, 1.0 / 60);
    for (const Rate& r : rates) {
        const RefreshFit fit = fitRefresh(r.refresh, r.fps);
        bool ok = fit.even == r.even;
        double mean = 0;
        for (int trial = 0; trial < 5; ++trial) {
            const auto counts = refreshCadence(r.refresh, r.fps, 600, phase(random));
            const auto [lo, hi] = std::minmax_element(counts.begin(), counts.end());
            ok &= *lo == r.low && *hi == r.high;
            mean = std::accumulate(counts.begin(), counts.end(), 0.0) / double(counts.size());
            ok &= std::abs(mean - r.mean) < 0.01;
        }
        char what[128];
        std::snprintf(what, sizeof what, "cadence: %.0f fps on %.0f Hz: %d-%d refreshes per frame, %s", r.fps, r.refresh,
                      r.low, r.high, r.even ? "even" : "uneven");
        check(ok, what, mean);
    }
    // 60 on 144 is 2,3,2,3,2 (repeating every 5 frames, 12 refreshes).
    const auto counts = refreshCadence(144, 60, 10, 0);
    int threes = int(std::count(counts.begin(), counts.end(), 3));
    check(threes == 4 && std::count(counts.begin(), counts.end(), 2) == 6, "cadence: 60 fps on 144 Hz = 2,3,2,3,2",
          threes);
    // 59.94 fps on 60 Hz: even (one refresh), one frame shown twice in 1000 (the clocks' slip).
    const auto slip = refreshCadence(60, 60000.0 / 1001, 2000, 0.003);
    check(fitRefresh(60, 60000.0 / 1001).even && std::count(slip.begin(), slip.end(), 2) == 2 &&
              std::count(slip.begin(), slip.end(), 0) == 0,
          "cadence: 59.94 fps on 60 Hz: even, a slip per 1000 frames", double(std::count(slip.begin(), slip.end(), 2)));
}

// VRR detection from the intervals of frames presented once per output frame.
void vrrDetection() {
    std::mt19937_64 random(11);
    std::normal_distribution<double> jitter(0, 0.15);
    std::vector<double> on, off, off75, even, few;
    for (int i = 0; i < 180; ++i) on.push_back(1000.0 / 60 + jitter(random));
    // Without VRR at 144 Hz the presents land on vblanks: 2 or 3 refreshes (13.9, 20.8 ms).
    for (int i = 0; i < 180; ++i) off.push_back((i % 5 == 1 || i % 5 == 3 ? 3 : 2) * 1000.0 / 144 + jitter(random) * 0.3);
    for (int i = 0; i < 180; ++i) off75.push_back((i % 4 == 3 ? 2 : 1) * 1000.0 / 75 + jitter(random) * 0.3);
    for (int i = 0; i < 180; ++i) even.push_back(1000.0 / 60 + jitter(random) * 0.3);
    for (int i = 0; i < 40; ++i) few.push_back(1000.0 / 60);
    check(detectVrr(on, 60, 144) == VrrState::Active, "vrr: 60 fps steady at 16.7 ms on 144 Hz -> active");
    check(detectVrr(off, 60, 144) == VrrState::Inactive, "vrr: 2,3 refreshes of 144 Hz -> not active");
    check(detectVrr(off75, 60, 75) == VrrState::Inactive, "vrr: 1,1,1,2 refreshes of 75 Hz -> not active");
    check(detectVrr(on, 60, 165) == VrrState::Active, "vrr: 60 fps steady on 165 Hz -> active");
    check(detectVrr(even, 60, 120) == VrrState::Unknown, "vrr: 60 fps on 120 Hz cannot tell (same times) -> unknown");
    check(detectVrr(few, 60, 144) == VrrState::Unknown, "vrr: too few frames -> unknown");
}

void syncAndAdvice() {
    const RefreshFit even = fitRefresh(120, 60), uneven = fitRefresh(144, 60);
    check(chooseSync(SyncMode::Auto, even, VrrState::Unknown) == Sync::Refresh, "sync: auto, 60 on 120 -> every refresh");
    check(chooseSync(SyncMode::Auto, uneven, VrrState::Unknown) == Sync::Frame, "sync: auto, 60 on 144 -> per frame (VRR?)");
    check(chooseSync(SyncMode::Auto, uneven, VrrState::Active) == Sync::Frame, "sync: auto, 60 on 144, VRR -> per frame");
    check(chooseSync(SyncMode::Auto, uneven, VrrState::Inactive) == Sync::Refresh,
          "sync: auto, 60 on 144, no VRR -> back to every refresh");
    check(chooseSync(SyncMode::Refresh, uneven, VrrState::Active) == Sync::Refresh, "sync: forced every refresh");
    check(chooseSync(SyncMode::Vrr, even, VrrState::Unknown) == Sync::Frame, "sync: forced VRR");
    check(chooseSync(SyncMode::Vrr, uneven, VrrState::Active) == Sync::Frame, "sync: forced VRR, active");
    check(chooseSync(SyncMode::Vrr, uneven, VrrState::Inactive) == Sync::Refresh, "sync: forced VRR, but there is none");
    check(screenNeeded(60, 119.88) == "needs a 120 Hz screen", "120 fps on 60 Hz: the hint");
    check(screenNeeded(144, 119.88) == "needs VRR in fullscreen, or the screen set to 120 Hz", "120 fps on 144 Hz: the hint");

    struct Expect {
        double refresh, fps;
        Sync sync;
        VrrState vrr;
        bool smooth;
        const char* inSummary;
        const char* inAdvice;   // "" = no advice
    };
    const Expect expects[] = {
        {60, 60, Sync::Refresh, VrrState::Unknown, true, "Smooth: 60 fps suits", ""},
        {120, 60, Sync::Refresh, VrrState::Unknown, true, "Smooth", ""},
        {180, 60, Sync::Refresh, VrrState::Unknown, true, "Smooth", ""},
        {240, 60, Sync::Refresh, VrrState::Unknown, true, "Smooth", ""},
        {240, 120, Sync::Refresh, VrrState::Unknown, true, "Smooth", ""},
        {75, 60, Sync::Refresh, VrrState::Inactive, false, "Uneven", "set the screen to 60 Hz"},
        {100, 60, Sync::Refresh, VrrState::Inactive, false, "Uneven", "set the screen to 60 Hz"},
        {144, 60, Sync::Refresh, VrrState::Inactive, false, "Uneven", "set the screen to 120 Hz"},
        {165, 60, Sync::Refresh, VrrState::Inactive, false, "Uneven", "set the screen to 120 Hz"},
        {144, 60, Sync::Frame, VrrState::Unknown, false, "Looking for VRR", "Turn on VRR"},
        {144, 60, Sync::Frame, VrrState::Active, true, "follows the", ""},
        {165, 120, Sync::Frame, VrrState::Active, true, "follows the", ""},
        {180, 120, Sync::Refresh, VrrState::Unknown, false, "Uneven", "set the screen to 120 Hz"},
        {60, 120, Sync::Refresh, VrrState::Unknown, false, "cannot show all", "120 Hz or more"},
    };
    for (const Expect& e : expects) {
        const DisplayAdvice advice = adviseDisplay(e.refresh, e.fps, e.sync, e.vrr);
        const bool ok = advice.smooth == e.smooth && advice.summary.find(e.inSummary) != std::string::npos &&
                        (*e.inAdvice ? advice.advice.find(e.inAdvice) != std::string::npos : advice.advice.empty());
        check(ok, "advice: " + advice.summary + (advice.advice.empty() ? "" : " | " + advice.advice));
    }
    const double ntsc = 60000.0 / 1001;
    const std::vector<double> tv = {24, 30, 50, ntsc, 60, 120};
    check(std::abs(slipSeconds(60, ntsc) - 16.68) < 0.01 && std::abs(slipSeconds(ntsc, 60) - 16.68) < 0.01,
          "slip: 59.94 and 60 differ by a frame every 17 s", slipSeconds(60, ntsc));
    check(slipSeconds(60.003, 60) == 0 && slipSeconds(120, ntsc) == 0 && slipSeconds(144, ntsc) == 0,
          "slip: none between two clocks of the same rate, nor at 120 Hz and up");
    check(adviseSlip(60, ntsc, 60, tv).find("59.94 frames a second, so one is shown twice every 17 seconds") !=
                  std::string::npos && adviseSlip(60, ntsc, 60, tv).find("set the screen to 59.94 Hz") != std::string::npos,
          "slip: " + adviseSlip(60, ntsc, 60, tv));
    check(adviseSlip(ntsc, 60, ntsc, tv).find("left out every 17 seconds") != std::string::npos &&
              adviseSlip(ntsc, 60, ntsc, tv).find("to 60.00 Hz") != std::string::npos, "slip: 60 fps on a 59.94 Hz screen");
    check(adviseSlip(60, ntsc, 60, {50, 60}).empty() && adviseSlip(ntsc, ntsc, ntsc, tv).empty() &&
              adviseSlip(60, ntsc, ntsc, {ntsc, 60}).empty() && adviseSlip(0, ntsc, 60, tv).empty(),
          "slip: no advice without a better rate");
    check(!outputFitsDisplay(60, 120, VrrState::Unknown) && outputFitsDisplay(120, 120, VrrState::Unknown) &&
              outputFitsDisplay(240, 120, VrrState::Unknown) && outputFitsDisplay(120, 119.88, VrrState::Unknown) &&
              !outputFitsDisplay(144, 120, VrrState::Inactive) && outputFitsDisplay(144, 120, VrrState::Active) &&
              !outputFitsDisplay(180, 120, VrrState::Unknown),
          "output 120 offered on 120/240 Hz (and 144+ with VRR), not on 60/180 Hz");
    // 30 to 120 fps: the display delay is the tighter limit at 45 ms, and the interval at 75 ms.
    const IntervalBudget balanced = intervalBudget(60000.0 / 1001, 2, 0.5, 45, 5);
    const IntervalBudget smooth = intervalBudget(60000.0 / 1001, 2, 0.5, 75, 5);
    check(std::abs(balanced.binding() - 14.97) < 0.05 && std::abs(smooth.binding() - 33.37) < 0.05,
          "budget: 30 -> 120 has 15.0 ms at 45 ms lookahead, 33.4 ms at 75", balanced.binding());
    // Work on the right frame counts towards the interval, not towards the display delay.
    const IntervalBudget later = intervalBudget(60000.0 / 1001, 2, 1, 48, 5, 4);
    check(std::abs(later.latencyMs - 26.32) < 0.05 && std::abs(later.throughputMs - 29.37) < 0.05,
          "budget: the right frame's upscaling only shortens the interval");
    // macOS takes a frame one refresh early (Presenter::handOverLead), which comes on top of the latch.
    const double lead = 1000.0 / 60;
    const IntervalBudget early = intervalBudget(60, 2, 1, 48, 5 + lead), enough = intervalBudget(60, 2, 1, 75, 5 + lead);
    check(std::abs(early.binding() - 9.67) < 0.01 && std::abs(enough.binding() - 33.33) < 0.01,
          "budget: with a 60 Hz hand-over lead 9.7 ms are left at 48 ms lookahead, the whole interval at 75",
          early.binding());
    {
        const auto size = [](uint32_t w, uint32_t h) { return upscaledSize(1920, 1080, w, h); };
        check(size(1920, 1080) == OutputSize{1920, 1080} && size(1280, 720) == OutputSize{1920, 1080} &&
                  size(2560, 1440) == OutputSize{2560, 1440} && size(2560, 1600) == OutputSize{2560, 1440} &&
                  size(3440, 1440) == OutputSize{2560, 1440} && size(3840, 2160) == OutputSize{3840, 2160} &&
                  size(7680, 4320) == OutputSize{3840, 2160},
              "upscaling: the letterboxed window size, at most 2x");
        const FrameRect exact = letterbox(2561, 1440, 2561, 1600), wide = letterbox(1920, 1080, 3440, 1440);
        check(exact.width == 2561 && exact.height == 1440 && exact.y == 80 && wide.width == 2560 && wide.x == 440,
              "letterbox: centred, and a frame made for the window is not scaled");
    }
    // A frame dropped by a 60 fps game needs 3 generated frames at 120 fps output. A slow GPU makes only the middle
    // one and shows it twice. Gaps of the usual length are never cut down.
    {
        const double fps = 60000.0 / 1001;
        const auto fit = [&](int64_t gap, int64_t usual, int multiple, double frameMs, double lookahead, int maxGap) {
            const OutputPlan plan = planOutputInterval(gap, false, false, maxGap, true, multiple, 3);
            return fitOutputPlan(plan, gap, usual, multiple, fps, frameMs, 1.3, lookahead, 5);
        };
        const OutputPlan slow = fit(2, 1, 2, 9.8, 45, 2), fast = fit(2, 1, 2, 2.0, 45, 2);
        const OutputPlan smoothSlow = fit(2, 1, 2, 9.8, 75, 2), smoothFast = fit(2, 1, 2, 5.0, 75, 2);
        const OutputPlan usual = fit(2, 2, 2, 9.8, 45, 2), at60 = fit(2, 1, 1, 9.8, 45, 2);
        const OutputPlan gap3 = fit(3, 1, 2, 9.8, 45, 3), gap4 = fit(4, 1, 2, 9.8, 45, 4);
        check(slow.generated == 1 && slow.step == 2 && slow.ticks == 4 && slow.held() == 2 && fast.generated == 3 &&
                  smoothSlow.generated == 1 && smoothFast.generated == 3 && usual.generated == 3 &&
                  at60.generated == 1 && at60.step == 1 && gap3.generated == 2 && gap3.step == 2 &&
                  gap4.generated == 3 && gap4.step == 2,
              "drop policy: a dropped frame at 120 fps falls back to the 60 fps step only when over its budget",
              slow.generated);
    }
}

// 59.94 fps on 120 Hz, with wake-ups that come late now and then. Counting from the last wake-up shows some frames for
// 1 and 3 refreshes. With the fitted times only the clocks' own slip is left: 3 refreshes once every 8.3 s.
void fittedTargets() {
    const double refresh = 120.0, period = 1.0 / refresh, rate = 60000.0 / 1001, lookahead = 0.045;
    const double seconds = 120;
    for (const bool useFit : {false, true}) {
        std::mt19937_64 random(21);
        std::exponential_distribution<double> wake(1.0 / 0.00015);
        std::uniform_real_distribution<double> uniform(0, 1);
        LineFit::Config config;
        config.nominalPeriod = period;
        LineFit fit(config);
        const double base = 0.0123;   // the source clock's tick 0
        double lastShown = -1;
        int64_t lastIndex = -1;
        std::vector<int64_t> shownTicks;
        for (int64_t v = 0; v < int64_t(seconds * refresh); ++v) {
            const double vblank = 1.0 + double(v) * period;
            // The present for vblank v is decided after the previous one was seen (present wait, one queued).
            double target = vblank;
            if (lastShown >= 0) {
                const VblankTarget next = nextVblank(lastShown, lastIndex, 0, lastShown + 0.0005, period,
                                                     useFit ? &fit : nullptr);
                target = next.time;
            }
            const double position = (target - 1.0 - base - lookahead) * rate;
            int64_t tick = int64_t(std::floor(position + 1e-3));
            if (useFit) {
                // As the engine picks: with the hysteresis for 2 refreshes per frame.
                int count = 0;
                for (auto it = shownTicks.rbegin(); it != shownTicks.rend() && *it == shownTicks.back(); ++it) ++count;
                tick = holdShortFrame(position, shownTicks.empty() ? -1 : shownTicks.back(), count, 2);
            }
            shownTicks.push_back(tick);
            // It is seen at its vblank plus the wake-up delay (2 % of them 1.5-3.5 ms late).
            double seen = vblank + 0.0001 + wake(random);
            if (uniform(random) < 0.02) seen += 0.0015 + 0.002 * uniform(random);
            const int64_t index = lastShown < 0 ? 0 : lastIndex + std::max<int64_t>(1, std::llround((seen - lastShown) / period));
            fit.add(index, seen);
            lastShown = seen;
            lastIndex = index;
        }
        // Refreshes per frame after the first second (whole frames: from the first change on).
        std::map<int, int> histogram;
        int64_t run = -1;
        for (size_t i = size_t(refresh) + 1; i < shownTicks.size(); ++i) {
            if (shownTicks[i] != shownTicks[i - 1]) {
                if (run > 0) ++histogram[int(run)];
                run = 0;
            }
            if (run >= 0) ++run;
        }
        const double slips = (seconds - 1) * std::abs(refresh - 2 * rate);   // frames shown 3 times by the clocks
        std::printf("     %s target: refreshes per frame:", useFit ? "fitted" : "wake-up");
        for (const auto& [count, frames] : histogram) std::printf(" %dx%d", count, frames);
        std::printf(" (clock slips expected: %.1f)\n", slips);
        if (useFit) {
            const int threes = histogram.count(3) ? histogram.at(3) : 0;
            check(histogram.count(1) == 0 && threes <= int(slips) + 2 && histogram.size() <= 2,
                  "pacing: fitted grid, 59.94 fps on 120 Hz: no 1-refresh frames, 3s only at clock slips", threes);
        } else {
            const int ones = histogram.count(1) ? histogram.at(1) : 0;
            check(ones > 0, "pacing: wake-up target shows the 1/3 alternation the fit removes", ones);
        }
    }
    // A frame is held a little longer rather than cut short, unless it was shown often enough or the next is well due.
    check(holdShortFrame(10.02, 9, 1, 2) == 9 && holdShortFrame(10.02, 9, 2, 2) == 10 &&
              holdShortFrame(10.30, 9, 1, 2) == 10 && holdShortFrame(11.02, 9, 1, 2) == 11 &&
              holdShortFrame(10.02, 9, 1, 1) == 10,
          "pacing: hold rule (boundary < 0.25 tick, frame shown < N times, next tick only)");
}

// Auto delay: feeds `count` intervals that need about `need` ms, every `spike`th one 20 ms more. Returns the delay after.
double feed(AutoDelay& automatic, double delay, double need, int count, int spike = 0, bool generated = true) {
    for (int i = 0; i < count; ++i) {
        delay = automatic.add(need + i % 3 * 0.1 + (spike && i % spike == 0 ? 20 : 0), delay, generated);
    }
    return delay;
}

void autoDelay() {
    for (const auto& [need, want] : {std::pair{42.0, 45.0}, {64.4, 67.0}, {27.5, 30.0}, {5.0, 30.0}, {90.0, 75.0}}) {
        AutoDelay automatic;
        check(feed(automatic, 48, need, 89) == 48 && !automatic.settled(), "auto delay: measures first", need);
        const double delay = feed(automatic, 48, need, 1);
        check(delay == want && automatic.settled(), "auto delay: the need and a little more, from 30 to 75 ms", delay);
        check(feed(automatic, delay, need, 3600) == delay, "auto delay: then stays", need);
    }
    check(AutoDelay::first(48, 0) == 48 && AutoDelay::first(48, 16.7) == 64.7 && AutoDelay::first(71, 16.7) == 71,
          "auto delay: begins with the saved delay, or the usual one and the lead");
    AutoDelay automatic;
    double delay = feed(automatic, 48, 44.5, 90);
    check(delay == 48, "auto delay: not lower for less than 2 ms", delay);
    AutoDelay close;
    check(feed(close, 48, 46.5, 90) == 49, "auto delay: higher for any", 46.5);
    delay = feed(automatic, delay, 42, 900, 60);
    check(delay == 48, "auto delay: single slow frames do not move it", delay);
    delay = feed(automatic, delay, 55, 90);
    check(delay == 48 && feed(automatic, delay, 42, 90) == 48, "auto delay: nor do 3 slow seconds", delay);
    delay = feed(automatic, delay, 55, 180);
    check(delay == 58, "auto delay: up after 6 slow seconds", delay);
    automatic.restart();
    check(feed(automatic, delay, 40, 90) == 43, "auto delay: down again after a change", delay);

    AutoDelay calm;
    delay = feed(calm, feed(calm, 48, 40, 90), 56, 180);
    check(delay == 59 && feed(calm, delay, 40, 810) == 59, "auto delay: a slow scene, and not yet calm for 30 s", delay);
    check(feed(calm, delay, 56, 90) == 59 && feed(calm, delay, 40, 899) == 59, "auto delay: a slow moment begins the 30 s anew");
    delay = feed(calm, delay, 40, 1);
    check(delay == 43 && feed(calm, delay, 40, 3600) == 43, "auto delay: down after 30 calm seconds", delay);
    check(feed(calm, 48, 40, 3600) == 48, "auto delay: not down for less than 6 ms");
    // A menu at 60 fps, for which nothing is generated.
    AutoDelay menu;
    delay = feed(menu, 48, 5, 850, 0, false);
    check(delay == 48 && !menu.settled(), "auto delay: a menu before the game does not count", delay);
    check(feed(menu, delay, 38, 90) == 41, "auto delay: the game does", 41);
    AutoDelay fast;
    delay = feed(fast, 48, 5, 900, 0, false);
    check(delay == 30 && feed(fast, delay, 5, 3600, 0, false) == 30, "auto delay: a 60 fps game gets a short one", delay);
    check(feed(fast, delay, 38, 9) == 30 && feed(fast, delay, 38, 10) == 48, "auto delay: back at once when frames are made", 48);
    // A game that is slow again and again: down after 30 s, then after 60 s.
    AutoDelay often;
    delay = feed(often, feed(often, 48, 40, 90), 56, 180);
    delay = feed(often, feed(often, delay, 40, 900), 56, 180);
    check(delay == 59 && feed(often, delay, 40, 1799) == 59 && feed(often, 59, 40, 1) == 43,
          "auto delay: waits longer when going down did not last", delay);
}

// Motion detail Auto goes lower after 6 seconds with many late frames, and not for less.
void autoDetail() {
    const auto lowered = [](AutoDetail& automatic, int intervals, int lateOfTen) {
        int times = 0;
        for (int i = 0; i < intervals; ++i) times += automatic.add(i % 10 < lateOfTen ? 80 : 60, 75);
        return times;
    };
    AutoDetail cool, some, hiccup, hot;
    check(lowered(cool, 3600, 0) == 0 && lowered(some, 3600, 3) == 0, "auto detail: stays while most frames are in time");
    check(lowered(hiccup, 90, 9) == 0 && lowered(hiccup, 90, 0) == 0 && lowered(hiccup, 90, 9) == 0,
          "auto detail: 3 slow seconds are not enough");
    check(lowered(hot, 179, 6) == 0 && lowered(hot, 1, 6) == 1, "auto detail: lower after 6 slow seconds");
    check(lowered(hot, 179, 6) == 0 && lowered(hot, 1, 6) == 1, "auto detail: the next level takes as long again");
}

// RIFE lets a draw go first that is due within 4 ms, and never waits long for it.
void drawBeforeRife() {
    const double refresh = 1.0 / 60, drawn = 100, next = drawn + refresh;
    const auto waits = [&](double now, bool ready = true) { return (waitForDraw(now, drawn, refresh, ready) - now) * 1e3; };
    check(waits(next - 0.0035) > 4.9 && waits(next - 0.0005) > 1.9, "draw first: waits for one that is due soon");
    check(waits(drawn + 0.001) == 0 && waits(next - 0.0045) == 0, "draw first: not when the draw is far off");
    check(waits(next - 0.0035, false) == 0 && waits(next, false) == 0, "draw first: not when its frame is not finished");
    check(waits(next + 0.002) == 0 && waits(next + 1) == 0 && waitForDraw(50, 0, refresh, true) == 50 &&
              waitForDraw(50, 50, 0, true) == 50,
          "draw first: not when the draws have stopped");
    for (const double hz : {60.0, 120.0}) {
        double longest = 0;
        for (double now = drawn; now < drawn + 0.1; now += 0.0001) {
            longest = std::max(longest, (waitForDraw(now, drawn, 1 / hz, true) - now) * 1e3);
        }
        check(longest > 5.3 && longest < 5.6, "draw first: 5.5 ms at most", longest);
    }
}

// A gap of 50 ms in a 30 fps game takes two frames. The costs and needed delays are measured ones.
void longGaps() {
    const double usual = 1e3 / 30;
    const auto mac = [&](double one, double need, double allowed = 75) {   // an M4 without a fan
        return longGapFits(2, one, need, 14.4, 2.6, usual, allowed);
    };
    check(mac(0, 0), "long gap: filled while nothing is measured");
    check(mac(19.6, 59.7) && mac(21, 61.1), "long gap: filled while an M4 is cool");
    check(!mac(25, 65.1) && !mac(29, 69), "long gap: left when it is hot");
    check(longGapFits(2, 25, 65.1, 14.4, 2.6, 1.5 * usual, 75), "long gap: a slower game leaves more time");
    const auto gtx = [&](double one, double two, double need, double allowed) {   // a GTX 1050 Ti
        return longGapFits(2, one, need, two - one, 2 * one - two, usual, allowed);
    };
    check(gtx(19.8, 35.9, 43.8, 75) && gtx(19.8, 35.9, 43.8, 48), "long gap: filled at 1080p, also with a short delay");
    check(gtx(27.2, 45.7, 47.3, 75) && !gtx(27.2, 45.7, 47.3, 48), "long gap: filled at 4K when the delay may be longer");
    check(!gtx(29.4, 55.1, 53.5, 75), "long gap: left at motion detail Max");
    check(longGapFits(1, 100, 100, 14.4, 2.6, usual, 75) && longGapFits(2, 100, 60, 0, 0, usual, 75),
          "long gap: one frame, or unknown costs, are not its business");

    // The same with a second frame that shares the first one's motion.
    const auto how = [&](double one, double need, double frame, double shared, double fixed, double delay, double most) {
        return planLongGap(2, one, need, frame, shared, fixed, usual, delay, most);
    };
    check(how(0, 0, 14.4, 3.2, 2.6, 75, 75) == LongGap::Fill && how(19.6, 50, 14.4, 3.2, 2.6, 75, 75) == LongGap::Fill,
          "long gap: two estimates when there is time");
    check(how(19.6, 59.7, 14.4, 3.2, 2.6, 75, 75) == LongGap::Share && how(29, 69, 14.4, 3.2, 2.6, 75, 75) == LongGap::Share,
          "long gap: one estimate on an M4, also when it is hot");
    check(how(19.8, 43.8, 16.1, 3.5, 3.7, 48, 48) == LongGap::Share && how(29.4, 53.5, 25.7, 5, 3.7, 75, 75) == LongGap::Share,
          "long gap: one estimate on a GTX 1050 Ti with a short delay, or at motion detail Max");
    check(how(40, 74, 14.4, 3.2, 2.6, 75, 75) == LongGap::Leave, "long gap: still left when one frame is too much");
    check(how(29, 69, 14.4, 0, 2.6, 75, 75) == LongGap::Leave && how(29, 69, 14.4, 15, 2.6, 75, 75) == LongGap::Leave,
          "long gap: not shared when that is not known to be faster");
    check(planLongGap(3, 29, 69, 14.4, 3.2, 2.6, usual, 75, 75) == LongGap::Leave &&
              planLongGap(1, 100, 100, 14.4, 3.2, 2.6, usual, 75, 75) == LongGap::Fill,
          "long gap: only two frames share");
}

// An M4 that takes 36 instead of 24 ms per frame for a second or so, with 33.3 ms from one frame to the next.
void catchingUp() {
    const double tick = 1e3 / 60;
    const auto left = [&](int generated, double need, double behind, bool longGap, double run = 36) {
        return framesToLeaveOut(generated, need, tick, WorkStart{behind, run, 2 * tick, longGap}, 70, 75);
    };
    check(!left(1, 60, 0, false) && !left(2, 76, 0, true) && !left(1, 69, 10, false),
          "catch up: nothing to do while frames are in time");
    check(!left(1, 90, 0, false) && !left(1, 72, 3, false), "catch up: a frame that is late by itself is still made");
    check(!left(1, 72, 8, false, 20), "catch up: so is one that is done before the next frame arrives");
    check(!left(2, 200, 0, false), "catch up: a game that is always this slow keeps its frames");
    check(left(2, 90, 0, true) == 1 && left(2, 200, 0, true) == 1,
          "catch up: of two in a long gap, the first is left out when nothing can save it");
    check(left(1, 72, 10, false) == 1 && left(2, 80, 10, true) == 1 && left(2, 90, 20, true) == 2,
          "catch up: once behind, every frame that would be late");
    struct Spell {
        int late = 0, left = 0;
        double worst = 0;
    };
    const auto run = [&](bool on, double slow, int count) {
        constexpr double kDelay = 75, kLead = 1e3 / 60, kRest = 2;
        Spell out;
        std::vector<double> runs(3, 24);
        double free = 0;
        for (int i = 0; i < 300; ++i) {
            const double arrival = i * 2 * tick, begin = std::max(arrival + 1.5, free);
            const double cost = i >= 100 && i < 100 + count ? slow : 24;
            std::vector<double> sorted(runs.end() - 3, runs.end());
            std::sort(sorted.begin(), sorted.end());
            const auto need = [&](double ready) { return ready - (arrival - tick) + kLead; };
            if (on && framesToLeaveOut(1, need(begin + sorted[1]), tick, {begin - arrival, sorted[1], 2 * tick}, kDelay, kDelay - 5)) {
                ++out.left;
                free = begin + kRest;
                continue;
            }
            runs.push_back(cost);
            free = begin + cost + kRest;
            out.late += need(begin + cost) > kDelay;
            out.worst = std::max(out.worst, need(begin + cost));
        }
        return out;
    };
    const Spell without = run(false, 36, 36), with = run(true, 36, 36), once = run(true, 60, 1), fast = run(true, 28, 200);
    check(without.late > 30 && without.worst > 200, "catch up: without it a slow second ends far behind", without.worst);
    check(with.worst < 80 && with.late <= 2, "catch up: with it the frames stay close to their time", with.worst);
    // 38 ms of work in 33.3, and the delay has 4 ms to spare: at best every other frame can be in time.
    check(with.left > 0 && with.left <= 18, "catch up: so it leaves out every other one, not more", with.left);
    check(once.left <= 1 && fast.left == 0 && fast.late == 0, "catch up: a single slow frame, or a little less speed", once.left);
}

} // namespace

// Early hand-over stops when pictures come late in a row, not for single ones, and comes back.
void earlyGuard() {
    EarlyGuard guard;
    double now = 100;
    const auto show = [&](int pictures, int lateEvery) {
        for (int i = 1; i <= pictures; ++i, now += 1 / 60.0) guard.add(lateEvery && i % lateEvery == 0, now);
    };
    show(3600, 10);
    check(guard.allowed(now), "early hand-over: goes on with single late pictures");
    const double began = now;
    while (guard.allowed(now) && now < began + 5) show(1, 1);
    check(now - began < 0.25, "early hand-over: stops within a quarter of a second when every picture is late");
    show(60, 1);   // still from before the pause
    check(!guard.allowed(began + 9) && guard.allowed(began + 11), "early hand-over: comes back after 10 s");
    now = began + 11;
    show(10, 1);
    check(!guard.allowed(now + 15) && guard.allowed(now + 21), "early hand-over: a longer pause when it happens again");
    now += 21;
    show(3700, 0);
    show(10, 1);
    check(guard.allowed(now + 11), "early hand-over: a short pause again after a good minute");
}

int main() {
    earlyGuard();
    catchingUp();
    longGaps();
    drawBeforeRife();
    autoDelay();
    autoDetail();
    planAtOneIsTheWorkers();
    planAtTwo();
    cadences();
    vrrDetection();
    syncAndAdvice();
    fittedTargets();
    std::printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
