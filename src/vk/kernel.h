// SPDX-License-Identifier: GPL-3.0-or-later
// A compute kernel for the image passes. The layout is read from the shader; descriptor sets are cached.
// Shader interface (set 0):
//   binding i                                 sampled image i
//   binding kStorageBase + j                  storage image j
//   binding kNearestBinding, kLinearBinding   clamp-to-edge samplers
//   push constants                            parameters, up to kMaxParams bytes
// Images that are not given are bound to a 1x1 placeholder.
#pragma once
#include "vk/context.h"

#include <cstdint>
#include <initializer_list>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace framaleon {

class Kernel {
public:
    static constexpr uint32_t kStorageBase = 16;
    static constexpr uint32_t kNearestBinding = 48, kLinearBinding = 49;
    static constexpr uint32_t kMaxParams = 128;   // the push-constant size every Vulkan device offers

    Kernel();
    // Throws std::runtime_error when the shader cannot be loaded.
    Kernel(VkContext& context, const std::string& spirvPath);
    ~Kernel();
    Kernel(Kernel&& other) noexcept;
    Kernel& operator=(Kernel&& other) noexcept;
    Kernel(const Kernel&) = delete;
    Kernel& operator=(const Kernel&) = delete;
    explicit operator bool() const { return state_ != nullptr; }

    // Records the kernel into the frame's command buffer, without a barrier.
    template <typename Params>
    void run(std::initializer_list<const ImageRes*> sampled, std::initializer_list<const ImageRes*> storage,
             const Params& params, uint32_t groupsX, uint32_t groupsY, uint32_t groupsZ = 1) {
        static_assert(sizeof(Params) <= kMaxParams, "kernel parameters must fit the push constants");
        run(sampled.begin(), uint32_t(sampled.size()), storage.begin(), uint32_t(storage.size()), &params,
            uint32_t(sizeof(Params)), groupsX, groupsY, groupsZ);
    }
    void run(const ImageRes* const* sampled, uint32_t sampledCount, const ImageRes* const* storage,
             uint32_t storageCount, const void* params, uint32_t paramBytes, uint32_t groupsX, uint32_t groupsY,
             uint32_t groupsZ = 1);

private:
    struct State;
    VkDescriptorSet setFor(const ImageRes* const* sampled, uint32_t sampledCount, const ImageRes* const* storage,
                           uint32_t storageCount);
    std::unique_ptr<State> state_;
};

} // namespace framaleon
