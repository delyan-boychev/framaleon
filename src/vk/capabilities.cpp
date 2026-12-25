// SPDX-License-Identifier: GPL-3.0-or-later
#include "vk/capabilities.h"

#include "enhance/hud_net.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <exception>

namespace framaleon {

namespace {

bool hasExtension(const std::vector<VkExtensionProperties>& list, const char* name) {
    for (const auto& e : list) {
        if (std::strcmp(e.extensionName, name) == 0) return true;
    }
    return false;
}

std::string formatFeatures(VkFormatFeatureFlags flags) {
    std::string text;
    const auto add = [&](VkFormatFeatureFlags bit, const char* name) {
        if (flags & bit) text += (text.empty() ? "" : "+") + std::string(name);
    };
    add(VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT, "storage");
    add(VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT, "sampled");
    add(VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT, "linear");
    add(VK_FORMAT_FEATURE_TRANSFER_SRC_BIT, "src");
    add(VK_FORMAT_FEATURE_TRANSFER_DST_BIT, "dst");
    return text.empty() ? "none" : text;
}

} // namespace

std::string CapabilityReport::failures() const {
    std::string text;
    for (const Requirement& r : items) {
        if (r.needed && !r.met) {
            text += "  " + r.group + " " + r.name + ": has " + r.value + ", needs " + r.need + " (" + r.usedBy + ")";
            if (!r.fallback.empty()) text += "; " + r.fallback;
            text += "\n";
        }
    }
    return text;
}

CapabilityReport checkCapabilities(VkPhysicalDevice device, const CapabilityNeeds& needs) {
    CapabilityReport report;
    const auto add = [&](Requirement r) { report.items.push_back(std::move(r)); };

    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(device, &properties);
    const VkPhysicalDeviceLimits& limits = properties.limits;
    uint32_t extensionCount = 0;
    vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, nullptr);
    std::vector<VkExtensionProperties> extensions(extensionCount);
    vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, extensions.data());
    VkPhysicalDeviceFeatures features{};
    vkGetPhysicalDeviceFeatures(device, &features);

    const bool v12 = properties.apiVersion >= VK_API_VERSION_1_2;
    add({"Version", "Vulkan API", v12, true,
         std::to_string(VK_API_VERSION_MAJOR(properties.apiVersion)) + "." +
             std::to_string(VK_API_VERSION_MINOR(properties.apiVersion)),
         "1.2", "the context (1.1 features, image format lists)", "", false});

    add({"Feature", "shaderStorageImageWriteWithoutFormat", features.shaderStorageImageWriteWithoutFormat == VK_TRUE,
         true, features.shaderStorageImageWriteWithoutFormat ? "yes" : "no", "yes",
         "every pass writes storage images declared without a format", "", false});

    // Every Image is created with sampled, storage and transfer usage.
    const VkFormatFeatureFlags image = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                       VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    const auto format = [&](VkFormat f, const char* name, VkFormatFeatureFlags need, bool needed, bool guaranteed,
                            const char* usedBy, const char* fallback) {
        VkFormatProperties p{};
        vkGetPhysicalDeviceFormatProperties(device, f, &p);
        const bool met = (p.optimalTilingFeatures & need) == need;
        add({"Format", name, met, needed, formatFeatures(p.optimalTilingFeatures), formatFeatures(need), usedBy,
             fallback, guaranteed});
    };
    format(VK_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8_UNORM", image | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT, true,
           true, "frames, RIFE warps (linear), sharpening, upscaling output", "");
    format(VK_FORMAT_R8G8B8A8_SRGB, "R8G8B8A8_SRGB view", VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
           VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT, needs.nis, true,
           "NIS samples frames in linear light (MUTABLE_FORMAT view)", "");
    format(VK_FORMAT_R16G16B16A16_SFLOAT, "R16G16B16A16_SFLOAT", image, true, true,
           "Lanczos intermediate, HUD guides and small frames, kernel placeholders", "");
    format(VK_FORMAT_R32G32B32A32_SFLOAT, "R32G32B32A32_SFLOAT", image, needs.hudNet || needs.nis, true,
           "HUD coefficients, NIS filter tables", "");
    format(VK_FORMAT_R8_UNORM, "R8_UNORM", image, needs.nv12 || needs.hudNet, false,
           "NV12 luma planes, HUD reach", "without it: leave out --input-nv12/--gpu-encode, or use --no-hud");
    format(VK_FORMAT_R8G8_UNORM, "R8G8_UNORM", image, needs.nv12, false, "NV12 chroma planes",
           "without it: RGBA transport (leave out --input-nv12 and --gpu-encode)");
    format(VK_FORMAT_R16_SFLOAT, "R16_SFLOAT", image | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT, needs.hudNet,
           false, "HUD weight and raw mask (the weight sampled linearly in synthesis)",
           "without it: --no-hud");
    format(VK_FORMAT_R16G16_SFLOAT, "R16G16_SFLOAT", image, needs.hudNet, false, "HUD protection",
           "without it: --no-hud");

    const auto limit = [&](const char* name, uint64_t value, uint64_t need, uint64_t specMinimum, bool needed,
                           const char* usedBy) {
        add({"Limit", name, value >= need, needed, std::to_string(value), "at least " + std::to_string(need), usedBy,
             "", need <= specMinimum});
    };
    const uint32_t shared = std::max({needs.nis ? ShaderLimits::kSharedNis : 0u,
                                      needs.interpolate ? ShaderLimits::kSharedRife : 0u,
                                      needs.hudNet ? ShaderLimits::kSharedHud : 0u, ShaderLimits::kSharedOther});
    limit("maxComputeSharedMemorySize", limits.maxComputeSharedMemorySize, shared, 16384, true,
          needs.nis ? "NIS upscaling (21776 B); RIFE downscale 17424 B" : "RIFE downscale and Winograd GEMM");
    if (needs.nis && limits.maxComputeSharedMemorySize >= ShaderLimits::kSharedRife) {
        report.items.back().fallback = "--upscale lanczos needs only " + std::to_string(ShaderLimits::kSharedRife);
    }
    limit("maxComputeWorkGroupInvocations", limits.maxComputeWorkGroupInvocations, ShaderLimits::kInvocations, 128,
          true, "16x16 and 256x1 workgroups");
    limit("maxComputeWorkGroupSize[0]", limits.maxComputeWorkGroupSize[0], ShaderLimits::kGroupSizeX, 128, true,
          "256x1 workgroups (HUD features and tracker, NIS)");
    limit("maxComputeWorkGroupSize[1]", limits.maxComputeWorkGroupSize[1], ShaderLimits::kGroupSizeY, 128, true,
          "16x16 workgroups");
    limit("maxPushConstantsSize", limits.maxPushConstantsSize, ShaderLimits::kPushBytes, 128, true,
          "image-pass kernels (NIS uses 112 bytes)");
    limit("maxImageDimension2D", limits.maxImageDimension2D,
          std::max({needs.width, needs.height, needs.outWidth, needs.outHeight}), 4096, true, "frame size");
    limit("maxPerStageDescriptorStorageBuffers", limits.maxPerStageDescriptorStorageBuffers, 5, 4, true,
          "RIFE and HUD layouts (5 buffers)");
    limit("maxPerStageDescriptorSampledImages", limits.maxPerStageDescriptorSampledImages, 6, 16, true,
          "HUD layout (6 sampled images)");
    limit("maxPerStageDescriptorSamplers", limits.maxPerStageDescriptorSamplers, 6, 16, true,
          "combined image samplers (HUD: 6)");
    limit("maxPerStageDescriptorStorageImages", limits.maxPerStageDescriptorStorageImages, 3, 4, true,
          "HUD layout (3 storage images)");
    limit("maxStorageBufferRange", limits.maxStorageBufferRange, needs.largestBuffer, 1u << 27, true,
          "the largest storage buffer (RIFE's weights, or its activations at large flow sizes)");
    limit("maxComputeWorkGroupCount[0]", limits.maxComputeWorkGroupCount[0], 65535, 65535, true, "dispatch sizes");

    // The HUD network picks its feature path from these (hud_net.h).
    if (needs.hudNet) {
        VkPhysicalDeviceSubgroupSizeControlFeaturesEXT sizeControl{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 features2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        const bool control = hasExtension(extensions, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME);
        if (control) features2.pNext = &sizeControl;
        vkGetPhysicalDeviceFeatures2(device, &features2);
        std::string value;
        bool fast = false;
        try {
            const HudPathChoice choice = chooseHudPath(device, sizeControl.subgroupSizeControl,
                                                       sizeControl.computeFullSubgroups,
                                                       std::getenv("FRAMALEON_HUD_PATH"));
            value = std::string(hudPathName(choice.path)) + " path (" + choice.reason + ")";
            fast = choice.path != HudPath::Shared;
        } catch (const std::exception& e) {
            value = e.what();
        }
        add({"Subgroups", "HUD feature pass", fast, false, value,
             "subgroups of 32 with shuffles (native), or full 32..256 (virtual)", "HUD network",
             "otherwise the shared-memory path (same output, slower)", false});
    }

    const auto extension = [&](const char* name, bool needed, const char* usedBy, const char* fallback) {
        const bool met = hasExtension(extensions, name);
        add({"Extension", name, met, needed, met ? "yes" : "no", "yes", usedBy, fallback, false});
    };
    extension(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, needs.directNvenc, "direct NVENC (CUDA interop)",
              "otherwise encode through FFmpeg (leave out --gpu-encode)");
    extension(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME, needs.directNvenc, "direct NVENC (CUDA interop)",
              "otherwise encode through FFmpeg (leave out --gpu-encode)");
    extension(VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME, false, "HUD native path on AMD and Intel (subgroups of 32)",
              "otherwise the virtual or shared HUD path");
    extension(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME, false, "VRAM check against the free budget",
              "otherwise against the heap size");
    if (needs.directNvenc) {
        add({"Device", "NVIDIA GPU", properties.vendorID == 0x10de, true,
             properties.vendorID == 0x10de ? "yes" : "no", "yes", "direct NVENC", "", false});
    }
    return report;
}

} // namespace framaleon
