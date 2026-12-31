// SPDX-License-Identifier: GPL-3.0-or-later
// The clocks that the live app follows: the capture card's, the screen's and the sound device's. Times are seconds of the
// host's monotonic clock.
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <utility>

namespace framaleon::live {

// A robust linear fit of event times against their index. Late frames are left out as outliers; a run of outliers on
// one side means the clock changed and restarts the fit. A nominal period adds a prior that settles the first seconds.
class LineFit {
public:
    struct Config {
        double nominalPeriod = 0;      // seconds; 0 = unknown (no prior; the first two samples set the slope)
        double priorPpm = 200;         // the prior's standard deviation around the nominal period
        double windowSec = 30;         // samples older than this (behind the newest) leave the fit
        double outlierFloorSec = 0.0015;
        double outlierSigmas = 4;
        double minSigmaSec = 0.0001;   // jitter assumed at least this (keeps the prior's weight finite)
        int resetRun = 12;             // this many outliers in a row on the same side restart the fit
    };
    enum class Added { Inlier, Outlier, Reset };

    explicit LineFit(const Config& config);
    Added add(int64_t index, double time);
    void reset(double nominalPeriod);
    // Applies a new prior to the samples already in the window.
    void setPrior(double nominalPeriod, double priorPpm);

    bool valid() const { return count_ > 0 && period_ > 0; }
    double period() const { return period_; }
    double timeAt(double index) const { return base_ + period_ * (index - double(ref_)); }
    double indexAt(double time) const { return double(ref_) + (time - base_) / period_; }
    double sigma() const { return sigma_; }            // inlier residual RMS
    size_t count() const { return count_; }            // inliers in the window
    double spanSec() const;                            // time covered by the window's inliers

private:
    void refit();
    void rebuildSums();
    Config config_;
    std::deque<std::pair<int64_t, double>> samples_;   // inliers, oldest first
    // Sums over the inliers, relative to (sumRef_, sumBase_).
    int64_t sumRef_ = 0;
    double sumBase_ = 0, sx_ = 0, sy_ = 0, sxx_ = 0, sxy_ = 0, syy_ = 0;
    size_t count_ = 0, sinceRebuild_ = 0;
    int64_t ref_ = 0;
    double base_ = 0, period_ = 0, sigma_ = 0;
    std::deque<std::pair<int64_t, double>> outliers_;   // the current run of outliers
    int outlierSide_ = 0;
};

// The capture card's clock: when each capture tick happens. Cards say 60 fps for 59.94 as well, so after a few seconds the
// measured rate decides which standard rate it is.
class CaptureClock {
public:
    explicit CaptureClock(double fps);
    void add(int64_t tick, double time);
    const LineFit& fit() const { return fit_; }

private:
    static constexpr double kPriorPpm = 1500;
    LineFit fit_;
    bool rateKnown_ = false;
};

// Holds the sound on the picture by playing it slightly faster or slower: a PI loop on the low-passed error.
class SoundLoop {
public:
    // The error is > 0 when too much sound is waiting. Returns true when it is too large to correct smoothly and the
    // sound should jump.
    bool add(double errorSec, double now);
    double ratio() const { return 1 + correction_; }   // how fast to play
    // The error was taken away by other means. Keeps what was learned about the speed.
    void arrived() {
        filtered_ = correction_ = 0;
        time_ = -1;
    }

private:
    static constexpr double kResyncSec = 0.040;        // as in GStreamer
    static constexpr double kFilterSec = 1.0;          // as in mpv
    static constexpr double kRecoverySec = 10, kIntegralSec = 60, kErrorClampSec = 0.020;
    static constexpr double kMaxCorrection = 1250e-6, kIntegralClamp = 500e-6;
    double integral_ = 0, correction_ = 0, time_ = -1, filtered_ = 0;
};

} // namespace framaleon::live
