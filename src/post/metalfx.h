// SPDX-License-Identifier: GPL-3.0-or-later
// Apple's MetalFX spatial scaler, on images that Vulkan made. macOS only.
#pragma once
#include "vk/resources.h"

#include <memory>
#include <vector>

namespace framaleon {

class MetalFx {
public:
    // For RGBA8 images of these sizes. Throws std::runtime_error when this Mac cannot.
    MetalFx(VkContext& context, uint32_t inWidth, uint32_t inHeight, uint32_t outWidth, uint32_t outHeight);
    ~MetalFx();
    // Scales `input` into `output`. Comes after the frame's commands so far, and before those that follow. Nothing
    // waits on the CPU.
    void run(const ImageRes& input, const ImageRes& output);
    // The same into an image that the frame does not use any more. It needs color attachment usage.
    void runToDisplay(const ImageRes& input, const ImageRes& output);
    // When the GPU finished each run since the last call, as Vulkan timestamps, 0 if it failed. Call it once the frame
    // is done.
    std::vector<uint64_t> takeEnds();

private:
    void scale(const ImageRes& input, const ImageRes& output);

    struct State;
    std::unique_ptr<State> state_;
};

} // namespace framaleon
