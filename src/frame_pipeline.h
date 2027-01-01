// SPDX-License-Identifier: GPL-3.0-or-later
// The GPU work for one interval between two real frames: upload, frame generation, HUD network, upscaling, sharpening
// and colour conversion. Output frames go to host memory or to the direct NVENC encoder.
#pragma once
#include "color/converter.h"
#include "direct_encoder.h"
#include "enhance/hud_net.h"
#include "frame_io.h"
#include "interval_plan.h"
#include "post/sharpener.h"
#include "post/upscaler.h"
#include "rife/interpolator.h"
#include "vk/resources.h"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace framaleon {

struct PipelineOptions {
    uint32_t width = 0, height = 0;          // processing size: input frames and frame generation
    uint32_t outWidth = 0, outHeight = 0;    // output size; larger means upscaling
    bool interpolate = false;                // RIFE frame generation (otherwise frames repeat)
    bool inputNv12 = false, outputNv12 = false;   // limited-range BT.709 NV12, otherwise RGBA8
    float sharpen = 0;                       // 0..1
    UpscaleFilter upscale = UpscaleFilter::Lanczos;
    float nisStrength = 0.35f;
    uint32_t directNumerator = 0, directDenominator = 0;   // direct NVENC output frame rate, or 0
    EncoderConfig encoder{};                 // direct NVENC's codec and rate control
    bool profile = false;                    // per-stage GPU timing
    std::string flowSize = "high";           // RIFE's flow size (rife::chooseFlowSize, or "auto": auto_flow.h)
    std::string rifeBits = "auto";           // how RIFE stores its values (rife::halfStorage)
    double outputFps = 0;                    // output frames per second: the budget of --motion-detail auto
    bool hudNet = false;                     // the HUD mask network (with interpolation)
    bool readback = true;                    // frames to host memory (pixels()); off: only to display targets
    bool display = false;                    // render() is given display targets (the live app)

    bool upscales() const { return width != outWidth || height != outHeight; }
    size_t inputBytes() const { return size_t(width) * height * (inputNv12 ? 3 : 8) / 2; }
    size_t outputBytes() const { return size_t(outWidth) * outHeight * (outputNv12 ? 3 : 8) / 2; }
    // Whether real frames also need GPU processing.
    bool processesAnchors() const {
        return upscales() || sharpen > 0 || (outputNv12 && !inputNv12);
    }
    bool needsGpu() const { return interpolate || processesAnchors() || directNumerator; }
};

class FramePipeline {
public:
    static constexpr int kMaxGenerated = framaleon::kMaxGenerated;
    enum Stage : size_t {
        Upload, InputColor, Interpolate, Upscale, Sharpen, Convert, Readback, EncoderCopy, HudPass, StageCount
    };
    struct Result {
        bool hudApplied = false;
        double gpuMs = -1;        // -1: not measured
        double firstGpuMs = -1;   // until the generated frames were done. Both without the pause between their jobs
        std::array<double, StageCount> stageMs{};
        double stagingMs = 0, submitWaitMs = 0, encoderWaitMs = 0;
    };

    // Throws std::runtime_error when the GPU or a component cannot be set up.
    explicit FramePipeline(const PipelineOptions& options);
    // Uses the caller's context, which must outlive the pipeline.
    FramePipeline(const PipelineOptions& options, VkContext& context);
    ~FramePipeline();
    FramePipeline(const FramePipeline&) = delete;
    FramePipeline& operator=(const FramePipeline&) = delete;

