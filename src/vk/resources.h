// SPDX-License-Identifier: GPL-3.0-or-later
// Owning handle for a VkContext image. It must outlive the GPU work that uses it.
#pragma once
#include "vk/context.h"
#include "vk/kernel.h"

#include <utility>

namespace framaleon {

class Image {
public:
    static constexpr VkImageUsageFlags kUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                                                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    Image() = default;
    // Throws std::runtime_error when allocation fails.
    Image(VkContext& context, uint32_t width, uint32_t height, VkFormat format, uint32_t depth = 1, bool volume = false);
    // An RGBA8 frame that can also be sampled as sRGB.
    static Image srgbReadable(VkContext& context, uint32_t width, uint32_t height);
    // An RGBA8 frame that can also be drawn to.
    static Image drawable(VkContext& context, uint32_t width, uint32_t height);
    ~Image() { reset(); }
    Image(Image&& other) noexcept : context_(other.context_), image_(std::exchange(other.image_, {})) {}
    Image& operator=(Image&& other) noexcept;
    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;

    const ImageRes& operator*() const { return image_; }
    const ImageRes* operator->() const { return &image_; }
    // nullptr when there is no image.
    const ImageRes* get() const { return image_.image ? &image_ : nullptr; }
    explicit operator bool() const { return image_.image != VK_NULL_HANDLE; }
    void reset();

private:
    Image(VkContext& context, ImageRes image, uint32_t width, uint32_t height);
    VkContext* context_ = nullptr;
    ImageRes image_{};
};

} // namespace framaleon
