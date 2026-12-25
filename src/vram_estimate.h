// SPDX-License-Identifier: GPL-3.0-or-later
// Estimates the device memory a run needs before anything is allocated, so that a run that does not fit stops with a
// clear error. Keep it in step with the allocations in the pipeline, RIFE, the HUD network and the encoder.
#pragma once
#include "rife/model.h"

#include <vulkan/vulkan.h>

#include <cstdint>
#include <string>

namespace framaleon {

struct VramNeeds {
    uint32_t width = 0, height = 0;          // processing size
    uint32_t outWidth = 0, outHeight = 0;    // output size
    bool interpolate = true;
    uint32_t flowWidth = 0, flowHeight = 0;  // RIFE's flow size (rife::chooseFlowSize)
    bool hudNet = true;
    bool inputNv12 = false, outputNv12 = false;
    bool upscaleNis = false;                 // otherwise Lanczos (when upscaling)
    bool sharpen = false;
    bool directNvenc = false;
};

struct VramEstimate {
    VkDeviceSize frames = 0, rife = 0, hud = 0, post = 0, encoder = 0, overhead = 0;
    VkDeviceSize host = 0;   // host-visible staging (system memory on discrete GPUs; not counted in total)
    uint32_t allocations = 0;
    VkDeviceSize largestBuffer = 0;   // for maxStorageBufferRange
    VkDeviceSize total() const { return frames + rife + hud + post + encoder + overhead; }
    std::string describe() const;   // "612 MiB (frames 40, RIFE 380, ...)"
};

constexpr VkDeviceSize kAllocationGranularity = 4096;
constexpr VkDeviceSize kDriverOverhead = VkDeviceSize(32) << 20;

VramEstimate estimateVram(const VramNeeds& needs, const rife::Model& model);

// The largest device-local heap. Budget and usage are known only with VK_EXT_memory_budget.
struct VramBudget {
    VkDeviceSize heapSize = 0, budget = 0, usage = 0;
    bool hasBudget = false;
    // budget - usage, or 90 % of the heap without the extension.
    VkDeviceSize available() const;
};
VramBudget queryVramBudget(VkPhysicalDevice device);

} // namespace framaleon
