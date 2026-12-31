// SPDX-License-Identifier: GPL-3.0-or-later
// Scales the image to show into the swapchain, draws the overlay and presents. Present times come from
// VK_KHR_present_wait, VK_GOOGLE_display_timing (MoltenVK) or, without either, vkAcquireNextImageKHR.
// Off screen (--render-to) the frames go to FFmpeg, one per vblank of a simulated display.
//
// Timing log, one CSV row per present:
//   present_id, vblank            the present, and the refresh count when it was shown
//   target_s, actual_s, missed    when it was due, when it was shown, and whether that was a vblank late
//   cpu_ms                        host time, without the waits
//   gpu_ms                        gpu_copy_ms (scaling) and gpu_ui_ms (overlay)
//   wait_ms, acquire_ms           time in vkWaitForPresentKHR and vkAcquireNextImageKHR
//   latch_ms                      time spent waiting for a late frame on purpose
//   overlay                       1 when an overlay was drawn
//   target_vblank                 the refresh count that was aimed for
//   source, content_tick          what was shown (early: handed over unfinished), and its output tick
//   timing                        present_wait, display_timing or acquire
#pragma once

#include "live/clock_model.h"
#include "live/host_clock.h"
#include "live/pacing.h"
#include "live/run_stats.h"
#include "vk/context.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

struct SDL_Window;

namespace framaleon::live {

struct PresenterOptions {
    int queued = 1;            // presents queued ahead of the screen: wait for present N - queued + 1 before frame N+1
    std::string timingLog;     // CSV path, or empty
    bool vsync = true;         // FIFO (false: IMMEDIATE when available, for diagnosis only)
    // Off screen: the video file to write ("none" for no video), its size and its H.264 QP. Empty presents to the
    // window.
    std::string renderTo;
    uint32_t renderWidth = 1920, renderHeight = 1080;
    int renderQp = 18;
    std::string renderPreset = "p5";   // NVENC preset (p1 fastest .. p7 best)
    double renderRefresh = 60;   // the simulated display's refresh rate
    std::optional<bool> renderVrr;   // whether it has VRR; not given: always Sync::Refresh
};

// Waits without a busy loop. The standard library is up to 2 ms late on Windows, SDL uses a finer timer there.
void sleepFor(double seconds);

// An RGBA8 image, or nothing.
struct PresentContent {
    const ImageRes* image = nullptr;
    const char* kind = "none";   // for the timing log
    int64_t tick = -1;
    bool fresh = false;          // a new frame, not the last one again
    bool unfinished = false;     // the GPU still works on it, in the queue that also draws
    bool early = false;          // when it was shown says whether that works (EarlyGuard)
};

// One present that reached the screen, and the vblanks since the previous one that got no new frame.
struct PresentSample {
    double time = 0;
    float intervalMs = 0;
    int skipped = 0;
};

struct PresentStats {
    double refreshHz = 0;          // nominal (from the display mode)
    double measuredHz = 0;         // from recent actual present times (Sync::Frame: the frames' rate)
    double fittedHz = 0;           // the display fit's (0 before it has settled)
    Sync sync = Sync::Refresh;
    double outputFps = 60;
    double intervalP50 = 0, intervalP99 = 0;   // ms, recent presents
    double gpuMs = 0, cpuMs = 0;   // latest
    double gpuCopyMs = 0, gpuUiMs = 0, acquireMs = 0, waitMs = 0;   // latest
    int64_t targetVblank = 0;      // the latest target's vblank count from the first present
    int64_t skipped = 0;           // targetVblank - (presents - 1): vblanks that got no new present
    int64_t presents = 0, missed = 0;
    bool presentWait = false;
    bool sharedQueue = false;
};

class Presenter {
public:
    // window is null off screen. `lock` is held around submissions and presents, so that a pipeline rebuild can wait
    // for the whole device.
    Presenter(VkContext& context, SDL_Window* window, const PresenterOptions& options, std::mutex& lock);
    ~Presenter();
    Presenter(const Presenter&) = delete;
    Presenter& operator=(const Presenter&) = delete;

