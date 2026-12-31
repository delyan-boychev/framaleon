// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/presenter.h"

#include "percentile.h"
#include "platform.h"
#include "vk/result.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <backends/imgui_impl_vulkan.h>
#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <thread>

namespace framaleon::live {

void sleepFor(double seconds) {
    if (seconds > 0) SDL_DelayNS(Uint64(seconds * 1e9));
}

namespace {

} // namespace

Presenter::Presenter(VkContext& context, SDL_Window* window, const PresenterOptions& options, std::mutex& lock)
    : context_(context), window_(window), options_(options), lock_(lock), device_(context.device()),
      queue_(context.presentQueue()), offscreen_(!options.renderTo.empty()) {
    if (!queue_ || (!offscreen_ && !context_.surface())) {
        throw std::runtime_error("Presenter: the Vulkan context has no surface");
    }
    options_.queued = std::clamp(options_.queued, 1, 3);
    if (context_.displayTiming() && !offscreen_) {
        pastTiming_ = reinterpret_cast<PFN_vkGetPastPresentationTimingGOOGLE>(
            vkGetDeviceProcAddr(device_, "vkGetPastPresentationTimingGOOGLE"));
    }
    if (context_.presentWait() && !pastTiming_) {
        waitForPresent_ = reinterpret_cast<PFN_vkWaitForPresentKHR>(vkGetDeviceProcAddr(device_, "vkWaitForPresentKHR"));
    }
    VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = context_.presentFamily();
    checkVk(vkCreateCommandPool(device_, &poolInfo, nullptr, &pool_), "vkCreateCommandPool");
    inFlight_.resize(size_t(options_.queued) + 1);
    for (InFlight& slot : inFlight_) {
        VkCommandBufferAllocateInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        info.commandPool = pool_;
        info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        info.commandBufferCount = 1;
        checkVk(vkAllocateCommandBuffers(device_, &info, &slot.commands), "vkAllocateCommandBuffers");
        VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        checkVk(vkCreateFence(device_, &fence, nullptr, &slot.fence), "vkCreateFence");
        VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        checkVk(vkCreateSemaphore(device_, &semaphore, nullptr, &slot.acquired), "vkCreateSemaphore");
    }
    uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(context_.physical(), &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(context_.physical(), &familyCount, families.data());
    const uint32_t bits = families.at(context_.presentFamily()).timestampValidBits;
    if (bits) {
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(context_.physical(), &properties);
        nsPerTick_ = properties.limits.timestampPeriod;
        timestampMask_ = bits >= 64 ? UINT64_MAX : (uint64_t(1) << bits) - 1;
        VkQueryPoolCreateInfo query{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        query.queryType = VK_QUERY_TYPE_TIMESTAMP;
        query.queryCount = uint32_t(3 * inFlight_.size());
        checkVk(vkCreateQueryPool(device_, &query, nullptr, &queries_), "vkCreateQueryPool");
    }
    if (!options_.timingLog.empty()) {
        log_.open(options_.timingLog);
        if (!log_) throw std::runtime_error("Could not open the timing log " + options_.timingLog);
        log_ << "present_id,vblank,target_s,actual_s,missed,cpu_ms,gpu_ms,wait_ms,source,content_tick,timing,"
                "acquire_ms,gpu_copy_ms,gpu_ui_ms,target_vblank,latch_ms,overlay\n";
        log_.setf(std::ios::fixed);
    }
    stats_.presentWait = waitForPresent_ || pastTiming_;
    stats_.sharedQueue = context_.presentSharesQueue();
    if (offscreen_) {
        refreshHz_ = options_.renderRefresh;
        createOffscreen();
    }
    else createSwapchain();
    resetFit();
}

void Presenter::resetFit() {
    fit_.reset(1.0 / refreshHz_);
}

void Presenter::setRefresh(double hz) {
    if (!(hz > 0) || hz == refreshHz_) return;
    refreshHz_ = hz;
    resetFit();
}

void Presenter::setSync(Sync sync, double outputFps) {
    if (offscreen_ && !options_.renderVrr) sync = Sync::Refresh;
    if (sync == sync_ && outputFps == outputFps_) return;
    sync_ = sync;
    outputFps_ = outputFps > 0 ? outputFps : 60;
    // Keep the vblank count, restart its timing.
    lastActual_ = -1;
    resetFit();
}

void Presenter::createRenderPass(VkImageLayout finalLayout) {
    VkAttachmentDescription attachment{};
    attachment.format = format_;
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.finalLayout = finalLayout;
    VkAttachmentReference reference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &reference;
    VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    info.attachmentCount = 1;
    info.pAttachments = &attachment;
    info.subpassCount = 1;
    info.pSubpasses = &subpass;
    checkVk(vkCreateRenderPass(device_, &info, nullptr, &renderPass_), "vkCreateRenderPass");
}

void Presenter::createOffscreen() {
    format_ = VK_FORMAT_B8G8R8A8_UNORM;   // FFmpeg's bgra
    VkFormatProperties properties{};
    vkGetPhysicalDeviceFormatProperties(context_.physical(), format_, &properties);
    const VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
    if ((properties.optimalTilingFeatures & needed) != needed) {
        throw std::runtime_error("B8G8R8A8_UNORM cannot be drawn into here (off screen)");
    }
    extent_ = {options_.renderWidth, options_.renderHeight};
    createRenderPass(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    const VkDeviceSize bytes = VkDeviceSize(extent_.width) * extent_.height * 4;
    for (size_t i = 0; i < inFlight_.size(); ++i) {
        ImageRes image = context_.createImage(extent_.width, extent_.height, format_,
                                              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        if (!image.image) throw std::runtime_error("Could not create the off-screen images");
        targets_.push_back(image);
        images_.push_back(image.image);
        views_.push_back(VK_NULL_HANDLE);   // owned by targets_
        VkFramebufferCreateInfo framebuffer{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        framebuffer.renderPass = renderPass_;
        framebuffer.attachmentCount = 1;
        framebuffer.pAttachments = &image.view;
        framebuffer.width = extent_.width;
        framebuffer.height = extent_.height;
        framebuffer.layers = 1;
        VkFramebuffer made = VK_NULL_HANDLE;
        checkVk(vkCreateFramebuffer(device_, &framebuffer, nullptr, &made), "vkCreateFramebuffer");
        framebuffers_.push_back(made);
        readback_.push_back(context_.createBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true));
        if (!readback_.back().mapped) throw std::runtime_error("Could not create the off-screen readback buffers");
    }
    // FFmpeg encodes one frame per vblank.
    const double ntsc = 60000.0 / 1001.0;
    char rate[32];
    if (std::abs(refreshHz_ - ntsc) < 1e-3) std::snprintf(rate, sizeof rate, "60000/1001");
    else std::snprintf(rate, sizeof rate, "%.6g", refreshHz_);
    const std::string quoted = shellQuoted(options_.renderTo);
    const std::string command =
        "ffmpeg -hide_banner -loglevel error -y -f rawvideo -pix_fmt bgra -s " + std::to_string(extent_.width) + "x" +
        std::to_string(extent_.height) + " -framerate " + rate +
        " -i - -vf scale=out_color_matrix=bt709:out_range=tv,format=yuv420p -c:v h264_nvenc -profile:v high -preset " +
        options_.renderPreset + " -tune hq"
        " -rc constqp -qp " + std::to_string(options_.renderQp) +
        " -colorspace bt709 -color_primaries bt709 -color_trc bt709 -color_range tv -movflags +faststart " + quoted;
    stale_ = false;
    if (options_.renderTo == "none") return;   // frames for captureNext only
    encoder_.reset(openPipe(command));
    if (!encoder_) throw std::runtime_error("Could not start FFmpeg for " + options_.renderTo);
    writer_ = std::thread([this] { writerLoop(); });
    std::fprintf(stderr, "Framaleon live: rendering off screen to %s (%ux%u, %s fps, h264_nvenc QP %d)\n",
                 options_.renderTo.c_str(), extent_.width, extent_.height, rate, options_.renderQp);
    stale_ = false;
}

void Presenter::writerLoop() {
    std::vector<uint8_t> last;
    int64_t lastVblank = -1;
    for (;;) {
        std::pair<int64_t, std::vector<uint8_t>> frame;
        {
            std::unique_lock lock(writerMutex_);
            writerChanged_.wait(lock, [&] { return writerDone_ || !frames_.empty(); });
            if (frames_.empty()) return;
            frame = std::move(frames_.front());
            frames_.pop_front();
        }
        writerChanged_.notify_all();
        // Vblanks in between showed the previous frame again.
        for (int64_t v = lastVblank + 1; lastVblank >= 0 && v < frame.first; ++v) {
            std::fwrite(last.data(), 1, last.size(), encoder_.get());
            ++framesRepeated_;
            ++framesWritten_;
        }
        std::fwrite(frame.second.data(), 1, frame.second.size(), encoder_.get());
        ++framesWritten_;
        lastVblank = frame.first;
        last = std::move(frame.second);
    }
}

void Presenter::encode(InFlight& slot) {
    const size_t index = size_t(&slot - inFlight_.data());
    const BufferRes& buffer = readback_[index];
    const auto* pixels = static_cast<const uint8_t*>(buffer.mapped);
    while (!captures_.empty() && captures_.front().first < slot.presentId) {
        std::fprintf(stderr, "Framaleon live: frame %llu was not read back; no %s\n",
                     (unsigned long long)captures_.front().first, captures_.front().second.c_str());
        captures_.pop_front();
    }
    if (!captures_.empty() && captures_.front().first == slot.presentId) {
        // FFmpeg writes PNG files; anything else becomes a PPM.
        const std::string& path = captures_.front().second;
        const bool png = path.size() > 4 && path.compare(path.size() - 4, 4, ".png") == 0;
        const std::string command = "ffmpeg -hide_banner -loglevel error -y -f rawvideo -pix_fmt rgb24 -s " +
                                    std::to_string(extent_.width) + "x" + std::to_string(extent_.height) +
                                    " -i - -frames:v 1 " + shellQuoted(path);
        const std::unique_ptr<FILE, int (*)(FILE*)> file(png ? openPipe(command) : std::fopen(path.c_str(), "wb"),
                                                         png ? closePipe : std::fclose);
        if (file) {
            if (!png) std::fprintf(file.get(), "P6\n%u %u\n255\n", extent_.width, extent_.height);
            std::vector<uint8_t> rgb(size_t(extent_.width) * extent_.height * 3);
            for (size_t i = 0, n = size_t(extent_.width) * extent_.height; i < n; ++i) {
                rgb[3 * i] = pixels[4 * i + 2];
                rgb[3 * i + 1] = pixels[4 * i + 1];
                rgb[3 * i + 2] = pixels[4 * i];
            }
            std::fwrite(rgb.data(), 1, rgb.size(), file.get());
        }
        captures_.pop_front();
    }
    if (!encoder_) return;
    std::vector<uint8_t> copy(pixels, pixels + size_t(extent_.width) * extent_.height * 4);
    if (!slot.content && !videoStarted_) return;   // the start, before the first frame arrived: not in the video
    videoStarted_ = true;
    std::unique_lock lock(writerMutex_);
    // The queue absorbs encoder and disk hiccups. Only an encoder slower than real time holds the presenter back.
    const size_t limit = std::max<size_t>(8, (size_t(768) << 20) / copy.size());
    if (frames_.size() >= limit) {
        const double start = hostSeconds();
        writerChanged_.wait(lock, [&] { return frames_.size() < limit; });
        std::fprintf(stderr, "Framaleon live: the video encoder held the presenter back %.0f ms\n",
                     (hostSeconds() - start) * 1e3);
    }
    frames_.emplace_back(slot.vblank, std::move(copy));
    lock.unlock();
    writerChanged_.notify_all();
}

void Presenter::PipeCloser::operator()(FILE* pipe) const { closePipe(pipe); }

Presenter::~Presenter() {
    {
        std::lock_guard lock(lock_);
        std::unique_lock queueLock(context_.queueMutex(), std::defer_lock);
        if (context_.presentSharesQueue()) queueLock.lock();
        vkQueueWaitIdle(queue_);
    }
    // Oldest first, so the video's frames stay in order.
    for (size_t k = 0; k < inFlight_.size(); ++k) {
        InFlight& slot = inFlight_[(frameIndex_ + k) % inFlight_.size()];
        if (slot.submitted) retire(slot);
    }
    for (InFlight& slot : inFlight_) {
        vkDestroyFence(device_, slot.fence, nullptr);
        vkDestroySemaphore(device_, slot.acquired, nullptr);
    }
    flushRows(true);
    if (offscreen_) {
        {
            std::lock_guard lock(writerMutex_);
            writerDone_ = true;
        }
        writerChanged_.notify_all();
        if (writer_.joinable()) writer_.join();
        if (encoder_ && closePipe(encoder_.release()) != 0) {
            std::fprintf(stderr, "Framaleon live: FFmpeg failed writing %s\n", options_.renderTo.c_str());
        }
        std::fprintf(stderr, "Framaleon live: wrote %lld video frames (%lld repeats of a vblank without a new "
                     "frame) to %s\n", (long long)framesWritten_, (long long)framesRepeated_, options_.renderTo.c_str());
        for (VkFramebuffer framebuffer : framebuffers_) vkDestroyFramebuffer(device_, framebuffer, nullptr);
        for (ImageRes& image : targets_) context_.destroy(image);
        for (BufferRes& buffer : readback_) context_.destroy(buffer);
        framebuffers_.clear();
        views_.clear();
        images_.clear();
    }
    destroySwapchain();
    if (renderPass_) vkDestroyRenderPass(device_, renderPass_, nullptr);
    if (queries_) vkDestroyQueryPool(device_, queries_, nullptr);
    vkDestroyCommandPool(device_, pool_, nullptr);
}

void Presenter::destroySwapchain() {
    for (VkFramebuffer framebuffer : framebuffers_) vkDestroyFramebuffer(device_, framebuffer, nullptr);
    for (VkImageView view : views_) vkDestroyImageView(device_, view, nullptr);
    for (VkSemaphore semaphore : rendered_) vkDestroySemaphore(device_, semaphore, nullptr);
    framebuffers_.clear();
    views_.clear();
    rendered_.clear();
    images_.clear();
    if (swapchain_) vkDestroySwapchainKHR(device_, swapchain_, nullptr);
    swapchain_ = VK_NULL_HANDLE;
}

void Presenter::createSwapchain() {
    // Nothing may still use the old swapchain.
    {
        std::lock_guard lock(lock_);
        std::unique_lock queueLock(context_.queueMutex(), std::defer_lock);
        if (context_.presentSharesQueue()) queueLock.lock();
        vkQueueWaitIdle(queue_);
    }
    for (InFlight& slot : inFlight_) {
        if (slot.submitted) retire(slot);
    }
    // Presents of the old swapchain can no longer be waited for.
    for (uint64_t id : unshown_) {
        if (auto row = rows_.find(id); row != rows_.end()) row->second.shown = true;
    }
    unshown_.clear();
    flushRows(false);

    const VkPhysicalDevice physical = context_.physical();
    const VkSurfaceKHR surface = context_.surface();
    VkSurfaceCapabilitiesKHR caps{};
    checkVk(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps), "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    if (format_ == VK_FORMAT_UNDEFINED) {
        uint32_t count = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, nullptr);
        std::vector<VkSurfaceFormatKHR> formats(count);
        vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, formats.data());
        // The frames are already gamma-encoded, so prefer a UNORM format.
        for (const VkSurfaceFormatKHR& candidate : formats) {
            if ((candidate.format == VK_FORMAT_B8G8R8A8_UNORM || candidate.format == VK_FORMAT_R8G8B8A8_UNORM) &&
                candidate.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                format_ = candidate.format;
                break;
            }
        }
        if (format_ == VK_FORMAT_UNDEFINED) throw std::runtime_error("The window offers no 8-bit UNORM swapchain format");
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(physical, format_, &properties);
        if (!(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
            throw std::runtime_error("The swapchain format cannot be a blit destination");
        }
        createRenderPass(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    }

    int width = 0, height = 0;
    SDL_GetWindowSizeInPixels(window_, &width, &height);
    if (caps.currentExtent.width != UINT32_MAX) {
        extent_ = caps.currentExtent;
    } else {
        extent_.width = std::clamp(uint32_t(std::max(width, 1)), caps.minImageExtent.width, caps.maxImageExtent.width);
        extent_.height = std::clamp(uint32_t(std::max(height, 1)), caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    const VkSwapchainKHR old = swapchain_;
    for (VkFramebuffer framebuffer : framebuffers_) vkDestroyFramebuffer(device_, framebuffer, nullptr);
    for (VkImageView view : views_) vkDestroyImageView(device_, view, nullptr);
    for (VkSemaphore semaphore : rendered_) vkDestroySemaphore(device_, semaphore, nullptr);
    framebuffers_.clear();
    views_.clear();
    rendered_.clear();
    images_.clear();
    swapchain_ = VK_NULL_HANDLE;
    if (extent_.width == 0 || extent_.height == 0) {   // minimised
        if (old) vkDestroySwapchainKHR(device_, old, nullptr);
        return;
    }

    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    if (!options_.vsync) {
        uint32_t count = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &count, nullptr);
        std::vector<VkPresentModeKHR> modes(count);
        vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &count, modes.data());
        if (std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_IMMEDIATE_KHR) != modes.end()) {
            mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        }
    }
    // One image on screen, `queued` waiting and one being drawn.
    uint32_t images = std::max(caps.minImageCount, uint32_t(options_.queued + ahead()) + 2);
    if (caps.maxImageCount) images = std::min(images, caps.maxImageCount);
    minImageCount_ = std::max<uint32_t>(caps.minImageCount, 2);
    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = surface;
    info.minImageCount = images;
    info.imageFormat = format_;
    info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    info.imageExtent = extent_;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                            ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
    info.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                              ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                              : VkCompositeAlphaFlagBitsKHR(caps.supportedCompositeAlpha & -caps.supportedCompositeAlpha);
    info.presentMode = mode;
    info.clipped = VK_TRUE;
    info.oldSwapchain = old;
    checkVk(vkCreateSwapchainKHR(device_, &info, nullptr, &swapchain_), "vkCreateSwapchainKHR");
    if (old) vkDestroySwapchainKHR(device_, old, nullptr);

    uint32_t count = 0;
    vkGetSwapchainImagesKHR(device_, swapchain_, &count, nullptr);
    images_.resize(count);
    vkGetSwapchainImagesKHR(device_, swapchain_, &count, images_.data());
    for (VkImage image : images_) {
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = format_;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView created = VK_NULL_HANDLE;
        checkVk(vkCreateImageView(device_, &view, nullptr, &created), "vkCreateImageView");
        views_.push_back(created);
        VkFramebufferCreateInfo framebuffer{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        framebuffer.renderPass = renderPass_;
        framebuffer.attachmentCount = 1;
        framebuffer.pAttachments = &created;
        framebuffer.width = extent_.width;
        framebuffer.height = extent_.height;
        framebuffer.layers = 1;
        VkFramebuffer made = VK_NULL_HANDLE;
        checkVk(vkCreateFramebuffer(device_, &framebuffer, nullptr, &made), "vkCreateFramebuffer");
        framebuffers_.push_back(made);
        VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VkSemaphore rendered = VK_NULL_HANDLE;
        checkVk(vkCreateSemaphore(device_, &semaphore, nullptr, &rendered), "vkCreateSemaphore");
        rendered_.push_back(rendered);
    }
    candidates_ = 0;
    lastActual_ = -1;   // the next present starts the vblank count's timing again (the count carries on)
    resetFit();
    stale_ = false;
}

void Presenter::retire(InFlight& slot) {
    vkWaitForFences(device_, 1, &slot.fence, VK_TRUE, UINT64_MAX);
    vkResetFences(device_, 1, &slot.fence);
    slot.submitted = false;
    if (queries_ && slot.presentId) {
        const uint32_t first = uint32_t(3 * size_t(&slot - inFlight_.data()));
        uint64_t stamps[3] = {};
        if (vkGetQueryPoolResults(device_, queries_, first, 3, sizeof(stamps), stamps, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            const auto ms = [&](int a, int b) { return double((stamps[b] - stamps[a]) & timestampMask_) * nsPerTick_ / 1e6; };
            stats_.gpuMs = ms(0, 2);
            stats_.gpuCopyMs = ms(0, 1);
            stats_.gpuUiMs = ms(1, 2);
            if (auto row = rows_.find(slot.presentId); row != rows_.end()) {
                row->second.gpuMs = ms(0, 2);
                row->second.gpuCopyMs = ms(0, 1);
                row->second.gpuUiMs = ms(1, 2);
            }
        }
    }
    if (offscreen_ && slot.presentId) encode(slot);
    if (auto row = rows_.find(slot.presentId); row != rows_.end()) row->second.gpuKnown = true;
    flushRows(false);
}

void Presenter::shown(uint64_t id, double time, double waitMs) {
    auto found = rows_.find(id);
    if (found == rows_.end()) return;
    Row& row = found->second;
    row.shown = true;
    row.waitMs = waitMs;
    if (time < 0) return;
    row.actual = time;
    const double p = countPeriod();
    if (lastActual_ < 0) {
        row.vblank = lastVblank_ + 1;
    } else {
        const double interval = time - lastActual_;
        row.vblank = lastVblank_ + std::max<int64_t>(1, std::llround(interval / p));
        intervals_.push_back(interval);
        if (intervals_.size() > 600) intervals_.pop_front();
        history_.push_back({time, float(interval * 1e3), int(row.vblank - lastVblank_ - 1)});
        while (!history_.empty() && history_.front().time < time - 70) history_.pop_front();
    }
    lastActual_ = time;
    lastVblank_ = row.vblank;
    if (runStats_ && row.fresh) runStats_->addShown(time);
    if (!offscreen_ && sync_ == Sync::Refresh) fit_.add(row.vblank, time);
    row.missed = time > row.target + 0.5 * p;
    if (row.missed) ++stats_.missed;
    if (row.early) early_.add(row.missed, hostSeconds());
}

void Presenter::flushRows(bool all) {
    while (!rows_.empty()) {
        Row& row = rows_.begin()->second;
        if (!all && !(row.shown && row.gpuKnown)) break;
        if (log_.is_open()) {
            log_.precision(6);
            log_ << row.id << ',';
            if (row.vblank >= 0) log_ << row.vblank;
            log_ << ',' << row.target << ',';
            if (row.actual >= 0) log_ << row.actual;
            log_.precision(3);
            log_ << ',' << int(row.missed) << ',' << row.cpuMs << ',';
            if (row.gpuMs >= 0) log_ << row.gpuMs;
            log_ << ',' << row.waitMs << ',' << row.kind << ',' << row.tick << ','
                 << (offscreen_ ? "simulated" : pastTiming_ ? "display_timing" : waitForPresent_ ? "present_wait" : "acquire")
                 << ',' << row.acquireMs << ',';
            if (row.gpuCopyMs >= 0) log_ << row.gpuCopyMs;
            log_ << ',';
            if (row.gpuUiMs >= 0) log_ << row.gpuUiMs;
            log_ << ',' << row.targetVblank << ',' << row.latchMs << ',' << int(row.overlay) << '\n';
        }
        rows_.erase(rows_.begin());
    }
    if (all && log_.is_open()) log_.flush();
}

// With Sync::Frame: until just before the frame's time.
void Presenter::waitUntilDue(double desired) {
    constexpr double kLead = 0.001;
    const double now = hostSeconds(), wake = std::min(desired - kLead, now + 0.25);
    if (sync_ != Sync::Frame || !(desired > 0) || wake <= now) return;
    sleepFor(wake - now);
    waitMs_ += (hostSeconds() - now) * 1e3;
}

double Presenter::beginFrame(double desired) {
    frameStart_ = hostSeconds();
    waitMs_ = acquireMs_ = latchMs_ = 0;
    if (offscreen_) {
        InFlight& slot = inFlight_[frameIndex_];
        if (slot.submitted) retire(slot);
        const double p = period();
        if (clockStart_ < 0) clockStart_ = frameStart_ + p;
        // The frame starts once all but `queued - 1` of the earlier ones are on the simulated screen.
        while (pendingShow_.size() >= size_t(options_.queued)) {
            const auto [id, at] = pendingShow_.front();
            const double started = hostSeconds();
            sleepFor(at - started);
            const double waited = (hostSeconds() - started) * 1e3;
            waitMs_ += waited;
            pendingShow_.pop_front();
            shown(id, at, waited);
        }
        flushRows(false);
        waitUntilDue(desired);
        // The vblank after the last one taken, or the next one if that has passed.
        const double now = hostSeconds();
        targetIndex_ = std::max(assignedVblank_ + 1, int64_t(std::floor((now - clockStart_) / p)) + 1);
        target_ = sync_ == Sync::Frame && desired > 0 ? std::max(desired, now) : clockStart_ + double(targetIndex_) * p;
        if (previousTarget_ >= 0) targetVblank_ += std::max<int64_t>(1, std::llround((target_ - previousTarget_) / p));
        previousTarget_ = target_;
        return target_;
    }
    if (stale_) createSwapchain();
    InFlight& slot = inFlight_[frameIndex_];
    if (slot.submitted) retire(slot);
    // Wait until all but `queued - 1` of the earlier presents are on screen. The moment one appears is its vblank.
    if (waitForPresent_ && swapchain_) {
        while (unshown_.size() >= size_t(options_.queued)) {
            const uint64_t id = unshown_.front();
            const double started = hostSeconds();
            const VkResult result = waitForPresent_(device_, swapchain_, id, 200'000'000ull);
            const double now = hostSeconds();
            unshown_.pop_front();
            waitMs_ += (now - started) * 1e3;
            if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
                shown(id, now, (now - started) * 1e3);
            } else {
                shown(id, -1, (now - started) * 1e3);   // timed out (window hidden) or out of date
                if (result == VK_ERROR_OUT_OF_DATE_KHR) stale_ = true;
            }
        }
        flushRows(false);
    }
    if (pastTiming_) {
        waitForRoom();
        flushRows(false);
    }
    const double p = countPeriod();
    waitUntilDue(desired);
    const double now = hostSeconds();
    if (sync_ == Sync::Frame && desired > 0) {
        target_ = std::max(desired, now);
    } else if (lastActual_ >= 0) {
        // A present on the Mac cannot make the very next refresh.
        const double soonest = ahead() ? now + double(ahead()) * p + 0.0025 : now;
        const VblankTarget next = nextVblank(lastActual_, lastVblank_, int(unshown_.size()), soonest, p,
                                             sync_ == Sync::Refresh ? &fit_ : nullptr);
        target_ = next.time;
    } else {
        target_ = now + p * double(unshown_.size() + 1 + size_t(ahead()));
    }
    // Skipped vblanks are counted too.
    if (previousTarget_ >= 0) targetVblank_ += std::max<int64_t>(1, std::llround((target_ - previousTarget_) / p));
    previousTarget_ = target_;
    return target_;
}

void Presenter::endFrame(const PresentContent& content) {
    InFlight& slot = inFlight_[frameIndex_];
    uint32_t imageIndex = 0;
    VkResult result = VK_SUCCESS;
    if (offscreen_) {
        imageIndex = uint32_t(frameIndex_);
    } else if (stale_ || !swapchain_) {
        if (stale_) createSwapchain();
        return;
    }
    const double acquireStart = hostSeconds();
    if (!offscreen_) result = vkAcquireNextImageKHR(device_, swapchain_, 1'000'000'000ull, slot.acquired, VK_NULL_HANDLE,
                                            &imageIndex);
    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_TIMEOUT || result == VK_NOT_READY) {
        stale_ = result == VK_ERROR_OUT_OF_DATE_KHR;
        return;
    }
    if (result == VK_SUBOPTIMAL_KHR) stale_ = true;
    else checkVk(result, "vkAcquireNextImageKHR");
    acquireMs_ = offscreen_ ? 0 : (hostSeconds() - acquireStart) * 1e3;
    if (!waitForPresent_ && !pastTiming_ && !offscreen_) {
        // Without present wait, a free image marks the vblank.
        const double now = hostSeconds();
        if (unshown_.size() >= size_t(std::max<size_t>(images_.size(), 2) - 1)) {
            shown(unshown_.front(), now, (now - acquireStart) * 1e3);
            unshown_.pop_front();
        }
        waitMs_ += (now - acquireStart) * 1e3;
        acquireMs_ = 0;   // counted as the wait
    }

    const uint64_t id = nextId_++;
    const VkCommandBuffer cmd = slot.commands;
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &begin);
    const uint32_t query = uint32_t(3 * frameIndex_);
    if (queries_) {
        vkCmdResetQueryPool(cmd, queries_, query, 3);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries_, query);
    }
    const VkImage target = images_[imageIndex];
    VkImageMemoryBarrier toTransfer{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    toTransfer.srcAccessMask = 0;
    toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toTransfer.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    toTransfer.srcQueueFamilyIndex = toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toTransfer.image = target;
    toTransfer.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr,
                         1, &toTransfer);
    const VkClearColorValue black{{0.f, 0.f, 0.f, 1.f}};
    const VkImageSubresourceRange whole{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &whole);
    if (content.image && content.image->image) {
        // Letterbox at the frame's aspect ratio.
        const ImageRes& frame = *content.image;
        const auto [x, y, w, h] = letterbox(frame.width, frame.height, extent_.width, extent_.height);
        VkMemoryBarrier cleared{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        cleared.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        cleared.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        VkPipelineStageFlags after = VK_PIPELINE_STAGE_TRANSFER_BIT;
        if (content.unfinished) {
            after |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            cleared.srcAccessMask |= VK_ACCESS_SHADER_WRITE_BIT;
            cleared.dstAccessMask |= VK_ACCESS_TRANSFER_READ_BIT;
        }
        vkCmdPipelineBarrier(cmd, after, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &cleared, 0, nullptr, 0, nullptr);
        VkImageBlit blit{};
        blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {int32_t(frame.width), int32_t(frame.height), 1};
        blit.dstOffsets[0] = {x, y, 0};
        blit.dstOffsets[1] = {x + w, y + h, 1};
        const bool exact = w == int32_t(frame.width) && h == int32_t(frame.height);
        vkCmdBlitImage(cmd, frame.image, VK_IMAGE_LAYOUT_GENERAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                       &blit, exact ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    }
    // Skip the render pass when there is no overlay.
    ImDrawData* const draw = ImGui::GetDrawData();
    const bool overlay = draw && draw->TotalVtxCount > 0;
    VkImageMemoryBarrier toColor = toTransfer;
    toColor.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toColor.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    if (overlay) {
        toColor.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        toColor.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &toColor);
    } else if (offscreen_) {
        toColor.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        toColor.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &toColor);
    } else {
        toColor.dstAccessMask = 0;
        toColor.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &toColor);
    }
    if (queries_) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, queries_, query + 1);
    VkRenderPassBeginInfo pass{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    pass.renderPass = renderPass_;
    pass.framebuffer = framebuffers_[imageIndex];
    pass.renderArea.extent = extent_;

    std::lock_guard lock(lock_);
    std::unique_lock queueLock(context_.queueMutex(), std::defer_lock);
    if (context_.presentSharesQueue()) queueLock.lock();
    if (overlay) {
        vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
        // ImGui also uploads changed textures here.
        ImGui_ImplVulkan_RenderDrawData(draw, cmd);
        vkCmdEndRenderPass(cmd);
    }
    if (offscreen_ && (encoder_ || (!captures_.empty() && captures_.back().first == id))) {
        // The slot's fence covers this copy.
        if (overlay) {
            VkMemoryBarrier drawn{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            drawn.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            drawn.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                 1, &drawn, 0, nullptr, 0, nullptr);
        }
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {extent_.width, extent_.height, 1};
        vkCmdCopyImageToBuffer(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback_[imageIndex].buffer, 1, &copy);
        VkMemoryBarrier toHost{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        toHost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &toHost, 0, nullptr,
                             0, nullptr);
    }
    if (queries_) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries_, query + 2);
    checkVk(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");

    const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    if (!offscreen_) {
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &slot.acquired;
        submit.pWaitDstStageMask = &waitStage;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &rendered_[imageIndex];
    }
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    drawnAt_ = hostSeconds();
    drawnFor_ = target_;
    checkVk(vkQueueSubmit(queue_, 1, &submit, slot.fence), "vkQueueSubmit");
    slot.submitted = true;
    slot.presentId = id;
    if (offscreen_) {
        // Submitted after its vblank, so it shows at the next one.
        const double now = hostSeconds(), p = period();
        int64_t vblank = targetIndex_;
        if (now > clockStart_ + double(vblank) * p) vblank = int64_t(std::floor((now - clockStart_) / p)) + 1;
        slot.vblank = assignedVblank_ = vblank;
        slot.content = content.image && content.image->image;
        const bool follows = options_.renderVrr.value_or(false) && sync_ == Sync::Frame;
        pendingShow_.emplace_back(id, follows ? std::max(now, target_) : clockStart_ + double(vblank) * p);
        queueLock = {};
        const double presented = hostSeconds();
        Row row;
        row.id = id;
        row.target = target_;
        row.cpuMs = (presented - frameStart_) * 1e3 - waitMs_ - latchMs_;
        row.latchMs = latchMs_;
        row.overlay = overlay;
        row.targetVblank = targetVblank_;
        row.kind = content.kind;
        row.tick = content.tick;
        row.fresh = content.fresh;
        rows_[id] = row;
        stats_.waitMs = waitMs_;
        stats_.targetVblank = targetVblank_;
        stats_.skipped = targetVblank_ - stats_.presents;
        stats_.cpuMs = row.cpuMs;
        ++stats_.presents;
        frameIndex_ = (frameIndex_ + 1) % inFlight_.size();
        return;
    }

    VkPresentIdKHR presentId{VK_STRUCTURE_TYPE_PRESENT_ID_KHR};
    presentId.swapchainCount = 1;
    presentId.pPresentIds = &id;
    VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    if (context_.presentId()) present.pNext = &presentId;
    const VkPresentTimeGOOGLE timed{uint32_t(id), 0};   // as soon as possible
    VkPresentTimesInfoGOOGLE times{VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE, present.pNext, 1, &timed};
    if (pastTiming_) present.pNext = &times;
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &rendered_[imageIndex];
    present.swapchainCount = 1;
    present.pSwapchains = &swapchain_;
    present.pImageIndices = &imageIndex;
    const double handedOver = hostSeconds();
    result = vkQueuePresentKHR(queue_, &present);
    queueLock = {};
    const double presented = hostSeconds();

    Row row;
    row.id = id;
    row.target = row.expected = target_;
    row.handedOver = handedOver;
    row.cpuMs = (presented - frameStart_) * 1e3 - waitMs_ - acquireMs_ - latchMs_;
    row.latchMs = latchMs_;
    row.overlay = overlay;
    row.acquireMs = acquireMs_;
    row.targetVblank = targetVblank_;
    stats_.acquireMs = acquireMs_;
    stats_.waitMs = waitMs_;
    stats_.targetVblank = targetVblank_;
    stats_.skipped = targetVblank_ - stats_.presents;
    row.kind = content.kind;
    row.tick = content.tick;
    row.fresh = content.fresh;
    row.early = content.early;
    rows_[id] = row;
    stats_.cpuMs = row.cpuMs;
    ++stats_.presents;
    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR) stale_ = true;
    else checkVk(result, "vkQueuePresentKHR");
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        rows_[id].shown = true;   // never shown
    } else {
        unshown_.push_back(id);
    }
    frameIndex_ = (frameIndex_ + 1) % inFlight_.size();
}

std::vector<PresentSample> Presenter::history(double seconds) const {
    std::vector<PresentSample> recent;
    if (history_.empty()) return recent;
    const double from = history_.back().time - seconds;
    for (auto it = history_.rbegin(); it != history_.rend() && it->time >= from; ++it) recent.push_back(*it);
    return {recent.rbegin(), recent.rend()};
}

PresentStats Presenter::stats() const {
    PresentStats stats = stats_;
    stats.refreshHz = refreshHz_;
    stats.sync = sync_;
    stats.outputFps = outputFps_;
    if (fit_.valid() && fit_.count() >= 30) stats.fittedHz = 1.0 / fit_.period();
    std::vector<double> recent(intervals_.begin(), intervals_.end());
    if (!recent.empty()) {
        stats.intervalP50 = percentile(recent, 0.5) * 1e3;
        if (stats.intervalP50 > 0) stats.measuredHz = 1e3 / stats.intervalP50;
        stats.intervalP99 = percentile(recent, 0.99) * 1e3;
    }
    return stats;
}

} // namespace framaleon::live
