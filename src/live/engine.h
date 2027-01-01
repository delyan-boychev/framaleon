// SPDX-License-Identifier: GPL-3.0-or-later
// Runs a video source through the frame pipeline into a ring of GPU frames.
//   source thread   reads the file or the capture card
//   process thread  finds the real frames and renders each interval into the ring
//   presenter       calls pick() for the frame due at a present
// Ring entries are keyed in half source ticks, so they stay valid when the output rate changes.
#pragma once

#include "frame_change.h"
#include "frame_pipeline.h"
#include "interval_plan.h"
#include "live/capture.h"
#include "live/clock_model.h"
#include "live/file_source.h"
#include "live/pacing.h"
#include "live/presenter.h"
#include "live/run_stats.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace framaleon::live {

struct EngineOptions {
    std::string input;                       // a file; empty to use a capture card
    CaptureSettings capture;
    std::string fakeCapture;                 // for testing: play the file as a card with these faults (fake_capture.h)
    uint32_t width = 1920, height = 1080;    // processing size (framaleon.py: --process-size, else --size)
    std::string fps = "60000/1001";          // the output grid (framaleon.py --fps)
    // The defaults of framaleon.py run.
    std::string flowSize = "high";
    bool autoFlow = false;                   // LiveSettings::autoFlow
    std::string rifeBits = "auto";           // LiveSettings::rifeBits
    bool interpolate = true;                 // --method rife
    bool hudNet = true;
    float hudLooseness = 0;
    bool softLanding = true;                 // LiveSettings::softLanding
    std::string warpSampler = "sharp5";
    int maxGap = 2;
    float cutMean = 35;
    std::string upscale = "lanczos";         // lanczos, nis, metalfx (macOS), or none (the display's own stretch)
    uint32_t outputWidth = 0, outputHeight = 0;   // the window's size at the start (setWindowSize), or the dump's
    float sharpen = 0;
    std::string repeats = "auto";            // how repeats are told from new frames: auto, exact, compressed
    double start = 0;
    double inputSeconds = 0;                 // framaleon.py --seconds (0: the whole file)
    int threads = 4;
    double lookaheadMs = kUsualDelayMs;
    bool autoDelay = true;
    bool loop = false;
    std::string processingLog;               // the worker's cadence CSV columns, plus timing
    std::string dump;                        // test mode: the output frames, as the worker writes them
    int outputMultiple = 1;                  // output ticks per source tick: 1 (60 fps) or 2 (120 fps)
    double latchMs = 5;  // time kept free before the vblank (--latch-ms)
    RunStats* stats = nullptr;               // or null
};

// Whether MetalFX upscaling can be chosen.
#ifdef __APPLE__
inline constexpr bool kHasMetalFx = true;
#else
inline constexpr bool kHasMetalFx = false;
#endif

// Settings that can change while running. The motion detail, RIFE's precision and the HUD network rebuild the pipeline;
// the rest applies at once.
struct LiveSettings {
    bool rife = true, hud = true;
    float hudLooseness = 0;  // applies at once
    std::string flow = "high";
    bool autoFlow = false;                // motion detail Auto: the engine lowers flow when it cannot keep up
    std::string rifeBits = "auto";        // auto, 16 or 32: how RIFE stores its values (rife::halfStorage)
    double lookaheadMs = kUsualDelayMs;   // the display delay
    bool autoDelay = true;                // the engine sets it (AutoDelay)
    std::string upscale = "lanczos";
    float sharpen = 0;
    std::string repeats = "auto";    // auto (exact for a capture card), exact, compressed (RepeatRule)
    bool softLanding = true;         // when the game misses a frame, slow down for a moment (Engine::softLand)
    int outputMultiple = 1;          // 1: output at the source grid (60 fps), 2: twice it (120 fps); applies at once
    bool operator==(const LiveSettings&) const = default;
};

// An output rate the settings offer, for an interval of the usual length.
struct RateOption {
    double gridFps = 60;
    int gap = 2, multiple = 1;   // on that grid
    OutputPlan plan;
};