    // Waits until a frame can be queued and returns the target time of its present. With Sync::Frame, `desired` is when
    // the frame should reach the screen.
    double beginFrame(double desired = -1);
    // Draws the content and the overlay, then presents. Call ImGui::Render() first.
    void endFrame(const PresentContent& content);
    // Recreates the swapchain before the next frame.
    void invalidate() { stale_ = true; }
    // Where to count the new frames.
    void setStats(RunStats* stats) { runStats_ = stats; }
    // Time spent waiting on purpose, which does not count as work.
    void addLatch(double ms) { latchMs_ += ms; }
    // How long before its target a frame must be handed over: one refresh on macOS, else 0.
    double handOverLead() const { return double(ahead()) * period(); }
    // Whether pictures may be handed over before they are finished.
    bool earlyWorks() const { return ahead() > 0 && context_.presentSharesQueue() && early_.allowed(hostSeconds()); }
    // When the last frame's draw was submitted, or 0, and the refresh it is for.
    double drawnAt() const { return drawnAt_; }
    double drawnFor() const { return drawnFor_; }
    void setRefresh(double hz);
    double refreshHz() const { return refreshHz_; }
    double period() const { return 1.0 / refreshHz_; }
    void setSync(Sync sync, double outputFps);
    Sync sync() const { return sync_; }
    // The period that vblanks are counted in.
    double countPeriod() const { return sync_ == Sync::Frame ? 1.0 / outputFps_ : 1.0 / refreshHz_; }
    PresentStats stats() const;
    // Presents of the last `seconds` (at most 70), oldest first.
    std::vector<PresentSample> history(double seconds) const;
    const char* presentModeName() const { return offscreen_ ? "simulated FIFO" : options_.vsync ? "FIFO" : "immediate"; }
    bool offscreen() const { return offscreen_; }
    // Off screen: saves the next frame as PNG or PPM.
    void captureNext(const std::string& path) { captures_.emplace_back(nextId_, path); }
    bool capturePending() const { return !captures_.empty(); }
    uint32_t width() const { return extent_.width; }
    uint32_t height() const { return extent_.height; }
    int64_t targetVblank() const { return targetVblank_; }   // of the frame being made
    uint32_t imageCount() const { return uint32_t(images_.size()); }
    VkRenderPass renderPass() const { return renderPass_; }
    uint32_t minImageCount() const { return minImageCount_; }

private:
    struct InFlight {
        VkCommandBuffer commands = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkSemaphore acquired = VK_NULL_HANDLE;
        uint64_t presentId = 0;   // the present this slot's work belongs to (0: none yet)
        bool submitted = false;
        int64_t vblank = -1;      // off screen: the simulated vblank the frame shows at
        bool content = false;     // off screen: it shows a frame (the video starts at the first one)
    };
    struct Row {
        uint64_t id = 0;
        double target = 0, expected = 0, handedOver = 0;   // expected: moved when it misses its target
        double actual = -1, cpuMs = 0, gpuMs = -1, waitMs = 0, acquireMs = 0, gpuCopyMs = -1, gpuUiMs = -1;
        double latchMs = 0;
        int64_t vblank = -1, tick = -1, targetVblank = 0;
        bool missed = false, gpuKnown = false, shown = false, overlay = false, fresh = false, early = false;
        std::string kind;
    };

    void createSwapchain();
    void createRenderPass(VkImageLayout finalLayout);
    void createOffscreen();
    void writerLoop();
    void encode(InFlight& slot);
    void destroySwapchain();
    void retire(InFlight& slot);
    void shown(uint64_t id, double time, double waitMs);
    void flushRows(bool all);
    // Display timing on MoltenVK (presenter_times.cpp).
    void readTimes();
    void waitForRoom();
    void waitUntilDue(double desired);
    int ahead() const { return pastTiming_ && sync_ == Sync::Refresh ? 1 : 0; }   // refreshes macOS needs on top
    bool believable(double time) const;

    VkContext& context_;
    SDL_Window* window_;
    PresenterOptions options_;
    std::mutex& lock_;
    VkDevice device_;
    VkQueue queue_;
    PFN_vkWaitForPresentKHR waitForPresent_ = nullptr;
    PFN_vkGetPastPresentationTimingGOOGLE pastTiming_ = nullptr;   // used instead of present wait when set
    double candidate_ = 0;                // the last shown time off the grid, and how many agree with it
    int candidates_ = 0;
    EarlyGuard early_;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkQueryPool queries_ = VK_NULL_HANDLE;
    double nsPerTick_ = 1;
    uint64_t timestampMask_ = 0;
    std::vector<InFlight> inFlight_;
    size_t frameIndex_ = 0;
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    VkFormat format_ = VK_FORMAT_UNDEFINED;
    VkExtent2D extent_{};
    uint32_t minImageCount_ = 2;
    VkRenderPass renderPass_ = VK_NULL_HANDLE;
    std::vector<VkImage> images_;
    std::vector<VkImageView> views_;
    std::vector<VkFramebuffer> framebuffers_;
    std::vector<VkSemaphore> rendered_;   // per swapchain image: the present waits on it
    bool stale_ = true;
    double refreshHz_ = 60;
    Sync sync_ = Sync::Refresh;
    double outputFps_ = 60;
    LineFit fit_{LineFit::Config{}};      // vblank -> present-wait time (Sync::Refresh, on screen)
    void resetFit();
    uint64_t nextId_ = 1;
    std::deque<uint64_t> unshown_;        // presented ids not yet seen on screen (present wait)
    std::map<uint64_t, Row> rows_;        // ids whose row is not complete
    double frameStart_ = 0, target_ = 0, waitMs_ = 0, acquireMs_ = 0, latchMs_ = 0;
    double previousTarget_ = -1;
    double drawnAt_ = 0, drawnFor_ = 0;
    int64_t targetVblank_ = 0;
    double lastActual_ = -1;
    int64_t lastVblank_ = -1;
    std::deque<double> intervals_;        // recent actual-time intervals, seconds
    std::deque<PresentSample> history_;   // the last 70 s
    PresentStats stats_;
    RunStats* runStats_ = nullptr;
    std::ofstream log_;
    // Off screen only.
    bool offscreen_ = false;
    std::vector<ImageRes> targets_;       // per in-flight slot
    std::vector<BufferRes> readback_;     // per in-flight slot
    double clockStart_ = -1;              // host time of simulated vblank 0
    int64_t targetIndex_ = 0, assignedVblank_ = -1;
    std::deque<std::pair<uint64_t, double>> pendingShow_;   // (id, when it is on the simulated screen), still to come
    struct PipeCloser {
        void operator()(FILE* pipe) const;
    };
    std::unique_ptr<FILE, PipeCloser> encoder_;
    std::thread writer_;
    std::mutex writerMutex_;
    std::condition_variable writerChanged_;
    std::deque<std::pair<int64_t, std::vector<uint8_t>>> frames_;   // (vblank, BGRA pixels) to write
    bool writerDone_ = false, videoStarted_ = false;
    int64_t framesWritten_ = 0, framesRepeated_ = 0;
    std::deque<std::pair<uint64_t, std::string>> captures_;   // (the frame's present id, the image file)
};

} // namespace framaleon::live
