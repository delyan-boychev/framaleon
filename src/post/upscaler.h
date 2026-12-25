// SPDX-License-Identifier: GPL-3.0-or-later
// Upscales finished RGBA8 frames by up to 2x per axis, with Lanczos-3, NVIDIA Image Scaling or Apple's MetalFX.
#pragma once
#include "vk/resources.h"

#include <memory>
#include <string>
#include <vector>

struct NISConfig;

namespace framaleon {

class MetalFx;

enum class UpscaleFilter { Lanczos, Nis, MetalFx };   // MetalFx: macOS only

class Upscaler {
public:
    // nisSharpness (0..1) applies to NIS only. Throws std::runtime_error for unsupported scale factors.
    Upscaler(VkContext& context, const std::string& shaderDirectory, UpscaleFilter filter, float nisSharpness,
             uint32_t inWidth, uint32_t inHeight, uint32_t outWidth, uint32_t outHeight);
    ~Upscaler();
    Upscaler(const Upscaler&) = delete;
    Upscaler& operator=(const Upscaler&) = delete;

    // NIS samples the input in linear light (Image::srgbReadable).
    bool needsSrgbInput() const { return filter_ == UpscaleFilter::Nis; }
    // Whether record submits the frame's commands so far.
    bool submits() const { return filter_ == UpscaleFilter::MetalFx; }
    // Writes to `target`, or to an own image that is valid until the next call. Returns the one written.
    // For MetalFX, `target` needs color attachment usage. It goes on in a new command buffer (VkContext::splitFrame).
    const ImageRes& record(const ImageRes& input, const ImageRes* target = nullptr);
    // The own image, also as a target.
    const ImageRes& image() const { return *output_; }
    // MetalFX: when each scaling since the last call ended (MetalFx::takeEnds). Vulkan's timestamps do not wait for it.
    std::vector<uint64_t> takeEnds();

private:
    VkContext& context_;
    UpscaleFilter filter_;
    uint32_t outWidth_, outHeight_;
    Image output_;
    Image widthScaled_;                     // Lanczos: the frame scaled along its width only
    Image coefficients_, usmCoefficients_;  // NIS: its filter tables
    std::unique_ptr<NISConfig> nisConfig_;
    Kernel lanczos_, nis_;
#ifdef __APPLE__
    std::unique_ptr<MetalFx> metalFx_;
#endif
};

} // namespace framaleon
