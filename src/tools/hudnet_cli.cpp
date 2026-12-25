// SPDX-License-Identifier: GPL-3.0-or-later
// framaleon-hudnet: runs the HUD network on stored inputs, for tests and timing.
//   framaleon-hudnet LINES WIDTH HEIGHT NET_WIDTH NET_HEIGHT FRAMES INPUT_DIR OUTPUT_PREFIX
//
// INPUT_DIR has a sequence of real frames and RIFE's motion between them (frames.rgb, flow.f16, logit.f16). The tool
// writes one weight and one composed frame per pair (.weight.f16, .composed.rgba), and prints each pass's median time.
#include "resources.h"
#include "enhance/hud_net.h"
#include "rife/interpolator.h"
#include "rife/model.h"
#include "vk/context.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace framaleon;

std::vector<uint8_t> readFile(const std::string& path, size_t bytes) {
    std::ifstream file(path, std::ios::binary);
    std::vector<uint8_t> data(bytes);
    if (!file.read(reinterpret_cast<char*>(data.data()), std::streamsize(bytes))) {
        throw std::runtime_error("Cannot read " + std::to_string(bytes) + " bytes from " + path);
    }
    return data;
}

float halfToFloat(uint16_t h) {
    const uint32_t sign = uint32_t(h >> 15) << 31, exponent = (h >> 10) & 31u, mantissa = h & 1023u;
    float value;
    if (exponent == 0) value = std::ldexp(float(mantissa), -24);
    else if (exponent == 31) value = mantissa ? NAN : INFINITY;
    else value = std::ldexp(float(mantissa | 1024u), int(exponent) - 25);
    return sign ? -value : value;
}

std::vector<float> halves(const uint8_t* data, size_t count) {
    std::vector<float> result(count);
    for (size_t i = 0; i < count; ++i) {
        uint16_t h;
        std::memcpy(&h, data + 2 * i, 2);
        result[i] = halfToFloat(h);
    }
    return result;
}

