// SPDX-License-Identifier: GPL-3.0-or-later
// The overlay's statistics on series whose results are known.
#include "live/run_stats.h"
#include "live/run_watch.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

using namespace framaleon::live;

namespace {

int failures = 0, checks = 0;

void check(double got, double want, const std::string& what, double tolerance = 1e-4) {
    const bool ok = std::abs(got - want) <= tolerance;
    ++checks;
    if (!ok) ++failures;
    std::printf("%s %-70s %g, expected %g\n", ok ? "ok  " : "FAIL", what.c_str(), got, want);
}

constexpr size_t kGame = size_t(Series::GameFrames), kShown = size_t(Series::ShownFrames), kDelay = size_t(Series::Delay);

// The statistics' own thread sums up twice a second, and at once after a reset or when they are first shown.
RunStats::View viewOf(RunStats& stats) {
    stats.setActive(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const RunStats::View view = *stats.view();
    stats.setActive(false);
    return view;
}

void knownSeries() {
    // 1000 frames of 10 ms, of which 10 take 50 ms and one of those 100 ms.
    std::vector<Sample> samples;
    double time = 100.5;
    for (int i = 0; i < 1000; ++i) {
        const float ms = i % 100 == 50 ? (i == 550 ? 100.0f : 50.0f) : 10.0f;
        time += ms / 1e3;
        samples.push_back({time, ms});
    }
    const SeriesStats s = summarize(samples, time);
    const double total = 990 * 10 + 9 * 50 + 100;
    check(s.min, 10, "minimum");
    check(s.max, 100, "maximum");
    check(s.avg, total / 1000, "mean");
    check(s.slowest, 55, "slowest 1 %: the mean of the 10 slowest");
    check(s.fpsAvg, 1e6 / total, "average fps: frames over time");
    check(s.fpsLow, 1000.0 / 55, "1 % low: the rate at that mean");
    check(s.latest, 10, "latest");
    // Seconds hold 96 frames of 10 ms and one of 50, or 91 and the one of 100, give or take those at their edges.
    check(s.fpsMin, 92, "slowest second", 2);
    check(s.fpsMax, 97, "fastest second", 3.5);
}

void onlyTheLastMinute() {
    std::vector<Sample> samples;
    for (int i = 0; i < 100; ++i) samples.push_back({i * 0.1, 500});
    for (int i = 0; i < 600; ++i) samples.push_back({100 + i * 0.1, 100});
    const SeriesStats s = summarize(samples, 160);
    check(s.max, 100, "values older than a minute are gone");
    check(s.columns.front().high, 100, "the plot starts a minute ago");
    check(s.columns.back().low, 100, "and ends now");
}

void tooLittle() {
    std::vector<Sample> samples(9, Sample{10, 5});
    SeriesStats s = summarize(samples, 10);
    check(s.avg, -1, "9 values: no mean");
    check(s.fpsAvg, -1, "9 values: no frame rate");
    samples.resize(99, Sample{10, 5});
    s = summarize(samples, 10);
    check(s.avg, 5, "99 values: a mean");
    check(s.slowest, -1, "but no slowest 1 %");
    check(s.fpsMin, -1, "and no slowest second before a full one");
    s = summarize({}, 10);
    check(s.avg, -1, "nothing: nothing");
}

void whatIsLeftOut() {
    RunStats stats;
    using framaleon::live::Series;
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    double time = now - 20;
    const auto play = [&](int frames, double ms) {
        for (int i = 0; i < frames; ++i) {
            time += ms / 1e3;
            stats.addShown(time);
            stats.add(Series::Delay, time, ms);
        }
    };
    play(60, 30);     // start-up: 1.8 s of slow frames
    play(20, 10);     // still within the first 2 s
    play(300, 10);
    stats.interrupt();
    time += 0.3;      // a short pause
    play(300, 10);
    time += 3;        // a still picture
    play(300, 10);
    RunStats::View view = viewOf(stats);
    check(view[kShown].max, 10, "start-up, pauses and still pictures are left out", 0.01);
    check(view[kShown].fpsAvg, 100, "and not counted as time", 0.05);
    check(view[kDelay].avg, 10, "the delay's mean", 0.01);
    check(view[kGame].avg, -1, "a series without values");
    time += 0.2;      // a hitch
    play(1, 10);
    view = viewOf(stats);
    check(view[kShown].max, 210, "a hitch is counted", 0.01);
    stats.reset();
    view = viewOf(stats);
    check(view[kShown].avg, -1, "reset clears all");
}

// The console goes off after two minutes and stays off, and the refreshes missed meanwhile say nothing about the computer.
void aPictureThatStops() {
    RunWatch watch(100);
    CaptureStatus card;
    int64_t missed = 0;
    const auto pass = [&](double from, double to, CaptureState state, const char* problem = "") {
        card.state = state;
        card.problem = problem;
        const bool picture = state == CaptureState::Running;
        for (double t = from; t < to; ++t) {
            missed += picture ? 1 : 60;
            watch.add({t + 1, &card, picture ? 30.0 : 0.0, picture ? 60.0 : 0.0, picture ? 50.0 : t * 1e3, picture ? t / 10 : 0, missed});
        }
    };
    pass(100, 102, CaptureState::Waiting);
    pass(102, 222, CaptureState::Running);
    pass(222, 672, CaptureState::NoFrames);
    check(watch.firstPictureSec(), 3, "the first picture came after");
    check(watch.pictureSec(), 120, "time with a picture");
    check(watch.steadySec(), 0, "none now");
    check(watch.stops(), 1, "stops");
    check(watch.stoppedSec(), 450, "time without");
    check(watch.stopReason() == "no signal", 1, "for want of a signal");
    check(watch.usualFpsIn(), 30, "the game's usual rate");
    check(watch.usualDelayMs(), 50, "the usual delay");
    check(double(missed - watch.missedWithout()), 120, "refreshes missed with a picture");
    check(watch.gpuMsAtStart(), 13.1, "the graphics card's time after half a minute");
    pass(672, 675, CaptureState::Running);
    pass(675, 676, CaptureState::Lost, "unplugged");
    check(watch.stops() * 10 + (watch.stopReason() == "unplugged"), 21, "a second stop, unplugged");
    card.problem = "Anna's card: error 0xC00D3EA3";
    check(stopReason(card) == "error 0xC00D3EA3", 1, "an error without the card's name");
}

} // namespace

int main() {
    aPictureThatStops();
    knownSeries();
    onlyTheLastMinute();
    tooLittle();
    whatIsLeftOut();
    std::printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
