// SPDX-License-Identifier: GPL-3.0-or-later
#define VK_USE_PLATFORM_METAL_EXT
#include "post/metalfx.h"

#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>

#include <stdexcept>
#include <unordered_map>

namespace framaleon {

namespace {
void copy(VkCommandBuffer cmd, const ImageRes& from, const ImageRes& to) {
    VkImageCopy whole{};
    whole.srcSubresource = whole.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    whole.extent = {from.width, from.height, 1};
    vkCmdCopyImage(cmd, from.image, VK_IMAGE_LAYOUT_GENERAL, to.image, VK_IMAGE_LAYOUT_GENERAL, 1, &whole);
}
} // namespace

// Metal does not see MoltenVK's fences, but it orders the images that a copy or the scaler uses directly. So the scaler
// works on its own images, with copies around it, in Vulkan's queue. Never use a semaphore here: MoltenVK would then
// hand a frame to macOS only when it is finished, too late for the early hand-over (Engine::setHandOver).
struct MetalFx::State {
    VkContext& context;
    PFN_vkExportMetalObjectsEXT exportObjects = nullptr;
    id<MTLCommandQueue> queue;                               // Vulkan's
    id scaler;                                               // MTLFXSpatialScaler
    std::vector<id<MTLCommandBuffer>> runs;                  // since the last takeEnds
    double nsPerTimestamp = 1;
    Image input, output;                                     // output: made when needed
    std::unordered_map<uint64_t, id<MTLTexture>> textures;   // by ImageRes::id

    explicit State(VkContext& owner) : context(owner) {}

    template <typename Info>
    void read(Info& info) const {
        VkExportMetalObjectsInfoEXT objects{VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECTS_INFO_EXT};
        objects.pNext = &info;
        exportObjects(context.device(), &objects);
    }

    id<MTLTexture> texture(const ImageRes& image) {
        id<MTLTexture> __strong& known = textures[image.id];
        if (known) return known;
        VkExportMetalTextureInfoEXT info{VK_STRUCTURE_TYPE_EXPORT_METAL_TEXTURE_INFO_EXT};
        info.image = image.image;
        info.plane = VK_IMAGE_ASPECT_COLOR_BIT;
        read(info);
        if (!info.mtlTexture) throw std::runtime_error("MetalFX: no Metal texture for a Vulkan image");
        return known = info.mtlTexture;
    }
};

MetalFx::MetalFx(VkContext& context, uint32_t inWidth, uint32_t inHeight, uint32_t outWidth, uint32_t outHeight)
    : state_(std::make_unique<State>(context)) {
    if (context.metalObjects()) {
        state_->exportObjects = reinterpret_cast<PFN_vkExportMetalObjectsEXT>(
            vkGetDeviceProcAddr(context.device(), "vkExportMetalObjectsEXT"));
    }
    if (!state_->exportObjects) throw std::runtime_error("MetalFX needs a MoltenVK with VK_EXT_metal_objects");
    VkExportMetalDeviceInfoEXT info{VK_STRUCTURE_TYPE_EXPORT_METAL_DEVICE_INFO_EXT};
    state_->read(info);
    const id<MTLDevice> device = info.mtlDevice;
    if (@available(macOS 13.0, *)) {
        MTLFXSpatialScalerDescriptor* const wanted = [MTLFXSpatialScalerDescriptor new];
        wanted.inputWidth = inWidth;
        wanted.inputHeight = inHeight;
        wanted.outputWidth = outWidth;
        wanted.outputHeight = outHeight;
        wanted.colorTextureFormat = wanted.outputTextureFormat = MTLPixelFormatRGBA8Unorm;
        wanted.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;
        if (device && [MTLFXSpatialScalerDescriptor supportsDevice:device]) {
            state_->scaler = [wanted newSpatialScalerWithDevice:device];
        }
    }
    VkExportMetalCommandQueueInfoEXT vulkans{VK_STRUCTURE_TYPE_EXPORT_METAL_COMMAND_QUEUE_INFO_EXT};
    vulkans.queue = context.queue();
    state_->read(vulkans);
    state_->queue = vulkans.mtlCommandQueue;
    if (!state_->scaler || !state_->queue) throw std::runtime_error("This Mac has no MetalFX upscaling");
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(context.physical(), &properties);
    state_->nsPerTimestamp = properties.limits.timestampPeriod;
    state_->input = Image(context, inWidth, inHeight, VK_FORMAT_R8G8B8A8_UNORM);
}

MetalFx::~MetalFx() = default;

void MetalFx::run(const ImageRes& input, const ImageRes& output) {
    if (!state_->output) state_->output = Image::drawable(state_->context, output.width, output.height);
    scale(input, *state_->output);
    copy(state_->context.cmd(), *state_->output, output);
}

void MetalFx::runToDisplay(const ImageRes& input, const ImageRes& output) { scale(input, output); }

void MetalFx::scale(const ImageRes& input, const ImageRes& output) {
    copy(state_->context.cmd(), input, *state_->input);
    if (!state_->context.splitFrame()) throw std::runtime_error("Vulkan submit failed");
    if (@available(macOS 13.0, *)) @autoreleasepool {
        const id<MTLFXSpatialScaler> scaler = state_->scaler;
        scaler.colorTexture = state_->texture(*state_->input);
        scaler.outputTexture = state_->texture(output);
        const id<MTLCommandBuffer> commands = [state_->queue commandBuffer];
        [scaler encodeToCommandBuffer:commands];
        [commands commit];
        state_->runs.push_back(commands);
    }
}

std::vector<uint64_t> MetalFx::takeEnds() {
    std::vector<uint64_t> ends;
    if (state_->runs.empty()) return ends;
    // Metal tells the end in the computer's time. Both clocks, read at the same moment, turn it into the GPU's.
    MTLTimestamp host = 0, gpu = 0;
    [state_->queue.device sampleTimestamps:&host gpuTimestamp:&gpu];
    for (const id<MTLCommandBuffer>& run : state_->runs) {
        [run waitUntilCompleted];   // already so: the frame's last commands came after it
        const double ago = double(host) - run.GPUEndTime * 1e9;
        ends.push_back(run.GPUEndTime > 0 ? gpu - uint64_t(int64_t(ago / state_->nsPerTimestamp)) : 0);
    }
    state_->runs.clear();
    return ends;
}

} // namespace framaleon
