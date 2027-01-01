// SPDX-License-Identifier: GPL-3.0-or-later
// The Vulkan device: queues, memory, images, compute pipelines and the frame's command buffer.
// Approach informed by VeyAmux's Vulkan context (https://github.com/8BiTw0LF/VeyAmux, commit 5294e54c); no code copied.
#pragma once
#include "vk/device_choice.h"

#include <vulkan/vulkan.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace framaleon {

// What sharing memory with CUDA needs.
#ifdef _WIN32
inline constexpr const char* kSharedMemoryExtension = "VK_KHR_external_memory_win32";
inline constexpr const char* kSharedSemaphoreExtension = "VK_KHR_external_semaphore_win32";
#else
inline constexpr const char* kSharedMemoryExtension = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
inline constexpr const char* kSharedSemaphoreExtension = VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME;
#endif

// Workgroups needed to cover `size` items with `local` items each.
constexpr uint32_t groupsFor(uint32_t size, uint32_t local) { return (size + local - 1) / local; }

// Makes the instance list MoltenVK's devices too, when the loader knows the portability extension.
void enumeratePortability(VkInstanceCreateInfo& info, std::vector<const char*>& extensions);
// Whether every pass can run on the device.
bool deviceUsable(VkPhysicalDevice device);
// Whether the device calculates in FP16 itself (shaderFloat16). Older cards, such as NVIDIA's GTX 10 series, do not.
bool nativeHalf(VkPhysicalDevice device);
// What chooseCard needs to know about the devices.
std::vector<GpuCard> readCards(const std::vector<VkPhysicalDevice>& devices);
// Fills in FRAMALEON_GPU (framaleon.py's --gpu) and the variables for tests.
GpuWish withEnvironment(GpuWish wish);

// Extra setup for an on-screen app. The defaults give a headless context.
struct ContextOptions {
    // Required by the window system (SDL_Vulkan_GetInstanceExtensions).
    std::vector<std::string> instanceExtensions;
    // Creates the window surface. When set, the device must be able to present to it. The context owns the surface.
    std::function<VkSurfaceKHR(VkInstance)> createSurface;
    // Separate uses a second queue of the compute family when it has one; Shared presents on the compute queue.
    enum class PresentQueue { Separate, Shared } presentQueue = PresentQueue::Separate;
    // Create the presenter's queue without a surface, for off-screen rendering (--render-to).
    bool offscreenPresenter = false;
    GpuWish gpu;
};

struct BufferRes {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    VkDeviceSize size = 0;
};

struct ImageRes {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkImageView srgbView = VK_NULL_HANDLE;   // RGBA8 images made with an sRGB view: sampling decodes to linear light
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0, depth = 1;
    uint64_t id = 0;   // unique for the life of the process: names the image in cached descriptor sets
};

// An sRGB view of the same image. Throws when it was created without one.
ImageRes srgbAlias(const ImageRes& image);

class VkContext {
public:
    VkContext() = default;
    ~VkContext();
    VkContext(const VkContext&) = delete;
    VkContext& operator=(const VkContext&) = delete;

    bool init(std::string& error) { return init(ContextOptions{}, error); }
    bool init(const ContextOptions& options, std::string& error);
    bool ok() const { return device_ != VK_NULL_HANDLE; }

    const std::string& deviceName() const { return deviceName_; }
    bool isSoftware() const { return software_; }
    // The cards of this computer, and whether the saved one was not among them.
    const GpuMenu& gpus() const { return gpus_; }
    bool savedGpuMissing() const { return savedGpuMissing_; }
    bool subgroupSizeControl() const { return subgroupSizeControl_; }
    bool computeFullSubgroups() const { return computeFullSubgroups_; }
    bool halfMaths() const { return halfMaths_; }   // nativeHalf of the device
    // File-descriptor export of memory and semaphores, for direct NVENC.
    bool externalMemory() const { return externalMemory_; }
    VkInstance instance() const { return instance_; }
    VkDevice device() const { return device_; }
    VkPhysicalDevice physical() const { return physical_; }
    VkQueue queue() const { return queue_; }
    uint32_t queueFamily() const { return family_; }
    // Valid only with ContextOptions::createSurface.
    VkSurfaceKHR surface() const { return surface_; }
    VkQueue presentQueue() const { return presentQueue_; }
    uint32_t presentFamily() const { return presentFamily_; }
    bool presentSharesQueue() const { return presentQueue_ == queue_; }
    bool presentId() const { return presentId_; }
    bool presentWait() const { return presentWait_; }
    // VK_GOOGLE_display_timing, only on MoltenVK: its present wait returns when the GPU is done, not when it shows.
    bool displayTiming() const { return displayTiming_; }
    // VK_EXT_metal_objects: Metal can use this context's images and queue (MetalFX).
    bool metalObjects() const { return metalObjects_; }
    // Hold this around every vkQueueSubmit on queue().
    std::mutex& queueMutex() const { return queueMutex_; }
    // An image written by the compute queue and read by the present queue.
    ImageRes createSharedImage(uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage);
    // The frame's command buffer, valid between beginFrame and submitAndWait or endFrame. splitFrame changes it.
    VkCommandBuffer cmd() const { return frame_; }
    // Clamp-to-edge samplers.
    VkSampler sampler(bool linear) const { return linear ? linearSampler_ : nearestSampler_; }

