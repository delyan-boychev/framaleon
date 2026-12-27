// SPDX-License-Identifier: GPL-3.0-or-later
// framaleon-doctor: lists the Vulkan devices, the one Framaleon picks, and what each supports.
#include "config.h"
#include "enhance/hud_net.h"
#include "resources.h"
#include "rife/interpolator.h"
#include "rife/model.h"
#include "vk/capabilities.h"
#include "vk/context.h"
#include "vram_estimate.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <tuple>
#include <vector>

namespace {
using namespace framaleon;

const char* mark(bool value) { return value ? "yes" : "no "; }

const char* typeName(VkPhysicalDeviceType type) {
    switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return "discrete GPU";
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "integrated GPU";
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return "virtual GPU";
    case VK_PHYSICAL_DEVICE_TYPE_CPU: return "CPU (software)";
    default: return "other";
    }
}

const char* vendorName(uint32_t vendor) {
    switch (vendor) {
    case 0x10de: return "NVIDIA";
    case 0x1002: return "AMD";
    case 0x8086: return "Intel";
    case 0x10005: return "Mesa (software)";
    case 0x13b5: return "ARM";
    case 0x5143: return "Qualcomm";
    default: return "unknown vendor";
    }
}

std::string version(uint32_t v) {
    return std::to_string(VK_API_VERSION_MAJOR(v)) + "." + std::to_string(VK_API_VERSION_MINOR(v)) + "." +
           std::to_string(VK_API_VERSION_PATCH(v));
}

// NVIDIA packs its driver version as 10.8.8.6 bits.
std::string driverVersion(uint32_t vendor, uint32_t v) {
    if (vendor == 0x10de) {
        return std::to_string(v >> 22) + "." + std::to_string((v >> 14) & 0xff) + "." + std::to_string((v >> 6) & 0xff);
    }
    return version(v);
}

bool hasExtension(const std::vector<VkExtensionProperties>& available, const char* name) {
    for (const auto& e : available) {
        if (std::strcmp(e.extensionName, name) == 0) return true;
    }
    return false;
}

std::string subgroupOps(VkSubgroupFeatureFlags ops) {
    static const std::pair<VkSubgroupFeatureFlagBits, const char*> names[] = {
        {VK_SUBGROUP_FEATURE_BASIC_BIT, "basic"},          {VK_SUBGROUP_FEATURE_VOTE_BIT, "vote"},
        {VK_SUBGROUP_FEATURE_ARITHMETIC_BIT, "arithmetic"}, {VK_SUBGROUP_FEATURE_BALLOT_BIT, "ballot"},
        {VK_SUBGROUP_FEATURE_SHUFFLE_BIT, "shuffle"},      {VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT, "shuffle-relative"},
        {VK_SUBGROUP_FEATURE_CLUSTERED_BIT, "clustered"},  {VK_SUBGROUP_FEATURE_QUAD_BIT, "quad"}};
    std::string result;
    for (const auto& [bit, name] : names) {
        if (ops & bit) result += (result.empty() ? "" : " ") + std::string(name);
    }
    return result.empty() ? "none" : result;
}

