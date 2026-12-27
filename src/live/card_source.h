// SPDX-License-Identifier: GPL-3.0-or-later
// What capture has in common on all systems: which card to open and when, the status, and the frames' numbers and times.
#pragma once

#include "live/capture.h"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>

namespace framaleon::live {

class CardSource : public CaptureSource {
public:
    void stop() override;
    double fps() const override;
    std::string description() const override;
    CaptureStatus status() const override;
    void configure(const CaptureSettings& settings) override;

protected:
    CardSource(const CaptureSettings& settings, uint32_t width, uint32_t height);

    // A search for the card to open, and what to say when it finds none.
    struct Attempt {
        CaptureSettings settings;
        std::vector<Search> steps;   // what to look for, in this order
        CaptureState state = CaptureState::Lost;
        std::string problem, tried, page;

        // Whether this device is the one that a step looks for. Notes a webcam that is left alone.
        bool wants(const Search& step, const CaptureDevice& device);
        void failed(const CaptureDevice& device, const std::string& why);
        void denied(const std::string& why, const std::string& settingsPage = {});
    };

    virtual bool isOpen() const = 0;
    virtual bool openCard(Attempt& search) = 0;   // returns false when no card could be opened
    virtual void closeCard() = 0;                // does nothing when none is open
    // Both are called with mutex_ held.
    virtual CaptureColors colorsOf(const CaptureMode& mode) const;
    virtual bool mustReopen(const CaptureSettings& next) const;

    // For the reading thread. Opens a card when none is open; false after a wait without one.
    bool ready();
    CaptureMode modeFor(const CaptureDevice& device, const CaptureSettings& settings) const;
    void useMode(const CaptureMode& mode, const std::optional<CaptureColors>& driver);   // before the first frame can come
    void opened(const CaptureDevice& device);
    void say(const Attempt& search);   // shows its problem
    void lose(const std::string& why);
    void noFrame(double now);         // finds out whether the signal is lost
    // taken: when the frame began to arrive, or 0; arrival: when it was complete. counted: how far the card's own counter
    // moved, or 0 when it does not count.
    FrameStamp gotFrame(double taken, double arrival, double now, int64_t counted = 0);

    const uint32_t width_, height_;
    mutable std::mutex mutex_;   // guards what follows, but the reading thread may read mode_ without it
    std::condition_variable changed_;
    CaptureSettings settings_;
    CaptureStatus status_;
    CaptureMode mode_;
    std::optional<CaptureColors> driverColors_;
    std::atomic<bool> stopping_{false}, reopen_{false};

private:
    void setState(CaptureState state);

    // These belong to the reading thread.
    int64_t sequence_ = -1;
    bool restart_ = true;
    bool failing_ = false;   // the card opens, but stops before its first frame
    double opened_ = 0, lastFrame_ = 0, lastTime_ = 0, retryAt_ = 0;
};

} // namespace framaleon::live
