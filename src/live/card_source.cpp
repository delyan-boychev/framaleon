// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/card_source.h"

#include "live/host_clock.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <utility>

namespace framaleon::live {

namespace {

// USB cards do not report a lost signal; the frames just stop.
constexpr double kNoFramesPeriods = 5;   // this many frame times without one count as no signal
constexpr double kFirstFrameSec = 3;     // cards need a moment to start
constexpr double kReopenSec = 3;         // reopen the card this often while there is no signal
constexpr double kRestartSec = 0.25;     // after a longer pause the clock starts afresh
constexpr double kSearchSec = 0.5;       // how often to look for a missing card
constexpr double kDeniedSec = 1;         // how often to try one that the system refused
constexpr double kOldestSec = 0.5;       // a driver's time further back than this is wrong

} // namespace

bool CardSource::Attempt::wants(const Search& step, const CaptureDevice& device) {
    const auto& [name, kind] = step;
    if (!name.empty()) return name == device.name || name == device.id;
    if (device.kind == kind) return true;
    if (device.kind == DeviceKind::Webcam && problem == noCardText("")) problem = noCardText(device.name);
    return false;
}

void CardSource::Attempt::failed(const CaptureDevice& device, const std::string& why) {
    tried = device.name;
    problem = device.name + ": " + why;
}

void CardSource::Attempt::denied(const std::string& why, const std::string& settingsPage) {
    state = CaptureState::Denied;
    problem = why;
    page = settingsPage;
}

CardSource::CardSource(const CaptureSettings& settings, uint32_t width, uint32_t height)
    : width_(width), height_(height), settings_(settings) {}

void CardSource::stop() {
    std::lock_guard lock(mutex_);
    stopping_ = true;
    changed_.notify_all();
}

double CardSource::fps() const {
    std::lock_guard lock(mutex_);
    return mode_.fps();
}

std::string CardSource::description() const {
    std::lock_guard lock(mutex_);
    return status_.device.empty() ? std::string("capture card") : status_.device + ", " + status_.mode;
}

CaptureStatus CardSource::status() const {
    std::lock_guard lock(mutex_);
    return status_;
}

void CardSource::configure(const CaptureSettings& settings) {
    std::lock_guard lock(mutex_);
    if (mustReopen(settings)) reopen_ = true;
    settings_ = settings;
    status_.colors = colorsOf(mode_);
    changed_.notify_all();
}

CaptureColors CardSource::colorsOf(const CaptureMode& mode) const {
    return captureColors(settings_, mode, driverColors_ ? &*driverColors_ : nullptr);
}

bool CardSource::mustReopen(const CaptureSettings& next) const {
    return next.device != settings_.device || next.mode != settings_.mode;
}

bool CardSource::ready() {
    if (reopen_.exchange(false)) {
        closeCard();
        retryAt_ = 0;
    }
    if (isOpen()) return true;
    if (hostSeconds() >= retryAt_) {
        Attempt search;
        {
            std::lock_guard lock(mutex_);
            search.settings = settings_;
            search.steps = searches(settings_.device, status_.device);
        }
        const std::string& chosen = search.settings.device;
        search.problem = chosen.empty() ? noCardText("") : chosen + " not found";
        if (openCard(search)) return true;
        if (search.state == CaptureState::Denied) retryAt_ = hostSeconds() + kDeniedSec;
        say(search);
    }
    std::unique_lock lock(mutex_);
    changed_.wait_for(lock, std::chrono::duration<double>(kSearchSec), [&] { return stopping_ || reopen_; });
    return false;
}

CaptureMode CardSource::modeFor(const CaptureDevice& device, const CaptureSettings& settings) const {
    ModeWish wish;
    parseModeWish(settings.mode, wish);
    return *chooseMode(device.modes, wish, width_, height_);
}

void CardSource::useMode(const CaptureMode& mode, const std::optional<CaptureColors>& driver) {
    std::lock_guard lock(mutex_);
    mode_ = mode;
    driverColors_ = driver;
    status_.colors = colorsOf(mode);
}

void CardSource::opened(const CaptureDevice& device) {
    opened_ = hostSeconds();
    restart_ = true;
    std::lock_guard lock(mutex_);
    status_.device = device.name;
    status_.model = device.model.empty() ? device.name : device.model;
    status_.id = device.id;
    status_.mode = mode_.name();
    status_.largest = largestPicture(device.modes, settings_.mode);
    if (failing_) return;   // the message stays until a frame comes
    if (status_.state != CaptureState::NoFrames) status_.state = CaptureState::Waiting;
    status_.problem.clear();
    status_.page.clear();
    std::fprintf(stderr, "Framaleon live: %s (%s): %s, BT.%s %s range\n", device.name.c_str(), device.id.c_str(),
                 status_.mode.c_str(), status_.colors.bt709 ? "709" : "601", status_.colors.full ? "full" : "limited");
}

void CardSource::say(const Attempt& search) {
    std::lock_guard lock(mutex_);
    if (status_.problem != search.problem) std::fprintf(stderr, "Framaleon live: %s\n", search.problem.c_str());
    status_.state = search.state;
    status_.problem = search.problem;
    status_.tried = search.tried;
    status_.page = search.page;
}

void CardSource::lose(const std::string& why) {
    closeCard();
    retryAt_ = hostSeconds() + kSearchSec;
    std::lock_guard lock(mutex_);
    if (!failing_) std::fprintf(stderr, "Framaleon live: %s: %s\n", status_.device.c_str(), why.c_str());
    failing_ = lastFrame_ < opened_;
    status_.state = CaptureState::Lost;
    status_.problem = why;
    status_.page.clear();
}

void CardSource::setState(CaptureState state) {
    std::lock_guard lock(mutex_);
    if (status_.state == state) return;
    status_.state = state;
    status_.problem.clear();
    status_.page.clear();
    std::fprintf(stderr, "Framaleon live: %s: %s\n", status_.device.c_str(),
                 state == CaptureState::Running ? "receiving frames" : "no signal");
}

void CardSource::noFrame(double now) {
    const double since = now - std::max(lastFrame_, opened_);
    const double limit = lastFrame_ > opened_ ? kNoFramesPeriods / mode_.fps() : kFirstFrameSec;
    if (since <= std::max(limit, 0.05)) return;
    setState(CaptureState::NoFrames);
    if (since > kReopenSec) closeCard();
}

FrameStamp CardSource::gotFrame(double taken, double arrival, double now, int64_t counted) {
    const bool sound = taken <= now && taken > lastTime_ && now - taken <= kOldestSec;
    const double time = sound ? taken : arrival;
    if (now - lastFrame_ > kRestartSec) restart_ = true;
    int64_t step = 1;
    if (!restart_) step = counted ? counted : std::max<int64_t>(1, std::llround((time - lastTime_) * mode_.fps()));
    sequence_ += step;
    if (step > 1) {
        std::lock_guard lock(mutex_);
        status_.missing += step - 1;
    }
    lastTime_ = time;
    lastFrame_ = now;
    failing_ = false;
    setState(CaptureState::Running);
    return {sequence_, time, std::exchange(restart_, false)};
}

} // namespace framaleon::live
