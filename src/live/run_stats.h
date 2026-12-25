// SPDX-License-Identifier: GPL-3.0-or-later
// The last minute's statistics for the Detailed overlay. The threads that show and make frames only add values; a
// thread of its own sums them up while the overlay shows them.
#pragma once

#include <array>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <thread>

namespace framaleon::live {

// All in ms.
enum class Series {
    GameFrames,    // from one of the game's frames to the next
    ShownFrames,   // from one new frame on screen to the next
    Delay,         // from a frame's arrival until it is on screen
    GpuTime,       // GPU work per game frame
};
constexpr int kSeriesCount = 4;

struct Sample {
    double time = 0;   // host seconds
    float ms = 0;
};

// -1 stands for "not enough data".
struct SeriesStats {
    static constexpr int kSeconds = 60, kColumns = 120;
    struct Column {
        float low = -1, high = -1;
    };
    double min = -1, avg = -1, max = -1;
    double slowest = -1;        // the mean of the slowest 1 %
    // The same as frame rates: the slowest second, all frames over all their time, the fastest second, and the rate at
    // the slowest 1 %.
    double fpsMin = -1, fpsAvg = -1, fpsMax = -1, fpsLow = -1;
    double latest = -1;
    std::array<Column, kColumns> columns{};   // for the plot, oldest first
    std::array<float, kSeconds> fps{};        // each whole second's frame rate, or -1
};

SeriesStats summarize(std::span<const Sample> samples, double now);

class RunStats {
public:
    using View = std::array<SeriesStats, kSeriesCount>;

    RunStats();
    ~RunStats();
    RunStats(const RunStats&) = delete;
    RunStats& operator=(const RunStats&) = delete;

    void add(Series series, double time, double ms);
    // A new frame reached the screen.
    void addShown(double time);
    // The picture is about to stand still for a reason other than the game: a pause, or a setting being applied.
    void interrupt();
    void reset();

    // Whether anyone looks at the statistics.
    void setActive(bool active);
    std::shared_ptr<const View> view() const;

private:
    void run();
    void addLocked(Series series, double time, double ms);

    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::array<std::deque<Sample>, kSeriesCount> samples_;
    std::array<bool, kSeriesCount> skipNext_{};
    double firstShown_ = -1, lastShown_ = -1;
    std::shared_ptr<const View> view_ = std::make_shared<View>();
    bool active_ = false, stopping_ = false, refresh_ = false;
    std::thread thread_;
};

} // namespace framaleon::live
