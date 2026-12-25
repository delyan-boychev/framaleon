// SPDX-License-Identifier: GPL-3.0-or-later
// Finds the pixels of generated frames that are HUD and should show the newest real frame instead of a warped one.
// record() runs between RIFE's motion estimate and its synthesis:
//   features -> coarse network with its memory -> weight per pixel -> guard -> overlay for the synthesis
// The network sees frames of `lines` rows, so its cost hardly depends on the frame size.
#pragma once
#include "vk/resources.h"

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace framaleon {

constexpr uint32_t kHudInternalLines = 540;

// The bundled weights, or the file named by FRAMALEON_HUD_WEIGHTS.
const char* hudWeightsPath();

// `lines` rows at the frame's aspect ratio, or the frame size when that is smaller.
std::pair<uint32_t, uint32_t> hudInternalSize(uint32_t width, uint32_t height, uint32_t lines);

// How the features pass pools pixels: subgroups of 32, wider subgroups in blocks of 32, or shared memory.
enum class HudPath { Native, Virtual, Shared };
struct HudPathChoice {
    HudPath path = HudPath::Shared;
    uint32_t requiredSubgroupSize = 0;   // 32 when the pipeline asks for it, else 0
    bool fullSubgroups = false;          // VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT
    bool varyingSubgroups = false;       // VK_PIPELINE_SHADER_STAGE_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT
    std::string reason;
};
const char* hudPathName(HudPath path);
// Picks the fastest path the device supports. `forced` names a path (FRAMALEON_HUD_PATH) or is null.
// Throws std::runtime_error when the forced path cannot run.
HudPathChoice chooseHudPath(VkPhysicalDevice physical, bool sizeControl, bool fullSubgroups, const char* forced);

class HudNet {
public:
    // width x height is the frame size, netWidth x netHeight RIFE's flow size.
    // Throws std::runtime_error when the weights or a pipeline cannot be loaded.
    HudNet(VkContext& context, const std::string& shaderDirectory, const std::string& weightsPath, uint32_t width,
           uint32_t height, uint32_t netWidth, uint32_t netHeight, uint32_t lines = kHudInternalLines);
    ~HudNet();
    HudNet(const HudNet&) = delete;
    HudNet& operator=(const HudNet&) = delete;

    // Records the weight for (old, newest) from RIFE's motion at t = 0.5. The two frames before `newest` must have
    // been observed or recorded since the last reset. Ends with a barrier.
    void record(const ImageRes& old, const ImageRes& newest, const BufferRes& flow, const BufferRes& logits);
    // A real frame without a pair, such as the first two after a reset. Ends with a barrier.
    void observe(const ImageRes& frame);
    // The network reads the previous real frame from the caller's image. Call this before that image is overwritten;
    // it records a copy if one is still needed.
    void retain();
    bool hasHistory() const { return observed_ >= 2; }
    // Clears all history, after a scene cut or for a new stream.
    void reset();

    // How readily pixels are held: 0 as trained, higher holds more. Defaults to FRAMALEON_HUD_LOOSENESS.
    void setLooseness(float looseness) { looseness_ = looseness; }
    // The last weight (R, 0..1), and the overlay for Interpolator::record.
    const ImageRes& weight() const { return *weight_[current_]; }
    const ImageRes& overlay() const { return *reach_; }

    uint32_t width() const { return width_; }   // the internal size
    uint32_t height() const { return height_; }
    uint32_t maskWidth() const { return 2 * width_; }
    uint32_t maskHeight() const { return 2 * height_; }
    const HudPathChoice& path() const { return path_; }
    // Called with a label after each pass ("start" first), for GPU timestamps.
    void setStamp(std::function<void(const char*)> stamp) { stamp_ = std::move(stamp); }

private:
    struct Layer {
        uint32_t outputs, inputs, kernel, stride, dilation;
        // Offsets in floats. `packed` holds the weights in the order hud_conv.comp reads them.
        uint32_t weights, biases, packed;
    };
    struct Binding {
        uint32_t slot;
        const BufferRes* buffer;
    };
    struct Images {
        std::vector<std::pair<uint32_t, const ImageRes*>> sampled, storage;
    };

    void loadWeights(const std::string& path);
    VkPipeline pipeline(const std::string& shader, std::vector<uint32_t> constants = {}, bool subgroups = false);
    VkDescriptorSet set(const std::vector<Binding>& buffers, const Images& images);
    // Set barrier to false when the next pass does not depend on this one.
    void run(const char* label, VkPipeline pipeline, VkDescriptorSet set, const void* push, uint32_t pushBytes,
             uint32_t groupsX, uint32_t groupsY, uint32_t groupsZ = 1, bool barrier = true);
    // planes4: the input stores four channels per texel.
    void conv(const Layer& layer, const BufferRes& input, uint32_t inWidth, uint32_t inHeight, const BufferRes& output,
              bool residual, bool planes4, bool relu = true);
    // Stores a real frame at the internal and mask sizes.
    void prepare(const ImageRes& frame);
    // At 1080p the frames already have the mask's size and are used directly.
    bool sameSize() const { return maskWidth() == frameWidth_ && maskHeight() == frameHeight_; }
    void clear(const ImageRes& image);

    VkContext& context_;
    std::string shaderDirectory_;
    uint32_t frameWidth_, frameHeight_, width_, height_, netWidth_, netHeight_;
    HudPathChoice path_;
    uint32_t pooledWidth_, pooledHeight_, width1_, height1_, width2_, height2_;
    VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE;
    std::map<std::pair<std::string, std::vector<uint32_t>>, VkPipeline> pipelines_;
    std::map<std::vector<uint64_t>, VkDescriptorSet> sets_;
    std::vector<Layer> layers_;
    BufferRes weights_{}, pooled_{}, first_{}, skip_{}, deep_{};   // the outputs of c1, c2 and c3
    BufferRes memory_{}, joined_{}, gates_{}, candidate_{};
    Image guardTerms_, evidence_, cells_, around_, keep_, coefficientsA_, coefficientsB_, weight_[2], reach_;
    // The last two real frames and the tracker's state, at the internal size and at the mask's.
    Image small_[2], state_, fine_[2], fineState_;
    int head_ = 0, fineHead_ = 0;
    ImageRes fineNow_{}, fineBefore_{};   // the caller's images or fine_
    float looseness_ = 0;
    int observed_ = 0, current_ = 0;
    std::function<void(const char*)> stamp_;
};

} // namespace framaleon