void run(int argc, char** argv) {
    if (argc != 9) {
        throw std::runtime_error("usage: framaleon-hudnet LINES WIDTH HEIGHT NET_WIDTH NET_HEIGHT FRAMES INPUT_DIR "
                                 "OUTPUT_PREFIX");
    }
    const auto number = [&](int i) { return uint32_t(std::stoul(argv[i])); };
    const uint32_t lines = number(1), width = number(2), height = number(3), netWidth = number(4), netHeight = number(5);
    const int frames = int(number(6));
    const std::string input = std::string(argv[7]) + "/", prefix = argv[8];
    const size_t pixels = size_t(width) * height, netPixels = size_t(netWidth) * netHeight;
    VkContext context;
    std::string error;
    if (!context.init(error)) throw std::runtime_error(error);
    HudNet net(context, shaderFolder("enhance"), hudWeightsPath(), width, height, netWidth, netHeight, lines);
    std::fprintf(stderr, "framaleon-hudnet: %s, path %s (%s), working size %ux%u\n", context.deviceName().c_str(),
                 hudPathName(net.path().path), net.path().reason.c_str(), net.width(), net.height());
    const bool half = rife::halfStorage("auto", context.halfMaths());
    rife::Interpolator interpolator(context, rife::loadModel(rifeModelFolder(), half), shaderFolder("rife"), width,
                                    height, netWidth, netHeight);
    const auto rgb = readFile(input + "frames.rgb", pixels * 3 * size_t(frames));
    const auto flowData = readFile(input + "flow.f16", netPixels * 8 * size_t(frames - 2));
    const auto logitData = readFile(input + "logit.f16", netPixels * 2 * size_t(frames - 2));
    std::array<Image, 3> real;
    for (Image& image : real) image = Image(context, width, height, VK_FORMAT_R8G8B8A8_UNORM);
    const Image output(context, width, height, VK_FORMAT_R8G8B8A8_UNORM);
    const size_t smallPixels = size_t(net.maskWidth()) * net.maskHeight();
    BufferRes readback = context.createBuffer(smallPixels * 2 + pixels * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
    constexpr uint32_t kQueries = 64;
    VkQueryPoolCreateInfo queryInfo{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    queryInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
    queryInfo.queryCount = kQueries;
    VkQueryPool queries;
    if (vkCreateQueryPool(context.device(), &queryInfo, nullptr, &queries) != VK_SUCCESS) {
        throw std::runtime_error("vkCreateQueryPool failed");
    }
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(context.physical(), &properties);
    std::vector<std::string> labels, order;
    std::map<std::string, std::vector<double>> stages;
    const auto stamp = [&](const char* label) {
        if (labels.size() == kQueries) return;
        vkCmdWriteTimestamp(context.cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, uint32_t(labels.size()));
        labels.push_back(label);
    };
    net.setStamp(stamp);
    std::ofstream weightFile(prefix + ".weight.f16", std::ios::binary), composedFile(prefix + ".composed.rgba", std::ios::binary);
    for (int i = 0; i < frames; ++i) {
        const ImageRes& frame = *real[size_t(i % 3)];
        std::vector<uint8_t> rgba(pixels * 4, 255);
        for (size_t k = 0; k < pixels; ++k) std::memcpy(&rgba[k * 4], &rgb[(size_t(i) * pixels + k) * 3], 3);
        if (!context.uploadImage(frame, rgba.data(), width * 4)) throw std::runtime_error("Upload failed");
        if (i >= 2) {
            const auto flow = halves(flowData.data() + size_t(i - 2) * netPixels * 8, netPixels * 4);
            const auto logit = halves(logitData.data() + size_t(i - 2) * netPixels * 2, netPixels);
            if (!interpolator.loadMotion(flow.data(), logit.data())) throw std::runtime_error("Motion upload failed");
        }
        context.beginFrame();
        labels.clear();
        vkCmdResetQueryPool(context.cmd(), queries, 0, kQueries);
        if (i == 0) net.reset();
        if (i < 2) {
            net.observe(frame);
        } else {
            net.record(*real[size_t((i - 1) % 3)], frame, interpolator.flow(), interpolator.maskLogits());
            interpolator.synthesize(*real[size_t((i - 1) % 3)], frame, *output, &net.overlay(), &net.weight());
            context.computeBarrier();
            stamp("(synthesis)");
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {net.maskWidth(), net.maskHeight(), 1};
            vkCmdCopyImageToBuffer(context.cmd(), net.weight().image, VK_IMAGE_LAYOUT_GENERAL, readback.buffer, 1, &region);
            region.bufferOffset = smallPixels * 2;
            region.imageExtent = {width, height, 1};
            vkCmdCopyImageToBuffer(context.cmd(), output->image, VK_IMAGE_LAYOUT_GENERAL, readback.buffer, 1, &region);
        }
        if (!context.submitAndWait(error)) throw std::runtime_error(error);
        if (i >= 2) {
            std::vector<uint64_t> stamps(labels.size());
            vkGetQueryPoolResults(context.device(), queries, 0, uint32_t(labels.size()), stamps.size() * 8, stamps.data(),
                                  8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
            std::map<std::string, double> sums;
            for (size_t k = 1; k < stamps.size(); ++k) {
                const double ms = double(stamps[k] - stamps[k - 1]) * properties.limits.timestampPeriod / 1e6;
                if (!sums.count(labels[k]) && !stages.count(labels[k])) order.push_back(labels[k]);
                sums[labels[k]] += ms;
                if (labels[k] != "(synthesis)") sums["HUD total"] += ms;
            }
            for (const auto& [label, ms] : sums) stages[label].push_back(ms);
            const auto* bytes = static_cast<const char*>(readback.mapped);
            weightFile.write(bytes, std::streamsize(smallPixels * 2));
            composedFile.write(bytes + smallPixels * 2, std::streamsize(pixels * 4));
        }
    }
    order.push_back("HUD total");
    for (const auto& label : order) {
        std::vector<double>& v = stages[label];
        if (v.empty()) continue;
        std::sort(v.begin(), v.end());
        std::fprintf(stderr, "  %-12s %6.3f ms\n", label.c_str(), v[v.size() / 2]);
    }
    vkDestroyQueryPool(context.device(), queries, nullptr);
    if (!weightFile || !composedFile) throw std::runtime_error("Cannot write " + prefix);
    context.destroy(readback);
}
} // namespace

int main(int argc, char** argv) {
    try {
        run(argc, argv);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "framaleon-hudnet: %s\n", e.what());
        return 1;
    }
}
