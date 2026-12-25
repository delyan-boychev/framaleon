// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/run_stats.h"

#include "live/host_clock.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <vector>

namespace framaleon::live {

namespace {

constexpr double kStartUpSec = 2.0;     // left out after the first frame
constexpr double kStillMs = 500;        // a picture that stands still this long is a menu or a pause, not a slow frame
constexpr double kUpdateSec = 0.5;
constexpr size_t kEnough = 10;          // values needed for a minimum, mean and maximum,
constexpr size_t kEnoughForSlowest = 100;   // and for the slowest 1 %
constexpr double kFullSecondMs = 800;   // a second with less than this in it is not counted

} // namespace

SeriesStats summarize(std::span<const Sample> samples, double now) {
    SeriesStats out;
    out.fps.fill(-1);
    // Columns and seconds start at round times, so the plot does not shimmer as it moves.
    constexpr double kColumnSec = double(SeriesStats::kSeconds) / SeriesStats::kColumns;
    const double columnsEnd = std::ceil(now / kColumnSec) * kColumnSec, secondsEnd = std::floor(now);
    std::array<double, SeriesStats::kSeconds> sums{};
    std::array<int, SeriesStats::kSeconds> counts{};
    std::vector<float> values;
    values.reserve(samples.size());
    double sum = 0;
    for (const Sample& sample : samples) {
        if (sample.time <= now - SeriesStats::kSeconds) continue;
        values.push_back(sample.ms);
        sum += sample.ms;
        const int column = std::clamp(SeriesStats::kColumns - 1 - int((columnsEnd - sample.time) / kColumnSec), 0,
                                      SeriesStats::kColumns - 1);
        SeriesStats::Column& c = out.columns[size_t(column)];
        c.low = c.low < 0 ? sample.ms : std::min(c.low, sample.ms);
        c.high = std::max(c.high, sample.ms);
        const int second = SeriesStats::kSeconds - int(std::ceil(secondsEnd - sample.time));
        if (sample.time < secondsEnd && second >= 0) {
            sums[size_t(second)] += sample.ms;
            ++counts[size_t(second)];
        }
    }
    if (values.empty()) return out;
    out.latest = values.back();
    for (size_t i = 0; i < sums.size(); ++i) {
        if (sums[i] < kFullSecondMs) continue;
        const double fps = counts[i] * 1e3 / sums[i];
        out.fps[i] = float(fps);
        out.fpsMin = out.fpsMin < 0 ? fps : std::min(out.fpsMin, fps);
        out.fpsMax = std::max(out.fpsMax, fps);
    }
    if (values.size() < kEnough) return out;
    out.avg = sum / double(values.size());
    if (out.avg > 0) out.fpsAvg = 1e3 / out.avg;
    const auto [low, high] = std::minmax_element(values.begin(), values.end());
    out.min = *low;
    out.max = *high;
    if (values.size() < kEnoughForSlowest) return out;
    const size_t slow = std::max<size_t>(1, size_t(std::lround(double(values.size()) / 100)));
    std::nth_element(values.begin(), values.begin() + std::ptrdiff_t(slow - 1), values.end(), std::greater<>());
    double slowSum = 0;
    for (size_t i = 0; i < slow; ++i) slowSum += values[i];
    out.slowest = slowSum / double(slow);
    if (out.slowest > 0) out.fpsLow = 1e3 / out.slowest;
    return out;
}

RunStats::RunStats() : thread_([this] { run(); }) {}

RunStats::~RunStats() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    changed_.notify_all();
    thread_.join();
}

void RunStats::addLocked(Series series, double time, double ms) {
    if (firstShown_ < 0 || time < firstShown_ + kStartUpSec) return;
    bool& skip = skipNext_[size_t(series)];
    const bool interval = series == Series::GameFrames || series == Series::ShownFrames;
    if (interval && (skip || ms > kStillMs)) {
        skip = false;
        return;
    }
    auto& samples = samples_[size_t(series)];
    samples.push_back({time, float(ms)});
    while (samples.front().time < time - SeriesStats::kSeconds) samples.pop_front();
}

void RunStats::add(Series series, double time, double ms) {
    std::lock_guard lock(mutex_);
    addLocked(series, time, ms);
}

void RunStats::addShown(double time) {
    std::lock_guard lock(mutex_);
    if (firstShown_ < 0) firstShown_ = time;
    if (lastShown_ >= 0) addLocked(Series::ShownFrames, time, (time - lastShown_) * 1e3);
    lastShown_ = time;
}

void RunStats::interrupt() {
    std::lock_guard lock(mutex_);
    skipNext_.fill(true);
}

void RunStats::reset() {
    std::lock_guard lock(mutex_);
    for (auto& samples : samples_) samples.clear();
    refresh_ = true;
    changed_.notify_all();
}

void RunStats::setActive(bool active) {
    std::lock_guard lock(mutex_);
    if (active == active_) return;
    active_ = refresh_ = active;
    changed_.notify_all();
}

std::shared_ptr<const RunStats::View> RunStats::view() const {
    std::lock_guard lock(mutex_);
    return view_;
}

void RunStats::run() {
    std::array<std::vector<Sample>, kSeriesCount> copies;
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        if (!active_) {
            changed_.wait(lock, [&] { return stopping_ || active_; });
            continue;
        }
        refresh_ = false;
        for (size_t i = 0; i < copies.size(); ++i) copies[i].assign(samples_[i].begin(), samples_[i].end());
        lock.unlock();
        auto view = std::make_shared<View>();
        const double now = hostSeconds();
        for (size_t i = 0; i < copies.size(); ++i) (*view)[i] = summarize(copies[i], now);
        lock.lock();
        view_ = std::move(view);
        changed_.wait_for(lock, std::chrono::duration<double>(kUpdateSec), [&] { return stopping_ || refresh_; });
    }
}

} // namespace framaleon::live
