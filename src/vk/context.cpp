// SPDX-License-Identifier: GPL-3.0-or-later
// Approach informed by VeyAmux's Vulkan context (https://github.com/8BiTw0LF/VeyAmux, commit 5294e54c); no code copied.
#ifdef __APPLE__
#define VK_USE_PLATFORM_METAL_EXT
#endif
#include "vk/context.h"

#include "platform.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace framaleon {

namespace {

std::atomic<uint64_t> nextImageId{1};

bool failed(std::string& error, const char* what, VkResult result) {
    error = std::string(what) + " failed: VkResult " + std::to_string(int(result));
    return false;
}

std::vector<VkExtensionProperties> deviceExtensions(VkPhysicalDevice physical) {
    uint32_t count = 0;
    vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> list(count);
    vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, list.data());
    return list;
}

bool listed(const std::vector<VkExtensionProperties>& list, const char* name) {
    for (const VkExtensionProperties& extension : list) {
        if (std::strcmp(extension.extensionName, name) == 0) return true;
    }
    return false;
}

VkFormat srgbFormatOf(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB;
    case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;
    default: return VK_FORMAT_UNDEFINED;
    }
}

// FRAMALEON_VK_VALIDATION=<prefix> enables the Khronos validation layer and logs to <prefix>-<pid>.log.
// Never stdout: that is the worker's frame pipe.
std::mutex validationMutex;
std::unique_ptr<FILE, int (*)(FILE*)> validationLog(nullptr, std::fclose);

VKAPI_ATTR VkBool32 VKAPI_CALL logValidation(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                             VkDebugUtilsMessageTypeFlagsEXT types,
                                             const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
    std::lock_guard lock(validationMutex);
    if (!validationLog) return VK_FALSE;
    const char* level = severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT     ? "ERROR"
                        : severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT ? "WARNING"
                                                                                      : "INFO";
    const char* kind = (types & VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT) ? "performance"
                       : (types & VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT) ? "validation"
                                                                                  : "general";
    std::fprintf(validationLog.get(), "%s %s [%s] %s\n\n", level, kind, data->pMessageIdName ? data->pMessageIdName : "-",
                 data->pMessage ? data->pMessage : "");
    std::fflush(validationLog.get());
    return VK_FALSE;
}

bool instanceLayerPresent(const char* name) {
    uint32_t count = 0;
    vkEnumerateInstanceLayerProperties(&count, nullptr);
    std::vector<VkLayerProperties> layers(count);
    vkEnumerateInstanceLayerProperties(&count, layers.data());
    for (const VkLayerProperties& layer : layers) {
        if (std::strcmp(layer.layerName, name) == 0) return true;
    }
    return false;
}

} // namespace

