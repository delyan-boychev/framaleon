// SPDX-License-Identifier: GPL-3.0-or-later
#include "color/converter.h"

namespace framaleon {

namespace {
struct Size {
    uint32_t width, height;
};
// Pixels per workgroup: 16x8 invocations of 2x2 pixels.
constexpr uint32_t kGroupWidth = 32, kGroupHeight = 16;
} // namespace

ColorConverter::ColorConverter(VkContext& context, const std::string& shaderDirectory)
    : context_(context), decode_(context, shaderDirectory + "/color/nv12_decode.spv"),
      encode_(context, shaderDirectory + "/color/nv12_encode.spv") {}

void ColorConverter::toRgba(const ImageRes& luma, const ImageRes& chroma, const ImageRes& rgba) {
    decode_.run({&luma, &chroma}, {&rgba}, Size{rgba.width, rgba.height}, groupsFor(rgba.width, kGroupWidth),
                groupsFor(rgba.height, kGroupHeight));
    context_.computeBarrier();
}

void ColorConverter::toNv12(const ImageRes& rgba, const ImageRes& luma, const ImageRes& chroma) {
    encode_.run({&rgba}, {&luma, &chroma}, Size{rgba.width, rgba.height}, groupsFor(rgba.width, kGroupWidth),
                groupsFor(rgba.height, kGroupHeight));
    context_.computeBarrier();
}

} // namespace framaleon
