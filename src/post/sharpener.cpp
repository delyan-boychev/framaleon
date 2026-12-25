// SPDX-License-Identifier: GPL-3.0-or-later
#include "post/sharpener.h"

#include <array>

namespace framaleon {

Sharpener::Sharpener(VkContext& context, const std::string& shaderDirectory, float strength, uint32_t width,
                     uint32_t height)
    : context_(context), strength_(strength), output_(context, width, height, VK_FORMAT_R8G8B8A8_UNORM),
      sharpen_(context, shaderDirectory + "/post/sharpen.spv") {}

const ImageRes& Sharpener::record(const ImageRes& input, const ImageRes* target) {
    const ImageRes& output = target ? *target : *output_;
    const std::array<float, 4> params{strength_, 0, 0, 0};
    sharpen_.run({&input}, {&output}, params, groupsFor(output.width, 16), groupsFor(output.height, 16));
    context_.computeBarrier();
    return output;
}

} // namespace framaleon
