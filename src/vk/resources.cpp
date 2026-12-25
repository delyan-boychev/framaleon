// SPDX-License-Identifier: GPL-3.0-or-later
#include "vk/resources.h"

#include <stdexcept>
#include <string>

namespace framaleon {

Image::Image(VkContext& context, ImageRes image, uint32_t width, uint32_t height) : context_(&context), image_(image) {
    if (!image_.image) {
        throw std::runtime_error("Could not allocate a " + std::to_string(width) + "x" + std::to_string(height) +
                                 " GPU image");
    }
}

Image::Image(VkContext& context, uint32_t width, uint32_t height, VkFormat format, uint32_t depth, bool volume)
    : Image(context, context.createImage(width, height, format, kUsage, depth, volume || depth > 1), width, height) {}

Image Image::srgbReadable(VkContext& context, uint32_t width, uint32_t height) {
    return Image(context, context.createImage(width, height, VK_FORMAT_R8G8B8A8_UNORM, kUsage, 1, false, true), width,
                 height);
}

Image Image::drawable(VkContext& context, uint32_t width, uint32_t height) {
    return Image(context, context.createImage(width, height, VK_FORMAT_R8G8B8A8_UNORM,
                                              kUsage | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT), width, height);
}

Image& Image::operator=(Image&& other) noexcept {
    if (this != &other) {
        reset();
        context_ = other.context_;
        image_ = std::exchange(other.image_, {});
    }
    return *this;
}

void Image::reset() {
    if (context_ && image_.image) context_->destroy(image_);
    image_ = {};
}

} // namespace framaleon