// Statistics for the overlay.
struct EngineSnapshot {
    std::string source;              // the decoder and the file's size
    uint32_t width = 0, height = 0;
    PictureSize largest;             // the largest picture that the card or the file gives
    double gridFps = 0;
    double outputFps = 0;            // the output grid
    double measuredFps = 0;          // the same by the card's clock, which says 59.94 for 60. 0 before it has settled
    int outputMultiple = 1;          // LiveSettings::outputMultiple in use
    int generatedPerInterval = 0;    // frames generated in such an interval at this output rate
    // GPU cost of one generated frame and of the rest of an interval, measured during warm-up. 0 before.
    double frameMs = 0, fixedMs = 0;
    double outputMs = 0;             // upscaling and sharpening per frame (part of frameMs)
    uint32_t outWidth = 0, outHeight = 0;   // size of the finished frames
    bool enlarged = false;           // the window is larger than the picture, whatever enlarges it
    bool upscaleFits = true;         // false: left out, there is not enough video memory
    std::array<RateOption, 3> rateAt{};   // by LiveSettings::outputMultiple
    int64_t intervalsAtRate = 0;     // intervals rendered since the output rate last changed
    double fpsIn = 0, fpsOut = 0;    // real frames processed, new frames shown, in the last second
    int64_t real = 0, generated = 0, held = 0, late = 0, stalls = 0;
    int64_t lateRecent = 0;          // presents that held a late frame in the last 2 s
    double gpuP50 = 0, gpuP99 = 0, renderP50 = 0;   // pipeline per interval, recent
    // Until the generated frames are ready, in intervals of the usual length only. Longer ones have their own budget.
    double usualGpuP50 = 0, usualGpuP99 = 0;
    double budgetMs = 0;             // the interval the pipeline has (recent median gap), for the headroom
    double detectorMs = 0, decodeMs = 0;            // CPU per frame, recent mean
    std::array<double, FramePipeline::StageCount> stageMs{};   // pipeline GPU stages per interval, recent mean
    double latencyMs = 0;            // from a frame's arrival until it is on screen, mean of the last few
    double lookaheadMs = 0;
    double longestDelayMs = 0;       // what Auto may raise it to, else the same
    bool delaySettled = true;        // false: Auto is still measuring
    double deliveryMs = 0;           // from a frame's start to its arrival here (capture)
    bool capturing = false;          // the source is a card
    CaptureStatus capture;
    bool rebuilding = false, paused = false;
    LiveSettings applied;            // what the pipeline runs with
    uint64_t vramBytes = 0;          // Framaleon's device-local allocations
};

class Engine {
public:
    // paced: frames arrive on the source clock; otherwise the engine runs as fast as it can. deviceLock is held while
    // the pipeline is rebuilt.
    Engine(VkContext& context, const EngineOptions& options, bool paced, std::mutex* deviceLock = nullptr);
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    void start();       // the decode and process threads
    void runToEnd();    // unpaced: decode and process on this thread until the end; rethrows a failure
    void stop();

    // What to show at host time `target`.
    PresentContent pick(double target);
    // VRR: when the next output frame after `after` is due on screen.
    double nextDue(double after) const;
    double outputFps() const;   // the output grid in use
    // How many refreshes each frame is shown for, or 0 when that is uneven (pacing.h).
    void setRefreshesPerFrame(int refreshes);
    // leadMs: how long before its refresh a frame must be handed over (Presenter::handOverLead).
    // early: it may be handed over before it is finished. macOS then only needs it finished shortly before the refresh.
    void setHandOver(double leadMs, bool early);
    // How long before its refresh a frame is picked, and how long before it must be finished, ms.
    double pickMs() const;
    double finishMs() const;
    // When the last frame was drawn and for which refresh, and the time until the next one. For a GPU queue shared with
    // RIFE (waitForDraw).
    void setLastDraw(double drawn, double target, double refresh);
    // Waits until the frame due at `target` is ready, or until `deadline`. Returns whether it waited.
    bool waitDue(double target, double deadline);
    EngineSnapshot snapshot();
    LiveSettings settings() const;
    void setSettings(const LiveSettings& settings);
    void setWindowSize(uint32_t width, uint32_t height);   // in pixels: the size to upscale to
    void setCompare(bool on) { compare_ = on; }   // leaves out upscaling and sharpening for a moment
    void setCapture(const CaptureSettings& settings);
    static void useSettings(const LiveSettings& settings, EngineOptions& options);   // to start with them
    bool capturing() const { return capture_ != nullptr; }
    CaptureStatus captureStatus() const { return capture_ ? capture_->status() : CaptureStatus{}; }

