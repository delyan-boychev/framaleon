// SPDX-License-Identifier: GPL-3.0-or-later
// Maps output frames onto a display's refreshes. At a fixed refresh every vblank shows the newest frame due. With VRR
// each frame is presented once and the display follows.
#pragma once

#include "interval_plan.h"
#include "live/clock_model.h"

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace framaleon::live {

// The vblank a new present should aim for, after those still queued. Uses the fitted vblank grid once it has settled,
// so that a late wake-up does not move a frame to the wrong vblank.
struct VblankTarget {
    double time = 0;
    int64_t index = 0;
    bool fitted = false;
};
VblankTarget nextVblank(double lastShown, int64_t lastIndex, int queued, double now, double period, const LineFit* fit);

struct RefreshFit {
    double refreshHz = 0, outputFps = 0;
    double ratio = 0;     // refreshes per output frame
    int whole = 0;        // the ratio rounded (at least 1)
    bool even = false;    // a whole number of refreshes per frame (59.94 fps on 60 Hz counts as even)
};
RefreshFit fitRefresh(double refreshHz, double outputFps, double tolerance = 0.01);

// The output tick to show at a vblank. A frame boundary that falls just before the vblank does not cut the current
// frame short, which would turn one long frame into a long and a short one.
int64_t holdShortFrame(double position, int64_t shownTick, int shownCount, int refreshesPerFrame,
                       double hysteresis = 0.25);

constexpr double kFollowEarly = 0.1;   // ticks
// The same with one refresh per frame. While a captured frame's boundary drifts past the vblank, this keeps the frames
// in order until the drift is clear, then repeats or skips one.
int64_t followFrames(double position, int64_t shownTick, double hysteresis = kFollowEarly);

// How many refreshes each frame is shown for at a fixed refresh.
std::vector<int> refreshCadence(double refreshHz, double outputFps, int frames, double phase = 0);

// Where a frame goes in a window: centred at its own aspect ratio.
struct FrameRect {
    int x = 0, y = 0, width = 0, height = 0;
};
FrameRect letterbox(uint32_t frameWidth, uint32_t frameHeight, uint32_t windowWidth, uint32_t windowHeight);

// The size to upscale to for a window: its letterboxed size, at most 2x per axis. The frame's own size when the window
// is not larger. The presenter stretches or shrinks what is left.
struct OutputSize {
    uint32_t width = 0, height = 0;
    bool operator==(const OutputSize&) const = default;
};
OutputSize upscaledSize(uint32_t frameWidth, uint32_t frameHeight, uint32_t windowWidth, uint32_t windowHeight);

// Refresh presents at every vblank, Frame once per output frame (VRR).
enum class Sync { Refresh, Frame };
// Auto uses Frame where the rates do not divide and VRR has not been ruled out.
enum class SyncMode { Auto, Refresh, Vrr };
enum class VrrState { Unknown, Active, Inactive };

const char* syncModeName(SyncMode mode);           // "auto", "refresh", "vrr" (the config file and --sync)
bool parseSyncMode(const std::string& text, SyncMode& mode);

// Active when the intervals between shown frames follow the output rate, Inactive when they follow the refresh. Unknown
// when there are too few samples or both would look the same.
VrrState detectVrr(const std::vector<double>& intervalsMs, double outputFps, double refreshHz, size_t minSamples = 90);

Sync chooseSync(SyncMode mode, const RefreshFit& fit, VrrState vrr);

// What the settings tell the user about the display.
struct DisplayAdvice {
    std::string summary;   // "Uneven: 60 fps does not divide into this screen's 144 Hz."
    std::string advice;    // what the user can do about it, or empty
    bool smooth = false;
};
DisplayAdvice adviseDisplay(double refreshHz, double outputFps, Sync sync, VrrState vrr);

// 59.94 fps on a 60 Hz screen: every so many seconds a frame is shown twice, or left out the other way round. Returns
// the seconds, or 0 if that hardly ever happens or is too short to see. Both rates are measured ones.
double slipSeconds(double refreshHz, double outputFps);

// What to tell the user about that, or "" if none of the rates the screen offers is better than the one it is set to.
std::string adviseSlip(double refreshHz, double outputFps, double setHz, const std::vector<double>& offeredHz);

// The highest refresh rate at or below `refreshHz` that shows `outputFps` evenly, or 0.
double evenRefreshBelow(double refreshHz, double outputFps);

// Whether the display can show an output rate evenly.
bool outputFitsDisplay(double refreshHz, double outputFps, VrrState vrr);
// What a screen that does not fit lacks, as in "120 fps needs a 120 Hz screen".
std::string screenNeeded(double refreshHz, double outputFps);

// Below kRefuseHeadroom 120 fps output is refused; below kWarnHeadroom it is offered with a warning.
constexpr double kRefuseHeadroom = 0.15, kWarnHeadroom = 0.20;

// Estimates an interval's cost with another number of generated frames.
inline double intervalCost(double measuredMs, int generatedNow, int generatedThen, double frameMs) {
    return measuredMs + double(generatedThen - generatedNow) * frameMs;
}

// The time available for an interval: the smaller of the interval itself and the lookahead less the wait for the right
// frame. rightMs: work on the right frame after the generated ones. It only counts towards the interval.
struct IntervalBudget {
    double throughputMs = 0, latencyMs = 0;
    double binding() const { return latencyMs < throughputMs ? latencyMs : throughputMs; }
};
IntervalBudget intervalBudget(double sourceFps, int64_t gapTicks, double firstOffsetTicks, double lookaheadMs,
                              double latchMs, double rightMs = 0);

// The display delay that is used until Auto has measured, and without Auto.
constexpr double kUsualDelayMs = 48;

// Motion detail "Auto": tells when frames keep coming late, so that the engine goes one level lower. It never says to go
// up again: a level that keeps changing would be seen.
class AutoDetail {
public:
    static constexpr size_t kWindow = 90;     // intervals with generated frames, 3 s of a 30 fps game
    static constexpr double kMaxLate = 0.3;   // the share of late ones that is too much, twice in a row
    void restart() { *this = AutoDetail(); }
    // needMs: the display delay an interval needed. allowedMs: the longest it may have. True: go lower.
    bool add(double needMs, double allowedMs);

private:
    size_t seen_ = 0, late_ = 0;
    bool wasLate_ = false;
};

// Finds the shortest display delay that this computer can keep. It settles after a few seconds. Each change is seen and
// heard, so it then goes up only for lasting lateness, and down again only after a calm half minute.
class AutoDelay {
public:
    static constexpr double kMinMs = 30, kMaxMs = 75;   // more than kMaxMs feels too slow to play
    // The delay to begin with: a saved one, or the usual one and the hand-over lead (Presenter::handOverLead).
    static double first(double delayMs, double leadMs) { return delayMs == kUsualDelayMs ? delayMs + leadMs : delayMs; }
    // Measures again: the work per frame has changed.
    void restart();
    // needMs: the delay that would have been just enough for an interval's frames. generated: some of them had to be made.
    // Returns the delay to use from now on.
    double add(double needMs, double delayMs, bool generated);
    bool settled() const { return settled_; }

private:
    static constexpr size_t kWindow = 90;   // intervals; 3 s of a 30 fps game
    static constexpr double kSpareMs = 2;
    static constexpr double kWorthMs = 6;   // the least that is worth going down for
    static constexpr int kCalm = 10, kMaxCalm = 80;   // windows before it goes down: 30 s, and 4 minutes at most
    std::vector<double> needs_;
    bool settled_ = false, wasLate_ = false;
    int calm_ = 0, wait_ = kCalm;   // windows in a row that needed clearly less, and how many it takes
    int sinceDown_ = kMaxCalm;
    double calmMs_ = 0;   // the most that the calm ones needed
    size_t made_ = 0;     // intervals of this window with generated frames
    double before_ = 0;   // the delay before a menu or another 60 fps scene brought it down
    bool measured_ = false;   // with generated frames
    void waitLonger();
};

// Whether pictures may be handed over before they are finished (Engine::setHandOver). They are a refresh late while
// something covers the window on macOS, so this then says no, for longer each time.
class EarlyGuard {
public:
    static constexpr size_t kWindow = 30, kMaxLate = 8;   // pictures
    static constexpr double kPauseSec = 10, kMaxPauseSec = 300, kGoodSec = 60;
    // One picture from when early ones were allowed and the display delay was long enough, and whether it was shown a
    // refresh late.
    void add(bool late, double now);
    bool allowed(double now) const { return now >= until_; }

private:
    std::deque<bool> recent_;
    double until_ = 0, pause_ = 0;
};

// A frame drawn just after a RIFE job began waits for all of it, so RIFE lets a draw that is due very soon go first.
// Returns until when to wait, or `now`. drawn: the last draw's submission. refresh: the time between draws. Both 0 if
// unknown. ready: the next draw's frame is finished. If not, that draw may be waiting for this very job.
constexpr double kDrawSoonMs = 4;
double waitForDraw(double now, double drawn, double refresh, bool ready);

// At 120 fps output, an unusually long interval (a dropped frame) that would not fit its budget is rendered at 60 fps
// instead of late.
OutputPlan fitOutputPlan(const OutputPlan& plan, int64_t gap, int64_t usualGap, int multiple, double sourceFps,
                         double frameMs, double fixedMs, double lookaheadMs, double latchMs,
                         double rightMs = 0);

// Whether a long interval can be filled with `generated` frames without making the next one late. oneMs, needMs: the
// GPU time and display delay that intervals with one frame need now (0: unknown). frameMs, fixedMs: a frame's own cost
// and the rest. usualMs: the time between two game frames. allowedMs: the longest display delay.
bool longGapFits(int generated, double oneMs, double needMs, double frameMs, double fixedMs, double usualMs,
                 double allowedMs);

// How to fill a long interval: a motion estimate for each frame, or, when time is short, one for both. The second frame
// then costs sharedMs. delayMs: the display delay in use. The rest as for longGapFits.
enum class LongGap { Fill, Share, Leave };
LongGap planLongGap(int generated, double oneMs, double needMs, double frameMs, double sharedMs, double fixedMs,
                    double usualMs, double delayMs, double allowedMs);

// How the work on an interval begins, in ms.
struct WorkStart {
    double behind = 0;   // after the right frame's arrival
    double run = 0;      // what the first generated frame takes at the moment
    double usual = 0;    // from one of the game's frames to the next
    bool longGap = false;   // the interval is longer than that
};
// How many of an interval's first generated frames to leave out because they would be late, so that the next interval
// starts in time again. Never all of them for a long gap alone.
// firstNeedMs: the display delay that the first frame would need. Each further one needs tickMs more.
int framesToLeaveOut(int generated, double firstNeedMs, double tickMs, const WorkStart& start, double delayMs,
                     double longestMs);

} // namespace framaleon::live
