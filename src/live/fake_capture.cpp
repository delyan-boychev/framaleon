// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/fake_capture.h"

#include "live/host_clock.h"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace framaleon::live {

namespace {

class FakeCapture : public CaptureSource {
public:
    FakeCapture(const std::string& faults, const FileSourceOptions& file) : options_(file) {
        std::istringstream list(faults);
        for (std::string item; std::getline(list, item, ',');) {
            const auto equals = item.find('=');
            const auto value = faults_.find(item.substr(0, equals));
            if (equals == std::string::npos || value == faults_.end()) {
                throw std::runtime_error("Unknown capture fault " + item);
            }
            value->second = std::atof(item.c_str() + equals + 1);
        }
        source_ = std::make_unique<FileSource>(options_);
        rate_ = source_->fps();
        CaptureMode mode{file.width, file.height, file.fpsNumerator, file.fpsDenominator, PixelFormat::Nv12};
        status_.device = "Test card";
        status_.mode = mode.name();
        status_.largest = source_->size();
        gone_ = faults_["unplug"] > 0 ? faults_["unplug"] : 1e12;
    }

    bool read(Frame& frame, FrameStamp& stamp) override {
        const double period = 1 / (rate_ * (1 + faults_["ppm"] * 1e-6));
        const int64_t drop = int64_t(faults_["drop"]), repeat = int64_t(faults_["repeat"]);
        if (start_ == 0) start_ = hostSeconds();
        for (;;) {
            if (double(number_) * period >= gone_) {
                setState(CaptureState::Lost);
                if (!sleepUntil(start_ + gone_ + faults_["back"])) return false;
                number_ = int64_t((gone_ + faults_["back"]) / period) + 1;
                gone_ = 1e12;
                sequenceBase_ = -number_;   // a card starts counting again
                restart_ = true;
            }
            const int64_t number = number_++;
            FrameStamp none;
            Frame next;
            if (!source_->read(next, none)) {
                source_ = std::make_unique<FileSource>(options_);
                if (!source_->read(next, none)) return false;
            }
            if (!repeat || number % repeat != repeat - 1 || last_.empty()) last_ = std::move(next);
            if (drop && number % drop == drop - 1) {
                std::lock_guard lock(mutex_);
                ++status_.missing;
                continue;
            }
            const double time = start_ + double(number) * period;
            const double late = faults_["transfer"] + faults_["jitter"] * std::uniform_real_distribution<>()(random_);
            if (!sleepUntil(time + late / 1e3)) return false;
            frame = last_;
            stamp = {sequenceBase_ + number + 1000000, time, std::exchange(restart_, false)};
            setState(CaptureState::Running);
            return true;
        }
    }

    double fps() const override { return rate_; }
    std::string description() const override { return status().device + ", " + status().mode; }
    CaptureStatus status() const override {
        std::lock_guard lock(mutex_);
        return status_;
    }
    void configure(const CaptureSettings&) override {}
    void stop() override {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        stopped_.notify_all();
    }

private:
    void setState(CaptureState state) {
        std::lock_guard lock(mutex_);
        status_.state = state;
        status_.problem = state == CaptureState::Lost ? "unplugged" : "";
    }
    // Returns false when stopped.
    bool sleepUntil(double time) {
        std::unique_lock lock(mutex_);
        while (!stopping_ && hostSeconds() < time) {
            stopped_.wait_for(lock, std::chrono::duration<double>(time - hostSeconds()));
        }
        return !stopping_;
    }

    FileSourceOptions options_;
    std::unique_ptr<FileSource> source_;
    std::map<std::string, double> faults_{{"ppm", 0},  {"transfer", 0}, {"jitter", 0}, {"drop", 0},
                                          {"repeat", 0}, {"unplug", 0}, {"back", 1}};
    double rate_ = 60, start_ = 0, gone_ = 0;
    int64_t number_ = 0, sequenceBase_ = 0;
    bool restart_ = true;
    Frame last_;
    std::mt19937 random_{1};
    mutable std::mutex mutex_;   // guards status_ and stopping_
    std::condition_variable stopped_;
    CaptureStatus status_;
    bool stopping_ = false;
};

} // namespace

std::unique_ptr<CaptureSource> openFakeCapture(const std::string& faults, const FileSourceOptions& file) {
    return std::make_unique<FakeCapture>(faults, file);
}

} // namespace framaleon::live