    // For the sound: which moment of the source is on screen at a host time. A file's in seconds from its start, a
    // card's as the host time it was captured. False while the picture stands still.
    bool shownAt(double host, double& source) const;
    // When a file's nth round (with loop) starts, in the same seconds. False when that is not known yet.
    bool lapStart(int lap, double& seconds) const;
    void togglePause();
    bool finished() const { return finished_; }
    void printSummary();   // the run's processing statistics, to stderr
    bool failed() const { return failed_; }
    std::string failure();   // why, or ""

private:
    struct Slot {
        ImageRes image;
        bool forMetalFx = false;   // MetalFX can write to the image
        int refs = 0;               // output ticks in entries_ that show it
        int64_t lastPick = -1000;   // pick count when last shown
        bool reserved = false;      // being rendered into
        uint64_t serial = 0;        // what it holds (changes per render)
    };
    struct Entry {
        int slot = -1;
        const char* kind = "original";
        double expected = 0;   // when it should be finished; 0: it is
    };
    enum PartOfInterval { kFirstPart, kSecondPart, kRightPart, kParts };   // what one GPU submission finishes
    using Settings = LiveSettings;

    struct QueuedFrame {
        int64_t tick = 0;   // files only
        Frame frame;
        FrameStamp stamp;
        double arrival = 0;
    };

    void sourceLoop();
    void readFile();
    void readCapture();
    bool nextFrame(Frame& frame, int64_t& tick);   // from the queue; false at the end
    bool captureTick(QueuedFrame& queued);   // gives a captured frame its tick; false when it is not needed
    void startClock(double fps, int64_t sequence);
    FileSourceOptions fileOptions() const;
    void processLoop();
    void process();
    std::unique_ptr<FramePipeline> makePipeline(const Settings& settings);
    RepeatRule repeatRule() const;
    void warmUp();   // shader pipelines, and the generated frame's cost (frameMs_, fixedMs_)
    // Fits the upscaling and sharpening to the window and the settings (process thread, between intervals).
    void updateOutput(const Settings& wanted);
    void lowerDetail();              // one level down, for motion detail Auto. Needs mutex_
    static double longestDelay(const LiveSettings& settings);   // the longest display delay the settings allow
    // The game's next frame is missing at `tick`. Shows one more frame before the last real one, at `anchor`, which moves
    // back by a tick. Only one frame is then left to make when the next one comes, so the delay can be shorter.
    void softLand(int64_t anchor, int64_t tick);
    bool canSoftLand() const;        // needs mutex_
    void closeKey();                 // openKey_ will not move any more
    int64_t usualGap() const;        // ticks from one real frame to the next. Needs mutex_
    // Leaves out the first frames of an interval that would be late, and notes the delay they would have needed.
    OutputPlan catchUp(const OutputPlan& plan, int64_t anchor, int64_t usualGap, const LiveSettings& settings);
    std::pair<double, double> recentForOne() const;   // median GPU ms and needed delay of oneGpuMs_ and oneNeedMs_, or 0s
    void correctWarmUp();   // lowers the warm-up's estimate to what the intervals really take
    OutputPlan usualPlan(bool rife, int& gap) const;
    ImageRes slotImage(int index);   // the slot's image, at the output size
    void renderInterval(int64_t anchor, int64_t next, const OutputPlan& plan, int multiple,
                        const FrameChangeDetector::Decision& change, bool end, bool first, double arrival);
    void setMultiple(int multiple);   // the output rate (process thread, between intervals)
    int acquireSlot();
    void publish(int64_t tick, int slot, const char* kind);
    // The source clock, paused or not (under mutex_): the tick that arrives at a host time, and the reverse.
    double position(double host) const;
    double timeOf(double tick) const;
    bool stalled() const;                        // no captured frame for a while (under mutex_)
    int multipleFor(int outputMultiple) const;   // output ticks per source tick for the setting
    int64_t dueTick(double target) const;   // the ring key due at host time target (under mutex_)
    int64_t wantedKey(double target) const;   // dueTick with the short-frame hold (under mutex_)
    void setDelay(double ms);   // with mutex_ held
    double keyTime(int64_t key) const { return timeOf(double(key) / kSubTicks); }
    void waitArrival(int64_t tick);
    void letDrawGoFirst();   // before a RIFE job
    // Early hand-over: when the GPU must have the work, on top of leadMs_, and when the picture must be finished. One
    // that is handed over late needs more time.
    static constexpr double kEarlyPickMs = 4, kEarlyFinishMs = 6.5, kLateFinishMs = 9, kLateMs = 26;
    double finishLeadMs() const { return early_ ? kEarlyFinishMs - options_.latchMs : leadMs_; }   // without latchMs
    double expectedMs(int work, PartOfInterval part) const;
    bool inTime(const Entry& entry, double target) const;

