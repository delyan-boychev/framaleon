#include "replay.h"

#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <exception>
#include <map>
#include <mutex>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <thread>
#include <utility>

namespace framaleon {
namespace {

struct Anchor {
    int64_t tick;
    FramePtr pixels;
};

struct Captured {
    FramePtr pixels;
    Clock::time_point ready;
};

struct Interval {
    Anchor left, right;
    uint64_t scene;
};

struct Generated {
    FramePtr pixels;
    int64_t leftTick;
    Clock::time_point ready;
    double inferenceMs;
};

struct State {
    std::mutex mutex;
    std::condition_variable_any changed;
    std::map<int64_t, Captured> anchors;
    std::map<int64_t, Generated> generated;
    std::optional<Interval> pending;
    std::exception_ptr error;
    bool sourceEnded = false;
    int64_t lastInput = 0, nextOutput = 0;
    int64_t replacedJobs = 0, expiredJobs = 0, lateFrames = 0, discardedAnchors = 0;
};

double millis(Clock::duration duration) {
    return std::chrono::duration<double, std::milli>(duration).count();
}

} // namespace

void replay(const ReplayConfig& config, FramePtr first, const ReadFrame& read, const CompareFrames& compare,
            const GenerateFrames& generate, std::ostream& report) {
    using namespace std::chrono;
    State shared;
    const auto epoch = Clock::now();
    const auto delay = duration_cast<Clock::duration>(duration<double, std::milli>(config.lookaheadMs));
    const auto sourceTime = [&](int64_t tick) {
        return epoch + nanoseconds(tick * config.fpsDenominator * 1'000'000'000 / config.fpsNumerator);
    };
    const auto deadline = [&](int64_t tick) { return sourceTime(tick) + delay; };
    const size_t window = size_t(std::ceil(config.lookaheadMs * double(config.fpsNumerator) /
                                           (1000.0 * double(config.fpsDenominator)))) + size_t(config.maxGap) + 2;
    const auto failed = [&] {
        std::lock_guard lock(shared.mutex);
        shared.error = std::current_exception();
        shared.changed.notify_all();
    };

    std::jthread capture([&, first](std::stop_token stop) {
        try {
            Anchor left{0, first};
            uint64_t scene = 0;
            Frame next(first->size());
            for (int64_t tick = 1; !stop.stop_requested() && read(next); ++tick) {
                std::this_thread::sleep_until(sourceTime(tick));
                if (stop.stop_requested()) break;
                const auto kind = compare(*left.pixels, next, tick - left.tick);
                if (kind == FrameChange::Cut) ++scene;
                std::optional<Anchor> right;
                if (kind != FrameChange::Duplicate) {
                    right.emplace(tick, std::make_shared<const Frame>(std::move(next)));
                    next = Frame(first->size());
                }
                {
                    std::lock_guard lock(shared.mutex);
                    shared.lastInput = tick;
                    if (!right) continue;
                    shared.anchors.emplace(tick, Captured{right->pixels, Clock::now()});
                    if (shared.anchors.size() > window) {
                        shared.anchors.erase(shared.anchors.begin());
                        ++shared.discardedAnchors;
                    }
                    if (generate && kind == FrameChange::Motion && tick - left.tick >= 2 &&
                        tick - left.tick <= config.maxGap) {
                        shared.replacedJobs += shared.pending.has_value();
                        shared.pending = Interval{left, *right, scene};
                        shared.changed.notify_one();
                    }
                }
                left = std::move(*right);
            }
            std::lock_guard lock(shared.mutex);
            shared.sourceEnded = true;
            shared.changed.notify_all();
        } catch (...) {
            failed();
        }
    });

    std::jthread inference([&](std::stop_token stop) {
        try {
            while (!stop.stop_requested()) {
                std::optional<Interval> interval;
                {
                    std::unique_lock lock(shared.mutex);
                    shared.changed.wait(lock, stop, [&] {
                        return shared.pending || shared.sourceEnded || shared.error;
                    });
                    if (stop.stop_requested() || shared.error || !shared.pending) break;
                    interval = std::exchange(shared.pending, std::nullopt);
                    if (interval->right.tick - 1 < shared.nextOutput ||
                        Clock::now() >= deadline(interval->right.tick - 1)) {
                        ++shared.expiredJobs;
                        continue;
                    }
                }
                const auto start = Clock::now();
                const int count = int(interval->right.tick - interval->left.tick - 1);
                auto frames = generate(*interval->left.pixels, *interval->right.pixels, interval->left.tick, count, interval->scene);
                const auto ready = Clock::now();
                if (frames.size() != size_t(count)) throw std::runtime_error("Replay renderer returned the wrong frame count");
                std::lock_guard lock(shared.mutex);
                for (int i = 0; i < count; ++i) {
                    const int64_t tick = interval->left.tick + i + 1;
                    if (tick >= shared.nextOutput && ready <= deadline(tick) && shared.generated.size() < window) {
                        shared.generated.emplace(tick, Generated{
                            std::move(frames[i]), interval->left.tick, ready, millis(ready - start),
                        });
                    } else {
                        ++shared.lateFrames;
                    }
                }
            }
        } catch (...) {
            failed();
        }
    });

    report << "tick,deadline_ms,wake_late_ms,decision,anchor_tick,anchor_age_ms,ready_ms,inference_ms,pixel_sample\n";
    Anchor last{0, std::move(first)};
    for (int64_t tick = 0;; ++tick) {
        const auto due = deadline(tick);
        std::this_thread::sleep_until(due);
        auto now = Clock::now();
        const char* decision = "repeat";
        std::optional<Generated> generated;
        FramePtr selected;
        {
            std::lock_guard lock(shared.mutex);
            now = Clock::now();
            if (shared.error) std::rethrow_exception(shared.error);
            if (shared.sourceEnded && tick > shared.lastInput) break;
            shared.nextOutput = tick + 1;
            auto nextAnchor = shared.anchors.upper_bound(tick);
            while (nextAnchor != shared.anchors.begin() && std::prev(nextAnchor)->second.ready > due) {
                --nextAnchor;
            }
            if (nextAnchor != shared.anchors.begin()) {
                const auto previous = std::prev(nextAnchor);
                last = {previous->first, std::move(previous->second.pixels)};
                shared.anchors.erase(shared.anchors.begin(), nextAnchor);
            }
            const auto ready = shared.generated.find(tick);
            if (now >= deadline(tick + 1)) {
                decision = "scheduler_miss";
            } else if (last.tick == tick) {
                selected = last.pixels;
                decision = "original";
            } else if (ready != shared.generated.end()) {
                generated = std::move(ready->second);
                selected = generated->pixels;
                decision = "generated";
            } else {
                selected = last.pixels;
            }
            shared.generated.erase(shared.generated.begin(), shared.generated.upper_bound(tick));
        }
        const int64_t anchorTick = generated ? generated->leftTick : last.tick;
        report << tick << ',' << millis(due - epoch) << ',' << millis(now - due) << ','
               << decision << ',' << anchorTick << ',' << millis(now - sourceTime(anchorTick)) << ',';
        if (generated) report << millis(generated->ready - epoch) << ',' << generated->inferenceMs;
        else report << ',';
        report << ',';
        if (selected) {
            uint32_t sample = 0;
            for (size_t i = 0; i < 16; ++i) sample = sample * 31 + selected->at(i * (selected->size() / 16));
            report << sample;
        }
        report << '\n';
    }
    capture.request_stop();
    inference.request_stop();
    capture.join();
    inference.join();
    if (shared.error) std::rethrow_exception(shared.error);
    if (!report.flush()) throw std::runtime_error("Could not finish replay report");
    std::fprintf(stderr, "Replay: %lld replaced jobs, %lld expired jobs, %lld late frames, %lld discarded anchors\n",
                 static_cast<long long>(shared.replacedJobs), static_cast<long long>(shared.expiredJobs),
                 static_cast<long long>(shared.lateFrames), static_cast<long long>(shared.discardedAnchors));
}

} // namespace framaleon
