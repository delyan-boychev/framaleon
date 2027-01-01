// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/engine.h"

#include "live/fake_capture.h"
#include "live/file_source.h"

#include "interval_plan.h"
#include "percentile.h"
#include "vram_estimate.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace framaleon::live {

namespace {
constexpr int kQueueFrames = 6;        // decoded frames waiting (about 0.1 s at 60 fps)
constexpr size_t kCaptureQueue = 4;    // captured frames waiting. When it is full, only the newest is kept.
constexpr double kCaptureStallSec = 0.25;   // without a captured frame for this long, nothing counts as late
constexpr double kDeliveryStepMs = 2;  // the delivery time follows changes larger than this
constexpr int64_t kPickGuard = 6;      // a slot shown this many picks ago is no longer read by the presenter
constexpr double kResizeSettleSec = 0.25;   // upscale to a new window size once it has stayed this long
constexpr int64_t kAutoDelaySkip = 60;       // intervals after a change, while the GPU's clock settles
constexpr double kStallSec = 0.25;     // a frame this late re-bases the source clock instead of catching up
void setEnvironment(const char* name, const std::string& value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

UpscaleFilter upscaleFilter(const std::string& name) {
    return name == "nis" ? UpscaleFilter::Nis : name == "metalfx" ? UpscaleFilter::MetalFx : UpscaleFilter::Lanczos;
}

const char* filterName(UpscaleFilter filter) {
    return filter == UpscaleFilter::Nis ? "NIS" : filter == UpscaleFilter::MetalFx ? "MetalFX" : "Lanczos";
}

void keep(std::deque<double>& values, double value, size_t count) {
    values.push_back(value);
    while (values.size() > count) values.pop_front();
}

// Events within the last second.
double perSecond(std::deque<double>& times, double now) {
    while (!times.empty() && times.front() < now - 1.0) times.pop_front();
    return double(times.size());
}

} // namespace

Engine::Engine(VkContext& context, const EngineOptions& options, bool paced, std::mutex* deviceLock)
    : context_(context), options_(options), paced_(paced), deviceLock_(deviceLock) {
    if (!parseRate(options.fps, fpsNumerator_, fpsDenominator_)) throw std::runtime_error("Invalid --fps " + options.fps);
    fps_ = double(fpsNumerator_) / fpsDenominator_;
    settings_.rife = options.interpolate;
    settings_.hud = options.hudNet;
    settings_.hudLooseness = options.hudLooseness;
    settings_.softLanding = options.softLanding;
    settings_.flow = options.flowSize;
    settings_.autoFlow = options.autoFlow;
    settings_.rifeBits = options.rifeBits;
    settings_.lookaheadMs = options.lookaheadMs;
    settings_.autoDelay = options.autoDelay;
    settings_.upscale = options.upscale;
    settings_.sharpen = options.sharpen;
    settings_.repeats = options.repeats;
    windowWidth_ = options.outputWidth ? options.outputWidth : options.width;
    windowHeight_ = options.outputHeight ? options.outputHeight : options.height;
    settings_.outputMultiple = multiple_ = std::clamp(options.outputMultiple, 1, int(kSubTicks));
    maxGap_ = options.maxGap;
    if (!options.fakeCapture.empty()) {
        capture_ = openFakeCapture(options.fakeCapture, fileOptions());
    } else if (options.input.empty()) {
        capture_ = openCapture(options.capture, options.width, options.height);
    }
    // Reserve room for 120 fps output, so slots in use never move. renderInterval creates their images.
    slots_.reserve(size_t(std::max(kSlotsHigh, FramePipeline::kMaxGenerated + 2)));
    slots_.resize(size_t(!paced ? FramePipeline::kMaxGenerated + 2 : multiple_ > 1 ? kSlotsHigh : kSlots));
    if (!options.dump.empty()) {
        dump_.open(options.dump, std::ios::binary);
        if (!dump_) throw std::runtime_error("Could not open " + options.dump);
    }
    if (!options.processingLog.empty()) {
        log_.open(options.processingLog);
        if (!log_) throw std::runtime_error("Could not open " + options.processingLog);
        log_ << "anchor_tick,next_tick,gap_ticks,local_max,global_mean,noise_local,noise_global,action,generated,held,"
                "gpu_ms,worker_ms,arrival_s,ready_s,late_ms,first_ready_s,need_ms\n";
        log_.precision(10);
    }
}

Engine::~Engine() {
    stop();
    {
        std::unique_lock lock(deviceLock_ ? *deviceLock_ : mutex_, std::defer_lock);
        if (deviceLock_) lock.lock();
        pipeline_.reset();
    }
    for (Slot& slot : slots_) context_.destroy(slot.image);
}

void Engine::start() {
    sourceThread_ = std::thread([this] { sourceLoop(); });
    processThread_ = std::thread([this] { processLoop(); });
}

void Engine::stop() {
    stopping_ = true;
    if (capture_) capture_->stop();
    queueChanged_.notify_all();
    ringChanged_.notify_all();
    if (sourceThread_.joinable()) sourceThread_.join();
    if (processThread_.joinable()) processThread_.join();
}

void Engine::runToEnd() {
    sourceThread_ = std::thread([this] { sourceLoop(); });
    processLoop();
    stop();
    if (error_) std::rethrow_exception(error_);
}

std::string Engine::failure() {
    std::lock_guard lock(queueMutex_);
    if (!error_) return "";
    try {
        std::rethrow_exception(error_);
    } catch (const std::exception& error) {
        return error.what();
    } catch (...) {
        return "unknown error";
    }
}

FileSourceOptions Engine::fileOptions() const {
    FileSourceOptions file;
    file.path = options_.input;
    file.width = options_.width;
    file.height = options_.height;
    file.fpsNumerator = fpsNumerator_;
    file.fpsDenominator = fpsDenominator_;
    file.start = options_.start;
    file.seconds = options_.inputSeconds;
    file.threads = options_.threads;
    return file;
}

void Engine::sourceLoop() {
    try {
        if (capture_) readCapture();
        else readFile();
    } catch (...) {
        std::lock_guard lock(queueMutex_);
        if (!error_) error_ = std::current_exception();
        failed_ = true;
    }
    std::lock_guard lock(queueMutex_);
    sourceDone_ = true;
    queueChanged_.notify_all();
}

void Engine::readFile() {
    int64_t tick = 0;
    bool any = false;
    do {
        FileSource file(fileOptions());
        {
            std::lock_guard lock(queueMutex_);
            sourceDescription_ = file.description();
            fileSize_ = file.size();
            lapTicks_.push_back(tick);
        }
        bool gotOne = false;
        QueuedFrame queued;
        for (;;) {
            const auto decodeStarted = HostClock::now();
            if (stopping_ || !file.read(queued.frame, queued.stamp)) break;
            {
                const double ms = std::chrono::duration<double, std::milli>(HostClock::now() - decodeStarted).count();
                std::lock_guard lock(mutex_);
                decodeMs_ += (ms - decodeMs_) * 0.05;
            }
            gotOne = any = true;
            queued.tick = tick++;
            std::unique_lock lock(queueMutex_);
            queueChanged_.wait(lock, [&] { return stopping_ || queue_.size() < size_t(kQueueFrames); });
            if (stopping_) break;
            queue_.push_back(std::move(queued));
            queued = {};
            queueChanged_.notify_all();
        }
        if (!gotOne) break;
    } while (options_.loop && !stopping_);
    if (!any) throw std::runtime_error("The input gave no frames");
}

void Engine::readCapture() {
    for (;;) {
        QueuedFrame queued;
        if (!capture_->read(queued.frame, queued.stamp)) return;
        queued.arrival = hostSeconds();
        std::lock_guard lock(queueMutex_);
        if (queue_.size() >= kCaptureQueue) {
            for (const QueuedFrame& old : queue_) queued.stamp.restart |= old.stamp.restart;
            queueSkipped_ += int64_t(queue_.size());
            queue_.clear();
        }
        queue_.push_back(std::move(queued));
        queueChanged_.notify_all();
    }
}

bool Engine::nextFrame(Frame& frame, int64_t& tick) {
    for (;;) {
        QueuedFrame queued;
        {
            std::unique_lock lock(queueMutex_);
            queueChanged_.wait(lock, [&] { return stopping_ || !queue_.empty() || sourceDone_; });
            if (stopping_ || queue_.empty()) return false;
            queued = std::move(queue_.front());
            queue_.pop_front();
            queueChanged_.notify_all();
        }
        if (capture_ && !captureTick(queued)) continue;
        tick = queued.tick;
        frame = std::move(queued.frame);
        return true;
    }
}

bool Engine::captureTick(QueuedFrame& queued) {
    const double rate = capture_->fps();
    std::lock_guard lock(mutex_);
    // A slow signal still has two ticks per frame, for frames in between. A fast one is halved for 60 fps output.
    const int ticks = rate < 31 ? 2 : 1, frames = rate > 90 && settings_.outputMultiple < 2 ? 2 : 1;
    const FrameStamp& stamp = queued.stamp;
    if (stamp.restart || !clock_ || ticks != ticksPerFrame_ || frames != framesPerTick_ ||
        double(stamp.sequence - lastSequence_) > rate) {
        ticksPerFrame_ = ticks;
        framesPerTick_ = frames;
        startClock(rate * ticks / frames, stamp.sequence);
    }
    lastSequence_ = stamp.sequence;
    lastArrival_ = queued.arrival;
    const int64_t number = stamp.sequence - firstSequence_;
    if (number % framesPerTick_) return false;
    queued.tick = lastCaptured_ = firstTick_ + number * ticksPerFrame_ / framesPerTick_;
    clock_->add(queued.tick, stamp.time);
    // The frame's trip to here is not part of the display delay. Follow it in steps, so the picture does not wander.
    keep(deliveriesMs_, (queued.arrival - clock_->fit().timeAt(double(queued.tick))) * 1e3, 120);
    const double usual = percentile(deliveriesMs_, 0.95);
    const size_t count = deliveriesMs_.size();
    if (count == 1 || (count % 30 == 0 && std::abs(usual - delivery_ * 1e3) > kDeliveryStepMs)) {
        delivery_ = std::max(0.0, usual) / 1e3;
    }
    return true;
}

void Engine::startClock(double fps, int64_t sequence) {
    // Called with mutex_ held. Ticks go on from the last frame's. It stays on screen until the first new one is due.
    clock_ = std::make_unique<CaptureClock>(fps);
    fps_ = fps;
    maxGap_ = fps > 90 ? 4 : options_.maxGap;
    firstSequence_ = sequence;
    firstTick_ = lastCaptured_ + 2;
    cutNext_ = true;
    deliveriesMs_.clear();
    gaps_.clear();
    gapGpuMs_.clear();
    oneGpuMs_.clear();
    oneNeedMs_.clear();
    firstRunMs_.clear();
    intervalsAtRate_ = 0;
    shownKey_ = -1;
}

int Engine::multipleFor(int outputMultiple) const { return capture_ && fps_ > 90 ? 1 : outputMultiple; }

double Engine::position(double host) const {
    if (paused_) host = pausedAt_;
    if (!capture_) return (host - base_) * fps_;
    return clock_ ? clock_->fit().indexAt(host - delivery_) : 0;
}

double Engine::timeOf(double tick) const {
    if (!capture_) return base_ + tick / fps_;
    return clock_ ? clock_->fit().timeAt(tick) + delivery_ : 0;
}

bool Engine::shownAt(double host, double& source) const {
    std::lock_guard lock(mutex_);
    if (!clockStarted_ || paused_ || pictureDelay_ < 0 || stalled() || (rebuilding_ && !capture_)) return false;
    source = host - pictureDelay_ - (capture_ ? 0 : base_);
    return true;
}

bool Engine::lapStart(int lap, double& seconds) const {
    std::lock_guard lock(queueMutex_);
    if (size_t(lap) >= lapTicks_.size()) return false;
    seconds = double(lapTicks_[size_t(lap)]) / fps_;
    return true;
}

bool Engine::stalled() const { return capture_ && hostSeconds() - lastArrival_ > kCaptureStallSec; }

void Engine::waitArrival(int64_t tick) {
    if (!paced_) return;
    std::unique_lock lock(mutex_);
    if (capture_) {   // it is here already
        clockStarted_ = true;
        return;
    }
    const double due = double(tick) / fps_;
    if (!clockStarted_) {
        base_ = hostSeconds() - due;
        clockStarted_ = true;
    }
    for (;;) {
        if (stopping_) return;
        const double now = hostSeconds();
        const double lateness = (paused_ ? pausedAt_ : now) - base_ - due;
        if (!paused_ && lateness >= 0) {
            // Too late to catch up: move the clock instead.
            if (lateness > kStallSec) {
                base_ += lateness;
                ++stalls_;
            }
            return;
        }
        const double wait = paused_ ? 0.01 : std::min(-lateness, 0.01);
        ringChanged_.wait_for(lock, std::chrono::duration<double>(wait));
    }
}

std::unique_ptr<FramePipeline> Engine::makePipeline(const Settings& settings) {
    PipelineOptions pipeline;
    pipeline.width = pipeline.outWidth = options_.width;
    pipeline.height = pipeline.outHeight = options_.height;
    if (!options_.dump.empty()) {   // otherwise updateOutput sets these
        if (settings.upscale != "none") {
            const OutputSize size = upscaledSize(options_.width, options_.height, windowWidth_, windowHeight_);
            pipeline.outWidth = size.width;
            pipeline.outHeight = size.height;
        }
        pipeline.upscale = upscaleFilter(settings.upscale);
        pipeline.sharpen = settings.sharpen;
    }
    pipeline.interpolate = settings.rife;
    pipeline.inputNv12 = true;
    // The dump matches the worker's NV12 output.
    pipeline.outputNv12 = !options_.dump.empty();
    pipeline.readback = !options_.dump.empty();
    pipeline.display = true;
    pipeline.flowSize = settings.flow;
    pipeline.rifeBits = settings.rifeBits;
    pipeline.outputFps = fps_;
    pipeline.hudNet = settings.hud && settings.rife;
    pipeline.profile = paced_ && options_.dump.empty();
    setEnvironment("FRAMALEON_WARP_SAMPLER", options_.warpSampler);
    return std::make_unique<FramePipeline>(pipeline, context_);
}

int Engine::acquireSlot() {
    std::unique_lock lock(mutex_);
    for (;;) {
        for (size_t i = 0; i < slots_.size(); ++i) {
            Slot& slot = slots_[i];
            const bool free = !slot.reserved && (!paced_ || (slot.refs == 0 && picks_ - slot.lastPick >= kPickGuard));
            if (free) {
                slot.reserved = true;
                slot.serial = ++serial_;
                return int(i);
            }
        }
        if (stopping_) return -1;
        ringChanged_.wait_for(lock, std::chrono::milliseconds(5));
    }
}

void Engine::publish(int64_t tick, int slot, const char* kind) {
    // Called with mutex_ held.
    if (!paced_) return;
    auto [entry, added] = entries_.try_emplace(tick, Entry{slot, kind});
    if (!added) {
        --slots_[size_t(entry->second.slot)].refs;
        entry->second = Entry{slot, kind};
    }
    ++slots_[size_t(slot)].refs;
    lastKey_ = std::max(lastKey_, tick);
}

void Engine::processLoop() {
    try {
        process();
    } catch (...) {
        std::lock_guard lock(queueMutex_);
        if (!error_) error_ = std::current_exception();
        failed_ = true;
        std::fprintf(stderr, "Framaleon live: processing stopped\n");
    }
    // Wake the decoder if it waits for room.
    {
        std::lock_guard lock(queueMutex_);
        queue_.clear();
    }
    stopping_ = !paced_ || stopping_;
    queueChanged_.notify_all();
    if (!paced_ || failed_) finished_ = true;
}

void Engine::process() {
    int64_t tick = 0, anchor = 0;
    if (!nextFrame(left_, tick)) {
        if (error_) std::rethrow_exception(error_);
        if (capture_) return;   // closed before a frame came
        throw std::runtime_error("The input gave no frames");
    }
    cutNext_ = false;
    {
        std::lock_guard lock(mutex_);
        applied_ = settings_;
    }
    pipeline_ = makePipeline(applied_);
    if (paced_) {
        warmUp();
        updateOutput(applied_);
    }
    detector_ = std::make_unique<FrameChangeDetector>(options_.width, options_.height, true, options_.cutMean);
    waitArrival(tick);
    anchor = tick;
    double anchorArrival = hostSeconds();
    bool first = true;
    right_.resize(left_.size());
    int64_t next = 0;
    while (!stopping_ && nextFrame(right_, next)) {
        tick = next;
        waitArrival(tick);
        const double arrival = hostSeconds();
        const auto detectStarted = HostClock::now();
        detector_->setRepeatRule(repeatRule());
        auto change = detector_->next(left_.data(), right_.data());
        if (std::exchange(cutNext_, false)) change.changed = change.cut = true;
        {
            const double ms = std::chrono::duration<double, std::milli>(HostClock::now() - detectStarted).count();
            std::lock_guard lock(mutex_);
            detectorMs_ += (ms - detectorMs_) * 0.05;
            if (change.changed) {
                cutEvidenceMs_.push_back(change.evidence.ms);
                if (cutEvidenceMs_.size() > 108000) cutEvidenceMs_.pop_front();   // an hour of 30 fps
                cuts_ += change.cut;
                cutLevelCrossed_ += change.cutLevel;
            }
        }
        if (!change.changed) {
            const auto missing = [&] {
                std::lock_guard lock(mutex_);
                return tick - anchor >= usualGap();
            };
            if (missing()) {
                softLand(anchor, tick);
                closeKey();   // only now, or the screen takes the real frame while the extra one is made
            }
            continue;
        }
        closeKey();
        Settings wanted;
        int64_t usualGap = tick - anchor;
        double leadMs = 0;
        {
            std::lock_guard lock(mutex_);
            wanted = settings_;
            leadMs = finishLeadMs();
            if (compare_) {
                wanted.upscale = "none";
                wanted.sharpen = 0;
            }
            if (!gaps_.empty()) usualGap = std::max<int64_t>(1, std::llround(median(gaps_)));
        }
        if (paced_ && multipleFor(wanted.outputMultiple) != multiple_) setMultiple(multipleFor(wanted.outputMultiple));
        OutputPlan plan = fitOutputPlan(
            planOutputInterval(tick - anchor, change.cut, false, maxGap_, wanted.rife && applied_.rife,
                               multiple_, FramePipeline::kMaxGenerated),
            tick - anchor, usualGap, multiple_, fps_, frameMs_ + outputMs_, fixedMs_, wanted.lookaheadMs,
            options_.latchMs + leadMs, outputMs_);
        const bool landed = landedAt_ == anchor;
        if (landed && plan.action == "interpolate") {
            plan = OutputPlan{"soft_landing", int(tick - anchor - 2), 1, tick - anchor, 1};
        } else if (!landed) {
            plan = catchUp(plan, anchor, usualGap, wanted);
        }
        bool shareMotion = plan.lead > 0 && !landed;   // the HUD network prefers the midpoint
        if (!landed && paced_ && multiple_ == 1 && tick - anchor > usualGap && plan.generated > 1) {
            const auto [oneMs, needMs] = recentForOne();
            const double allowed = longestDelay(wanted) - (longGapLeft_ ? 2 : 0);   // no switching back and forth
            const LongGap how = planLongGap(plan.generated, oneMs, needMs, frameMs_ + outputMs_, sharedMs_ + outputMs_,
                                            fixedMs_, double(usualGap) * 1e3 / fps_, wanted.lookaheadMs, allowed);
            shareMotion = how == LongGap::Share;
            longGapLeft_ = how == LongGap::Leave;
            if (longGapLeft_) {
                plan = OutputPlan{"long_gap_hold", 0, 1, plan.ticks};
                ++longGapsLeft_;
            }
        }
        pipeline_->setShareMotion(shareMotion);
        pipeline_->setLead(landed ? 0 : plan.lead);
        pipeline_->setHudLooseness(wanted.hudLooseness);
        applied_.hudLooseness = wanted.hudLooseness;
        renderInterval(anchor, tick, plan, multiple_, change, false, first, arrival);
        if (change.cut) pipeline_->cut();
        first = false;
        anchor = tick;
        anchorArrival = arrival;
        left_.swap(right_);
        const bool sameBits = rife::halfStorage(wanted.rifeBits, context_.halfMaths()) ==
                              rife::halfStorage(applied_.rifeBits, context_.halfMaths());
        // These settings need a new pipeline. The source clock is held meanwhile.
        if (wanted.hud != applied_.hud || wanted.flow != applied_.flow || !sameBits ||
            (wanted.rife && !applied_.rife)) {
            const double started = hostSeconds();
            {
                std::lock_guard lock(mutex_);
                rebuilding_ = true;
            }
            {
                std::unique_lock device(deviceLock_ ? *deviceLock_ : mutex_, std::defer_lock);
                if (deviceLock_) device.lock();
                pipeline_.reset();
            }
            Settings rebuilt = wanted;
            rebuilt.rife = wanted.rife || applied_.rife;   // RIFE off needs no rebuild; keep it built
            pipeline_ = makePipeline(rebuilt);
            applied_ = rebuilt;
            warmUp();   // no shader compiles in the first intervals, and the new size's frame cost
            output_ = {};
            updateOutput(wanted);
            std::lock_guard lock(mutex_);
            base_ += hostSeconds() - started;
            rebuilding_ = false;
            if (options_.stats) options_.stats->interrupt();
        } else if (paced_) {
            const double started = hostSeconds();
            updateOutput(wanted);
            const double took = hostSeconds() - started;
            std::lock_guard lock(mutex_);
            if (took > 1e-3) {
                base_ += took;
                if (options_.stats) options_.stats->interrupt();
            }
        }
    }
    if (stopping_ && paced_) return;
    if (error_) std::rethrow_exception(error_);
    // Hold the last real frame until the end of the stream.
    const int64_t endGap = tick + 1 - anchor;
    renderInterval(anchor, tick + 1, OutputPlan{"end", 0, 1, endGap * multiple_}, multiple_, {}, true, first,
                   anchorArrival);
    if (dump_.is_open() && !dump_.flush()) throw std::runtime_error("Could not write the dump");
    if (log_.is_open()) log_.flush();
    std::lock_guard lock(mutex_);
    endTick_ = tick * kSubTicks;
    ringChanged_.notify_all();
}

RepeatRule Engine::repeatRule() const {
    std::lock_guard lock(mutex_);
    // A card's signal is digital, so a repeated frame is the same to the last bit. Measuring noise instead would take
    // the slow movement of a 60 fps game for it.
    if (settings_.repeats == "exact" || (settings_.repeats == "auto" && capture_)) return RepeatRule::Exact;
    return settings_.repeats == "compressed" ? RepeatRule::Compressed : RepeatRule::Auto;
}

void Engine::warmUp() {
    // Compiles the pipelines before the source clock starts, and times intervals with 1, 2 and 3 generated frames to
    // estimate other output rates. Negative ticks keep these frames apart from the stream's.
    const auto started = HostClock::now();
    pipeline_->render(left_, left_, -1000, applied_.rife ? 1 : 0, 2, {}, false);
    double frameMs = 0, sharedMs = 0, fixedMs = 0;
    if (applied_.rife && FramePipeline::kMaxGenerated >= 3) {
        double one = 1e9, two = 1e9, three = 1e9;   // the fastest runs: others share the GPU with the window
        int64_t tick = -990;
        for (int i = 0; i < 4; ++i) {
            const auto a = pipeline_->render(left_, left_, tick, 1, 2, {}, false);
            tick += 2;
            const auto b = pipeline_->render(left_, left_, tick, 3, 4, {}, false);
            tick += 4;
            pipeline_->setShareMotion(true);
            const auto c = pipeline_->render(left_, left_, tick, 2, 3, {}, false);
            pipeline_->setShareMotion(false);
            tick += 3;
            if (a.gpuMs > 0) one = std::min(one, a.gpuMs);
            if (b.gpuMs > 0) three = std::min(three, b.gpuMs);
            if (c.gpuMs > 0) two = std::min(two, c.gpuMs);
        }
        if (one < 1e9 && three < 1e9) {
            frameMs = std::max(0.0, (three - one) / 2);
            fixedMs = std::max(0.0, one - frameMs);
            sharedMs = two < 1e9 ? std::max(0.1, two - one) : frameMs;
        }
    }
    pipeline_->cut();
    {
        std::lock_guard lock(mutex_);
        frameMs_ = frameMs;
        sharedMs_ = sharedMs;
        fixedMs_ = fixedMs;
    }
    std::fprintf(stderr, "Framaleon live: pipeline warm-up %.0f ms (flow %s: a generated frame %.2f ms, the rest of "
                         "an interval %.2f ms)\n",
                 std::chrono::duration<double, std::milli>(HostClock::now() - started).count(),
                 applied_.flow.c_str(), frameMs, fixedMs);
}

void Engine::setMultiple(int multiple) {
    multiple = std::clamp(multiple, 1, int(kSubTicks));
    std::lock_guard lock(mutex_);
    // A higher output rate keeps more frames in flight, so the ring grows (within its reserved capacity).
    if (multiple > 1 && slots_.size() < size_t(kSlotsHigh)) slots_.resize(size_t(kSlotsHigh));
    multiple_ = multiple;
    gpuMs_.clear();
    gapGpuMs_.clear();
    oneGpuMs_.clear();
    oneNeedMs_.clear();
    firstRunMs_.clear();
    renderMs_.clear();
    stages_.clear();
    intervalsAtRate_ = 0;
    ringChanged_.notify_all();
}

OutputPlan Engine::usualPlan(bool rife, int& gap) const {
    gap = gaps_.empty() ? 2 : std::max(1, int(std::lround(median(gaps_))));
    return planOutputInterval(gap, false, false, maxGap_, rife, multiple_, FramePipeline::kMaxGenerated);
}

void Engine::lowerDetail() {
    const auto& presets = rife::kFlowPresets;
    for (size_t i = 1; i < presets.size(); ++i) {
        if (settings_.flow != presets[i].name) continue;
        settings_.flow = presets[i - 1].name;
        std::fprintf(stderr, "Framaleon live: too many late frames: motion detail %s\n", settings_.flow.c_str());
        return;
    }
}

double Engine::longestDelay(const LiveSettings& settings) {
    return settings.autoDelay ? std::max(AutoDelay::kMaxMs, settings.lookaheadMs) : settings.lookaheadMs;
}

int64_t Engine::usualGap() const { return gaps_.empty() ? 1 : std::max<int64_t>(1, std::llround(median(gaps_))); }

bool Engine::canSoftLand() const {
    return paced_ && settings_.softLanding && settings_.rife && multiple_ == 1 && pipeline_->canRenderAgain();
}

void Engine::closeKey() {
    std::lock_guard lock(mutex_);
    openKey_ = -1;
    ringChanged_.notify_all();
}

void Engine::softLand(int64_t anchor, int64_t tick) {
    constexpr double kSpareMs = 2;
    const int64_t key = anchor * kSubTicks;
    double takes = 0;
    {
        std::lock_guard lock(mutex_);
        const int64_t usual = usualGap();
        if (openKey_ != key || tick - anchor != usual || usual < 2 || maxGap_ <= usual || paused_ || !clockStarted_ ||
            firstRunMs_.size() < 3 || !canSoftLand()) {
            return;
        }
        const double now = hostSeconds();
        takes = landMs_.empty() ? sharedMs_ + outputMs_ + kSpareMs : median(landMs_);
        // The screen may take a frame that much before its time.
        const double early = refreshesPerFrame_ == 1 ? kFollowEarly * 1e3 / fps_ : 0;
        landNeedMs_ = (now - keyTime(key)) * 1e3 + takes + early + finishLeadMs();
        // The next frame comes one tick from now at the earliest. Is the delay long enough to make all of them then?
        const double toFill = (timeOf(double(tick + 1)) - keyTime(key + kSubTicks)) * 1e3 + median(firstRunMs_) +
                              finishLeadMs() + kSpareMs;
        if (toFill <= settings_.lookaheadMs) return;
        if (landNeedMs_ - early > settings_.lookaheadMs || shownKey_ >= key || !entries_.count(key)) {
            ++landingsLate_;
            return;
        }
    }
    const int slot = acquireSlot();
    if (slot < 0) return;
    const double begun = hostSeconds();
    // Half a tick before the frame, which was one tick after the generated one.
    pipeline_->renderAgain(0.75f, slotImage(slot));
    std::lock_guard lock(mutex_);
    const double now = hostSeconds();
    keep(landMs_, (now - begun) * 1e3, 5);
    landNeedMs_ += (now - begun) * 1e3 - takes;
    slots_[size_t(slot)].reserved = false;
    const auto real = entries_.find(key);
    if (shownKey_ >= key || real == entries_.end()) {
        ++landingsLate_;
        return;
    }
    publish(key + kSubTicks, real->second.slot, "original");
    publish(key, slot, "generated");
    landedAt_ = anchor;
    ++landings_;
    ++generatedFrames_;
    ringChanged_.notify_all();
}

OutputPlan Engine::catchUp(const OutputPlan& plan, int64_t anchor, int64_t usualGap, const LiveSettings& settings) {
    leftOutNeedMs_ = 0;
    std::lock_guard lock(mutex_);
    if (!paced_ || paused_ || !clockStarted_ || multiple_ != 1 || !plan.generated) return plan;
    if (firstRunMs_.size() < 3) return plan;
    // Three, so that a slow spell is noticed at once and a single slow job is not taken for one.
    const double now = hostSeconds(), tickMs = 1e3 / fps_;
    const WorkStart start{(now - timeOf(double(anchor + plan.ticks))) * 1e3, median(firstRunMs_),
                          double(usualGap) * tickMs, plan.ticks > usualGap};
    const double need = (now - keyTime((anchor + 1) * kSubTicks)) * 1e3 + start.run + finishLeadMs();
    const int left = framesToLeaveOut(plan.generated, need, tickMs, start, settings.lookaheadMs,
                                      longestDelay(settings) - options_.latchMs);
    if (!left) return plan;
    leftOutNeedMs_ = need;
    leftOut_ += left;
    OutputPlan rest = plan;
    rest.lead = left;
    rest.generated -= left;
    if (!rest.generated) rest.action = "catch_up_hold";
    // The left frame stays on purpose, so these ticks are not late.
    if (const auto shown = entries_.find(anchor * kSubTicks); shown != entries_.end()) {
        const int slot = shown->second.slot;
        for (int i = 1; i <= left; ++i) publish((anchor + i) * kSubTicks, slot, "hold");
        ringChanged_.notify_all();
    }
    return rest;
}

std::pair<double, double> Engine::recentForOne() const {
    std::lock_guard lock(mutex_);
    if (oneGpuMs_.size() < 5) return {0, 0};
    return {median(oneGpuMs_), median(oneNeedMs_)};
}

void Engine::correctWarmUp() {
    std::lock_guard lock(mutex_);
    int gap = 0;
    const OutputPlan plan = usualPlan(applied_.rife && settings_.rife, gap);
    std::deque<double> usual;
    for (const auto& [length, ms] : gapGpuMs_) {
        if (length == gap) usual.push_back(ms);
    }
    const double expected = fixedMs_ + plan.generated * frameMs_;
    const double measured = median(usual) - plan.generated * outputMs_;
    if (!plan.generated || !(measured > 0) || measured >= expected) return;
    fixedMs_ *= measured / expected;
    frameMs_ *= measured / expected;
    sharedMs_ *= measured / expected;
}

void Engine::updateOutput(const Settings& wanted) {
    OutputRequest request{{}, wanted.upscale, wanted.sharpen};
    {
        std::lock_guard lock(mutex_);
        const bool settled = hostSeconds() - windowChangedAt_ >= kResizeSettleSec;
        request.size = settled || !output_.size.width
                           ? upscaledSize(options_.width, options_.height, windowWidth_, windowHeight_)
                           : output_.size;
        applied_.upscale = wanted.upscale;
        applied_.sharpen = wanted.sharpen;
    }
    if (wanted.upscale == "none") request.size = {options_.width, options_.height};
    // The warm-up may have run before the GPU reached its full clock.
    if (intervalsAtRate_ == 90) correctWarmUp();
    if (request == output_) return;
    output_ = request;
    const UpscaleFilter filter = upscaleFilter(wanted.upscale);
    const OutputSize own{options_.width, options_.height};
    const auto apply = [&](const OutputSize& size) {
        pipeline_->setOutput(size.width, size.height, filter, wanted.sharpen);
        const double ms = pipeline_->measureOutput();
        std::lock_guard lock(mutex_);
        outputMs_ = ms;
        outWidth_ = size.width;
        outHeight_ = size.height;
    };
    OutputSize size = request.size;
    bool fits = true;
    if (size != own) {
        // The ring, and as much again for the upscaler's and sharpener's own images.
        const uint64_t needed = uint64_t(size.width) * size.height * 4 * (slots_.size() + 5);
        const uint64_t held = uint64_t(slots_[0].image.width) * slots_[0].image.height * 4 * slots_.size();
        fits = needed <= queryVramBudget(context_.physical()).available() + held;
    }
    if (!fits) {
        std::fprintf(stderr, "Framaleon live: not enough video memory to upscale to %ux%u\n", size.width, size.height);
        size = own;
    }
    apply(size);
    {
        std::lock_guard lock(mutex_);
        upscaleFits_ = fits;
        gpuMs_.clear();
        gapGpuMs_.clear();
        oneGpuMs_.clear();
        oneNeedMs_.clear();
        firstRunMs_.clear();
        stages_.clear();
        intervalsAtRate_ = 0;
    }
    std::fprintf(stderr, "Framaleon live: output %ux%u (%s, sharpening %.2f): %.2f ms per frame\n", size.width,
                 size.height, size == own ? "not upscaled" : filterName(filter),
                 double(wanted.sharpen), outputMs_);
}

ImageRes Engine::slotImage(int index) {
    // A reserved slot is no longer read by the presenter, so its image can be replaced.
    ImageRes& image = slots_[size_t(index)].image;
    const uint32_t width = pipeline_->options().outWidth, height = pipeline_->options().outHeight;
    const bool forMetalFx = pipeline_->options().upscale == UpscaleFilter::MetalFx;
    if (image.width != width || image.height != height || slots_[size_t(index)].forMetalFx != forMetalFx) {
        slots_[size_t(index)].forMetalFx = forMetalFx;
        context_.destroy(image);
        image = context_.createSharedImage(width, height, VK_FORMAT_R8G8B8A8_UNORM,
                                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                               VK_IMAGE_USAGE_STORAGE_BIT |
                                               (forMetalFx ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0));
        if (!image.image) throw std::runtime_error("Could not allocate the display ring");
    }
    return image;
}

void Engine::renderInterval(int64_t anchor, int64_t next, const OutputPlan& plan, int multiple,
                            const FrameChangeDetector::Decision& change, bool end, bool first, double arrival) {
    const int64_t gap = next - anchor;
    const int generated = plan.generated;
    // The left frame is already in the ring, as the previous interval's right frame.
    std::array<ImageRes, FramePipeline::kMaxGenerated + 2> targets{};
    std::array<int, FramePipeline::kMaxGenerated + 2> slots{};
    slots.fill(-1);
    const int count = generated + (end ? 1 : 2);
    for (int i = 0; i < count; ++i) {
        if (i == 0 && !first) continue;
        slots[size_t(i)] = acquireSlot();
        if (slots[size_t(i)] < 0) return;   // stopping
        targets[size_t(i)] = slotImage(slots[size_t(i)]);
    }
    {
        std::lock_guard lock(mutex_);
        rendering_ = true;
    }
    double firstReady = 0, ready = 0, lateMs = 0, needMs = 0;
    // Early hand-over: the GPU has the work, and its frames go into the ring with the time they should be finished.
    double submittedAt = 0;
    int submitted = 0;
    PartOfInterval part = kFirstPart;
    const int work = generated < 2 ? 0 : pipeline_->sharesMotion() ? 2 : 1;
    const int64_t subTicks = kSubTicks / multiple;   // of an output tick
    const auto publishEarly = [&](int frames) {
        std::lock_guard lock(mutex_);
        part = frames > generated ? kRightPart : submitted ? kSecondPart : kFirstPart;
        submittedAt = hostSeconds();
        const double expected = submittedAt + expectedMs(work, part) / 1e3;
        for (int i = submitted + 1; i <= frames; ++i) {
            const bool right = i > generated;
            if (right && end) break;
            const int64_t key = right ? next * kSubTicks
                                      : anchor * kSubTicks + (plan.lead + int64_t(i) * plan.step) * subTicks;
            const int slot = slots[size_t(i)];
            if (!paced_ || slot < 0 || entries_.count(key)) continue;
            entries_[key] = Entry{slot, right ? "early_original" : "early", expected};
            ++slots_[size_t(slot)].refs;
        }
        submitted = frames;
        ringChanged_.notify_all();
    };
    bool early = false;
    {
        std::lock_guard lock(mutex_);
        early = early_;
    }
    pipeline_->setSubmitted(early ? std::function<void(int)>(publishEarly) : nullptr);
    // The delay a frame needed. due: its time without the delay.
    const auto neededMs = [&](double finished, double due) {
        const double need = (finished - due) * 1e3 + finishLeadMs();
        if (submittedAt <= 0) return need;
        return std::max(need, (submittedAt - due) * 1e3 + leadMs_ + kEarlyPickMs + 0.5 - options_.latchMs);
    };
    int done = 0;   // generated frames that are finished
    bool published = false;
    // Shows everything up to the first generated frame that is not finished, or up to the right frame.
    const auto publishFrames = [&](int finished) {
        std::lock_guard lock(mutex_);
        ready = hostSeconds();
        if (!published) firstReady = ready;
        if (submittedAt > 0) keep(partMs_[size_t(work)][part], (ready - submittedAt) * 1e3, 3);
        // Output tick `offset` of the interval as a ring key.
        const int64_t unit = kSubTicks / multiple, base = anchor * kSubTicks;
        const auto key = [&](int64_t offset) { return base + offset * unit; };
        if (first && !published) publish(key(0), slots[0], "original");
        for (int i = done + 1; i <= finished; ++i) {
            publish(key(plan.lead + int64_t(i) * plan.step), slots[size_t(i)], "generated");
        }
        // Output ticks without a frame of their own repeat the one before.
        if (!plan.lead && plan.ticks > generated + 1) {
            const auto left = entries_.find(landedAt_ == anchor ? key(1) : base);
            const int64_t stop = finished < generated ? int64_t(finished + 1) * plan.step : plan.ticks;
            for (int64_t offset = published ? int64_t(done + 1) * plan.step : 1; offset < stop; ++offset) {
                if (offset % plan.step == 0 && offset / plan.step <= generated) continue;
                const int64_t frame = std::min<int64_t>(offset / plan.step, generated);
                if (frame > 0) publish(key(offset), slots[size_t(frame)], "hold");
                else if (left != entries_.end()) publish(key(offset), left->second.slot, "hold");
            }
        }
        // Each frame against its own time. Of those finished together the first is due first.
        if (paced_ && clockStarted_ && finished > done) {
            const double need = neededMs(ready, keyTime(key(plan.lead + int64_t(done + 1) * plan.step)));
            needMs = std::max(needMs, need);
            lateMs = std::max(lateMs, need - settings_.lookaheadMs);
        }
        done = finished;
        published = true;
        ringChanged_.notify_all();
    };
    const double begun = hostSeconds();
    const auto started = HostClock::now();
    // Ring keys are half source ticks, whatever the output rate.
    const FramePipeline::Result result =
        pipeline_->render(left_, right_, anchor * kSubTicks, generated, gap * kSubTicks,
                          std::span(targets).first(size_t(count)), !end, publishFrames, [this] { letDrawGoFirst(); });
    const double renderMs = std::chrono::duration<double, std::milli>(HostClock::now() - started).count();
    if (!published || done < generated) publishFrames(generated);
    if (dump_.is_open()) {
        // Written in the same order as the worker's output.
        const size_t bytes = pipeline_->options().outputBytes();
        const bool processed = pipeline_->options().processesAnchors();
        const uint8_t* original = processed ? pipeline_->pixels(0) : left_.data();
        for (int64_t offset = 0; offset < gap; ++offset) {
            const bool synthetic = offset > 0 && offset <= generated;
            dump_.write(reinterpret_cast<const char*>(synthetic ? pipeline_->pixels(int(offset)) : original),
                        std::streamsize(bytes));
        }
        if (!dump_) throw std::runtime_error("Could not write the dump");
    }
    {
        std::lock_guard lock(mutex_);
        rendering_ = false;
        const double now = hostSeconds();
        for (int i = 0; i < count; ++i) {
            if (slots[size_t(i)] >= 0) slots_[size_t(slots[size_t(i)])].reserved = false;
        }
        if (!end) publish(next * kSubTicks, slots[size_t(generated) + 1], "original");
        openKey_ = canSoftLand() && maxGap_ > usualGap() && !end ? next * kSubTicks : -1;
        ++intervals_;
        ++intervalsAtRate_;
        ++realFrames_;
        generatedFrames_ += generated;
        keep(realTimes_, now, 600);
        if (result.gpuMs >= 0) keep(gpuMs_, result.gpuMs, 240);
        if (result.gpuMs >= 0 && !end) {
            gapGpuMs_.emplace_back(gap, result.firstGpuMs);
            if (gapGpuMs_.size() > 240) gapGpuMs_.pop_front();
        }
        if (result.gpuMs >= 0 && pipeline_->options().profile) {
            stages_.push_back(result.stageMs);
            while (stages_.size() > 60) stages_.pop_front();
        }
        if (!end) {
            keep(gaps_, double(gap), 120);
            if (options_.stats) {
                options_.stats->add(Series::GameFrames, now, double(gap) * 1e3 / fps_);
                if (result.gpuMs >= 0) options_.stats->add(Series::GpuTime, now, result.gpuMs);
            }
        }
        held_ += plan.held();
        keep(renderMs_, renderMs, 240);
        if (paced_ && clockStarted_ && !end) {
            // How late the interval's frames were, at worst.
            if (submittedAt > 0 && part == kRightPart) keep(partMs_[size_t(work)][part], (now - submittedAt) * 1e3, 3);
            needMs = std::max(needMs, neededMs(now, keyTime(next * kSubTicks)));
            lateMs = std::max(lateMs, needMs - settings_.lookaheadMs);
            // Frames left out were not in time either.
            double delayNeeded = std::max(needMs, leftOutNeedMs_) + options_.latchMs;
            if (const double land = std::exchange(landNeedMs_, 0); land > 0) {
                // With a shorter delay there would have been a soft landing.
                const double longer = landedAt_ == anchor ? 0 : (double(gap) - median(gaps_)) * 1e3 / fps_;
                delayNeeded = std::max(delayNeeded - longer, land + options_.latchMs);
            }
            if (intervalsAtRate_ <= kAutoDelaySkip) autoDelay_.restart();
            else if (settings_.autoDelay && !paused_) {
                setDelay(autoDelay_.add(delayNeeded, settings_.lookaheadMs, generated || leftOutNeedMs_ > 0));
            }
            if (intervalsAtRate_ <= kAutoDelaySkip) autoDetail_.restart();
            else if (settings_.autoFlow && paced_ && !paused_ &&
                     autoDetail_.add(delayNeeded, longestDelay(settings_))) {
                lowerDetail();
            }
            if (generated) keep(firstRunMs_, (firstReady - begun) * 1e3, 3);
            if (generated == 1 && result.gpuMs >= 0) {
                keep(oneGpuMs_, result.firstGpuMs, 15);   // half a second
                keep(oneNeedMs_, needMs + options_.latchMs, 15);
            }
        }
        ringChanged_.notify_all();
    }
    if (log_.is_open()) {
        log_ << anchor << ',' << next << ',' << gap << ',' << change.local << ',' << change.global << ','
             << change.noiseLocal << ',' << change.noiseGlobal << ',' << plan.action << ',' << generated << ','
             << plan.held() << ',';
        if (result.gpuMs >= 0) log_ << result.gpuMs;
        log_ << ',' << renderMs << ',' << std::fixed << std::setprecision(6) << arrival << ',' << ready << ','
             << std::setprecision(3) << lateMs << ',' << std::setprecision(6) << firstReady << ','
             << std::setprecision(3) << needMs + options_.latchMs << std::defaultfloat << std::setprecision(10) << '\n';
    }
}

int64_t Engine::dueTick(double target) const {
    // Round down: a tick is due once its source time plus the lookahead has come.
    const double due = position(target - settings_.lookaheadMs / 1e3) * multiple_;
    return int64_t(std::floor(due + 1e-3)) * (kSubTicks / multiple_);
}

double Engine::nextDue(double after) const {
    std::lock_guard lock(mutex_);
    const double rate = fps_ * multiple_;
    if (!clockStarted_ || paused_) return after + 1.0 / rate;
    const double lookahead = settings_.lookaheadMs / 1e3;
    const double next = std::floor(position(after - lookahead) * multiple_ + 1e-3) + 1;
    return timeOf(next / multiple_) + lookahead;
}

void Engine::setRefreshesPerFrame(int refreshes) {
    std::lock_guard lock(mutex_);
    refreshesPerFrame_ = refreshes;
}

void Engine::setHandOver(double leadMs, bool early) {
    std::lock_guard lock(mutex_);
    if (leadMs == leadMs_ && early == early_) return;
    const double before = finishLeadMs();
    const bool running = leadMs == leadMs_ && clockStarted_;
    leadMs_ = leadMs;
    early_ = early;
    if (!settings_.autoDelay) return;
    if (running) {
        // The other way needs another delay: at once if it is longer, or else when that is measured.
        const double longer = settings_.lookaheadMs + std::max(0.0, finishLeadMs() - before);
        setDelay(std::max(settings_.lookaheadMs, std::min(std::ceil(longer), AutoDelay::kMaxMs)));
        autoDelay_.restart();
    } else if (!autoDelay_.settled()) {
        setDelay(AutoDelay::first(settings_.lookaheadMs, finishLeadMs()));
    }
}

double Engine::pickMs() const {
    std::lock_guard lock(mutex_);
    return leadMs_ + (early_ ? kEarlyPickMs : options_.latchMs);
}

double Engine::finishMs() const {
    std::lock_guard lock(mutex_);
    return finishLeadMs() + options_.latchMs;
}

double Engine::expectedMs(int work, PartOfInterval part) const {
    // As long as the slowest of the last ones, of the simplest kind when this one is new.
    const auto& same = partMs_[size_t(work)][part];
    const auto& known = !same.empty() ? same : partMs_[0][part == kRightPart ? kRightPart : kFirstPart];
    return known.empty() ? std::numeric_limits<double>::infinity() : *std::max_element(known.begin(), known.end());
}

bool Engine::inTime(const Entry& entry, double target) const {
    if (entry.expected <= 0) return true;
    const double finish = (target - hostSeconds()) * 1e3 < kLateMs ? kLateFinishMs : kEarlyFinishMs;
    return early_ && entry.expected <= target - finish / 1e3;
}

void Engine::setLastDraw(double drawn, double target, double refresh) {
    std::lock_guard lock(mutex_);
    drawnAt_ = drawn;
    drawnFor_ = target;
    drawEvery_ = refresh;
    ringChanged_.notify_all();
}

void Engine::letDrawGoFirst() {
    std::unique_lock lock(mutex_);
    const double drawn = drawnAt_, started = hostSeconds();
    double now = started;
    while (!stopping_ && drawnAt_ == drawn) {
        const double until = waitForDraw(now, drawn, drawEvery_, lastKey_ >= wantedKey(drawnFor_ + drawEvery_));
        if (until <= now) break;
        ringChanged_.wait_for(lock, std::chrono::duration<double>(until - now));
        now = hostSeconds();
    }
    if (now == started) return;
    ++holds_;
    longestHoldMs_ = std::max(longestHoldMs_, (now - started) * 1e3);
}

int64_t Engine::wantedKey(double target) const {
    const int64_t due = dueTick(target);
    if (refreshesPerFrame_ < (capture_ ? 1 : 2) || paused_ || shownKey_ < 0) return due;
    const int64_t unit = kSubTicks / multiple_;
    if (shownKey_ % unit) return due;   // shown before an output rate change
    const double at = position(target - settings_.lookaheadMs / 1e3) * multiple_;
    if (refreshesPerFrame_ == 1) return followFrames(at, shownKey_ / unit) * unit;
    return holdShortFrame(at, shownKey_ / unit, shownCount_, refreshesPerFrame_) * unit;
}

double Engine::outputFps() const {
    std::lock_guard lock(mutex_);
    return fps_ * multiple_;
}

bool Engine::waitDue(double target, double deadline) {
    std::unique_lock lock(mutex_);
    const auto submitted = [&] {
        const auto entry = entries_.find(wantedKey(target));
        return entry != entries_.end() && entry->first != openKey_ && inTime(entry->second, target);
    };
    const auto ready = [&] {
        return submitted() || stopping_ || !clockStarted_ || paused_ || rebuilding_ || stalled() ||
               (lastKey_ >= wantedKey(target) && wantedKey(target) != openKey_) || (endTick_ >= 0 && lastKey_ >= endTick_);
    };
    if (ready()) return false;
    const double wait = deadline - hostSeconds();
    if (wait > 0) ringChanged_.wait_for(lock, std::chrono::duration<double>(wait), ready);
    return true;
}

PresentContent Engine::pick(double target) {
    std::lock_guard lock(mutex_);
    PresentContent content;
    ++picks_;
    if (entries_.empty() || !clockStarted_) return content;
    const double lookahead = settings_.lookaheadMs / 1e3;
    const int64_t wanted = wantedKey(target);
    auto found = entries_.upper_bound(wanted);
    if (found == entries_.begin()) {
        // Nothing that old is left, so take the oldest.
        found = entries_.begin();
    } else {
        --found;
        for (; found != entries_.begin() && !inTime(found->second, target); --found) ++earlyRefused_;
    }
    const int64_t tick = found->first;
    const Entry entry = found->second;
    // Older ticks will not be shown again.
    for (auto it = entries_.begin(); it != found;) {
        --slots_[size_t(it->second.slot)].refs;
        it = entries_.erase(it);
    }
    Slot& slot = slots_[size_t(entry.slot)];
    slot.lastPick = picks_;
    // While the picture stands still there is no next frame, so nothing is late.
    const bool late = tick < wanted && tick == lastKey_ && rendering_ && !paused_ && !rebuilding_ && !stalled() &&
                      (endTick_ < 0 || tick < endTick_);
    if (late) {
        ++late_;
        lateTimes_.push_back(target);
    }
    if (int64_t(slot.serial) != lastShownSerial_) {
        lastShownSerial_ = int64_t(slot.serial);
        content.fresh = true;
        keep(shownTimes_, target, 600);
    }
    keep(latencies_, (target - keyTime(tick)) * 1e3, 15);
    shownTick_ = tick;
    if (tick == shownKey_) {
        ++shownCount_;
    } else {
        shownKey_ = tick;
        shownCount_ = 1;
        const double delay = target - keyTime(tick) + delivery_;
        const bool jumped = pictureDelay_ < 0 || delayChanged_ || std::abs(delay - pictureDelay_) > 0.03;
        delayChanged_ = false;
        if (options_.stats) options_.stats->add(Series::Delay, target, (target - keyTime(tick)) * 1e3);
        pictureDelay_ = jumped ? delay : pictureDelay_ + (delay - pictureDelay_) * 0.02;
    }
    if (endTick_ >= 0 && tick >= endTick_ && target - lookahead > keyTime(endTick_) + 1.0 / fps_) {
        finished_ = true;
    }
    content.image = &slot.image;
    content.unfinished = entry.expected > 0;
    // Late because the delay is too short says nothing about macOS.
    content.early = early_ && !late && (!settings_.autoDelay || autoDelay_.settled());
    if (content.unfinished) ++earlyPicks_;
    content.kind = late ? "late" : entry.kind;
    content.tick = tick * multiple_ / kSubTicks;   // in output ticks
    ringChanged_.notify_all();
    return content;
}

void Engine::printSummary() {
    std::lock_guard lock(mutex_);
    std::fprintf(stderr, "Framaleon live: %lld intervals, %lld real and %lld generated frames; %lld presents held a "
                         "late frame; %lld clock resets; pipeline GPU p50 %.2f ms p99 %.2f ms (recent)\n",
                 (long long)intervals_, (long long)realFrames_, (long long)generatedFrames_, (long long)late_,
                 (long long)stalls_, median(gpuMs_), percentile(gpuMs_, 0.99));
    if (drawnAt_ > 0) {
        std::fprintf(stderr, "Framaleon live: RIFE let a draw go first %lld times, for %.1f ms at most\n",
                     (long long)holds_, longestHoldMs_);
    }
    if (earlyPicks_ || earlyRefused_) {
        std::fprintf(stderr, "Framaleon live: %lld frames handed over early, %lld not in time for that\n",
                     (long long)earlyPicks_, (long long)earlyRefused_);
    }
    if (landings_ || landingsLate_) {
        std::fprintf(stderr, "Framaleon live: %lld soft landings, %lld were too late\n", (long long)landings_,
                     (long long)landingsLate_);
    }
    if (leftOut_) {
        std::fprintf(stderr, "Framaleon live: %lld frames left out to catch up\n", (long long)leftOut_);
    }
    if (longGapsLeft_) {
        std::fprintf(stderr, "Framaleon live: %lld long gaps not filled: this computer was too slow\n",
                     (long long)longGapsLeft_);
    }
    if (!cutEvidenceMs_.empty()) {
        std::fprintf(stderr, "Framaleon live: scene cuts: %lld held of %zu new frames (above the plain threshold: %lld); "
                             "cut evidence CPU p50 %.3f ms p99 %.3f ms max %.3f ms\n",
                     (long long)cuts_, cutEvidenceMs_.size(), (long long)cutLevelCrossed_, median(cutEvidenceMs_),
                     percentile(cutEvidenceMs_, 0.99), *std::max_element(cutEvidenceMs_.begin(), cutEvidenceMs_.end()));
    }
}

void Engine::togglePause() {
    std::lock_guard lock(mutex_);
    const double now = hostSeconds();
    if (!paused_) pausedAt_ = now;
    else if (!capture_) base_ += now - pausedAt_;   // a card goes on, so its picture jumps to the present
    paused_ = !paused_;
    if (options_.stats) options_.stats->interrupt();
    ringChanged_.notify_all();
}

LiveSettings Engine::settings() const {
    std::lock_guard lock(mutex_);
    return settings_;
}

void Engine::setSettings(const LiveSettings& settings) {
    std::lock_guard lock(mutex_);
    setDelay(settings.lookaheadMs);
    if (settings.autoDelay && (!settings_.autoDelay || settings.softLanding != settings_.softLanding)) autoDelay_.restart();
    const bool keepLevel = settings.autoFlow && settings_.autoFlow;   // the caller may not know the new level yet
    const std::string level = settings_.flow;
    if (settings.autoFlow && !settings_.autoFlow) autoDetail_.restart();
    settings_ = settings;
    if (keepLevel) settings_.flow = level;
}

void Engine::setDelay(double ms) {
    if (ms == settings_.lookaheadMs) return;
    if (pictureDelay_ >= 0) {
        // The sound follows at once. The next new frame shows the exact delay.
        pictureDelay_ += (ms - settings_.lookaheadMs) / 1e3;
        delayChanged_ = true;
    }
    settings_.lookaheadMs = ms;
}

void Engine::setWindowSize(uint32_t width, uint32_t height) {
    std::lock_guard lock(mutex_);
    if (width == windowWidth_ && height == windowHeight_) return;
    windowWidth_ = width;
    windowHeight_ = height;
    windowChangedAt_ = hostSeconds();
}

void Engine::useSettings(const LiveSettings& settings, EngineOptions& options) {
    options.interpolate = settings.rife;
    options.hudNet = settings.hud;
    options.hudLooseness = settings.hudLooseness;
    options.softLanding = settings.softLanding;
    options.flowSize = settings.flow;
    options.autoFlow = settings.autoFlow;
    options.rifeBits = settings.rifeBits;
    options.lookaheadMs = settings.lookaheadMs;
    options.autoDelay = settings.autoDelay;
    options.upscale = settings.upscale;
    options.sharpen = settings.sharpen;
    options.repeats = settings.repeats;
    options.outputMultiple = settings.outputMultiple;
}

void Engine::setCapture(const CaptureSettings& settings) {
    if (capture_) capture_->configure(settings);
}

EngineSnapshot Engine::snapshot() {
    EngineSnapshot snap;
    {
        std::lock_guard queueLock(queueMutex_);
        snap.source = sourceDescription_;
        snap.largest = fileSize_;
        snap.capture.skipped = queueSkipped_;
    }
    if (capture_) {
        const int64_t skipped = snap.capture.skipped;
        snap.capturing = true;
        snap.capture = capture_->status();
        snap.capture.skipped += skipped;
        snap.source = capture_->description();
        snap.largest = snap.capture.largest;
    }
    std::lock_guard lock(mutex_);
    const double now = hostSeconds();
    snap.width = options_.width;
    snap.height = options_.height;
    snap.gridFps = fps_;
    const bool doubled = capture_ && fps_ > 90;   // the card's own rate is the 120 fps grid
    snap.outputMultiple = doubled ? 2 : multiple_;
    snap.outputFps = fps_ * multiple_;
    if (capture_ && clock_ && clock_->fit().spanSec() > 10) snap.measuredFps = multiple_ / clock_->fit().period();
    const bool rife = applied_.rife && settings_.rife;   // turned off, it stays built
    const int gap = gaps_.empty() ? 2 : std::max(1, int(std::lround(median(gaps_))));
    for (int m = 1; m <= 2; ++m) {
        RateOption& option = snap.rateAt[size_t(m)];
        const bool halved = doubled && m == 1;
        option.gridFps = halved ? fps_ / 2 : fps_;
        option.gap = halved ? std::max(1, gap / 2) : gap;
        option.multiple = doubled ? 1 : m;
        option.plan = planOutputInterval(option.gap, false, false, halved ? options_.maxGap : maxGap_, rife,
                                         option.multiple, FramePipeline::kMaxGenerated);
    }
    snap.generatedPerInterval = snap.rateAt[size_t(snap.outputMultiple)].plan.generated;
    snap.intervalsAtRate = intervalsAtRate_;
    snap.frameMs = frameMs_ > 0 ? frameMs_ + outputMs_ : 0;
    snap.fixedMs = fixedMs_;
    snap.outputMs = outputMs_;
    snap.outWidth = outWidth_;
    snap.enlarged = upscaledSize(options_.width, options_.height, windowWidth_, windowHeight_).width > options_.width;
    snap.outHeight = outHeight_;
    snap.upscaleFits = upscaleFits_;
    snap.fpsIn = perSecond(realTimes_, now);
    snap.fpsOut = perSecond(shownTimes_, now);
    while (!lateTimes_.empty() && lateTimes_.front() < now - 2.0) lateTimes_.pop_front();
    snap.lateRecent = int64_t(lateTimes_.size());
    snap.real = realFrames_;
    snap.generated = generatedFrames_;
    snap.held = held_;
    snap.late = late_;
    snap.stalls = stalls_;
    snap.gpuP50 = median(gpuMs_);
    snap.gpuP99 = percentile(gpuMs_, 0.99);
    std::deque<double> usual;
    for (const auto& [length, ms] : gapGpuMs_) {
        if (length == gap) usual.push_back(ms);
    }
    snap.usualGpuP50 = usual.size() >= 10 ? median(usual) : snap.gpuP50;
    snap.usualGpuP99 = usual.size() >= 10 ? percentile(usual, 0.99) : snap.gpuP99;
    snap.renderP50 = median(renderMs_);
    snap.budgetMs = gaps_.empty() ? 2e3 / fps_ : median(gaps_) * 1e3 / fps_;
    snap.detectorMs = detectorMs_;
    snap.decodeMs = decodeMs_;
    for (const auto& stage : stages_) {
        for (size_t i = 0; i < stage.size(); ++i) snap.stageMs[i] += stage[i] / double(stages_.size());
    }
    for (double ms : latencies_) snap.latencyMs += ms / double(latencies_.size());
    snap.lookaheadMs = settings_.lookaheadMs;
    snap.longestDelayMs = longestDelay(settings_);
    snap.delaySettled = !settings_.autoDelay || autoDelay_.settled();
    snap.deliveryMs = delivery_ * 1e3;
    snap.rebuilding = rebuilding_;
    snap.paused = paused_;
    snap.applied = applied_;
    snap.applied.rife = rife;
    snap.vramBytes = context_.deviceBytes();
    return snap;
}

} // namespace framaleon::live