    VkContext& context_;
    EngineOptions options_;
    bool paced_;
    std::mutex* deviceLock_;
    int fpsNumerator_ = 60000, fpsDenominator_ = 1001;
    double fps_ = 60000.0 / 1001.0;   // source ticks per second
    int maxGap_ = 2;                  // options_.maxGap in ticks
    std::unique_ptr<CaptureSource> capture_;   // or null

    std::thread sourceThread_, processThread_;
    mutable std::mutex queueMutex_;
    std::condition_variable queueChanged_;
    std::deque<QueuedFrame> queue_;
    bool sourceDone_ = false;
    std::atomic<bool> stopping_{false};
    std::string sourceDescription_;
    PictureSize fileSize_;
    std::vector<int64_t> lapTicks_;     // files: the first tick of each round
    int64_t queueSkipped_ = 0;          // captured frames dropped from the queue

    // Process thread only.
    std::unique_ptr<FramePipeline> pipeline_;
    std::unique_ptr<FrameChangeDetector> detector_;
    Frame left_, right_;
    // Capture: how the card's frame numbers map to ticks, since the clock last started.
    int64_t firstSequence_ = -1, firstTick_ = 0, lastSequence_ = -1, lastCaptured_ = -2;
    int ticksPerFrame_ = 1, framesPerTick_ = 1;   // one of them is 1
    bool cutNext_ = false;               // the next frame has nothing to do with the last
    // What the output stage was last fitted to.
    struct OutputRequest {
        OutputSize size;
        std::string upscale;
        float sharpen = 0;
        bool operator==(const OutputRequest&) const = default;
    } output_;
    std::ofstream dump_, log_;

