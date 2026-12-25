// SPDX-License-Identifier: GPL-3.0-or-later
#include "auto_flow.h"

#include "resources.h"
#include "enhance/hud_net.h"
#include "vk/resources.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <optional>
#include <stdexcept>
#include <vector>

namespace framaleon {

namespace {
using Clock = std::chrono::steady_clock;

double msSince(Clock::time_point started) {
    return std::chrono::duration<double, std::milli>(Clock::now() - started).count();
}

// A gradient with blocky noise. The moved copy makes the HUD guard see motion everywhere, its slowest case.
std::vector<uint8_t> pattern(uint32_t width, uint32_t height, int dx, int dy) {
    std::vector<uint8_t> pixels(size_t(width) * height * 4);
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const uint32_t sx = uint32_t(int(x) + dx), sy = uint32_t(int(y) + dy);
            uint32_t hash = (sx / 6) * 0x9E3779B1u ^ (sy / 6) * 0x85EBCA77u;
            hash ^= hash >> 15;
            hash *= 0x2C1B3C6Du;
            hash ^= hash >> 12;
            uint8_t* pixel = &pixels[(size_t(y) * width + x) * 4];
            pixel[0] = uint8_t((sx * 255 / std::max(1u, width) + (hash & 63)) & 255);
            pixel[1] = uint8_t((sy * 255 / std::max(1u, height) + (hash >> 8 & 63)) & 255);
            pixel[2] = uint8_t(hash >> 16);
            pixel[3] = 255;
        }
    }
    return pixels;
}

double median(std::vector<double> values) {
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}
} // namespace

std::string AutoFlow::describe() const {
    std::string text;
    char buffer[160];
    std::snprintf(buffer, sizeof buffer, "budget %.2f ms per frame pair, limit %.2f ms (%.0f %%); measured", budgetMs,
                  limitMs, budgetMs > 0 ? 100 * limitMs / budgetMs : 0.0);
    text += buffer;
    for (const Candidate& candidate : candidates) {
        if (candidate.gpuMs < 0) continue;
        std::snprintf(buffer, sizeof buffer, " %s %ux%u %.2f ms,", candidate.preset.c_str(), candidate.size.width,
                      candidate.size.height, candidate.gpuMs);
        text += buffer;
    }
    if (text.back() == ',') text.pop_back();
    const Candidate& choice = candidates.at(chosen);
    std::snprintf(buffer, sizeof buffer, " -> %s %ux%u%s", choice.preset.c_str(), choice.size.width, choice.size.height,
                  fits ? "" : " (nothing fits: the smallest preset)");
    return text + buffer;
}

AutoFlow chooseAutoFlow(VkContext& context, const std::shared_ptr<const rife::Weights>& weights, uint32_t width,
                        uint32_t height, double outputFps, bool hudNet, const OutputWork& outputWork,
                        double share) {
    if (!(outputFps > 0) || !(share > 0)) throw std::runtime_error("Automatic motion detail needs a positive frame rate");
    AutoFlow result;
    result.budgetMs = 2000.0 / outputFps;
    result.limitMs = share * result.budgetMs;
    for (const rife::FlowPreset& preset : rife::kFlowPresets) {
        const rife::FlowSize size = rife::chooseFlowSize(preset.name, width, height);
        if (result.candidates.empty() || (size.width <= width && size.height <= height)) {
            result.candidates.push_back({preset.name, size});
        }
    }

    const auto makeFrame = [&](int dx, int dy) {
        Image frame = Image::srgbReadable(context, width, height);   // also upscaled by the output work
        if (!context.uploadImage(*frame, pattern(width, height, dx, dy).data(), width * 4)) {
            throw std::runtime_error("Automatic motion detail: frame upload failed");
        }
        return frame;
    };
    const Image frames[2] = {makeFrame(0, 0), makeFrame(6, 3)};
    const Image output = Image::srgbReadable(context, width, height);   // the output work may upscale with NIS
    std::string error;
    const auto submit = [&] {
        if (!context.submitAndWait(error)) throw std::runtime_error(error.empty() ? "Vulkan submit failed" : error);
    };

    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(context.physical(), &properties);
    VkQueryPool queries = VK_NULL_HANDLE;
    VkQueryPoolCreateInfo queryInfo{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    queryInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
    queryInfo.queryCount = 2;
    if (vkCreateQueryPool(context.device(), &queryInfo, nullptr, &queries) != VK_SUCCESS) queries = VK_NULL_HANDLE;

    const bool software = context.isSoftware();
    const int runs = software ? 2 : 9;
    uint64_t id = 0;
    bool warm = false;
    try {
        for (size_t index = 0; index < result.candidates.size(); ++index) {
            AutoFlow::Candidate& candidate = result.candidates[index];
            rife::Interpolator interpolator(context, weights, shaderFolder("rife"), width, height,
                                            candidate.size.width, candidate.size.height);
            std::optional<HudNet> net;
            if (hudNet) {
                net.emplace(context, shaderFolder("enhance"), hudWeightsPath(), width, height,
                            interpolator.netWidth(), interpolator.netHeight());
                context.beginFrame();
                net->reset();
                net->observe(*frames[0]);
                net->observe(*frames[1]);
                submit();
            }
            const auto pair = [&]() -> double {
                const ImageRes& first = *frames[id % 2];
                const ImageRes& second = *frames[(id + 1) % 2];
                context.beginFrame();
                if (queries) {
                    vkCmdResetQueryPool(context.cmd(), queries, 0, 2);
                    vkCmdWriteTimestamp(context.cmd(), VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries, 0);
                }
                if (net) {
                    interpolator.estimate(first, id, second, id + 1, 0.5f);
                    net->record(first, second, interpolator.flow(), interpolator.maskLogits());
                    interpolator.synthesize(first, second, *output, &net->overlay(), &net->weight());
                } else {
                    interpolator.record(first, id, second, id + 1, 0.5f, *output);
                }
                if (outputWork) {
                    outputWork(*output);
                    outputWork(second);
                }
                if (queries) vkCmdWriteTimestamp(context.cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);
                ++id;
                const auto started = Clock::now();
                submit();
                const double wall = msSince(started);
                uint64_t stamps[2] = {};
                if (!queries || vkGetQueryPoolResults(context.device(), queries, 0, 2, sizeof stamps, stamps, 8,
                                                      VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS) {
                    return wall;
                }
                return double(stamps[1] - stamps[0]) * double(properties.limits.timestampPeriod) / 1e6;
            };
            // Warm up first: the GPU's clocks drop while it idles.
            const auto started = Clock::now();
            const double warmMs = warm ? 100 : 300;
            for (int i = 0; i < (software ? 1 : 200) && (i < 2 || msSince(started) < warmMs); ++i) pair();
            warm = true;
            std::vector<double> times;
            for (int i = 0; i < runs; ++i) times.push_back(pair());
            candidate.gpuMs = median(times);
            if (candidate.gpuMs > result.limitMs) break;
            result.chosen = index;
            result.fits = true;
        }
    } catch (...) {
        if (queries) vkDestroyQueryPool(context.device(), queries, nullptr);
        throw;
    }
    if (queries) vkDestroyQueryPool(context.device(), queries, nullptr);
    return result;
}

} // namespace framaleon