void enumeratePortability(VkInstanceCreateInfo& info, std::vector<const char*>& extensions) {
    uint32_t count = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> available(count);
    vkEnumerateInstanceExtensionProperties(nullptr, &count, available.data());
    if (!listed(available, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) return;
    extensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
    info.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
}

bool deviceUsable(VkPhysicalDevice device) {
    VkPhysicalDeviceFeatures features{};
    vkGetPhysicalDeviceFeatures(device, &features);
    return features.shaderStorageImageWriteWithoutFormat == VK_TRUE;
}

bool nativeHalf(VkPhysicalDevice device) {
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(device, &properties);
    if (properties.apiVersion < VK_API_VERSION_1_1 ||
        (properties.apiVersion < VK_API_VERSION_1_2 &&
         !listed(deviceExtensions(device), VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME))) {
        return false;
    }
    VkPhysicalDeviceShaderFloat16Int8Features half{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    features.pNext = &half;
    vkGetPhysicalDeviceFeatures2(device, &features);
    return half.shaderFloat16 == VK_TRUE;
}

std::vector<GpuCard> readCards(const std::vector<VkPhysicalDevice>& devices) {
    std::vector<GpuCard> cards;
    for (VkPhysicalDevice device : devices) {
        VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        vkGetPhysicalDeviceProperties(device, &properties.properties);
        if (properties.properties.apiVersion >= VK_API_VERSION_1_1) {
            properties.pNext = &id;
            vkGetPhysicalDeviceProperties2(device, &properties);
        }
        GpuCard card;
        card.name = properties.properties.deviceName;
        if (std::any_of(std::begin(id.deviceUUID), std::end(id.deviceUUID), [](uint8_t byte) { return byte != 0; })) {
            for (const uint8_t byte : id.deviceUUID) {
                card.uuid += "0123456789abcdef"[byte >> 4];
                card.uuid += "0123456789abcdef"[byte & 15];
            }
        }
        switch (properties.properties.deviceType) {
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: card.type = GpuCard::Type::Separate; break;
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: card.type = GpuCard::Type::BuiltIn; break;
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: card.type = GpuCard::Type::Virtual; break;
        default: card.type = GpuCard::Type::Other; break;
        }
        card.software = properties.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
        card.usable = deviceUsable(device);
        cards.push_back(card);
    }
    return cards;
}

GpuWish withEnvironment(GpuWish wish) {
    const char* const given = std::getenv("FRAMALEON_GPU");
    if (given && wish.given.empty()) wish.given = given;
    if (const char* const forced = std::getenv("FRAMALEON_VK_DEVICE")) wish.forced = std::atoi(forced);
    const char* const software = std::getenv("FRAMALEON_ALLOW_SOFTWARE");
    wish.allowSoftware = software && std::string(software) == "1";
    return wish;
}

ImageRes srgbAlias(const ImageRes& image) {
    if (!image.srgbView) throw std::logic_error("srgbAlias: the image has no sRGB view");
    ImageRes alias = image;
    alias.view = image.srgbView;
    alias.id = image.id | (uint64_t(1) << 63);   // a view of its own in descriptor-set caches
    return alias;
}

VkContext::~VkContext() {
    if (device_) {
        vkDeviceWaitIdle(device_);
        for (VkSampler sampler : {nearestSampler_, linearSampler_}) {
            if (sampler) vkDestroySampler(device_, sampler, nullptr);
        }
        for (VkFence fence : {frameFence_, oneShotFence_}) {
            if (fence) vkDestroyFence(device_, fence, nullptr);
        }
        if (commandPool_) vkDestroyCommandPool(device_, commandPool_, nullptr);   // frees its command buffers
        vkDestroyDevice(device_, nullptr);
    }
    if (surface_) vkDestroySurfaceKHR(instance_, surface_, nullptr);
    if (messenger_) {
        if (auto destroyMessenger = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
                vkGetInstanceProcAddr(instance_, "vkDestroyDebugUtilsMessengerEXT"))) {
            destroyMessenger(instance_, messenger_, nullptr);
        }
    }
    if (instance_) vkDestroyInstance(instance_, nullptr);
}

bool VkContext::init(const ContextOptions& options, std::string& error) {
    VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application.pApplicationName = "Framaleon";
    application.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo instanceInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    instanceInfo.pApplicationInfo = &application;
    const char* validationPrefix = std::getenv("FRAMALEON_VK_VALIDATION");
    const char* validationLayer = "VK_LAYER_KHRONOS_validation";
    const bool validate = validationPrefix && *validationPrefix && instanceLayerPresent(validationLayer);
    VkDebugUtilsMessengerCreateInfoEXT messengerInfo{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    if (validate) {
        {
            std::lock_guard lock(validationMutex);
            if (!validationLog) {
                const std::string path = std::string(validationPrefix) + "-" + std::to_string(processId()) + ".log";
                validationLog.reset(std::fopen(path.c_str(), "a"));
            }
        }
        messengerInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                                        VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        messengerInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                                    VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                                    VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        messengerInfo.pfnUserCallback = logValidation;
        instanceInfo.enabledLayerCount = 1;
        instanceInfo.ppEnabledLayerNames = &validationLayer;
        instanceInfo.pNext = &messengerInfo;   // also covers vkCreateInstance and vkDestroyInstance
    }
    std::vector<const char*> instanceExtensions;
    if (validate) instanceExtensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    if (options.createSurface) {
        for (const std::string& name : options.instanceExtensions) instanceExtensions.push_back(name.c_str());
    }
    enumeratePortability(instanceInfo, instanceExtensions);
    instanceInfo.enabledExtensionCount = uint32_t(instanceExtensions.size());
    instanceInfo.ppEnabledExtensionNames = instanceExtensions.data();
    if (const VkResult result = vkCreateInstance(&instanceInfo, nullptr, &instance_); result != VK_SUCCESS) {
        instance_ = VK_NULL_HANDLE;
        if (result != VK_ERROR_INCOMPATIBLE_DRIVER) return failed(error, "vkCreateInstance", result);
        error = kNoGraphicsCard;   // no driver is installed
        return false;
    }
    if (validate) {
        if (auto createMessenger = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
                vkGetInstanceProcAddr(instance_, "vkCreateDebugUtilsMessengerEXT"))) {
            createMessenger(instance_, &messengerInfo, nullptr, &messenger_);
        }
    }
    if (options.createSurface) {
        surface_ = options.createSurface(instance_);
        if (!surface_) {
            error = "Could not create the window's Vulkan surface";
            return false;
        }
    }
    if (!pickDevice(options, error) || !createDevice(options, error)) return false;

    VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = family_;
    if (const VkResult result = vkCreateCommandPool(device_, &poolInfo, nullptr, &commandPool_); result != VK_SUCCESS) {
        return failed(error, "vkCreateCommandPool", result);
    }
    VkCommandBuffer buffers[kFrameParts + 1] = {};
    VkCommandBufferAllocateInfo bufferInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    bufferInfo.commandPool = commandPool_;
    bufferInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    bufferInfo.commandBufferCount = kFrameParts + 1;
    if (const VkResult result = vkAllocateCommandBuffers(device_, &bufferInfo, buffers); result != VK_SUCCESS) {
        return failed(error, "vkAllocateCommandBuffers", result);
    }
    std::copy_n(buffers, kFrameParts, frameParts_);
    frame_ = frameParts_[0];
    oneShot_ = buffers[kFrameParts];
    const VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    for (VkFence* fence : {&frameFence_, &oneShotFence_}) {
        if (const VkResult result = vkCreateFence(device_, &fenceInfo, nullptr, fence); result != VK_SUCCESS) {
            return failed(error, "vkCreateFence", result);
        }
    }
    for (const bool linear : {false, true}) {
        VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        info.magFilter = info.minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        info.addressModeU = info.addressModeV = info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        VkSampler& sampler = linear ? linearSampler_ : nearestSampler_;
        if (const VkResult result = vkCreateSampler(device_, &info, nullptr, &sampler); result != VK_SUCCESS) {
            return failed(error, "vkCreateSampler", result);
        }
    }
    return true;
}

namespace {
std::vector<VkQueueFamilyProperties> queueFamilies(VkPhysicalDevice physical) {
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
    return families;
}

bool isMoltenVk(VkPhysicalDevice device) {
    VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    properties.pNext = &driver;
    vkGetPhysicalDeviceProperties2(device, &properties);
    return driver.driverID == VK_DRIVER_ID_MOLTENVK;
}

// The presenter blits and draws, so its family needs graphics as well as present support.
bool presents(VkPhysicalDevice physical, uint32_t family, const VkQueueFamilyProperties& properties,
              VkSurfaceKHR surface) {
    VkBool32 supported = VK_FALSE;
    return (properties.queueFlags & VK_QUEUE_GRAPHICS_BIT) &&
           vkGetPhysicalDeviceSurfaceSupportKHR(physical, family, surface, &supported) == VK_SUCCESS && supported;
}
} // namespace

bool VkContext::pickDevice(const ContextOptions& options, std::string& error) {
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance_, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(instance_, &count, devices.data());
    std::vector<GpuCard> cards = readCards(devices);
    if (surface_) {
        for (size_t i = 0; i < devices.size(); ++i) {
            const std::vector<VkQueueFamilyProperties> families = queueFamilies(devices[i]);
            bool any = false;
            for (uint32_t f = 0; f < families.size() && !any; ++f) any = presents(devices[i], f, families[f], surface_);
            cards[i].presents = any && listed(deviceExtensions(devices[i]), VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        }
    }
    const GpuWish wish = withEnvironment(options.gpu);
    const GpuChoice choice = chooseCard(cards, wish);
    if (choice.index < 0) {
        error = choice.error;
        return false;
    }
    gpus_ = gpuMenu(cards, wish.allowSoftware);
    gpus_.running = choice.index;
    savedGpuMissing_ = choice.missing;
    physical_ = devices[size_t(choice.index)];
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(physical_, &properties);
    deviceName_ = properties.deviceName;
    software_ = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    vkGetPhysicalDeviceMemoryProperties(physical_, &memory_);

    // Prefer one family with both graphics and compute.
    uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical_, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(physical_, &familyCount, families.data());
    int best = -1;
    for (uint32_t i = 0; i < familyCount; ++i) {
        const VkQueueFlags flags = families[i].queueFlags;
        if (!(flags & VK_QUEUE_COMPUTE_BIT)) continue;
        if (flags & VK_QUEUE_GRAPHICS_BIT) {
            best = int(i);
            break;
        }
        if (best < 0) best = int(i);
    }
    if (best < 0) {
        error = "No compute queue";
        return false;
    }
    family_ = uint32_t(best);

    if (!surface_ && options.offscreenPresenter) {
        if (!(families[family_].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            error = "The compute queue family has no graphics (needed to draw frames off screen)";
            return false;
        }
        presentFamily_ = family_;
        presentIndex_ = options.presentQueue == ContextOptions::PresentQueue::Separate &&
                                families[family_].queueCount >= 2 ? 1 : 0;
        offscreen_ = true;
    }
    if (surface_) {
        // Prefer a second queue of the compute family, then the compute queue, then any graphics family that presents.
        if (presents(physical_, family_, families[family_], surface_)) {
            presentFamily_ = family_;
            presentIndex_ = options.presentQueue == ContextOptions::PresentQueue::Separate &&
                                    families[family_].queueCount >= 2 ? 1 : 0;
        } else {
            bool found = false;
            for (uint32_t i = 0; i < familyCount && !found; ++i) {
                if (presents(physical_, i, families[i], surface_)) {
                    presentFamily_ = i;
                    presentIndex_ = 0;
                    found = true;
                }
            }
            if (!found) {
                error = "No queue family presents to the window";
                return false;
            }
        }
    }
    return true;
}

bool VkContext::createDevice(const ContextOptions& /*options*/, std::string& error) {
    const std::vector<VkExtensionProperties> available = deviceExtensions(physical_);
    std::vector<const char*> extensions;
    halfMaths_ = nativeHalf(physical_);

    // Storage writes without a format are required. Subgroup size control is used when present.
    VkPhysicalDeviceSubgroupSizeControlFeaturesEXT sizeControl{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES_EXT};
    const bool hasSizeControl = listed(available, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME);
    VkPhysicalDeviceVulkan11Features supported11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    if (hasSizeControl) supported11.pNext = &sizeControl;
    VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    supported.pNext = &supported11;
    vkGetPhysicalDeviceFeatures2(physical_, &supported);

    VkPhysicalDeviceVulkan11Features wanted11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceFeatures2 wanted{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    wanted.pNext = &wanted11;
    wanted.features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
    if (hasSizeControl && (sizeControl.subgroupSizeControl || sizeControl.computeFullSubgroups)) {
        sizeControl.pNext = nullptr;   // reused as the request: the features it reported, nothing else chained
        wanted11.pNext = &sizeControl;
        extensions.push_back(VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME);
        subgroupSizeControl_ = sizeControl.subgroupSizeControl;
        computeFullSubgroups_ = sizeControl.computeFullSubgroups;
    }
    // CUDA imports memory and semaphores as file descriptors.
    externalMemory_ = true;
    for (const char* name : {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME}) {
        if (listed(available, name)) extensions.push_back(name);
        else externalMemory_ = false;
    }
    // Used by the free-memory check (vram_estimate.h).
    if (listed(available, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)) extensions.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);

    // Vulkan requires enabling this one on every device that lists it (MoltenVK).
    if (listed(available, "VK_KHR_portability_subset")) extensions.push_back("VK_KHR_portability_subset");

    // Present id and present wait let the presenter measure display times.
    VkPhysicalDevicePresentIdFeaturesKHR presentIdFeature{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR};
    VkPhysicalDevicePresentWaitFeaturesKHR presentWaitFeature{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR};
    if (surface_) {
        extensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        if (listed(available, VK_KHR_PRESENT_ID_EXTENSION_NAME) && listed(available, VK_KHR_PRESENT_WAIT_EXTENSION_NAME)) {
            VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            query.pNext = &presentIdFeature;
            presentIdFeature.pNext = &presentWaitFeature;
            vkGetPhysicalDeviceFeatures2(physical_, &query);
            presentIdFeature.pNext = nullptr;
            if (presentIdFeature.presentId && presentWaitFeature.presentWait) {
                extensions.push_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
                extensions.push_back(VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
                auto* tail = reinterpret_cast<VkBaseOutStructure*>(&wanted11);
                while (tail->pNext) tail = tail->pNext;
                tail->pNext = reinterpret_cast<VkBaseOutStructure*>(&presentIdFeature);
                presentIdFeature.pNext = &presentWaitFeature;
                presentId_ = presentWait_ = true;
            }
        }
    }

    if (surface_ && isMoltenVk(physical_) && listed(available, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME)) {
        extensions.push_back(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
        displayTiming_ = true;
    }

#ifdef __APPLE__
    if (listed(available, VK_EXT_METAL_OBJECTS_EXTENSION_NAME)) {
        extensions.push_back(VK_EXT_METAL_OBJECTS_EXTENSION_NAME);
        metalObjects_ = true;
    }
#endif

    const float priorities[2] = {1.0f, 1.0f};
    VkDeviceQueueCreateInfo queueInfos[3] = {{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO},
                                             {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO},
                                             {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}};
    uint32_t queueInfoCount = 1;
    queueInfos[0].queueFamilyIndex = family_;
    queueInfos[0].queueCount = 1;
    queueInfos[0].pQueuePriorities = priorities;
    if ((surface_ || offscreen_) && presentFamily_ == family_) {
        queueInfos[0].queueCount = presentIndex_ + 1;
    } else if (surface_) {
        queueInfos[1].queueFamilyIndex = presentFamily_;
        queueInfos[1].queueCount = 1;
        queueInfos[1].pQueuePriorities = priorities;
        queueInfoCount = 2;
    }
    VkDeviceCreateInfo deviceInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    deviceInfo.pNext = &wanted;
    deviceInfo.queueCreateInfoCount = queueInfoCount;
    deviceInfo.pQueueCreateInfos = queueInfos;
    deviceInfo.enabledExtensionCount = uint32_t(extensions.size());
    deviceInfo.ppEnabledExtensionNames = extensions.data();
    if (const VkResult result = vkCreateDevice(physical_, &deviceInfo, nullptr, &device_); result != VK_SUCCESS) {
        device_ = VK_NULL_HANDLE;
        return failed(error, "vkCreateDevice", result);
    }
    vkGetDeviceQueue(device_, family_, 0, &queue_);
    if (surface_ || offscreen_) vkGetDeviceQueue(device_, presentFamily_, presentIndex_, &presentQueue_);
    return true;
}

uint32_t VkContext::memoryType(uint32_t allowed, VkMemoryPropertyFlags wanted) const {
    for (uint32_t type = 0; type < memory_.memoryTypeCount; ++type) {
        const bool permitted = (allowed >> type) & 1u;
        if (permitted && (memory_.memoryTypes[type].propertyFlags & wanted) == wanted) return type;
    }
    return UINT32_MAX;
}

VkDeviceMemory VkContext::allocate(const VkMemoryRequirements& requirements, VkMemoryPropertyFlags wanted,
                                   VkMemoryPropertyFlags fallback) {
    uint32_t type = memoryType(requirements.memoryTypeBits, wanted);
    if (type == UINT32_MAX) type = memoryType(requirements.memoryTypeBits, fallback);
    if (type == UINT32_MAX) return VK_NULL_HANDLE;
    VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    info.allocationSize = requirements.size;
    info.memoryTypeIndex = type;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (vkAllocateMemory(device_, &info, nullptr, &memory) != VK_SUCCESS) return VK_NULL_HANDLE;
    if (memory_.memoryHeaps[memory_.memoryTypes[type].heapIndex].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
        std::lock_guard lock(allocationMutex_);
        deviceLocal_[memory] = requirements.size;
        deviceBytes_ += requirements.size;
        peakDeviceBytes_ = std::max(peakDeviceBytes_, deviceBytes_);
    }
    return memory;
}

void VkContext::free(VkDeviceMemory memory) {
    if (!memory) return;
    {
        std::lock_guard lock(allocationMutex_);
        if (const auto found = deviceLocal_.find(memory); found != deviceLocal_.end()) {
            deviceBytes_ -= found->second;
            deviceLocal_.erase(found);
        }
    }
    vkFreeMemory(device_, memory, nullptr);
}

VkDeviceSize VkContext::deviceBytes() const {
    std::lock_guard lock(allocationMutex_);
    return deviceBytes_;
}

VkDeviceSize VkContext::peakDeviceBytes() const {
    std::lock_guard lock(allocationMutex_);
    return peakDeviceBytes_;
}

BufferRes VkContext::createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool hostCachedReadback) {
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = size;
    info.usage = usage;
    BufferRes buffer;
    if (vkCreateBuffer(device_, &info, nullptr, &buffer.buffer) != VK_SUCCESS) return {};
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device_, buffer.buffer, &requirements);
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    buffer.memory = allocate(requirements, hostCachedReadback ? host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT : host, host);
    buffer.size = size;
    if (!buffer.memory || vkBindBufferMemory(device_, buffer.buffer, buffer.memory, 0) != VK_SUCCESS ||
        vkMapMemory(device_, buffer.memory, 0, VK_WHOLE_SIZE, 0, &buffer.mapped) != VK_SUCCESS) {
        destroy(buffer);
        return {};
    }
    return buffer;
}

BufferRes VkContext::createDeviceBuffer(VkDeviceSize size, VkBufferUsageFlags usage) {
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = size;
    info.usage = usage;
    BufferRes buffer;
    if (vkCreateBuffer(device_, &info, nullptr, &buffer.buffer) != VK_SUCCESS) return {};
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device_, buffer.buffer, &requirements);
    buffer.memory = allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    buffer.size = size;
    if (!buffer.memory || vkBindBufferMemory(device_, buffer.buffer, buffer.memory, 0) != VK_SUCCESS) {
        destroy(buffer);
        return {};
    }
    return buffer;
}

void VkContext::destroy(BufferRes& buffer) {
    if (device_) {
        if (buffer.mapped) vkUnmapMemory(device_, buffer.memory);
        if (buffer.buffer) vkDestroyBuffer(device_, buffer.buffer, nullptr);
        free(buffer.memory);
    }
    buffer = {};
}

ImageRes VkContext::createImage(uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage,
                                uint32_t depth, bool volume, bool srgbView) {
    return makeImage(width, height, format, usage, depth, volume, srgbView, false);
}

ImageRes VkContext::createSharedImage(uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage) {
    return makeImage(width, height, format, usage, 1, false, false, true);
}

ImageRes VkContext::makeImage(uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage,
                              uint32_t depth, bool volume, bool srgbView, bool shared) {
    const bool is3d = volume || depth > 1;
    const VkFormat srgb = srgbView ? srgbFormatOf(format) : VK_FORMAT_UNDEFINED;
    if (srgbView && srgb == VK_FORMAT_UNDEFINED) return {};
    ImageRes image;
    image.width = width;
    image.height = height;
    image.depth = depth;
    image.format = format;
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.flags = srgbView ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
    // Listing the view formats lets drivers keep compression on mutable images.
    const VkFormat viewFormats[2] = {format, srgb};
    VkImageFormatListCreateInfo formatList{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    formatList.viewFormatCount = 2;
    formatList.pViewFormats = viewFormats;
    if (srgbView) info.pNext = &formatList;
#ifdef __APPLE__
    VkExportMetalObjectCreateInfoEXT forMetal{VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECT_CREATE_INFO_EXT};
    forMetal.exportObjectType = VK_EXPORT_METAL_OBJECT_TYPE_METAL_TEXTURE_BIT_EXT;
    if (metalObjects_ && !is3d) {
        forMetal.pNext = info.pNext;
        info.pNext = &forMetal;
    }
#endif
    info.imageType = is3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {width, height, depth};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    const uint32_t families[2] = {family_, presentFamily_};
    if (shared && surface_ && presentFamily_ != family_) {
        info.sharingMode = VK_SHARING_MODE_CONCURRENT;
        info.queueFamilyIndexCount = 2;
        info.pQueueFamilyIndices = families;
    }
    if (vkCreateImage(device_, &info, nullptr, &image.image) != VK_SUCCESS) return {};
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(device_, image.image, &requirements);
    image.memory = allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (!image.memory || vkBindImageMemory(device_, image.image, image.memory, 0) != VK_SUCCESS) {
        destroy(image);
        return {};
    }
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = image.image;
    view.viewType = is3d ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(device_, &view, nullptr, &image.view) != VK_SUCCESS) {
        destroy(image);
        return {};
    }
    if (srgbView) {
        // sRGB formats rarely support storage.
        VkImageViewUsageCreateInfo sampledOnly{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
        sampledOnly.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        view.pNext = &sampledOnly;
        view.format = srgb;
        if (vkCreateImageView(device_, &view, nullptr, &image.srgbView) != VK_SUCCESS) {
            destroy(image);
            return {};
        }
    }
    image.id = nextImageId.fetch_add(1);
    // An open one-shot is submitted before the frame, so the layout change goes there.
    if (oneShotOpen_) layOut(oneShot_, &image.image, 1);
    else if (frameOpen_) layOut(frame_, &image.image, 1);
    else unlaid_.push_back(image.image);
    return image;
}

void VkContext::destroy(ImageRes& image) {
    if (device_) {
        std::erase(unlaid_, image.image);
        if (image.srgbView) vkDestroyImageView(device_, image.srgbView, nullptr);
        if (image.view) vkDestroyImageView(device_, image.view, nullptr);
        if (image.image) vkDestroyImage(device_, image.image, nullptr);
        free(image.memory);
    }
    image = {};
}

void VkContext::layOut(VkCommandBuffer commands, const VkImage* images, uint32_t count) {
    if (!count) return;
    std::vector<VkImageMemoryBarrier> barriers(count, {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER});
    for (uint32_t i = 0; i < count; ++i) {
        VkImageMemoryBarrier& barrier = barriers[i];
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                                VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = images[i];
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr,
                         count, barriers.data());
}

void VkContext::begin(VkCommandBuffer commands) {
    vkResetCommandBuffer(commands, 0);
    VkCommandBufferBeginInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(commands, &info);
    (commands == frame_ ? frameOpen_ : oneShotOpen_) = true;
    layOut(commands, unlaid_.data(), uint32_t(unlaid_.size()));
    unlaid_.clear();
}

bool VkContext::enqueue(VkCommandBuffer commands, VkFence fence) {
    (commands == frame_ ? frameOpen_ : oneShotOpen_) = false;
    VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    info.commandBufferCount = 1;
    info.pCommandBuffers = &commands;
    if (vkEndCommandBuffer(commands) != VK_SUCCESS) return false;
    std::lock_guard lock(queueMutex_);
    return vkQueueSubmit(queue_, 1, &info, fence) == VK_SUCCESS;
}

bool VkContext::submit(VkCommandBuffer commands, VkFence fence, uint64_t timeoutNs,
                       const std::function<void()>& submitted) {
    if (vkResetFences(device_, 1, &fence) != VK_SUCCESS || !enqueue(commands, fence)) return false;
    if (submitted) submitted();
    return vkWaitForFences(device_, 1, &fence, VK_TRUE, timeoutNs) == VK_SUCCESS;
}

bool VkContext::splitFrame() {
    if (framePart_ + 1 == kFrameParts || !enqueue(frame_, VK_NULL_HANDLE)) return false;
    frame_ = frameParts_[++framePart_];
    begin(frame_);
    return true;
}

void VkContext::beginFrame() { begin(frame_); }

VkCommandBuffer VkContext::endFrame() {
    frameOpen_ = false;
    if (vkEndCommandBuffer(frame_) != VK_SUCCESS) throw std::runtime_error("vkEndCommandBuffer failed");
    return frame_;
}

bool VkContext::submitAndWait(std::string& error, const std::function<void()>& submitted) {
    // Software devices run RIFE far slower than any GPU.
    const uint64_t timeout = software_ ? 600'000'000'000ull : 10'000'000'000ull;
    if (!submit(frame_, frameFence_, timeout, submitted)) {
        error = "Vulkan frame submit or wait failed";
        return false;
    }
    framePart_ = 0;   // all parts are done with the last one
    frame_ = frameParts_[0];
    return true;
}

VkCommandBuffer VkContext::beginOneShot() {
    begin(oneShot_);
    return oneShot_;
}

bool VkContext::endOneShot(VkCommandBuffer commands) { return submit(commands, oneShotFence_, UINT64_MAX); }

void VkContext::computeBarrier() {
    constexpr VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                            VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(frame_, stages, stages, 0, 1, &barrier, 0, nullptr, 0, nullptr);
}

bool VkContext::staged(const void* data, VkDeviceSize bytes,
                       const std::function<void(VkCommandBuffer, VkBuffer)>& copy) {
    if (!data || !bytes) return false;
    BufferRes staging = createBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false);
    if (!staging.mapped) return false;
    std::memcpy(staging.mapped, data, size_t(bytes));
    const VkCommandBuffer commands = beginOneShot();
    copy(commands, staging.buffer);
    VkMemoryBarrier visible{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    visible.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    visible.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &visible,
                         0, nullptr, 0, nullptr);
    const bool done = endOneShot(commands);
    destroy(staging);
    return done;
}

bool VkContext::uploadImage(const ImageRes& image, const void* data, uint32_t rowBytes) {
    if (!image.image) return false;
    return staged(data, VkDeviceSize(rowBytes) * image.height, [&](VkCommandBuffer commands, VkBuffer source) {
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {image.width, image.height, 1};
        vkCmdCopyBufferToImage(commands, source, image.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    });
}

bool VkContext::uploadBuffer(const BufferRes& buffer, const void* data, VkDeviceSize bytes, VkDeviceSize offset) {
    if (!buffer.buffer || offset + bytes > buffer.size) return false;
    return staged(data, bytes, [&](VkCommandBuffer commands, VkBuffer source) {
        const VkBufferCopy region{0, offset, bytes};
        vkCmdCopyBuffer(commands, source, buffer.buffer, 1, &region);
    });
}

VkPipeline VkContext::createComputePipeline(const std::vector<uint32_t>& spirv, VkPipelineLayout layout,
                                            std::string& error, const VkSpecializationInfo* specialization,
                                            VkPipelineShaderStageCreateFlags stageFlags, const void* stageNext) {
    VkShaderModuleCreateInfo moduleInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    moduleInfo.codeSize = spirv.size() * sizeof(uint32_t);
    moduleInfo.pCode = spirv.data();
    VkShaderModule module = VK_NULL_HANDLE;
    if (const VkResult result = vkCreateShaderModule(device_, &moduleInfo, nullptr, &module); result != VK_SUCCESS) {
        failed(error, "vkCreateShaderModule", result);
        return VK_NULL_HANDLE;
    }
    VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    info.stage.pNext = stageNext;
    info.stage.flags = stageFlags;
    info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    info.stage.module = module;
    info.stage.pName = "main";
    info.stage.pSpecializationInfo = specialization;
    info.layout = layout;
    VkPipeline pipeline = VK_NULL_HANDLE;
    const VkResult result = vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
    vkDestroyShaderModule(device_, module, nullptr);
    if (result != VK_SUCCESS) {
        failed(error, "vkCreateComputePipelines", result);
        return VK_NULL_HANDLE;
    }
    return pipeline;
}

void VkContext::destroy(VkPipeline pipeline) {
    if (pipeline && device_) vkDestroyPipeline(device_, pipeline, nullptr);
}

} // namespace framaleon