    // Guarded by mutex_.
    mutable std::mutex mutex_;
    std::condition_variable ringChanged_;
    static constexpr int kSlots = 16;
    static constexpr int kSlotsHigh = 24;   // at 120 fps output (more frames per interval in flight)
    static constexpr int64_t kSubTicks = 2;   // ring keys per source tick: 120 fps output's ticks
    std::vector<Slot> slots_;
    std::map<int64_t, Entry> entries_;  // output tick -> what shows it
    int64_t picks_ = 0;
    int64_t lastKey_ = -1;              // the newest key published
    int64_t endTick_ = -1;              // the key of the stream's last tick, once known
    int multiple_ = 1;                  // output ticks per source tick in use
    int refreshesPerFrame_ = 1;
    double leadMs_ = 0;
    bool early_ = false;
    int64_t earlyPicks_ = 0, earlyRefused_ = 0;
    // What the GPU took for each part of an interval (PartOfInterval), ms. By the frames made: one, two, or two that
    // share a motion estimate.
    std::array<std::array<std::deque<double>, kParts>, 3> partMs_;
    double drawnAt_ = 0, drawnFor_ = 0, drawEvery_ = 0;   // setLastDraw
    int64_t holds_ = 0;                 // RIFE jobs that let a draw go first
    double longestHoldMs_ = 0;
    bool longGapLeft_ = false;          // the last one was not filled
    double leftOutNeedMs_ = 0;          // the delay that the interval's frames left out would have needed, or 0
    int64_t leftOut_ = 0;               // frames left out to catch up
    int64_t longGapsLeft_ = 0;          // long gaps not filled because the computer was too slow (longGapFits)
    int64_t shownKey_ = -1;             // the key shown last, and how many presents in a row showed it
    int shownCount_ = 0;
    double base_ = 0;                   // host time of tick 0's arrival
    std::unique_ptr<CaptureClock> clock_;   // capture: maps the card's clock onto the host's
    double delivery_ = 0;                 // seconds from a frame's timestamp until it is here
    std::deque<double> deliveriesMs_;
    double lastArrival_ = -1e9;
    AutoDelay autoDelay_;
    AutoDetail autoDetail_;
    double pictureDelay_ = -1;            // seconds from a frame's capture until it is shown, smoothed; -1 before any
    bool delayChanged_ = false;           // the display delay was changed since the last new frame
    bool clockStarted_ = false, paused_ = false;
    double pausedAt_ = 0;
    Settings settings_, applied_;
    bool rebuilding_ = false;
    uint64_t serial_ = 0;
    std::deque<double> realTimes_, shownTimes_;   // host times: real frames processed, new frames shown
    std::deque<double> gpuMs_, renderMs_, latencies_, gaps_, lateTimes_;
    std::deque<std::pair<int64_t, double>> gapGpuMs_;   // (gap, GPU ms) of recent intervals
    std::deque<double> firstRunMs_;   // the last three: from the start of an interval until its first generated frame
    std::deque<double> oneGpuMs_, oneNeedMs_;   // the last intervals with one generated frame: GPU ms, delay needed
    std::deque<std::array<double, FramePipeline::StageCount>> stages_;
    double detectorMs_ = 0, decodeMs_ = 0;   // exponential means
    // Warm-up measurements, without the output stage. sharedMs_: a second frame with the first one's motion.
    double frameMs_ = 0, sharedMs_ = 0, fixedMs_ = 0;
    // Soft landing
    int64_t openKey_ = -1;       // the last real frame while it may still move: the screen takes it as late as it can
    int64_t landedAt_ = -1;      // the anchor that moved last
    double landNeedMs_ = 0;      // the display delay its extra frame needed, 0: none was due
    std::deque<double> landMs_;  // how long the last extra frames took
    int64_t landings_ = 0, landingsLate_ = 0;
    double outputMs_ = 0;                     // the output stage's cost per frame
    uint32_t outWidth_ = 0, outHeight_ = 0;
    bool upscaleFits_ = true;
    uint32_t windowWidth_ = 0, windowHeight_ = 0;
    double windowChangedAt_ = -1e9;
    std::deque<double> cutEvidenceMs_;  // CPU time per new frame, for the last hour
    int64_t cuts_ = 0, cutLevelCrossed_ = 0;  // cuts, and frames above the plain difference threshold
    bool rendering_ = false;            // an interval is being rendered
    int64_t held_ = 0;
    int64_t late_ = 0, stalls_ = 0, intervals_ = 0, realFrames_ = 0, generatedFrames_ = 0, intervalsAtRate_ = 0;
    int64_t lastShownSerial_ = -1;
    int64_t shownTick_ = -1;

    std::atomic<bool> finished_{false}, failed_{false}, compare_{false};
    std::exception_ptr error_;
};

} // namespace framaleon::live
