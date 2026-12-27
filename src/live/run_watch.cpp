// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/run_watch.h"

#include <algorithm>
#include <cstddef>

namespace framaleon::live {

namespace {

constexpr double kSettleSec = 3;    // the rates are of the last second, and the first frames are slow
constexpr double kStartSec = 30;
constexpr size_t kMostSeconds = 4 * 3600;

} // namespace

std::string stopReason(const CaptureStatus& card) {
    switch (card.state) {
    case CaptureState::Running: return "";
    case CaptureState::Waiting: return "waiting";
    case CaptureState::NoFrames: return "no signal";
    case CaptureState::Denied: return "blocked";
    case CaptureState::Lost: break;
    }
    for (const char* reason : {"unplugged", "in use by another program", "not found"}) {
        if (card.problem.find(reason) != std::string::npos) return reason;
    }
    if (card.problem.rfind("no capture card found", 0) == 0) return "not found";
    const size_t error = card.problem.find("error 0x");
    return error == std::string::npos ? "lost" : card.problem.substr(error, 16);
}

void RunWatch::add(const Second& now) {
    const double passed = std::max(0.0, now.time - last_);
    last_ = now.time;
    const bool picture = !now.card || now.card->state == CaptureState::Running;
    if (picture) {
        if (firstPicture_ < 0) firstPicture_ = now.time - started_;
        pictureSec_ += passed;
        steadySec_ += passed;
        if (gpuAtStart_ < 0 && pictureSec_ >= kStartSec && now.gpuMs > 0) gpuAtStart_ = now.gpuMs;
        if (steadySec_ >= kSettleSec && fpsIn_.size() < kMostSeconds) {
            fpsIn_.push_back(float(now.fpsIn));
            fpsOut_.push_back(float(now.fpsOut));
            delayMs_.push_back(float(now.delayMs));
        }
    } else {
        if (firstPicture_ >= 0) {
            if (steadySec_ > 0) {
                ++stops_;
                reason_ = live::stopReason(*now.card);
            }
            stoppedSec_ += passed;
        }
        steadySec_ = 0;
        missedWithout_ += now.missed - missed_;
    }
    missed_ = now.missed;
}

} // namespace framaleon::live
