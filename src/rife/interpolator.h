// SPDX-License-Identifier: GPL-3.0-or-later
// RIFE 4.6 frame interpolation. Motion is estimated at a reduced flow size and applied to the full-size frames.
#pragma once
#include "rife/model.h"
#include "vk/context.h"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace framaleon::rife {

// RIFE's weights on the GPU. Interpolators of different flow sizes can share them.
class Weights {
public:
    struct Layer {
        uint32_t weights, bias;   // offsets in buffer(), in vec4 or, for weights stored as FP16, in uvec2
    };
    // Throws std::runtime_error when the model has an unexpected shape or the upload fails.
    Weights(VkContext& context, const Model& model);
    ~Weights();
    Weights(const Weights&) = delete;
    Weights& operator=(const Weights&) = delete;

    const BufferRes& buffer() const { return buffer_; }
    // Layer shapes and, per block, the buffer offsets of its layers.
    const Model& shapes() const { return shapes_; }
    const std::vector<std::vector<Layer>>& layers() const { return layers_; }

private:
    VkContext& context_;
    BufferRes buffer_{};
    Model shapes_;
    std::vector<std::vector<Layer>> layers_;
};

struct FlowSize {
    uint32_t width = 0, height = 0;
};
// The motion detail presets, smallest first.
struct FlowPreset {
    const char* name;
    uint32_t rows;
    const char* oldName;   // still accepted
};
inline constexpr std::array<FlowPreset, 4> kFlowPresets{
    {{"low", 288, "performance"}, {"medium", 384, "balanced"}, {"high", 432, "quality"}, {"max", 576, "ultra"}}};
// Resolves a preset name, "H" (rows) or "WxH". The width follows the frame's aspect ratio unless it is given.
// Throws std::invalid_argument for a malformed spec or a size outside 32..4096.
FlowSize chooseFlowSize(const std::string& spec, uint32_t frameWidth, uint32_t frameHeight);

class Interpolator {
public:
    // Frames may be up to 16x the flow size per axis. The network runs on frames padded to multiples of 32; flow() and
    // maskLogits() are cropped back to the flow size.
    Interpolator(VkContext& context, std::shared_ptr<const Weights> weights, const std::string& shaderDirectory,
                 uint32_t frameWidth, uint32_t frameHeight, uint32_t flowWidth = 512, uint32_t flowHeight = 288);
    Interpolator(VkContext& context, const Model& model, const std::string& shaderDirectory, uint32_t frameWidth,
                 uint32_t frameHeight, uint32_t flowWidth = 512, uint32_t flowHeight = 288);
    ~Interpolator();
    Interpolator(const Interpolator&) = delete;
    Interpolator& operator=(const Interpolator&) = delete;

    // Records the frame between `first` and `second` at `timestep` (0..1) into `output`. The ids name frame contents,
    // so work on a frame is reused while its id stays the same. Optional, read from the red channel (0..1):
    // overlay: marks still pixels such as a HUD. Warped samples that land on it come from the other frame.
    // hold: how much of the unwarped second frame to show. The overlay must then have the frame's size.
    void record(const ImageRes& first, uint64_t firstId, const ImageRes& second, uint64_t secondId, float timestep,
                const ImageRes& output, const ImageRes* overlay = nullptr, const ImageRes* hold = nullptr);
    // record() in two steps, for passes that need the motion before synthesis.
    void estimate(const ImageRes& first, uint64_t firstId, const ImageRes& second, uint64_t secondId, float timestep);
    // estimated, timestep: the time the motion was estimated at, and the frame's. Motion is taken to be even in between.
    void synthesize(const ImageRes& first, const ImageRes& second, const ImageRes& output,
                    const ImageRes* overlay = nullptr, const ImageRes* hold = nullptr, float estimated = 0.5f,
                    float timestep = 0.5f);

    // Filter used to warp the frame colours: bilinear, catmull, keys, catmull-noclamp, catmull5, keys5 or
    // sharp5 (default). FRAMALEON_WARP_SAMPLER overrides it.
    static uint32_t warpSamplerFromName(const std::string& name);   // throws std::invalid_argument

    // Replaces the last estimate, for tests. Waits for completion.
    bool loadMotion(const void* flow, const void* logits);

