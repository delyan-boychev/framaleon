// SPDX-License-Identifier: GPL-3.0-or-later
#include "frame_pipeline.h"

#include "auto_flow.h"
#include "elapsed.h"
#include "resources.h"
#include "rife/model.h"
#include "vk/capabilities.h"
#include "vk/result.h"
#include "vram_estimate.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <utility>
#include <vector>

namespace framaleon {

namespace {

VkBufferImageCopy copyRegion(const ImageRes& image, size_t offset) {
    VkBufferImageCopy region{};
    region.bufferOffset = offset;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {image.width, image.height, 1};
    return region;
}
} // namespace

FramePipeline::FramePipeline(const PipelineOptions& options)
    : options_(options), uploadStride_((options.inputBytes() + 3) & ~size_t(3)),
      outputStride_((options.outputBytes() + 3) & ~size_t(3)), ownContext_(std::make_unique<VkContext>()),
      context_(*ownContext_) {
    std::string error;
    if (!context_.init(error)) throw std::runtime_error(error);
    setUp();
}

FramePipeline::FramePipeline(const PipelineOptions& options, VkContext& context)
    : options_(options), uploadStride_((options.inputBytes() + 3) & ~size_t(3)),
      outputStride_((options.outputBytes() + 3) & ~size_t(3)), context_(context) {
    if (!context_.ok()) throw std::runtime_error("FramePipeline: the Vulkan context is not initialised");
    setUp();
}

void FramePipeline::setUp() {
    const PipelineOptions& options = options_;
    // For tests only.
    const char* allowSoftware = std::getenv("FRAMALEON_ALLOW_SOFTWARE");
    if (context_.isSoftware() && !(allowSoftware && std::string(allowSoftware) == "1")) {
        throw std::runtime_error(kNoGraphicsCard);   // the processor would be far too slow
    }
    std::fprintf(stderr, "Framaleon Vulkan device: %s\n", context_.deviceName().c_str());
    const uint32_t w = options.width, h = options.height, ow = options.outWidth, oh = options.outHeight;

    // Check features, limits and memory before allocating anything. --motion-detail auto is checked at its smallest size.
    const bool half = options.interpolate && rife::halfStorage(options.rifeBits, context_.halfMaths());
    const rife::Model rifeModel = options.interpolate ? rife::loadModel(rifeModelFolder(), half) : rife::Model{};
    VramNeeds vram;
    vram.width = w;
    vram.height = h;
    vram.outWidth = ow;
    vram.outHeight = oh;
    vram.interpolate = options.interpolate;
    vram.hudNet = options.hudNet && options.interpolate;
    vram.inputNv12 = options.inputNv12;
    vram.outputNv12 = options.outputNv12;
    vram.upscaleNis = options.upscales() && options.upscale == UpscaleFilter::Nis;
    vram.sharpen = options.sharpen > 0;
    vram.directNvenc = options.directNumerator != 0;
    const auto estimateFor = [&](const std::string& flowSpec) {
        VramNeeds needs = vram;
        if (needs.interpolate) {
            const rife::FlowSize flow = rife::chooseFlowSize(flowSpec, w, h);
            needs.flowWidth = flow.width;
            needs.flowHeight = flow.height;
        }
        return estimateVram(needs, rifeModel);
    };
    const std::string checkedFlow = options.flowSize == "auto" ? "low" : options.flowSize;
    const VramEstimate estimate = estimateFor(checkedFlow);
    CapabilityNeeds needs;
    needs.width = w;
    needs.height = h;
    needs.outWidth = ow;
    needs.outHeight = oh;
    needs.interpolate = options.interpolate;
    needs.hudNet = vram.hudNet;
    needs.nv12 = options.inputNv12 || options.outputNv12;
    needs.nis = vram.upscaleNis;
    needs.directNvenc = vram.directNvenc;
    needs.largestBuffer = estimate.largestBuffer;
    if (const CapabilityReport report = checkCapabilities(context_.physical(), needs); !report.ok()) {
        throw std::runtime_error("The Vulkan device " + context_.deviceName() + " lacks what this run needs:\n" +
                                 report.failures() + "(framaleon.py doctor shows the device's support.)");
    }
    VramBudget budget = queryVramBudget(context_.physical());
    vramUsageBefore_ = budget.usage;
    // For tests: pretend this much memory is free.
    if (const char* free = std::getenv("FRAMALEON_VRAM_FREE_MIB"); free && *free) {
        budget.hasBudget = true;
        budget.usage = 0;
        budget.budget = VkDeviceSize(std::strtoull(free, nullptr, 10)) << 20;
    }
    std::fprintf(stderr, "Framaleon VRAM estimate: %s; free %llu MiB of %llu MiB%s\n", estimate.describe().c_str(),
                 (unsigned long long)(budget.available() >> 20), (unsigned long long)(budget.heapSize >> 20),
                 budget.hasBudget ? "" : " (no VK_EXT_memory_budget: 90 % of the heap assumed free)");
    const char* vramCheck = std::getenv("FRAMALEON_VRAM_CHECK");
    if (estimate.total() > budget.available() && !(vramCheck && std::string(vramCheck) == "0")) {
        std::string message = "Not enough free GPU memory: the run needs about " +
                              std::to_string((estimate.total() + (1u << 19)) >> 20) + " MiB and " +
                              std::to_string(budget.available() >> 20) + " MiB is free.";
        if (options.interpolate) {
            std::string fits;
            for (auto preset = rife::kFlowPresets.rbegin(); preset != rife::kFlowPresets.rend(); ++preset) {
                const VramEstimate smaller = estimateFor(preset->name);
                if (smaller.total() <= budget.available() && smaller.rife < estimate.rife) {
                    fits = std::string(" --motion-detail ") + preset->name + " needs about " +
                           std::to_string((smaller.total() + (1u << 19)) >> 20) + " MiB.";
                    break;
                }
            }
            message += fits.empty() ? " No motion detail fits: close other GPU programs, use a smaller --process-size, or "
                                      "use --no-hud."
                                    : fits;
        }
        throw std::runtime_error(message + " (FRAMALEON_VRAM_CHECK=0 runs anyway.)");
    }
    // NIS reads its input in linear light.
    const bool srgbFrames = options.display || (options.upscales() && options.upscale == UpscaleFilter::Nis);
    const auto rgba = [&] {
        return srgbFrames ? Image::srgbReadable(context_, w, h) : Image(context_, w, h, VK_FORMAT_R8G8B8A8_UNORM);
    };

    left_ = rgba();
    if (options.inputNv12 || options.outputNv12) color_ = std::make_unique<ColorConverter>(context_, shaderFolder());
    if (options.inputNv12) {
        inputLuma_ = Image(context_, w, h, VK_FORMAT_R8_UNORM);
        inputChroma_ = Image(context_, w / 2, h / 2, VK_FORMAT_R8G8_UNORM);
    }
    if (options.outputNv12) {
        outputLuma_ = Image(context_, ow, oh, VK_FORMAT_R8_UNORM);
        outputChroma_ = Image(context_, ow / 2, oh / 2, VK_FORMAT_R8G8_UNORM);
    }
    // Created first, because --motion-detail auto times this work too.
    makeOutputStage();
    if (options.display && !options.interpolate) right_ = rgba();
    if (options.interpolate) {
        right_ = rgba();
        for (Image& frame : generated_) frame = rgba();
        std::fprintf(stderr, "Framaleon RIFE model: %s (%d bit)\n", rifeModelFolder().c_str(), half ? 16 : 32);
        rifeWeights_ = std::make_shared<const rife::Weights>(context_, rifeModel);
        rife::FlowSize flow;
        if (options.flowSize == "auto") {
            if (!(options.outputFps > 0)) throw std::runtime_error("--motion-detail auto needs the output frame rate");
            OutputWork outputWork;
            if (upscaler_ || sharpener_) {
                outputWork = [this](const ImageRes& frame) {
                    const ImageRes* source = &frame;
                    if (upscaler_) source = &upscaler_->record(*source);
                    if (sharpener_) sharpener_->record(*source);
                };
            }
            const AutoFlow choice = chooseAutoFlow(context_, rifeWeights_, w, h, options.outputFps,
                                                   options.hudNet, outputWork);
            std::fprintf(stderr, "Framaleon motion detail auto (RIFE%s%s%s): %s\n", options.hudNet ? " + HUD net" : "",
                         upscaler_ ? " + upscale" : "", sharpener_ ? " + sharpen" : "", choice.describe().c_str());
            flow = choice.candidates[choice.chosen].size;
        } else {
            flow = rife::chooseFlowSize(options.flowSize, w, h);
        }
        interpolator_ = std::make_unique<rife::Interpolator>(context_, rifeWeights_, shaderFolder("rife"), w, h,
                                                             flow.width, flow.height);
        std::fprintf(stderr, "Framaleon RIFE flow size: %ux%u (network %ux%u)\n", interpolator_->netWidth(),
                     interpolator_->netHeight(), interpolator_->paddedWidth(), interpolator_->paddedHeight());
    }
    if (options.hudNet && options.interpolate) {
        hudNet_ = std::make_unique<HudNet>(context_, shaderFolder("enhance"), hudWeightsPath(), w, h,
                                           interpolator_->netWidth(), interpolator_->netHeight());
        std::fprintf(stderr, "Framaleon HUD model: %s (%ux%u, features path %s)\n",
                     hudWeightsPath(), hudNet_->width(), hudNet_->height(), hudPathName(hudNet_->path().path));
    }

    upload_ = context_.createBuffer(2 * uploadStride_, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false);
    if (options.directNumerator) {
        encoder_ = std::make_unique<DirectEncoder>(context_.device(), context_.physical(), ow, oh,
                                                   options.directNumerator, options.directDenominator, options.encoder);
        encodeQueue_ = context_.queue();
        VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        checkVk(vkCreateFence(context_.device(), &fence, nullptr, &encodeFence_), "vkCreateFence");
    } else if (options.readback) {
        download_ = context_.createBuffer((kMaxGenerated + 1) * outputStride_, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
    }
    if (!upload_.mapped || (!encoder_ && options.readback && !download_.mapped)) {
        throw std::runtime_error("Could not allocate staging buffers");
    }

    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(context_.physical(), &properties);
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(context_.physical(), &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(context_.physical(), &count, families.data());
    timestampBits_ = families.at(context_.queueFamily()).timestampValidBits;
    nsPerTimestamp_ = properties.limits.timestampPeriod;
    VkQueryPoolCreateInfo query{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    query.queryType = VK_QUERY_TYPE_TIMESTAMP;
    query.queryCount = options.profile ? kQueryCapacity : kFirstStageQuery;
    if (timestampBits_ && vkCreateQueryPool(context_.device(), &query, nullptr, &queries_) != VK_SUCCESS) {
        queries_ = VK_NULL_HANDLE;
    }
    if (options.profile && interpolator_ && timestampBits_ && std::getenv("FRAMALEON_PROFILE_RIFE")) {
        query.queryCount = kRifeQueryCapacity;
        if (vkCreateQueryPool(context_.device(), &query, nullptr, &rifeQueries_) != VK_SUCCESS) rifeQueries_ = VK_NULL_HANDLE;
        if (rifeQueries_) interpolator_->setStamp([this](const char* label) { rifeStamp(label); });
    }
    const VramBudget after = queryVramBudget(context_.physical());
    std::fprintf(stderr, "Framaleon VRAM allocated: %llu MiB in buffers and images (peak %llu MiB)%s\n",
                 (unsigned long long)(context_.deviceBytes() >> 20), (unsigned long long)(context_.peakDeviceBytes() >> 20),
                 after.hasBudget ? (", process use " + std::to_string(after.usage >> 20) + " MiB (+" +
                                    std::to_string((after.usage - std::min(after.usage, vramUsageBefore_)) >> 20) +
                                    " MiB)").c_str()
                                 : "");
}

void FramePipeline::makeOutputStage() {
    const PipelineOptions& o = options_;
    upscaler_.reset();
    sharpener_.reset();
    if (o.upscales()) {
        upscaler_ = std::make_unique<Upscaler>(context_, shaderFolder(), o.upscale, o.nisStrength, o.width, o.height,
                                               o.outWidth, o.outHeight);
    }
    if (o.sharpen > 0) {
        sharpener_ = std::make_unique<Sharpener>(context_, shaderFolder(), o.sharpen, o.outWidth, o.outHeight);
    }
}

void FramePipeline::setOutput(uint32_t width, uint32_t height, UpscaleFilter filter, float sharpen) {
    if (encoder_ || options_.readback) throw std::logic_error("FramePipeline::setOutput is for display targets only");
    options_.outWidth = width;
    options_.outHeight = height;
    options_.upscale = filter;
    options_.sharpen = sharpen;
    makeOutputStage();
}

double FramePipeline::measureOutput() {
    if (!queries_ || (!upscaler_ && !sharpener_)) return 0;
    // As in exportFrame: when MetalFX comes last, it writes straight to the frame's place.
    const bool straight = upscaler_ && upscaler_->submits() && !sharpener_ && !options_.readback;
    double best = 0;
    for (int run = 0; run < 3; ++run) {
        context_.beginFrame();
        queryCount_ = kFirstStageQuery;
        vkCmdResetQueryPool(context_.cmd(), queries_, 0, kFirstStageQuery);
        vkCmdWriteTimestamp(context_.cmd(), VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries_, 0);
        const ImageRes* source = left_.get();
        if (upscaler_) source = &upscaler_->record(*source, straight ? &upscaler_->image() : nullptr);
        if (sharpener_) source = &sharpener_->record(*source);
        context_.computeBarrier();
        vkCmdWriteTimestamp(context_.cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries_, 1);
        vkCmdWriteTimestamp(context_.cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries_, 2);
        Result result;
        submit(result);
        readTimings(result);
        if (result.gpuMs > 0 && (best == 0 || result.gpuMs < best)) best = result.gpuMs;
    }
    return best;
}

void FramePipeline::rifeStamp(const char* label) {
    if (!rifeQueries_ || rifeLabels_.size() >= kRifeQueryCapacity) return;
    vkCmdWriteTimestamp(context_.cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, rifeQueries_, uint32_t(rifeLabels_.size()));
    rifeLabels_.push_back(label);
}

FramePipeline::~FramePipeline() {
    if (!context_.ok()) return;
    if (ownContext_) {
        vkDeviceWaitIdle(context_.device());
    } else {
        std::lock_guard lock(context_.queueMutex());
        vkQueueWaitIdle(context_.queue());
    }
    encoder_.reset();
    if (encodeFence_) vkDestroyFence(context_.device(), encodeFence_, nullptr);
    if (queries_) vkDestroyQueryPool(context_.device(), queries_, nullptr);
    if (rifeQueries_) {
        vkDestroyQueryPool(context_.device(), rifeQueries_, nullptr);
        std::vector<std::pair<std::string, std::pair<double, int>>> steps(rifeSteps_.begin(), rifeSteps_.end());
        std::sort(steps.begin(), steps.end(), [](auto& a, auto& b) { return a.second.first > b.second.first; });
        double total = 0;
        for (auto& s : steps) total += s.second.first;
        std::fprintf(stderr, "RIFE step profile over %d generated intervals (ms per interval):\n", rifeIntervals_);
        for (auto& s : steps)
            std::fprintf(stderr, "  %-26s %7.3f  (%4.1f %%, %d dispatches)\n", s.first.c_str(),
                         s.second.first / std::max(rifeIntervals_, 1), 100.0 * s.second.first / std::max(total, 1e-9),
                         s.second.second);
        std::fprintf(stderr, "  %-26s %7.3f\n", "total", total / std::max(rifeIntervals_, 1));
    }
    context_.destroy(upload_);
    context_.destroy(download_);
    // Members are destroyed next, the context last.
}

FramePipeline::Result FramePipeline::render(const Frame& left, const Frame& right, int64_t tick, int generated,
                                            int64_t gap, std::span<const ImageRes> display, bool displayRight,
                                            const std::function<void(int)>& generatedReady,
                                            const std::function<void()>& beforeRife) {
    if (generated < 0 || generated > kMaxGenerated || (generated && !interpolator_)) {
        throw std::logic_error("FramePipeline::render: unsupported number of generated frames");
    }
    again_ = false;
    const bool anchors = options_.processesAnchors();
    const bool observeLeft = hudNet_ && (hudResetPending_ || hudObservedTick_ != tick);
    const bool toDisplay = !display.empty();
    if (toDisplay && (!options_.display || display.size() < size_t(generated) + 1 + (displayRight ? 1 : 0))) {
        throw std::logic_error("FramePipeline::render: too few display targets");
    }
    displayRight = displayRight && toDisplay;
    const bool displayLeft = toDisplay && display[0].image;
    if (!generated && !anchors && !encoder_ && !observeLeft && !toDisplay) return {};
    std::array<EncoderSurface, kMaxGenerated + 1> surfaces{};
    const auto output = std::span(surfaces).first(size_t(generated) + 1);
    Result result;
    result.encoderWaitMs = encoder_ ? encoder_->reserve(output) : 0;
    // Unprocessed NV12 frames go straight to the encoder.
    const bool rawAnchor = encoder_ && !anchors;
    // Two generated frames take twice as long, and the first one is due first: it gets a submission of its own.
    // Not when `left` is shown as well, which comes before both.
    const bool firstAlone = generated == 2 && generatedReady && toDisplay && !displayLeft && !encoder_;
    // A draw may go first before RIFE is submitted. An upscaler that submits by itself does so in exportFrame.
    const bool upscalerSubmits = upscaler_ && upscaler_->submits();
    const auto submitsRife = [&](bool byUpscaler) {
        if (generated && beforeRife && byUpscaler == upscalerSubmits) beforeRife();
    };
    // The previous interval's right frame is this one's left frame.
    const bool reuse = uploadedTick_ == tick;
    if (reuse) std::swap(left_, right_);
    const int64_t rightTick = tick + std::max<int64_t>(gap, generated + 1);
    uploadedTick_ = generated ? rightTick : displayRight ? tick + gap : -1;

    context_.beginFrame();
    const auto cmd = [&] { return context_.cmd(); };   // the upscaler may go on in another one
    queryCount_ = kFirstStageQuery;
    if (queries_) {
        vkCmdResetQueryPool(cmd(), queries_, 0, options_.profile ? kQueryCapacity : kFirstStageQuery);
        vkCmdWriteTimestamp(cmd(), VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries_, 0);
    }
    rifeLabels_.clear();
    if (rifeQueries_) vkCmdResetQueryPool(cmd(), rifeQueries_, 0, kRifeQueryCapacity);
    if (!reuse) {
        const bool toRgba = anchors || generated || observeLeft || toDisplay;
        if (hudNet_ && toRgba) hudNet_->retain();   // left_ may hold the last real frame the network saw
        if (toRgba || rawAnchor) stageUpload(left, *left_, 0, result, toRgba);
    }
    if (observeLeft) {
        timed(HudPass, [&] {
            if (hudResetPending_) hudNet_->reset();
            hudNet_->observe(*left_);
        });
        hudResetPending_ = false;
        hudObservedTick_ = tick;
    }
    // The input planes still hold this frame.
    if (rawAnchor) copyToEncoder(*inputLuma_, *inputChroma_, output.front());
    if (generated) {
        stageUpload(right, *right_, 1, result, true);
        const uint64_t first = uint64_t(tick), second = uint64_t(rightTick);
        const ImageRes* overlay = nullptr;
        const ImageRes* hold = nullptr;
        const bool network = hudNet_ && hudNet_->hasHistory();
        result.hudApplied = network;
        if (hudNet_ && !network) timed(HudPass, [&] { hudNet_->observe(*right_); });
        // The HUD network needs RIFE's motion for the pair. Reuse the pass of a generated frame, the midpoint if there
        // is one, instead of running RIFE once more.
        const auto timeOf = [&](int i) { return float(lead_ + i + 1) / float(lead_ + generated + 1); };
        const bool share = shareMotion_;
        constexpr float kShared = 0.5f;
        int reused = -1;
        if (network) {
            if (!share) reused = generated % 2 ? generated / 2 : 0;
            rifeStamp("(start)");
            timed(Interpolate, [&] {
                interpolator_->estimate(*left_, first, *right_, second, share ? kShared : timeOf(reused));
            });
            timed(HudPass, [&] { hudNet_->record(*left_, *right_, interpolator_->flow(), interpolator_->maskLogits()); });
            overlay = &hudNet_->overlay();
            hold = &hudNet_->weight();
        }
        if (hudNet_) hudObservedTick_ = int64_t(second);
        rifeStamp(network ? "(hud pass, not RIFE)" : "(start)");
        const auto synthesize = [&](int from, int to) {
            timed(Interpolate, [&] {
                if (share) {
                    if (!network && !from) interpolator_->estimate(*left_, first, *right_, second, kShared);
                    for (int i = from; i < to; ++i) {
                        interpolator_->synthesize(*left_, *right_, *generated_[size_t(i)], overlay, hold, kShared, timeOf(i));
                    }
                    context_.computeBarrier();
                    return;
                }
                // Synthesize this frame first: the other passes overwrite its motion.
                if (reused >= from && reused < to) {
                    interpolator_->synthesize(*left_, *right_, *generated_[size_t(reused)], overlay, hold);
                }
                for (int i = from; i < to; ++i) {
                    if (i == reused) continue;
                    interpolator_->record(*left_, first, *right_, second, timeOf(i), *generated_[size_t(i)],
                                          overlay, hold);
                }
                context_.computeBarrier();
            });
        };
        if (firstAlone) {
            synthesize(0, 1);
            submitsRife(true);
            exportFrame(*generated_[0], 1, nullptr, &display[1]);
            if (queries_) vkCmdWriteTimestamp(cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries_, 3);
            submitsRife(false);
            submit(result, 1);
            generatedReady(1);
            context_.beginFrame();
            if (queries_) vkCmdWriteTimestamp(cmd(), VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries_, 4);
        }
        synthesize(firstAlone ? 1 : 0, generated);
        submitsRife(true);
    }
    if (anchors && (displayLeft || encoder_ || options_.readback)) {
        exportFrame(*left_, 0, encoder_ ? &surfaces[0] : nullptr, displayLeft ? &display[0] : nullptr);
    } else if (displayLeft) {
        context_.computeBarrier();
        copyToDisplay(*left_, display[0]);
    }
    for (int i = firstAlone ? 1 : 0; i < generated; ++i) {
        const ImageRes* frame = generated_[size_t(i)].get();
        exportFrame(*frame, i + 1, encoder_ ? &surfaces[size_t(i) + 1] : nullptr,
                    toDisplay ? &display[size_t(i) + 1] : nullptr);
    }
    if (queries_) vkCmdWriteTimestamp(cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries_, 2);
    submitsRife(false);
    const bool split = generated && displayRight && anchors && generatedReady;
    if (split) {
        submit(result, generated);
        generatedReady(generated);
        context_.beginFrame();
    }
    if (displayRight) {
        context_.computeBarrier();
        if (!generated) stageUpload(right, *right_, 1, result, true);
        context_.computeBarrier();
        if (anchors) {
            exportFrame(*right_, 0, nullptr, &display[size_t(generated) + 1], false);
        } else {
            copyToDisplay(*right_, display[size_t(generated) + 1]);
            context_.computeBarrier();
        }
    }
    if (!encoder_ && options_.readback) {
        // Make the transfer visible to the CPU.
        VkBufferMemoryBarrier readback{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        readback.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        readback.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        readback.srcQueueFamilyIndex = readback.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        readback.buffer = download_.buffer;
        readback.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(cmd(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                             0, nullptr, 1, &readback, 0, nullptr);
    }
    if (queries_) vkCmdWriteTimestamp(cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries_, 1);
    if (encoder_) submitDirect(output, generated ? 1 : gap, result);
    else submit(result, generated + (displayRight ? 1 : 0));
    readTimings(result, split, firstAlone);
    again_ = generated == 1 && toDisplay && !encoder_;
    againOverlay_ = result.hudApplied;
    againEstimated_ = shareMotion_ ? 0.5f : float(lead_ + 1) / float(lead_ + 2);
    return result;
}

FramePipeline::Result FramePipeline::renderAgain(float timestep, const ImageRes& display) {
    if (!again_) throw std::logic_error("FramePipeline::renderAgain: no interval to render again");
    Result result;
    context_.beginFrame();
    queryCount_ = kFirstStageQuery;
    if (queries_) {
        vkCmdResetQueryPool(context_.cmd(), queries_, 0, options_.profile ? kQueryCapacity : kFirstStageQuery);
        vkCmdWriteTimestamp(context_.cmd(), VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries_, 0);
    }
    timed(Interpolate, [&] {
        interpolator_->synthesize(*left_, *right_, *generated_[0], againOverlay_ ? &hudNet_->overlay() : nullptr,
                                  againOverlay_ ? &hudNet_->weight() : nullptr, againEstimated_, timestep);
        context_.computeBarrier();
    });
    exportFrame(*generated_[0], 1, nullptr, &display);
    if (queries_) {
        vkCmdWriteTimestamp(context_.cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries_, 2);
        vkCmdWriteTimestamp(context_.cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries_, 1);
    }
    submit(result);
    readTimings(result);
    return result;
}

const uint8_t* FramePipeline::pixels(int slot) const {
    if (!download_.mapped) throw std::logic_error("FramePipeline::pixels: frames go to the encoder");
    return static_cast<const uint8_t*>(download_.mapped) + size_t(slot) * outputStride_;
}

void FramePipeline::setHudLooseness(float looseness) {
    if (hudNet_) hudNet_->setLooseness(looseness);
}

void FramePipeline::cut() {
    hudResetPending_ = true;
}

void FramePipeline::finishEncoding() {
    if (encoder_) encoder_->finish();
}

template <typename Record>
void FramePipeline::timed(Stage stage, Record&& record) {
    if (!options_.profile || !queries_ || queryCount_ + 2 > kQueryCapacity) {
        record();
        return;
    }
    const uint32_t start = queryCount_;
    queryCount_ += 2;
    stageForQuery_[start] = stage;
    vkCmdWriteTimestamp(context_.cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries_, start);
    record();
    vkCmdWriteTimestamp(context_.cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries_, start + 1);
}

void FramePipeline::stageUpload(const Frame& frame, const ImageRes& destination, int slot, Result& result,
                                bool toRgba) {
    const size_t offset = uploadStride_ * size_t(slot);
    const auto started = Clock::now();
    std::memcpy(static_cast<uint8_t*>(upload_.mapped) + offset, frame.data(), options_.inputBytes());
    result.stagingMs += elapsedMs(started);
    timed(Upload, [&] {
        const auto toImage = [&](const ImageRes& image, size_t planeOffset) {
            const auto region = copyRegion(image, planeOffset);
            vkCmdCopyBufferToImage(context_.cmd(), upload_.buffer, image.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        };
        if (options_.inputNv12) {
            toImage(*inputLuma_, offset);
            toImage(*inputChroma_, offset + size_t(options_.width) * options_.height);
        } else {
            toImage(destination, offset);
        }
        context_.computeBarrier();
    });
    if (!toRgba) return;
    if (options_.inputNv12) timed(InputColor, [&] { color_->toRgba(*inputLuma_, *inputChroma_, destination); });
}

void FramePipeline::copyToDisplay(const ImageRes& source, const ImageRes& display) {
    if (source.format != display.format || source.width != display.width || source.height != display.height) {
        throw std::logic_error("FramePipeline: a display target differs from the output frames");
    }
    VkImageCopy region{};
    region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {source.width, source.height, 1};
    vkCmdCopyImage(context_.cmd(), source.image, VK_IMAGE_LAYOUT_GENERAL, display.image, VK_IMAGE_LAYOUT_GENERAL, 1,
                   &region);
}

void FramePipeline::exportFrame(const ImageRes& frame, int slot, const EncoderSurface* surface,
                                const ImageRes* display, bool output) {
    const ImageRes* source = &frame;
    // The last step can write straight to the display's image, unless something else reads the frame too.
    const bool shared = output && (surface || options_.readback);
    const ImageRes* const target = shared ? nullptr : display;
    if (upscaler_) timed(Upscale, [&] { source = &upscaler_->record(*source, sharpener_ ? nullptr : target); });
    if (sharpener_) timed(Sharpen, [&] { source = &sharpener_->record(*source, target); });
    if (display && source != display) {
        context_.computeBarrier();
        copyToDisplay(*source, *display);
    }
    const size_t offset = size_t(slot) * outputStride_;
    if (!shared) {
        context_.computeBarrier();
        return;
    }
    if (options_.outputNv12) {
        timed(Convert, [&] { color_->toNv12(*source, *outputLuma_, *outputChroma_); });
        if (surface) {
            copyToEncoder(*outputLuma_, *outputChroma_, *surface);
        } else {
            timed(Readback, [&] {
                readImage(*outputLuma_, offset);
                readImage(*outputChroma_, offset + size_t(options_.outWidth) * options_.outHeight);
            });
        }
    } else {
        timed(Readback, [&] { readImage(*source, offset); });
    }
    context_.computeBarrier();
}

void FramePipeline::copyToEncoder(const ImageRes& luma, const ImageRes& chroma, const EncoderSurface& surface) {
    timed(EncoderCopy, [&] {
        VkBufferMemoryBarrier barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        barrier.buffer = surface.buffer;
        barrier.size = VK_WHOLE_SIZE;
        if (surface.recycled) {
            barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
            barrier.dstQueueFamilyIndex = context_.queueFamily();
            vkCmdPipelineBarrier(context_.cmd(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                                 nullptr, 1, &barrier, 0, nullptr);
        }
        const uint32_t pitch = encoder_->pitch();
        auto lumaRegion = copyRegion(luma, 0);
        lumaRegion.bufferRowLength = pitch;
        auto chromaRegion = copyRegion(chroma, size_t(pitch) * luma.height);
        chromaRegion.bufferRowLength = pitch / 2;
        vkCmdCopyImageToBuffer(context_.cmd(), luma.image, VK_IMAGE_LAYOUT_GENERAL, surface.buffer, 1, &lumaRegion);
        vkCmdCopyImageToBuffer(context_.cmd(), chroma.image, VK_IMAGE_LAYOUT_GENERAL, surface.buffer, 1, &chromaRegion);
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = 0;
        barrier.srcQueueFamilyIndex = context_.queueFamily();
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        vkCmdPipelineBarrier(context_.cmd(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                             nullptr, 1, &barrier, 0, nullptr);
        context_.computeBarrier();
    });
}

void FramePipeline::readImage(const ImageRes& source, size_t offset) {
    const auto region = copyRegion(source, offset);
    vkCmdCopyImageToBuffer(context_.cmd(), source.image, VK_IMAGE_LAYOUT_GENERAL, download_.buffer, 1, &region);
}

void FramePipeline::submit(Result& result, int newFrames) {
    const auto started = Clock::now();
    std::string error;
    std::function<void()> submitted;
    if (submitted_ && newFrames) submitted = [&] { submitted_(newFrames); };
    if (!context_.submitAndWait(error, submitted)) {
        throw std::runtime_error(error.empty() ? "Vulkan submit failed" : error);
    }
    result.submitWaitMs += elapsedMs(started);
}

void FramePipeline::submitDirect(std::span<const EncoderSurface> surfaces, int64_t copies, Result& result) {
    const auto started = Clock::now();
    std::array<VkSemaphore, kMaxGenerated + 1> ready{}, released{};
    std::array<VkPipelineStageFlags, kMaxGenerated + 1> waitStages{};
    uint32_t waitCount = 0;
    for (size_t i = 0; i < surfaces.size(); ++i) {
        ready[i] = surfaces[i].ready;
        if (surfaces[i].recycled) {
            released[waitCount] = surfaces[i].released;
            waitStages[waitCount++] = VK_PIPELINE_STAGE_TRANSFER_BIT;
        }
    }
    const VkCommandBuffer cmd = context_.endFrame();
    VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    info.commandBufferCount = 1;
    info.pCommandBuffers = &cmd;
    info.waitSemaphoreCount = waitCount;
    info.pWaitSemaphores = released.data();
    info.pWaitDstStageMask = waitStages.data();
    info.signalSemaphoreCount = uint32_t(surfaces.size());
    info.pSignalSemaphores = ready.data();
    checkVk(vkResetFences(context_.device(), 1, &encodeFence_), "vkResetFences");
    checkVk(vkQueueSubmit(encodeQueue_, 1, &info, encodeFence_), "vkQueueSubmit");
    encoder_->enqueue(surfaces, copies);
    checkVk(vkWaitForFences(context_.device(), 1, &encodeFence_, VK_TRUE, 10'000'000'000ull), "vkWaitForFences");
    result.submitWaitMs += elapsedMs(started);
}

void FramePipeline::readTimings(Result& result, bool split, bool pause) {
    const std::vector<uint64_t> scaled = upscaler_ ? upscaler_->takeEnds() : std::vector<uint64_t>{};
    std::array<uint64_t, kQueryCapacity> stamps{};
    const auto read = [&](uint32_t first, uint32_t count) {
        return !count || vkGetQueryPoolResults(context_.device(), queries_, first, count, sizeof(uint64_t) * count,
                                               &stamps[first], sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS;
    };
    // The pause's two are only written when there was one.
    if (!queries_ || !read(0, pause ? kFirstStageQuery : 3) || !read(kFirstStageQuery, queryCount_ - kFirstStageQuery)) return;
    // What ends with a scaling by MetalFX ends no sooner than that.
    const auto notBefore = [&](uint32_t stamp, size_t scaling) {
        if (scaling < scaled.size()) stamps[stamp] = std::max(stamps[stamp], scaled[scaling]);
    };
    if (pause) notBefore(3, 0);
    if (split) notBefore(2, scaled.size() - 2);   // the last one is the right frame's
    notBefore(1, scaled.size() - 1);
    const uint64_t mask = timestampBits_ >= 64 ? UINT64_MAX : (uint64_t(1) << timestampBits_) - 1;
    const auto duration = [&](uint32_t a, uint32_t b) {
        return double((stamps[b] - stamps[a]) & mask) * nsPerTimestamp_ / 1e6;
    };
    const double paused = pause ? duration(3, 4) : 0;   // the display may have drawn then
    result.gpuMs = duration(0, 1) - paused;
    result.firstGpuMs = split ? duration(0, 2) - paused : result.gpuMs;
    if (rifeQueries_ && rifeLabels_.size() > 1) {
        std::array<uint64_t, kRifeQueryCapacity> rife{};
        const uint32_t n = uint32_t(rifeLabels_.size());
        if (vkGetQueryPoolResults(context_.device(), rifeQueries_, 0, n, sizeof(rife), rife.data(), sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            ++rifeIntervals_;
            for (uint32_t i = 1; i < n; ++i) {
                if (std::string(rifeLabels_[i]) == "(start)") continue;
                auto& step = rifeSteps_[rifeLabels_[i]];
                step.first += double((rife[i] - rife[i - 1]) & mask) * nsPerTimestamp_ / 1e6;
                ++step.second;
            }
        }
    }
    size_t scaling = 0;
    for (uint32_t i = kFirstStageQuery; i < queryCount_; i += 2) {
        if (stageForQuery_[i] == Upscale) notBefore(i + 1, scaling++);
        result.stageMs[stageForQuery_[i]] += duration(i, i + 1);
    }
}

} // namespace framaleon
