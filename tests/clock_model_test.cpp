// SPDX-License-Identifier: GPL-3.0-or-later
// The app's clocks against simulated ones, with drift and jitter.
#include "live/clock_model.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>
#include <string>

using namespace framaleon::live;

namespace {

int failures = 0, checks = 0;

void check(bool ok, const std::string& what, double value) {
    ++checks;
    if (!ok) ++failures;
    std::printf("%s %-66s %g\n", ok ? "ok  " : "FAIL", what.c_str(), value);
}

// Line fit: 1.5 ms jitter, +40 ppm; rate within 30 ppm by 10 s, phase within 0.5 ms by 2 s.
void fitConvergence() {
    std::mt19937_64 random(7);
    std::normal_distribution<double> gauss(0, 0.0015);
    LineFit::Config config;
    config.nominalPeriod = 1001.0 / 60000;
    LineFit fit(config);
    const double period = config.nominalPeriod / (1 + 40e-6);
    double phaseAt2 = 0, rateAt10 = 0;
    for (int n = 0; n < 1200; ++n) {
        fit.add(n, n * period + gauss(random));
        if (n == 120) phaseAt2 = std::abs(fit.timeAt(n) - n * period);
        if (n == 600) rateAt10 = std::abs(fit.period() / period - 1) * 1e6;
    }
    check(phaseAt2 < 0.0005, "fit: phase error at 2 s (s) < 0.5 ms", phaseAt2);
    check(rateAt10 < 30, "fit: rate error at 10 s (ppm) < 30", rateAt10);
}

// 5 % of frames late by 10-20 ms: they are left out, the phase stays within 0.3 ms.
void fitLateFrames() {
    std::mt19937_64 random(8);
    std::normal_distribution<double> gauss(0, 0.0015);
    std::uniform_real_distribution<double> uniform(0, 1);
    LineFit fit(LineFit::Config{});
    const double period = 1.0 / 60;
    int outliers = 0;
    for (int n = 0; n < 1800; ++n) {
        double t = n * period + gauss(random);
        if (uniform(random) < 0.05) t += 0.010 * (1 + uniform(random));
        outliers += fit.add(n, t) == LineFit::Added::Outlier;
    }
    const double bias = std::abs(fit.timeAt(1800) - 1800 * period);
    check(bias < 0.0003, "fit: phase bias with 5% late frames (s) < 0.3 ms", bias);
    check(outliers > 50, "fit: late frames rejected as outliers (> 50 of ~90)", outliers);
}

// A 5 ms step in the clock: the fit restarts within 15 frames and then predicts within 1 ms.
void fitStep() {
    LineFit fit(LineFit::Config{});
    const double period = 1.0 / 60;
    int resetAt = -1;
    for (int n = 0; n < 1200; ++n) {
        const double t = n * period + (n >= 600 ? 0.005 : 0);
        if (fit.add(n, t) == LineFit::Added::Reset && resetAt < 0) resetAt = n;
    }
    const double error = std::abs(fit.timeAt(1200) - (1200 * period + 0.005));
    check(resetAt >= 600 && resetAt < 615, "fit: restart after a 5 ms step (frame)", resetAt);
    check(error < 0.001, "fit: prediction after the step (s) < 1 ms", error);
}

// A card that says 60 fps, sends 59.94 and drifts by 100 ppm. Steady rate and phase after 10 s, for every seed.
void captureClock(uint64_t seed) {
    std::mt19937_64 random(seed);
    std::normal_distribution<double> gauss(0, 0.0015);
    CaptureClock clock(60);
    const double period = 1001.0 / 60000 / (1 + 100e-6);
    double rate = 0, phase = 0;
    for (int n = 0; n < 3600; ++n) {
        clock.add(n, n * period + std::clamp(gauss(random), -0.004, 0.004));
        if (n < 600) continue;
        rate = std::max(rate, std::abs(clock.fit().period() / period - 1) * 1e6);
        phase = std::max(phase, std::abs(clock.fit().timeAt(n) - n * period));
    }
    const std::string s = " [seed " + std::to_string(seed) + "]";
    check(rate < 100, "capture: rate error after 10 s (ppm) < 100" + s, rate);
    check(phase < 0.0008, "capture: phase error after 10 s (s) < 0.8 ms" + s, phase);
}

// Sound in blocks of 5 ms from a clock that is `ppm` fast, starting 20 ms off, with 0.5 ms of noise.
void soundLoop(double ppm, uint64_t seed) {
    std::mt19937_64 random(seed);
    std::normal_distribution<double> gauss(0, 0.0005);
    SoundLoop loop;
    double error = 0.020, late = 0, ratio = 0;
    int jumps = 0, count = 0;
    constexpr double kBlock = 0.005;
    for (int n = 0; n < int(600 / kBlock); ++n) {
        jumps += loop.add(error + gauss(random), n * kBlock);
        error += (1 + ppm * 1e-6 - loop.ratio()) * kBlock;
        if (n * kBlock < 300) continue;
        late = std::max(late, std::abs(error));
        ratio += loop.ratio();
        ++count;
    }
    const std::string s = " [" + std::to_string(int(ppm)) + " ppm, seed " + std::to_string(seed) + "]";
    check(jumps == 0, "sound: no jumps" + s, jumps);
    check(late < 0.001, "sound: error after 5 minutes (s) < 1 ms" + s, late);
    check(std::abs((ratio / count - 1) * 1e6 - ppm) < 5, "sound: rate (ppm) within 5" + s, (ratio / count - 1) * 1e6);
}

void soundJump() {
    SoundLoop loop;
    check(!loop.add(0.039, 0) && loop.add(0.041, 0.005) && loop.ratio() == 1, "sound: jumps above 40 ms, then starts afresh",
          loop.ratio());
}

} // namespace

int main() {
    fitConvergence();
    fitLateFrames();
    fitStep();
    for (uint64_t seed = 1; seed <= 20; ++seed) {
        captureClock(seed);
        for (const double ppm : {-300.0, 0.0, 300.0}) soundLoop(ppm, seed);
    }
    soundJump();
    std::printf("%d of %d checks passed\n", checks - failures, checks);
    return failures == 0 ? 0 : 1;
}