    // Renders `left` and `generated` frames evenly spaced between it and `right`, into pixels(0..generated) or the
    // encoder.
    // gap: the interval's length in ticks. The next tick must be tick + gap to reuse the upload and the HUD history.
    // display: also copies each output frame into display[slot]; an empty display[0] leaves `left` out.
    // displayRight: `right` goes into the slot after the last generated frame.
    // generatedReady: called with the number of finished frames after each submission of their own.
    // beforeRife: called before each submission with RIFE in it.
    Result render(const Frame& left, const Frame& right, int64_t tick, int generated, int64_t gap = 1,
                  std::span<const ImageRes> display = {}, bool displayRight = false,
                  const std::function<void(int)>& generatedReady = {}, const std::function<void()>& beforeRife = {});
    // One more frame of the interval rendered last, at `timestep` (0..1) of it, into `display`. It takes the motion that
    // is already there, so it costs little. Only after an interval with one generated frame.
    bool canRenderAgain() const { return again_; }
    Result renderAgain(float timestep, const ImageRes& display);
    const uint8_t* pixels(int slot) const;
    // Resets the temporal passes at a scene cut.
    void cut();
    // Changes the output size, the upscaler and the sharpening between intervals.
    void setOutput(uint32_t width, uint32_t height, UpscaleFilter filter, float sharpen);
    // The generated frames share one motion estimate, at the midpoint: a second one then costs little.
    void setShareMotion(bool share) { shareMotion_ = share; }
    bool sharesMotion() const { return shareMotion_; }
    // Called when the GPU has the work for the first `frames` new frames of an interval and has not finished it. The
    // right frame counts too, after the generated ones.
    void setSubmitted(std::function<void(int frames)> submitted) { submitted_ = std::move(submitted); }
    // The generated frames are the last of lead + generated evenly spaced ones.
    void setLead(int lead) { lead_ = lead; }
    // GPU time to upscale and sharpen one frame, in ms.
    double measureOutput();
    // See HudNet::setLooseness.
    void setHudLooseness(float looseness);
    void finishEncoding();
    const std::string& deviceName() const { return context_.deviceName(); }
    VkContext& context() { return context_; }
    const PipelineOptions& options() const { return options_; }

private:
    // Timestamps 0 and 1 span the interval, 2 marks the generated frames, 3 and 4 the pause between two of them when
    // the first is submitted by itself; pairs per stage follow.
    static constexpr uint32_t kFirstStageQuery = 5, kQueryCapacity = 64;

    template <typename Record>
    void timed(Stage stage, Record&& record);
    void stageUpload(const Frame& frame, const ImageRes& destination, int slot, Result& result, bool toRgba);
    void exportFrame(const ImageRes& frame, int slot, const EncoderSurface* surface, const ImageRes* display,
                     bool output = true);
    void copyToDisplay(const ImageRes& source, const ImageRes& display);
    void setUp();
    void makeOutputStage();
    void copyToEncoder(const ImageRes& luma, const ImageRes& chroma, const EncoderSurface& surface);
    void readImage(const ImageRes& source, size_t offset);
    void submit(Result& result, int newFrames = 0);
    void submitDirect(std::span<const EncoderSurface> surfaces, int64_t copies, Result& result);
    void readTimings(Result& result, bool split = false, bool pause = false);

    PipelineOptions options_;
    size_t uploadStride_, outputStride_;
    std::unique_ptr<VkContext> ownContext_;   // first: destroyed after every component that uses it
    VkContext& context_;                      // ownContext_, or the caller's
    std::unique_ptr<ColorConverter> color_;
    std::unique_ptr<HudNet> hudNet_;
    VkDeviceSize vramUsageBefore_ = 0;   // the process's device memory use before the pipeline allocated
    std::shared_ptr<const rife::Weights> rifeWeights_;   // shareable by interpolators of other flow sizes
    std::unique_ptr<rife::Interpolator> interpolator_;
    std::unique_ptr<Upscaler> upscaler_;
    std::unique_ptr<Sharpener> sharpener_;
    std::unique_ptr<DirectEncoder> encoder_;
    Image left_, right_, inputLuma_, inputChroma_, outputLuma_, outputChroma_;
    std::array<Image, kMaxGenerated> generated_;
    BufferRes upload_{}, download_{};
    VkQueue encodeQueue_ = VK_NULL_HANDLE;
    VkFence encodeFence_ = VK_NULL_HANDLE;
    VkQueryPool queries_ = VK_NULL_HANDLE;
    std::array<Stage, kQueryCapacity> stageForQuery_{};
    uint32_t queryCount_ = kFirstStageQuery, timestampBits_ = 0;
    double nsPerTimestamp_ = 0;
    bool shareMotion_ = false;
    int lead_ = 0;
    bool again_ = false, againOverlay_ = false;
    float againEstimated_ = 0.5f;   // where the last motion was estimated
    std::function<void(int)> submitted_;
    int64_t hudObservedTick_ = -1;
    bool hudResetPending_ = true;
    int64_t uploadedTick_ = -1;   // the tick whose frame right_ holds, or -1
    // FRAMALEON_PROFILE_RIFE: a timestamp per RIFE step, summed and printed at the end.
    static constexpr uint32_t kRifeQueryCapacity = 512;
    void rifeStamp(const char* label);
    VkQueryPool rifeQueries_ = VK_NULL_HANDLE;
    std::vector<const char*> rifeLabels_;
    std::map<std::string, std::pair<double, int>> rifeSteps_;
    int rifeIntervals_ = 0;
};

} // namespace framaleon