    // Host-visible and mapped. hostCachedReadback prefers cached memory for CPU reads.
    BufferRes createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool hostCachedReadback);
    // Device-local, not mapped.
    BufferRes createDeviceBuffer(VkDeviceSize size, VkBufferUsageFlags usage);
    void destroy(BufferRes& buffer);
    // The image is in GENERAL layout by its first use. It is 3D when `volume` is set or depth > 1.
    // Returns an empty ImageRes when allocation fails.
    ImageRes createImage(uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage, uint32_t depth = 1,
                         bool volume = false, bool srgbView = false);
    void destroy(ImageRes& image);
    // Upload through a staging buffer and wait. Image rows are tightly packed.
    bool uploadImage(const ImageRes& image, const void* data, uint32_t rowBytes);
    bool uploadBuffer(const BufferRes& buffer, const void* data, VkDeviceSize bytes, VkDeviceSize offset = 0);

    VkPipeline createComputePipeline(const std::vector<uint32_t>& spirv, VkPipelineLayout layout, std::string& error,
                                     const VkSpecializationInfo* specialization = nullptr,
                                     VkPipelineShaderStageCreateFlags stageFlags = 0, const void* stageNext = nullptr);
    void destroy(VkPipeline pipeline);

    void beginFrame();
    VkCommandBuffer endFrame();
    // Submits the frame's commands so far without waiting. The frame goes on in another command buffer, and Metal's
    // work can go in between.
    bool splitFrame();
    // submitted: called when the GPU has the work, before waiting for it.
    bool submitAndWait(std::string& error, const std::function<void()>& submitted = {});
    // Makes earlier compute and transfer writes visible to later compute and transfer work.
    void computeBarrier();
    // A separate command buffer. endOneShot submits it and waits. Only one can be open.
    VkCommandBuffer beginOneShot();
    bool endOneShot(VkCommandBuffer commands);

    // Current and peak device-local memory. The direct encoder's own allocations are not counted.
    VkDeviceSize deviceBytes() const;
    VkDeviceSize peakDeviceBytes() const;

private:
    bool pickDevice(const ContextOptions& options, std::string& error);
    bool createDevice(const ContextOptions& options, std::string& error);
    ImageRes makeImage(uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage, uint32_t depth,
                       bool volume, bool srgbView, bool shared);
    uint32_t memoryType(uint32_t allowed, VkMemoryPropertyFlags wanted) const;
    // Prefers memory with the `wanted` properties, then `fallback`.
    VkDeviceMemory allocate(const VkMemoryRequirements& requirements, VkMemoryPropertyFlags wanted,
                            VkMemoryPropertyFlags fallback);
    void free(VkDeviceMemory memory);
    void begin(VkCommandBuffer commands);
    bool submit(VkCommandBuffer commands, VkFence fence, uint64_t timeoutNs,
                const std::function<void()>& submitted = {});
    bool enqueue(VkCommandBuffer commands, VkFence fence);
    void layOut(VkCommandBuffer commands, const VkImage* images, uint32_t count);
    bool staged(const void* data, VkDeviceSize bytes, const std::function<void(VkCommandBuffer, VkBuffer)>& copy);

    VkInstance instance_ = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT messenger_ = VK_NULL_HANDLE;   // FRAMALEON_VK_VALIDATION only
    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory_{};
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    uint32_t family_ = 0;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkQueue presentQueue_ = VK_NULL_HANDLE;
    bool offscreen_ = false;   // the presenter's queue without a surface
    uint32_t presentFamily_ = 0, presentIndex_ = 0;
    bool presentId_ = false, presentWait_ = false, displayTiming_ = false;
    mutable std::mutex queueMutex_;
    VkCommandPool commandPool_ = VK_NULL_HANDLE;
    static constexpr uint32_t kFrameParts = 8;
    VkCommandBuffer frameParts_[kFrameParts] = {};
    uint32_t framePart_ = 0;
    VkCommandBuffer frame_ = VK_NULL_HANDLE, oneShot_ = VK_NULL_HANDLE;
    VkFence frameFence_ = VK_NULL_HANDLE, oneShotFence_ = VK_NULL_HANDLE;
    bool frameOpen_ = false, oneShotOpen_ = false;   // being recorded
    std::vector<VkImage> unlaid_;                    // new images whose layout change is not recorded yet
    VkSampler nearestSampler_ = VK_NULL_HANDLE, linearSampler_ = VK_NULL_HANDLE;
    std::string deviceName_;
    bool software_ = false, savedGpuMissing_ = false;
    GpuMenu gpus_;
    bool subgroupSizeControl_ = false, computeFullSubgroups_ = false, halfMaths_ = false;
    bool externalMemory_ = false, metalObjects_ = false;
    mutable std::mutex allocationMutex_;
    std::unordered_map<VkDeviceMemory, VkDeviceSize> deviceLocal_;
    VkDeviceSize deviceBytes_ = 0, peakDeviceBytes_ = 0;
};

} // namespace framaleon
