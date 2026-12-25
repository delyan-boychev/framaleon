// SPDX-License-Identifier: GPL-3.0-or-later
// Contrast Adaptive Sharpening of finished RGBA8 frames.
#pragma once
#include "vk/resources.h"

#include <string>

namespace framaleon {

class Sharpener {
public:
    // strength is CAS's sharpness, 0..1.
    Sharpener(VkContext& context, const std::string& shaderDirectory, float strength, uint32_t width, uint32_t height);

    // Writes to `target`, or to an own image that is valid until the next call. Returns the one written.
    const ImageRes& record(const ImageRes& input, const ImageRes* target = nullptr);

private:
    VkContext& context_;
    float strength_;
    Image output_;
    Kernel sharpen_;
};

} // namespace framaleon