    // Called with a label after each step ("start" first), for GPU timestamps.
    void setStamp(std::function<void(const char*)> stamp) { stamp_ = std::move(stamp); }

    // The last estimate at the flow size: 4 flow floats and 1 mask logit per pixel.
    const BufferRes& flow() const { return padded() ? flowCrop_ : flow_; }
    const BufferRes& maskLogits() const { return padded() ? maskCrop_ : mask_; }
    uint32_t netWidth() const { return flowWidth_; }
    uint32_t netHeight() const { return flowHeight_; }
    uint32_t paddedWidth() const { return netWidth_; }
    uint32_t paddedHeight() const { return netHeight_; }
    // The network-size copy of a recent frame, or nullptr. For tests.
    const BufferRes* networkFrame(uint64_t id) const;

private:
    static constexpr uint32_t kSharp5 = 6;
    struct Step {
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        std::vector<uint32_t> push;
        uint32_t groups[3] = {1, 1, 1};
        int timestepWord = -1;   // index in `push` that carries the timestep, or -1
        const char* label = "";
        int choice = -1;         // index in options_, or -1
    };
    // One of several kernels for a layer. They give the same bits and differ in speed.
    struct Option {
        std::string shader;
        std::vector<uint32_t> constants;
        std::array<uint32_t, 3> groups;
    };
    struct Binding {
        uint32_t slot;
        const BufferRes* buffer;
    };

    VkPipeline pipeline(const std::string& shader, std::vector<uint32_t> constants = {});
    VkDescriptorSet bufferSet(std::initializer_list<Binding> bindings);
    VkDescriptorSet imageSet(std::initializer_list<Binding> buffers, const ImageRes* sampled0,
                             const ImageRes* sampled1, const ImageRes* storage, const ImageRes* overlay = nullptr,
                             const ImageRes* hold = nullptr);
    void buildNetwork();
    static std::vector<Option> gemmOptions(uint32_t tiles, uint32_t channels, const std::string& stored);
    void use(Step& step, const Option& option);
    void offer(Step& step, uint32_t choice, std::vector<Option> options);   // starts with the first one
    // Times the options on this device and uses the fastest (kernel_choice.cpp).
    struct Candidate;
    void chooseKernels();
    std::vector<Candidate> kernelCandidates();
    bool timeKernels(std::vector<Candidate>& candidates);
    std::vector<size_t> fastestKernels(std::vector<Candidate>& candidates) const;
    void useKernels(const std::vector<size_t>& picks);
    bool padded() const { return flowWidth_ != netWidth_ || flowHeight_ != netHeight_; }
    void bind(VkCommandBuffer cmd, const Step& step, const float* timestep = nullptr);
    void run(const Step& step, const float* timestep = nullptr);
    static void barrier(VkCommandBuffer cmd);

    VkContext& context_;
    std::string shaderDirectory_;
    std::shared_ptr<const Weights> weights_;
    // The network size is the flow size padded to multiples of 32.
    uint32_t frameWidth_, frameHeight_, flowWidth_, flowHeight_, netWidth_, netHeight_;
    uint32_t downscaleMaxScale_ = 0;  // largest frame-to-flow ratio downscale.comp is built for
    VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE;
    std::map<std::pair<std::string, std::vector<uint32_t>>, VkPipeline> pipelines_;
    // Descriptor sets that bind frames. Frames are reused, so this stays small.
    std::map<std::tuple<VkImageView, VkImageView, VkImageView, VkImageView, VkImageView, int>, VkDescriptorSet>
        imageSets_;

    BufferRes small_[2], flow_, mask_, blockInput_, activation_[2], shuffled_, transformed_, products_;
    BufferRes flowCrop_, maskCrop_;  // used only when the network is padded
    uint64_t smallIds_[2] = {UINT64_MAX, UINT64_MAX};
    uint32_t warpSampler_ = kSharp5;   // WARP_SAMPLER of synthesize.comp
    // One variant per order of the two network-size frames.
    std::vector<Step> network_[2];
    std::vector<std::vector<Option>> options_;   // per block and kind of layer
    std::function<void(const char*)> stamp_;
};

} // namespace framaleon::rife
