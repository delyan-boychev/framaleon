// SPDX-License-Identifier: GPL-3.0-or-later
// What happened in this run, for the reports: how steady the picture was, and the usual rates.
#pragma once

#include "live/capture.h"
#include "percentile.h"

#include <cstdint>
#include <string>
#include <vector>

namespace framaleon::live {

class RunWatch {
public:
    // The app as it is now. Without a card, a file plays and there is always a picture.
    struct Second {
        double time = 0;   // host seconds
        const CaptureStatus* card = nullptr;
        double fpsIn = 0, fpsOut = 0, delayMs = 0, gpuMs = 0;
        int64_t missed = 0;   // refreshes since the start
    };

    explicit RunWatch(double started) : started_(started), last_(started) {}
    void add(const Second& now);   // about once a second

    double pictureSec() const { return pictureSec_; }        // how long there was a picture
    double steadySec() const { return steadySec_; }          // and for how long without a stop
    double firstPictureSec() const { return firstPicture_; }   // from the start, or -1
    int stops() const { return stops_; }
    double stoppedSec() const { return stoppedSec_; }
    const std::string& stopReason() const { return reason_; }   // of the last stop
    int64_t missedWithout() const { return missedWithout_; }    // refreshes missed while there was no picture
    double gpuMsAtStart() const { return gpuAtStart_; }         // after half a minute with a picture, or -1

    // The median over the time with a picture, or -1.
    double usualFpsIn() const { return usual(fpsIn_); }
    double usualFpsOut() const { return usual(fpsOut_); }
    double usualDelayMs() const { return usual(delayMs_); }

private:
    static double usual(const std::vector<float>& values) { return values.empty() ? -1 : median(values); }

    double started_, last_;
    double pictureSec_ = 0, steadySec_ = 0, stoppedSec_ = 0, firstPicture_ = -1, gpuAtStart_ = -1;
    int stops_ = 0;
    std::string reason_;
    int64_t missed_ = 0, missedWithout_ = 0;
    std::vector<float> fpsIn_, fpsOut_, delayMs_;
};

// Why there is no picture, in a few words and without names.
std::string stopReason(const CaptureStatus& card);

} // namespace framaleon::live
