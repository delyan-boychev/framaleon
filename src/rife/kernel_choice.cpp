// SPDX-License-Identifier: GPL-3.0-or-later
// Which kernels RIFE uses. Some layers have several (Interpolator::Option). They give the same bits, and which one is
// fastest depends on the GPU, so they are timed when the network is built.
#include "rife/interpolator.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <string>

namespace framaleon::rife {
namespace {

constexpr double kClearlyFaster = 0.95;   // a kernel replaces the default below this share of its time
constexpr double kFarBehind = 1.5;        // and is not timed again above this one
constexpr double kSampleMs = 1;           // aimed at per sample, by repeating short kernels
constexpr double kEnoughMs = 300;         // slow GPUs stop after three timed rounds

double msSince(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

// Times GPU work in a command buffer of its own.
class GpuStopwatch {
public:
    explicit GpuStopwatch(VkContext& context) : context_(context) {
        uint32_t count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(context.physical(), &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(context.physical(), &count, families.data());
        const uint32_t bits = families.at(context.queueFamily()).timestampValidBits;
        if (!bits) return;
        mask_ = bits >= 64 ? UINT64_MAX : (uint64_t(1) << bits) - 1;
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(context.physical(), &properties);
        msPerTick_ = double(properties.limits.timestampPeriod) * 1e-6;
        VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        info.queryType = VK_QUERY_TYPE_TIMESTAMP;
        info.queryCount = 2;
        if (vkCreateQueryPool(context.device(), &info, nullptr, &pool_) != VK_SUCCESS) pool_ = VK_NULL_HANDLE;
    }
    ~GpuStopwatch() { vkDestroyQueryPool(context_.device(), pool_, nullptr); }
    GpuStopwatch(const GpuStopwatch&) = delete;
    GpuStopwatch& operator=(const GpuStopwatch&) = delete;

    // The milliseconds that the recorded work takes, or -1.
    template <typename Record>
    double time(Record&& record) {
        if (!pool_) return -1;
        const VkCommandBuffer cmd = context_.beginOneShot();
        vkCmdResetQueryPool(cmd, pool_, 0, 2);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pool_, 0);
        record(cmd);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool_, 1);
        uint64_t stamps[2] = {};
        if (!context_.endOneShot(cmd) ||
            vkGetQueryPoolResults(context_.device(), pool_, 0, 2, sizeof stamps, stamps, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS) {
            return -1;
        }
        return double((stamps[1] - stamps[0]) & mask_) * msPerTick_;
    }

private:
    VkContext& context_;
    VkQueryPool pool_ = VK_NULL_HANDLE;
    uint64_t mask_ = 0;
    double msPerTick_ = 0;
};

} // namespace

struct Interpolator::Candidate {
    size_t choice, option;   // options_[choice][option]
    Step step;
    std::vector<double> times;
};

void Interpolator::chooseKernels() {
    if (const char* forced = std::getenv("FRAMALEON_RIFE_KERNELS")) {   // for tests: always this option
        std::vector<size_t> picks;
        for (const auto& options : options_) {
            picks.push_back(std::min(size_t(std::strtoul(forced, nullptr, 10)), options.size() - 1));
        }
        return useKernels(picks);
    }
    if (context_.isSoftware()) return;   // keeps the defaults
    const auto started = std::chrono::steady_clock::now();
    std::vector<Candidate> candidates = kernelCandidates();
    const double built = msSince(started);
    std::vector<size_t> picks(options_.size(), 0);
    if (timeKernels(candidates)) picks = fastestKernels(candidates);
    useKernels(picks);
    if (std::getenv("FRAMALEON_PROFILE_RIFE")) {
        std::string list;
        for (size_t pick : picks) list += " " + std::to_string(pick);
        std::fprintf(stderr, "RIFE kernels:%s, picked in %.0f ms (%.0f ms to build them)\n", list.c_str(),
                     msSince(started), built);
    }
}

// Every option of every layer that has several, the default first.
std::vector<Interpolator::Candidate> Interpolator::kernelCandidates() {
    std::vector<Candidate> candidates;
    for (size_t c = 0; c < options_.size(); ++c) {
        const Step& layer = *std::find_if(network_[0].begin(), network_[0].end(),
                                          [&](const Step& step) { return step.choice == int(c); });
        for (size_t o = 0; o < options_[c].size(); ++o) {
            candidates.push_back({c, o, layer, {}});
            use(candidates.back().step, options_[c][o]);
        }
    }
    return candidates;
}

// Times the candidates in turns, so that a change of the GPU's clock meets all of them. Returns false if it cannot.
bool Interpolator::timeKernels(std::vector<Candidate>& candidates) {
    GpuStopwatch stopwatch(context_);
    std::vector<uint32_t> repeats(options_.size(), 1);
    const auto time = [&](const Candidate& candidate) {
        const uint32_t count = repeats[candidate.choice];
        return stopwatch.time([&](VkCommandBuffer cmd) {
            bind(cmd, candidate.step);
            for (uint32_t i = 0; i < count; ++i) {
                vkCmdDispatch(cmd, candidate.step.groups[0], candidate.step.groups[1], candidate.step.groups[2]);
                barrier(cmd);
            }
        }) / count;
    };
    // Leaves out the kernels far behind their layer's default, then the layers with nothing else left.
    const auto dropSlow = [&] {
        std::vector<double> usual(options_.size());
        std::vector<int> others(options_.size(), 0);
        for (const Candidate& c : candidates) {
            if (c.option == 0) usual[c.choice] = c.times[0];
            else others[c.choice] += c.times[0] < kFarBehind * usual[c.choice];
        }
        std::erase_if(candidates, [&](const Candidate& c) {
            return !others[c.choice] || (c.option > 0 && c.times[0] >= kFarBehind * usual[c.choice]);
        });
    };
    // The first round only wakes the GPU up and sets the repeats.
    const auto started = std::chrono::steady_clock::now();
    for (int round = 0; round <= 5 && (round <= 3 || msSince(started) < kEnoughMs); ++round) {
        for (Candidate& candidate : candidates) {
            const double ms = time(candidate);
            if (ms < 0) return false;
            if (round > 0) candidate.times.push_back(ms);
            else if (candidate.option == 0) {
                repeats[candidate.choice] = uint32_t(std::clamp(kSampleMs / std::max(ms, 0.01), 1.0, 16.0));
            }
        }
        if (round == 1) dropSlow();
    }
    return true;
}

std::vector<size_t> Interpolator::fastestKernels(std::vector<Candidate>& candidates) const {
    const bool report = std::getenv("FRAMALEON_PROFILE_RIFE") != nullptr;
    std::vector<size_t> picks(options_.size(), 0);
    std::vector<double> best(options_.size());
    for (Candidate& candidate : candidates) {
        const size_t c = candidate.choice, o = candidate.option;
        std::sort(candidate.times.begin(), candidate.times.end());
        const double ms = candidate.times[candidate.times.size() / 2];
        if (o == 0) {
            best[c] = ms * kClearlyFaster;
        } else if (ms < best[c]) {
            best[c] = ms;
            picks[c] = o;
        }
        if (report) {
            std::string constants;
            for (uint32_t value : options_[c][o].constants) constants += " " + std::to_string(value);
            std::fprintf(stderr, "RIFE %s, option %zu: %s%s, %.3f ms\n", candidate.step.label, o,
                         options_[c][o].shader.c_str(), constants.c_str(), ms);
        }
    }
    return picks;
}

void Interpolator::useKernels(const std::vector<size_t>& picks) {
    for (std::vector<Step>& steps : network_) {
        for (Step& step : steps) {
            if (step.choice >= 0) use(step, options_[size_t(step.choice)][picks[size_t(step.choice)]]);
        }
    }
    // The others are not needed again.
    std::erase_if(pipelines_, [&](const auto& entry) {
        for (const std::vector<Step>& steps : network_) {
            for (const Step& step : steps) {
                if (step.pipeline == entry.second) return false;
            }
        }
        context_.destroy(entry.second);
        return true;
    });
}

} // namespace framaleon::rife
