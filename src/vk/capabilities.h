// SPDX-License-Identifier: GPL-3.0-or-later
// What Framaleon needs from a Vulkan device. The worker checks it at startup; framaleon-doctor prints it.
#pragma once
#include <vulkan/vulkan.h>

#include <cstdint>
#include <string>
#include <vector>

namespace framaleon {

// The features a run uses.
struct CapabilityNeeds {
    uint32_t width = 1920, height = 1080;          // processing size
    uint32_t outWidth = 1920, outHeight = 1080;    // output size
    bool interpolate = true;   // RIFE
    bool hudNet = true;        // the HUD network
    bool nv12 = false;         // NV12 transport (--input-nv12, direct NVENC)
    bool nis = false;          // NIS upscaling
    bool directNvenc = false;  // CUDA interop
    VkDeviceSize largestBuffer = 32u << 20;   // the largest storage buffer (VramEstimate::largestBuffer)
};

struct Requirement {
    std::string group;     // Version, Feature, Format, Limit, Extension, Subgroups
    std::string name;
    bool met = false;
    bool needed = true;    // false: optional (has a fallback, or only a report needs it)
    std::string value;     // what the device has
    std::string need;      // what is needed
    std::string usedBy;
    std::string fallback;  // when missing and optional: what happens instead
    bool specGuaranteed = false;   // every conformant Vulkan 1.2 device has it
};

struct CapabilityReport {
    std::vector<Requirement> items;
    // Missing requirements, one per line. Empty when the device can run.
    std::string failures() const;
    bool ok() const { return failures().empty(); }
};

CapabilityReport checkCapabilities(VkPhysicalDevice device, const CapabilityNeeds& needs);

// Largest resource use among the compiled shaders.
struct ShaderLimits {
    static constexpr uint32_t kSharedRife = 17424;    // rife/downscale (66 x 66 texels); winograd_gemm up to 17408
    static constexpr uint32_t kSharedNis = 21776;     // post/nis_upscale (NVIDIA Image Scaling)
    static constexpr uint32_t kSharedHud = 19636;     // enhance/hud_keep
    static constexpr uint32_t kSharedOther = 13584;   // rife/strided_conv
    static constexpr uint32_t kInvocations = 256;     // 16 x 16 and 256 x 1 workgroups
    static constexpr uint32_t kGroupSizeX = 256, kGroupSizeY = 16;
    static constexpr uint32_t kPushBytes = 128;       // the Kernel layout's range (NIS uses 112)
};

} // namespace framaleon