// Prints one device's report. Returns whether frame generation can run on it.
bool describe(VkPhysicalDevice device, uint32_t index, bool chosen) {
    uint32_t extensionCount = 0;
    vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, nullptr);
    std::vector<VkExtensionProperties> extensions(extensionCount);
    vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, extensions.data());
    const bool sizeControlExtension = hasExtension(extensions, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME);
    const bool budgetExtension = hasExtension(extensions, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);

    VkPhysicalDeviceProperties basic;
    vkGetPhysicalDeviceProperties(device, &basic);
    const bool v12 = basic.apiVersion >= VK_API_VERSION_1_2;
    VkPhysicalDeviceSubgroupProperties subgroup{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    VkPhysicalDeviceSubgroupSizeControlPropertiesEXT sizeControl{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES_EXT};
    VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    properties.pNext = &subgroup;
    if (sizeControlExtension) {
        sizeControl.pNext = properties.pNext;
        properties.pNext = &sizeControl;
    }
    if (v12) {
        driver.pNext = properties.pNext;
        properties.pNext = &driver;
    }
    vkGetPhysicalDeviceProperties2(device, &properties);
    const VkPhysicalDeviceLimits& limits = basic.limits;

    VkPhysicalDeviceSubgroupSizeControlFeaturesEXT sizeControlFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES_EXT};
    VkPhysicalDeviceVulkan11Features features11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDevice16BitStorageFeatures storage16{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    // Vulkan11Features needs a 1.2 device; 1.1 has its own structure for 16-bit storage.
    features.pNext = v12 ? static_cast<void*>(&features11) : static_cast<void*>(&storage16);
    if (sizeControlExtension) {
        sizeControlFeatures.pNext = features.pNext;
        features.pNext = &sizeControlFeatures;
    }
    vkGetPhysicalDeviceFeatures2(device, &features);
    const bool buffer16 = v12 ? features11.storageBuffer16BitAccess : storage16.storageBuffer16BitAccess;

    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 memory{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
    if (budgetExtension) memory.pNext = &budget;
    vkGetPhysicalDeviceMemoryProperties2(device, &memory);

    const bool software = basic.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    std::printf("\nDevice %u: %s%s\n", index, basic.deviceName, chosen ? "  <- Framaleon uses this one" : "");
    std::printf("  Type:          %s, %s (vendor 0x%04x, device 0x%04x)\n", typeName(basic.deviceType),
                vendorName(basic.vendorID), basic.vendorID, basic.deviceID);
    std::printf("  Vulkan API:    %s\n", version(basic.apiVersion).c_str());
    if (v12) {
        std::printf("  Driver:        %s %s (driver version %s; conformance %u.%u.%u)\n", driver.driverName,
                    driver.driverInfo, driverVersion(basic.vendorID, basic.driverVersion).c_str(),
                    driver.conformanceVersion.major, driver.conformanceVersion.minor,
                    driver.conformanceVersion.subminor);
    } else {
        std::printf("  Driver:        version %s\n", driverVersion(basic.vendorID, basic.driverVersion).c_str());
    }
    for (uint32_t h = 0; h < memory.memoryProperties.memoryHeapCount; ++h) {
        const VkMemoryHeap& heap = memory.memoryProperties.memoryHeaps[h];
        if (!(heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
        std::printf("  VRAM:          heap %u: %llu MiB device-local", h, (unsigned long long)(heap.size >> 20));
        if (budgetExtension) {
            std::printf(" (budget %llu MiB, in use %llu MiB)", (unsigned long long)(budget.heapBudget[h] >> 20),
                        (unsigned long long)(budget.heapUsage[h] >> 20));
        }
        std::printf("\n");
    }
    const bool computeSubgroups = subgroup.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT;
    std::printf("  Subgroups:     size %u", subgroup.subgroupSize);
    if (sizeControlExtension) {
        std::printf(" (min %u, max %u)", sizeControl.minSubgroupSize, sizeControl.maxSubgroupSize);
    }
    std::printf(", compute stage %s\n", computeSubgroups ? "yes" : "no");
    std::printf("                 operations: %s\n", subgroupOps(subgroup.supportedOperations).c_str());
    std::printf("                 [%s] subgroup size control (VK_EXT_subgroup_size_control: %s, subgroupSizeControl %s, "
                "computeFullSubgroups %s)\n",
                mark(sizeControlExtension && sizeControlFeatures.subgroupSizeControl), sizeControlExtension ? "yes" : "no",
                sizeControlFeatures.subgroupSizeControl ? "yes" : "no",
                sizeControlFeatures.computeFullSubgroups ? "yes" : "no");

    std::printf("  Features:\n");
    const bool writeWithoutFormat = features.features.shaderStorageImageWriteWithoutFormat;
    std::printf("    [%s] shaderStorageImageWriteWithoutFormat (required: passes write formatless storage images)\n",
                mark(writeWithoutFormat));
    std::printf("    [%s] shaderStorageImageReadWithoutFormat (not needed)\n",
                mark(features.features.shaderStorageImageReadWithoutFormat));
    std::printf("    [%s] shaderFloat16 (RIFE precision Auto: 16 bit with it, 32 bit without)\n", mark(nativeHalf(device)));
    std::printf("    [%s] storageBuffer16BitAccess (not used)\n", mark(buffer16));
    std::printf("    [%s] shaderInt16 (not used)\n", mark(features.features.shaderInt16));

    std::printf("  Formats (optimal tiling):\n");
    const auto format = [&](VkFormat f, VkFormatFeatureFlags need, const char* name, const char* use) {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(device, f, &p);
        const bool ok = (p.optimalTilingFeatures & need) == need;
        std::printf("    [%s] %-28s %s\n", mark(ok), name, use);
        return ok;
    };
    const VkFormatFeatureFlags store = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    const VkFormatFeatureFlags filter = store | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    bool formats = format(VK_FORMAT_R8G8B8A8_UNORM, filter, "RGBA8 storage + linear", "frames, RIFE warps (required)");
    formats &= format(VK_FORMAT_R16G16B16A16_SFLOAT, store, "RGBA16F storage", "Lanczos, HUD network (required)");
    const bool rgba32 = format(VK_FORMAT_R32G32B32A32_SFLOAT, store, "RGBA32F storage", "HUD network coefficients");
    bool nv12 = format(VK_FORMAT_R8_UNORM, store, "R8 storage", "NV12 luma plane");
    nv12 &= format(VK_FORMAT_R8G8_UNORM, store, "RG8 storage", "NV12 chroma plane");
    format(VK_FORMAT_R16_SFLOAT, filter, "R16F storage + linear", "HUD network weight and mask");
    const bool rg16 = format(VK_FORMAT_R16G16_SFLOAT, store, "RG16F storage", "HUD network state");

    std::printf("  Extensions:\n");
    const auto extension = [&](const char* name, const char* use) {
        const bool ok = hasExtension(extensions, name);
        std::printf("    [%s] %-40s %s\n", mark(ok), name, use);
        return ok;
    };
    bool interop = extension(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, "direct NVENC (CUDA interop)");
    interop &= extension(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME, "direct NVENC (CUDA interop)");
    extension(VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME, "HUD network: subgroups of 32, full subgroups");
    extension(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME, "VRAM budget report");
    extension(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME, "dma-buf export, VAAPI zero copy (not used yet)");
    extension(VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME, "match DRM/VAAPI node (not used yet)");
    extension("VK_KHR_video_encode_queue", "Vulkan Video encode (not used yet)");
    extension("VK_KHR_video_encode_h264", "Vulkan Video H.264 encode (not used yet)");
    extension("VK_KHR_video_encode_h265", "Vulkan Video H.265 encode (not used yet)");

    std::printf("  Limits:\n");
    const auto limit = [&](const char* name, uint64_t value, uint64_t need, const char* use) {
        std::printf("    [%s] %-36s %10llu (needs %llu: %s)\n", mark(value >= need), name, (unsigned long long)value,
                    (unsigned long long)need, use);
        return value >= need;
    };
    bool limitsOk = limit("maxImageDimension2D", limits.maxImageDimension2D, 3840, "4K frames");
    limitsOk &= limit("maxComputeSharedMemorySize", limits.maxComputeSharedMemorySize, ShaderLimits::kSharedRife,
                      "RIFE downscale");
    const bool nisShared = limit("maxComputeSharedMemorySize", limits.maxComputeSharedMemorySize,
                                 ShaderLimits::kSharedNis, "NIS upscaling; Lanczos otherwise");
    limitsOk &= limit("maxComputeWorkGroupInvocations", limits.maxComputeWorkGroupInvocations, ShaderLimits::kInvocations,
                      "16x16 and 256x1 groups");
    limitsOk &= limit("maxComputeWorkGroupSize[0]", limits.maxComputeWorkGroupSize[0], ShaderLimits::kGroupSizeX,
                      "256x1 groups (HUD network, NIS)");
    limitsOk &= limit("maxPerStageDescriptorSampledImages", limits.maxPerStageDescriptorSampledImages, 6,
                      "image passes");
    limitsOk &= limit("maxPerStageDescriptorStorageImages", limits.maxPerStageDescriptorStorageImages, 3,
                      "image passes");
    limitsOk &= limit("maxPerStageDescriptorStorageBuffers", limits.maxPerStageDescriptorStorageBuffers, 5,
                      "RIFE, HUD network");
    limitsOk &= limit("maxPushConstantsSize", limits.maxPushConstantsSize, ShaderLimits::kPushBytes,
                      "image-pass kernels (NIS 112 bytes)");

    const bool usable = deviceUsable(device) && formats && limitsOk;
    std::string hudPath;
    bool hudNet = rgba32 && rg16;
    try {
        const HudPathChoice choice = chooseHudPath(device, sizeControlFeatures.subgroupSizeControl,
                                                   sizeControlFeatures.computeFullSubgroups,
                                                   std::getenv("FRAMALEON_HUD_PATH"));
        hudPath = std::string(hudPathName(choice.path)) + " path" +
                  (choice.requiredSubgroupSize ? ", subgroups of 32 requested" : "") + "; " + choice.reason;
    } catch (const std::exception& e) {
        hudPath = e.what();
        hudNet = false;
    }
    std::printf("  Summary:\n");
    std::printf("    [%s] RIFE frame generation and the image passes%s\n", mark(usable && !software),
                software ? " (software device: framaleon.py run refuses it; the RIFE test tool runs)" : "");
    std::printf("    [%s] HUD protection (--hud): %s\n", mark(hudNet), hudPath.c_str());
    std::printf("    [%s] NV12 transport (--input-nv12, NVENC paths)\n", mark(nv12));
    std::printf("    [%s] Direct NVENC interop (--gpu-encode; also needs CUDA and NVENC, see the encoder list)\n",
                mark(interop && basic.vendorID == 0x10de));
    std::printf("    [%s] NIS upscaling (--upscale nis; Lanczos needs less shared memory)\n", mark(nisShared));

    // The worker's startup check, with every optional path on.
    CapabilityNeeds all;
    all.width = all.outWidth = 3840;
    all.height = all.outHeight = 2160;
    all.nv12 = all.nis = true;
    all.directNvenc = basic.vendorID == 0x10de;
    const CapabilityReport report = checkCapabilities(device, all);
    std::printf("  Startup check (4K, RIFE, HUD network, NV12, NIS%s):\n", all.directNvenc ? ", direct NVENC" : "");
    if (report.ok()) std::printf("    [yes] everything Framaleon uses\n");
    for (const Requirement& r : report.items) {
        if (r.met) continue;
        std::printf("    [%s] %s %s: has %s, needs %s (%s)%s%s\n", r.needed ? "no " : "opt", r.group.c_str(), r.name.c_str(),
                    r.value.c_str(), r.need.c_str(), r.usedBy.c_str(), r.fallback.empty() ? "" : "; ",
                    r.fallback.c_str());
    }

    // Memory for common runs.
    if (chosen) {
        const VramBudget vram = queryVramBudget(device);
        std::printf("  Device memory: %llu MiB free of %llu MiB%s. Estimated need (RIFE + HUD network):\n",
                    (unsigned long long)(vram.available() >> 20), (unsigned long long)(vram.heapSize >> 20),
                    vram.hasBudget ? "" : " (no VK_EXT_memory_budget: 90 % assumed free)");
        try {
            const rife::Model model = rife::loadModel(rifeModelFolder(),
                                                       rife::halfStorage("auto", nativeHalf(device)));
            for (const auto& [name, w, h] : {std::tuple{"1080p", 1920u, 1080u}, std::tuple{"4K", 3840u, 2160u}}) {
                std::printf("    %-6s", name);
                for (const uint32_t rows : {288u, 432u, 576u}) {
                    VramNeeds needs;
                    needs.width = needs.outWidth = w;
                    needs.height = needs.outHeight = h;
                    const rife::FlowSize flow = rife::chooseFlowSize(std::to_string(rows), w, h);
                    needs.flowWidth = flow.width;
                    needs.flowHeight = flow.height;
                    const VkDeviceSize total = estimateVram(needs, model).total();
                    std::printf("  flow %u: %4llu MiB%s", rows, (unsigned long long)(total >> 20),
                                total > vram.available() ? " (too much)" : "");
                }
                std::printf("\n");
            }
        } catch (const std::exception& e) {
            std::printf("    (no estimate: %s)\n", e.what());
        }
    }
    return usable;
}

int run() {
    uint32_t loaderVersion = VK_API_VERSION_1_0;
    if (auto enumerate = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
            vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"))) {
        enumerate(&loaderVersion);
    }
    std::printf("Framaleon %s\nVulkan loader: %s\n", FRAMALEON_VERSION, version(loaderVersion).c_str());
    // Same instance settings as VkContext, so the devices are listed in the same order.
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "Framaleon doctor";
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo instanceInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    instanceInfo.pApplicationInfo = &app;
    std::vector<const char*> extensions;
    enumeratePortability(instanceInfo, extensions);
    instanceInfo.enabledExtensionCount = uint32_t(extensions.size());
    instanceInfo.ppEnabledExtensionNames = extensions.data();
    VkInstance instance = VK_NULL_HANDLE;
    if (const VkResult r = vkCreateInstance(&instanceInfo, nullptr, &instance); r != VK_SUCCESS) {
#ifdef __APPLE__
        const char* missing = "a Vulkan driver (MoltenVK) and the loader";
#elif defined(_WIN32)
        const char* missing = "the graphics driver from NVIDIA, AMD or Intel";
#else
        const char* missing = "a Vulkan driver (Mesa or NVIDIA) and the loader";
#endif
        std::printf("No Vulkan instance (VkResult %d): install %s.\n", int(r), missing);
        return 1;
    }
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(instance, &count, devices.data());
    const std::vector<GpuCard> cards = readCards(devices);
    const GpuChoice choice = chooseCard(cards, withEnvironment({}));
    const int chosen = choice.index;
    std::printf("Graphics cards (--gpu NAME or UUID chooses one):\n");
    for (uint32_t i = 0; i < count; ++i) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devices[i], &p);
        std::printf("  [%u] %s (%s)%s%s\n      UUID %s\n", i, p.deviceName, typeName(p.deviceType),
                    cards[i].usable ? "" : " - unusable: no formatless storage-image writes",
                    int(i) == chosen ? ("  <- chosen: " + choice.reason).c_str() : "",
                    cards[i].uuid.empty() ? "unknown" : cards[i].uuid.c_str());
    }
    if (count == 0) std::printf("  none\n");
    std::printf("  framaleon-live uses the card chosen in its settings, if there is one.\n");
    for (uint32_t i = 0; i < count; ++i) describe(devices[i], i, int(i) == chosen);
    vkDestroyInstance(instance, nullptr);

    if (chosen < 0) {
        std::printf("\n%s\nFramaleon cannot run.\n", choice.error.c_str());
        return 1;
    }
    VkContext context;
    std::string error;
    const bool created = context.init(error);
    std::printf("\nFramaleon Vulkan context on the chosen device: %s%s\n", created ? "created" : "FAILED: ",
                created ? "" : error.c_str());
    return created ? 0 : 1;
}
} // namespace

int main() {
    framaleon::useOwnVulkanDriver();
    return run();
}
