// SPDX-License-Identifier: GPL-3.0-or-later
// framaleon-rife: runs RIFE on raw RGBA8 frames, for tests and timing.
//   framaleon-rife [--flow SPEC] MODEL_DIR WIDTH HEIGHT FIRST.rgba SECOND.rgba TIMESTEP OUTPUT_PREFIX [ITERATIONS]
//     TIMESTEP@ESTIMATED uses the motion of another time, as for two frames that share one estimate.
//     Writes the interpolated frame (.rgba), the flow (.flow), the mask (.mask) and the network input (.small).
//   framaleon-rife stream [--flow SPEC] MODEL_DIR WIDTH HEIGHT
//     Reads frames from stdin and writes the frame halfway between each two of them to stdout.
//   framaleon-rife pairs [--flow SPEC] MODEL_DIR WIDTH HEIGHT
//     Reads records of TIMESTEP (float32), FIRST and SECOND from stdin and writes one frame per record.
#include "resources.h"
#include "platform.h"
#include "rife/interpolator.h"
#include "rife/model.h"
#include "vk/context.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

void writeFile(const std::string& path, const void* data, size_t bytes) {
    std::ofstream file(path, std::ios::binary);
    if (!file.write(static_cast<const char*>(data), std::streamsize(bytes))) throw std::runtime_error("Cannot write " + path);
}

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

double percentile(std::vector<double> v, double fraction) {
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(fraction * double(v.size())))];
}

constexpr VkImageUsageFlags kFrameUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

void copyImage(VkContext& context, const ImageRes& image, const BufferRes& to, VkDeviceSize offset = 0) {
    VkBufferImageCopy region{};
    region.bufferOffset = offset;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {image.width, image.height, 1};
    vkCmdCopyImageToBuffer(context.cmd(), image.image, VK_IMAGE_LAYOUT_GENERAL, to.buffer, 1, &region);
}

rife::Model load(const VkContext& context, const std::string& directory) {
    return rife::loadModel(directory, rife::halfStorage("auto", context.halfMaths()));
}

