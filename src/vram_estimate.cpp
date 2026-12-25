// SPDX-License-Identifier: GPL-3.0-or-later
#include "vram_estimate.h"

#include "enhance/hud_net.h"
#include "interval_plan.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

namespace framaleon {

namespace {

VkDeviceSize e4(uint32_t channels) { return (channels + 3) / 4; }
uint32_t half(uint32_t size) { return (size + 1) / 2; }
uint32_t ceilDiv(uint32_t size, uint32_t by) { return (size + by - 1) / by; }

struct Tally {
    VkDeviceSize* into;
    uint32_t* count;
    VkDeviceSize* largest = nullptr;
    void operator()(VkDeviceSize bytes) const {
        if (largest) *largest = std::max(*largest, bytes);
        *into += (bytes + kAllocationGranularity - 1) / kAllocationGranularity * kAllocationGranularity;
        ++*count;
    }
};

// Size of rife::Weights' buffer.
VkDeviceSize rifeWeightBytes(const rife::Model& model) {
    VkDeviceSize floats = 0;
    const auto strided = [&](const rife::Conv& c) {
        floats += VkDeviceSize(ceilDiv(c.outputs, 32)) * 32 * e4(c.inputs) * 9 * 4 + c.bias.size();
    };
    for (size_t b = 0; b < model.blocks.size(); ++b) {
        const rife::Block& block = model.blocks[b];
        strided(block.down0);
        strided(block.down1);
        for (const rife::Conv& c : block.residual) {
            floats += 36 * e4(c.inputs) * c.outputs * (model.storesHalf(b) ? 2 : 4) + c.bias.size();
        }
        floats += e4(block.deconv.inputs) * 16 * 4 * 5 * 4 + 20;
    }
    return floats * 4;
}

std::string mib(VkDeviceSize bytes) { return std::to_string((bytes + (1u << 19)) >> 20); }

} // namespace

std::string VramEstimate::describe() const {
    return mib(total()) + " MiB (frames " + mib(frames) + ", RIFE " + mib(rife) + ", HUD " + mib(hud) + ", upscale/sharpen " +
           mib(post) + ", NVENC " + mib(encoder) + ", driver allowance " + mib(overhead) + "; " +
           std::to_string(allocations) + " allocations; staging " + mib(host) + " MiB host memory)";
}

VramEstimate estimateVram(const VramNeeds& n, const rife::Model& model) {
    VramEstimate e;
    const VkDeviceSize in = VkDeviceSize(n.width) * n.height, out = VkDeviceSize(n.outWidth) * n.outHeight;
    const bool upscales = n.width != n.outWidth || n.height != n.outHeight;

    // Frames (frame_pipeline.cpp).
    const Tally frames{&e.frames, &e.allocations};
    frames(in * 4);
    if (n.interpolate) {
        frames(in * 4);
        for (int i = 0; i < kMaxGenerated; ++i) frames(in * 4);
    }
    if (n.inputNv12) {
        frames(in);
        frames(in / 4 * 2);
    }
    if (n.outputNv12) {
        frames(out);
        frames(out / 4 * 2);
    }

    // Upscaling and sharpening.
    const Tally post{&e.post, &e.allocations};
    if (upscales) {
        post(out * 4);
        if (n.upscaleNis) {
            post(VkDeviceSize(8 / 4) * 64 * 16);   // the scaler and USM coefficient tables (RGBA32F)
            post(VkDeviceSize(8 / 4) * 64 * 16);
        } else {
            post(VkDeviceSize(n.outWidth) * n.height * 8);   // the horizontal pass (RGBA16F)
        }
    }
    if (n.sharpen) post(out * 4);

    // RIFE (rife/interpolator.cpp).
    if (n.interpolate) {
        const Tally rife{&e.rife, &e.allocations, &e.largestBuffer};
        const uint32_t netWidth = (n.flowWidth + 31) / 32 * 32, netHeight = (n.flowHeight + 31) / 32 * 32;
        const VkDeviceSize pixels = VkDeviceSize(netWidth) * netHeight;
        VkDeviceSize activation = 0, winograd = 0;
        for (size_t b = 0; b < model.blocks.size(); ++b) {
            const rife::Block& block = model.blocks[b];
            const VkDeviceSize area = pixels / (VkDeviceSize(block.scale) * block.scale);
            activation = std::max({activation, e4(block.down0.outputs) * area / 4, e4(block.down1.outputs) * area / 16});
            const uint32_t w = netWidth / (4 * block.scale), h = netHeight / (4 * block.scale);
            winograd = std::max(winograd, VkDeviceSize(model.storesHalf(b) ? 8 : 16) * 36 *
                                              e4(block.residual[0].outputs) * ceilDiv(w, 4) * ceilDiv(h, 4));
        }
        rife(pixels * 8);
        rife(pixels * 8);
        rife(pixels * 16);
        rife(pixels * 4);
        rife(e4(rife::Model::kLaterInputs) * pixels * 8);
        rife(activation * 8);
        rife(activation * 8);
        rife(pixels * 32);
        rife(winograd);
        rife(winograd);
        if (netWidth != n.flowWidth || netHeight != n.flowHeight) {
            const VkDeviceSize flowPixels = VkDeviceSize(n.flowWidth) * n.flowHeight;
            rife(flowPixels * 16);
            rife(flowPixels * 4);
        }
        rife(rifeWeightBytes(model));   // bound whole, as every buffer: counts for maxStorageBufferRange too
    }

    // HUD network (enhance/hud_net.cpp).
    if (n.interpolate && n.hudNet) {
        const Tally hud{&e.hud, &e.allocations, &e.largestBuffer};
        const auto [w, h] = hudInternalSize(n.width, n.height, kHudInternalLines);
        const uint32_t pw = ceilDiv(w, 4), ph = ceilDiv(h, 4), w1 = half(pw), h1 = half(ph), w2 = half(w1), h2 = half(h1);
        const auto floats = [&](uint32_t channels, uint32_t x, uint32_t y) { hud(VkDeviceSize(channels) * x * y * 4); };
        floats(16, pw, ph);
        floats(24, w1, h1);
        floats(24, w1, h1);
        floats(24, w2, h2);
        for (uint32_t channels : {16u, 32u, 32u, 16u}) floats(channels, w2, h2);   // the memory
        std::ifstream weights(hudWeightsPath(), std::ios::binary | std::ios::ate);
        hud(weights ? VkDeviceSize(weights.tellg()) : 0);
        const VkDeviceSize area = VkDeviceSize(w) * h, cells = VkDeviceSize(pw) * ph, mask = 4 * area;
        for (VkDeviceSize bytes : {8, 8, 4, 8, 4, 2}) hud(area * bytes);   // the small frames, the states, the guard
        for (VkDeviceSize bytes : {2, 2, 16, 16}) hud(cells * bytes);      // the motion and the coefficients
        for (VkDeviceSize bytes : {2, 2, 4}) hud(mask * bytes);            // the weights and the tracker's state
        hud(in);                                                           // the overlay
        const bool same = 2 * w == n.width && 2 * h == n.height;
        for (int i = 0; i < (same ? 1 : 2); ++i) hud(mask * (same ? 4 : 8));   // the frames at the mask's size
    }

    // Direct encoder: 8 NV12 surfaces with rows padded to 256 bytes.
    if (n.directNvenc) {
        const Tally encoder{&e.encoder, &e.allocations};
        const VkDeviceSize pitch = (n.outWidth + 255) & ~VkDeviceSize(255);
        for (int i = 0; i < 8; ++i) encoder(pitch * n.outHeight * 3 / 2);
    }

    // Staging and readback.
    const auto aligned = [](VkDeviceSize bytes) { return (bytes + 3) & ~VkDeviceSize(3); };
    const VkDeviceSize inputBytes = in * (n.inputNv12 ? 3 : 8) / 2, outputBytes = out * (n.outputNv12 ? 3 : 8) / 2;
    e.host = 2 * aligned(inputBytes) + (n.directNvenc ? 0 : (kMaxGenerated + 1) * aligned(outputBytes));
    e.overhead = kDriverOverhead;
    return e;
}

VkDeviceSize VramBudget::available() const {
    if (hasBudget) return budget > usage ? budget - usage : 0;
    return heapSize / 10 * 9;
}

VramBudget queryVramBudget(VkPhysicalDevice device) {
    VramBudget result;
    uint32_t count = 0;
    vkEnumerateDeviceExtensionProperties(device, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> extensions(count);
    vkEnumerateDeviceExtensionProperties(device, nullptr, &count, extensions.data());
    result.hasBudget = std::any_of(extensions.begin(), extensions.end(), [](const VkExtensionProperties& e) {
        return std::strcmp(e.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0;
    });
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 memory{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
    if (result.hasBudget) memory.pNext = &budget;
    vkGetPhysicalDeviceMemoryProperties2(device, &memory);
    int best = -1;
    for (uint32_t h = 0; h < memory.memoryProperties.memoryHeapCount; ++h) {
        const VkMemoryHeap& heap = memory.memoryProperties.memoryHeaps[h];
        if ((heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) &&
            (best < 0 || heap.size > memory.memoryProperties.memoryHeaps[best].size)) {
            best = int(h);
        }
    }
    if (best < 0) return result;
    result.heapSize = memory.memoryProperties.memoryHeaps[best].size;
    if (result.hasBudget) {
        result.budget = budget.heapBudget[best];
        result.usage = budget.heapUsage[best];
    }
    return result;
}

} // namespace framaleon
