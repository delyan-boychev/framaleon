// SPDX-License-Identifier: GPL-3.0-or-later
// Converts between limited-range BT.709 NV12 and sRGB-coded RGBA.
#pragma once
#include "vk/resources.h"

#include <string>

namespace framaleon {

class ColorConverter {
public:
    ColorConverter(VkContext& context, const std::string& shaderDirectory);

    // Each records one conversion followed by a barrier. Chroma is half the size of luma.
    void toRgba(const ImageRes& luma, const ImageRes& chroma, const ImageRes& rgba);
    void toNv12(const ImageRes& rgba, const ImageRes& luma, const ImageRes& chroma);

private:
    VkContext& context_;
    Kernel decode_, encode_;
};

} // namespace framaleon