void stream(const std::string& modelDirectory, uint32_t width, uint32_t height, const std::string& flowSpec) {
    const size_t frameBytes = size_t(width) * height * 4;
    VkContext context;
    std::string error;
    if (!context.init(error)) throw std::runtime_error(error);
    const rife::FlowSize flow = rife::chooseFlowSize(flowSpec, width, height);
    rife::Interpolator interpolator(context, load(context, modelDirectory), shaderFolder("rife"), width,
                                    height, flow.width, flow.height);
    std::fprintf(stderr, "framaleon-rife stream: %s, flow %ux%u (network %ux%u), frames %ux%u\n",
                 context.deviceName().c_str(), interpolator.netWidth(), interpolator.netHeight(),
                 interpolator.paddedWidth(), interpolator.paddedHeight(), width, height);
    ImageRes frames[2], output = context.createImage(width, height, VK_FORMAT_R8G8B8A8_UNORM, kFrameUsage);
    for (auto& frame : frames) frame = context.createImage(width, height, VK_FORMAT_R8G8B8A8_UNORM, kFrameUsage);
    BufferRes readback = context.createBuffer(frameBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
    // Also write the flow after each frame.
    const bool streamFlow = std::getenv("FRAMALEON_RIFE_STREAM_FLOW") != nullptr;
    const VkDeviceSize flowBytes = VkDeviceSize(interpolator.netWidth()) * interpolator.netHeight() * 16;
    BufferRes flowReadback;
    if (streamFlow) flowReadback = context.createBuffer(flowBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
    VkQueryPoolCreateInfo queryInfo{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    queryInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
    queryInfo.queryCount = 2;
    VkQueryPool queries;
    if (vkCreateQueryPool(context.device(), &queryInfo, nullptr, &queries) != VK_SUCCESS) {
        throw std::runtime_error("vkCreateQueryPool failed");
    }
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(context.physical(), &properties);

    std::vector<uint8_t> pixels(frameBytes);
    std::vector<double> times;
    for (uint64_t index = 0; std::fread(pixels.data(), 1, frameBytes, stdin) == frameBytes; ++index) {
        if (!context.uploadImage(frames[index % 2], pixels.data(), width * 4)) throw std::runtime_error("Frame upload failed");
        if (index == 0) continue;
        context.beginFrame();
        vkCmdResetQueryPool(context.cmd(), queries, 0, 2);
        vkCmdWriteTimestamp(context.cmd(), VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries, 0);
        interpolator.record(frames[(index - 1) % 2], index - 1, frames[index % 2], index, 0.5f, output);
        vkCmdWriteTimestamp(context.cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);
        context.computeBarrier();
        copyImage(context, output, readback);
        if (streamFlow) {
            const VkBufferCopy flowCopy{0, 0, flowBytes};
            vkCmdCopyBuffer(context.cmd(), interpolator.flow().buffer, flowReadback.buffer, 1, &flowCopy);
        }
        if (!context.submitAndWait(error)) throw std::runtime_error(error);
        uint64_t stamps[2];
        vkGetQueryPoolResults(context.device(), queries, 0, 2, sizeof(stamps), stamps, 8,
                              VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        times.push_back(double(stamps[1] - stamps[0]) * properties.limits.timestampPeriod / 1e6);
        if (std::fwrite(readback.mapped, 1, frameBytes, stdout) != frameBytes) throw std::runtime_error("Cannot write output");
        if (streamFlow && std::fwrite(flowReadback.mapped, 1, flowBytes, stdout) != flowBytes) {
            throw std::runtime_error("Cannot write output");
        }
        std::fflush(stdout);
    }
    if (!times.empty()) {
        // Skip the first runs, which include warm-up.
        const std::vector<double> warm(times.begin() + std::min<size_t>(5, times.size() - 1), times.end());
        std::fprintf(stderr, "framaleon-rife stream: %zu interpolations, GPU ms median %.3f p95 %.3f max %.3f\n",
                     times.size(), median(warm), percentile(warm, 0.95), *std::max_element(warm.begin(), warm.end()));
    }
    vkDestroyQueryPool(context.device(), queries, nullptr);
    context.destroy(readback);
    if (streamFlow) context.destroy(flowReadback);
    context.destroy(output);
    for (auto& frame : frames) context.destroy(frame);
}

void pairs(const std::string& modelDirectory, uint32_t width, uint32_t height, const std::string& flowSpec) {
    const size_t frameBytes = size_t(width) * height * 4;
    VkContext context;
    std::string error;
    if (!context.init(error)) throw std::runtime_error(error);
    const rife::FlowSize flow = rife::chooseFlowSize(flowSpec, width, height);
    rife::Interpolator interpolator(context, load(context, modelDirectory), shaderFolder("rife"), width,
                                    height, flow.width, flow.height);
    std::fprintf(stderr, "framaleon-rife pairs: %s, model %s, flow %ux%u (network %ux%u), frames %ux%u\n",
                 context.deviceName().c_str(), modelDirectory.c_str(), interpolator.netWidth(),
                 interpolator.netHeight(), interpolator.paddedWidth(), interpolator.paddedHeight(), width, height);
    ImageRes frames[2], output = context.createImage(width, height, VK_FORMAT_R8G8B8A8_UNORM, kFrameUsage);
    for (auto& frame : frames) frame = context.createImage(width, height, VK_FORMAT_R8G8B8A8_UNORM, kFrameUsage);
    BufferRes readback = context.createBuffer(frameBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
    std::vector<uint8_t> pixels(frameBytes);
    uint64_t count = 0;
    float timestep = 0;
    while (std::fread(&timestep, sizeof timestep, 1, stdin) == 1) {
        if (!(timestep > 0 && timestep < 1)) throw std::runtime_error("TIMESTEP must be in (0, 1)");
        for (auto& frame : frames) {
            if (std::fread(pixels.data(), 1, frameBytes, stdin) != frameBytes) throw std::runtime_error("Incomplete record");
            if (!context.uploadImage(frame, pixels.data(), width * 4)) throw std::runtime_error("Frame upload failed");
        }
        context.beginFrame();
        // New ids for every record, so nothing is reused.
        interpolator.record(frames[0], 2 * count, frames[1], 2 * count + 1, timestep, output);
        context.computeBarrier();
        copyImage(context, output, readback);
        if (!context.submitAndWait(error)) throw std::runtime_error(error);
        if (std::fwrite(readback.mapped, 1, frameBytes, stdout) != frameBytes) throw std::runtime_error("Cannot write output");
        std::fflush(stdout);
        ++count;
    }
    std::fprintf(stderr, "framaleon-rife pairs: %llu interpolations\n", static_cast<unsigned long long>(count));
    context.destroy(readback);
    context.destroy(output);
    for (auto& frame : frames) context.destroy(frame);
}

void run(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
    const bool streaming = !args.empty() && args[0] == "stream";
    const bool pairing = !args.empty() && args[0] == "pairs";
    if (streaming || pairing) args.erase(args.begin());
    std::string flowSpec = "512x288";
    if (args.size() >= 2 && args[0] == "--flow") {
        flowSpec = args[1];
        args.erase(args.begin(), args.begin() + 2);
    }
    if (pairing) {
        if (args.size() != 3) throw std::runtime_error("usage: framaleon-rife pairs [--flow SPEC] MODEL_DIR WIDTH HEIGHT");
        pairs(args[0], uint32_t(std::stoul(args[1])), uint32_t(std::stoul(args[2])), flowSpec);
        return;
    }
    if (streaming) {
        if (args.size() != 3) throw std::runtime_error("usage: framaleon-rife stream [--flow SPEC] MODEL_DIR WIDTH HEIGHT");
        stream(args[0], uint32_t(std::stoul(args[1])), uint32_t(std::stoul(args[2])), flowSpec);
        return;
    }
    if (args.size() != 7 && args.size() != 8) {
        throw std::runtime_error("usage: framaleon-rife [--flow SPEC] MODEL_DIR WIDTH HEIGHT FIRST.rgba SECOND.rgba "
                                 "TIMESTEP OUTPUT_PREFIX [ITERATIONS]");
    }
    const uint32_t width = uint32_t(std::stoul(args[1])), height = uint32_t(std::stoul(args[2]));
    const float timestep = std::stof(args[5]);
    const size_t at = args[5].find('@');
    const float estimated = at == std::string::npos ? timestep : std::stof(args[5].substr(at + 1));
    const std::string prefix = args[6];
    const int iterations = args.size() == 8 ? std::stoi(args[7]) : 0;
    const size_t frameBytes = size_t(width) * height * 4;

    // Read the inputs before creating any Vulkan objects.
    const std::vector<uint8_t> inputs[2] = {readFile(args[3], frameBytes), readFile(args[4], frameBytes)};
    VkContext context;
    std::string error;
    if (!context.init(error)) throw std::runtime_error(error);
    const auto model = load(context, args[0]);
    const rife::FlowSize flow = rife::chooseFlowSize(flowSpec, width, height);
    rife::Interpolator interpolator(context, model, shaderFolder("rife"), width, height, flow.width, flow.height);

    ImageRes frames[2], output = context.createImage(width, height, VK_FORMAT_R8G8B8A8_UNORM, kFrameUsage);
    for (int i = 0; i < 2; ++i) {
        frames[i] = context.createImage(width, height, VK_FORMAT_R8G8B8A8_UNORM, kFrameUsage);
        if (!context.uploadImage(frames[i], inputs[i].data(), width * 4)) throw std::runtime_error("Frame upload failed");
    }

    const VkDeviceSize netPixels = VkDeviceSize(interpolator.netWidth()) * interpolator.netHeight();
    const VkDeviceSize paddedPixels = VkDeviceSize(interpolator.paddedWidth()) * interpolator.paddedHeight();
    const VkDeviceSize flowOffset = frameBytes, maskOffset = flowOffset + netPixels * 16,
                       smallOffset = maskOffset + netPixels * 4;
    BufferRes readback = context.createBuffer(smallOffset + paddedPixels * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
    context.beginFrame();
    interpolator.estimate(frames[0], 0, frames[1], 1, estimated);
    interpolator.synthesize(frames[0], frames[1], output, nullptr, nullptr, estimated, timestep);
    context.computeBarrier();
    copyImage(context, output, readback);
    const VkBufferCopy flowCopy{0, flowOffset, netPixels * 16}, maskCopy{0, maskOffset, netPixels * 4},
                       smallCopy{0, smallOffset, paddedPixels * 8};
    vkCmdCopyBuffer(context.cmd(), interpolator.flow().buffer, readback.buffer, 1, &flowCopy);
    vkCmdCopyBuffer(context.cmd(), interpolator.maskLogits().buffer, readback.buffer, 1, &maskCopy);
    vkCmdCopyBuffer(context.cmd(), interpolator.networkFrame(0)->buffer, readback.buffer, 1, &smallCopy);
    if (!context.submitAndWait(error)) throw std::runtime_error(error);
    const auto* bytes = static_cast<const uint8_t*>(readback.mapped);
    writeFile(prefix + ".rgba", bytes, frameBytes);
    writeFile(prefix + ".flow", bytes + flowOffset, netPixels * 16);
    writeFile(prefix + ".mask", bytes + maskOffset, netPixels * 4);
    writeFile(prefix + ".small", bytes + smallOffset, paddedPixels * 8);

    if (iterations > 0) {
        constexpr uint32_t kQueries = 128;
        VkQueryPoolCreateInfo queryInfo{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        queryInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
        queryInfo.queryCount = kQueries;
        VkQueryPool queries;
        if (vkCreateQueryPool(context.device(), &queryInfo, nullptr, &queries) != VK_SUCCESS) {
            throw std::runtime_error("vkCreateQueryPool failed");
        }
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(context.physical(), &properties);
        std::vector<const char*> labels;
        interpolator.setStamp([&](const char* label) {
            if (labels.size() == kQueries) return;
            vkCmdWriteTimestamp(context.cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, uint32_t(labels.size()));
            labels.push_back(label);
        });
        std::vector<double> totals;
        std::map<std::string, std::vector<double>> stages;
        std::vector<std::string> order;
        for (int i = 0; i < iterations; ++i) {
            labels.clear();
            context.beginFrame();
            vkCmdResetQueryPool(context.cmd(), queries, 0, kQueries);
            interpolator.record(frames[i % 2], uint64_t(i + 2), frames[(i + 1) % 2], uint64_t(i + 3), timestep, output);
            if (!context.submitAndWait(error)) throw std::runtime_error(error);
            std::vector<uint64_t> stamps(labels.size());
            vkGetQueryPoolResults(context.device(), queries, 0, uint32_t(labels.size()), stamps.size() * 8,
                                  stamps.data(), 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
            const auto ms = [&](size_t a, size_t b) {
                return double(stamps[b] - stamps[a]) * properties.limits.timestampPeriod / 1e6;
            };
            totals.push_back(ms(0, stamps.size() - 1));
            // Sum steps with the same label, in the order they ran.
            std::map<std::string, double> sums;
            for (size_t s = 1; s < stamps.size(); ++s) {
                if (!sums.count(labels[s]) && !stages.count(labels[s])) order.push_back(labels[s]);
                sums[labels[s]] += ms(s - 1, s);
            }
            for (const auto& [label, value] : sums) stages[label].push_back(value);
        }
        vkDestroyQueryPool(context.device(), queries, nullptr);
        interpolator.setStamp(nullptr);
        std::printf("RIFE 4.6 %ux%u (network %ux%u) -> %ux%u: %d interpolations, GPU ms per interpolation: median %.2f\n",
                    interpolator.netWidth(), interpolator.netHeight(), interpolator.paddedWidth(),
                    interpolator.paddedHeight(), width, height, iterations, median(totals));
        for (const auto& label : order) std::printf("  %-18s %6.3f ms\n", label.c_str(), median(stages[label]));
    }
    context.destroy(readback);
    context.destroy(output);
    for (auto& frame : frames) context.destroy(frame);
}
} // namespace

int main(int argc, char** argv) {
    useBinaryPipes();
    try {
        run(argc, argv);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "framaleon-rife: %s\n", error.what());
        return 1;
    }
}
