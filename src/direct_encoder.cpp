#include "direct_encoder.h"

#include <stdexcept>

#include <dynlink_cuda.h>
#include <nvEncodeAPI.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <vulkan/vulkan_win32.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace framaleon {
namespace {

void check(int result, const char* operation) {
    if (result != 0) throw std::runtime_error(std::string(operation) + " failed: " + std::to_string(result));
}

#ifdef _WIN32
constexpr const char* kCudaLibrary = "nvcuda.dll";
constexpr const char* kNvencLibrary = "nvEncodeAPI64.dll";
void* openLibrary(const char* name) { return LoadLibraryExA(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); }
void closeLibrary(void* library) { FreeLibrary(static_cast<HMODULE>(library)); }
void* findSymbol(void* library, const char* name) {
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(library), name));
}

// Vulkan and CUDA share memory and semaphores through handles.
constexpr auto memoryHandle = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
constexpr auto semaphoreHandle = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
constexpr auto cudaMemoryHandle = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32;
constexpr auto cudaSemaphoreHandle = CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32;
using GetMemoryHandle = PFN_vkGetMemoryWin32HandleKHR;
using GetSemaphoreHandle = PFN_vkGetSemaphoreWin32HandleKHR;
constexpr const char* kGetMemoryHandle = "vkGetMemoryWin32HandleKHR";
constexpr const char* kGetSemaphoreHandle = "vkGetSemaphoreWin32HandleKHR";
using MemoryHandleInfo = VkMemoryGetWin32HandleInfoKHR;
using SemaphoreHandleInfo = VkSemaphoreGetWin32HandleInfoKHR;
constexpr auto kMemoryHandleInfo = VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR;
constexpr auto kSemaphoreHandleInfo = VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR;

template <typename Description>
auto& sharedHandle(Description& description) { return description.handle.win32.handle; }

// CUDA opens its own handle, so ours is closed either way.
void afterImport(void* handle, bool) { CloseHandle(handle); }
#else
constexpr const char* kCudaLibrary = "libcuda.so.1";
constexpr const char* kNvencLibrary = "libnvidia-encode.so.1";
void* openLibrary(const char* name) { return dlopen(name, RTLD_NOW | RTLD_LOCAL); }
void closeLibrary(void* library) { dlclose(library); }
void* findSymbol(void* library, const char* name) { return dlsym(library, name); }

// Vulkan and CUDA share memory and semaphores through file descriptors.
constexpr auto memoryHandle = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
constexpr auto semaphoreHandle = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
constexpr auto cudaMemoryHandle = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD;
constexpr auto cudaSemaphoreHandle = CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD;
using GetMemoryHandle = PFN_vkGetMemoryFdKHR;
using GetSemaphoreHandle = PFN_vkGetSemaphoreFdKHR;
constexpr const char* kGetMemoryHandle = "vkGetMemoryFdKHR";
constexpr const char* kGetSemaphoreHandle = "vkGetSemaphoreFdKHR";
using MemoryHandleInfo = VkMemoryGetFdInfoKHR;
using SemaphoreHandleInfo = VkSemaphoreGetFdInfoKHR;
constexpr auto kMemoryHandleInfo = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
constexpr auto kSemaphoreHandleInfo = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;

template <typename Description>
auto& sharedHandle(Description& description) { return description.handle.fd; }

// A successful import takes the descriptor over.
void afterImport(int descriptor, bool imported) {
    if (!imported) close(descriptor);
}
#endif

class SharedLibrary {
public:
    explicit SharedLibrary(const char* name) : library_(openLibrary(name)) {
        if (!library_) throw std::runtime_error(std::string("Could not load ") + name);
    }

    ~SharedLibrary() { closeLibrary(library_); }
    SharedLibrary(const SharedLibrary&) = delete;
    SharedLibrary& operator=(const SharedLibrary&) = delete;

    template <typename Function>
    Function* symbol(const char* name) const {
        const auto address = reinterpret_cast<Function*>(findSymbol(library_, name));
        if (!address) throw std::runtime_error(std::string("Missing driver symbol ") + name);
        return address;
    }

private:
    void* library_;
};

struct Cuda {
    SharedLibrary lib{kCudaLibrary};
    tcuInit* init = lib.symbol<tcuInit>("cuInit");
    tcuDeviceGetCount* getCount = lib.symbol<tcuDeviceGetCount>("cuDeviceGetCount");
    tcuDeviceGet* getDevice = lib.symbol<tcuDeviceGet>("cuDeviceGet");
    tcuDeviceGetUuid* getUuid = lib.symbol<tcuDeviceGetUuid>("cuDeviceGetUuid");
    tcuDevicePrimaryCtxRetain* retain = lib.symbol<tcuDevicePrimaryCtxRetain>("cuDevicePrimaryCtxRetain");
    tcuDevicePrimaryCtxRelease* release = lib.symbol<tcuDevicePrimaryCtxRelease>("cuDevicePrimaryCtxRelease_v2");
    tcuCtxPushCurrent_v2* push = lib.symbol<tcuCtxPushCurrent_v2>("cuCtxPushCurrent_v2");
    tcuCtxPopCurrent_v2* pop = lib.symbol<tcuCtxPopCurrent_v2>("cuCtxPopCurrent_v2");
    tcuStreamCreate* createStream = lib.symbol<tcuStreamCreate>("cuStreamCreate");
    tcuStreamSynchronize* syncStream = lib.symbol<tcuStreamSynchronize>("cuStreamSynchronize");
    tcuStreamDestroy_v2* destroyStream = lib.symbol<tcuStreamDestroy_v2>("cuStreamDestroy_v2");
    tcuImportExternalMemory* importMemory = lib.symbol<tcuImportExternalMemory>("cuImportExternalMemory");
    tcuExternalMemoryGetMappedBuffer* mapMemory = lib.symbol<tcuExternalMemoryGetMappedBuffer>("cuExternalMemoryGetMappedBuffer");
    tcuDestroyExternalMemory* destroyMemory = lib.symbol<tcuDestroyExternalMemory>("cuDestroyExternalMemory");
    tcuMemFree_v2* free = lib.symbol<tcuMemFree_v2>("cuMemFree_v2");
    tcuImportExternalSemaphore* importSemaphore = lib.symbol<tcuImportExternalSemaphore>("cuImportExternalSemaphore");
    tcuDestroyExternalSemaphore* destroySemaphore = lib.symbol<tcuDestroyExternalSemaphore>("cuDestroyExternalSemaphore");
    tcuWaitExternalSemaphoresAsync* wait = lib.symbol<tcuWaitExternalSemaphoresAsync>("cuWaitExternalSemaphoresAsync");
    tcuSignalExternalSemaphoresAsync* signal = lib.symbol<tcuSignalExternalSemaphoresAsync>("cuSignalExternalSemaphoresAsync");
};

constexpr VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
constexpr size_t bufferCount = 8;

struct Slot {
    EncoderSurface surface;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    CUexternalMemory cudaMemory = nullptr;
    CUdeviceptr pointer = 0;
    CUexternalSemaphore ready = nullptr, released = nullptr;
    NV_ENC_REGISTERED_PTR resource = nullptr;
    NV_ENC_OUTPUT_PTR bitstream = nullptr;
};

GUID codecGuid(EncoderConfig::Codec codec) {
    switch (codec) {
    case EncoderConfig::Codec::Hevc: return NV_ENC_CODEC_HEVC_GUID;
    case EncoderConfig::Codec::Av1: return NV_ENC_CODEC_AV1_GUID;
    default: return NV_ENC_CODEC_H264_GUID;
    }
}

// Matches the CUDA device to the Vulkan device by UUID.
CUdevice cudaDeviceFor(Cuda& cuda, VkPhysicalDevice physical) {
    VkPhysicalDeviceIDProperties id{};
    id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    VkPhysicalDeviceProperties2 properties{};
    properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    properties.pNext = &id;
    vkGetPhysicalDeviceProperties2(physical, &properties);
    check(cuda.init(0), "cuInit");
    int count = 0;
    check(cuda.getCount(&count), "cuDeviceGetCount");
    for (int i = 0; i < count; ++i) {
        CUdevice candidate;
        CUuuid uuid{};
        check(cuda.getDevice(&candidate, i), "cuDeviceGet");
        check(cuda.getUuid(&uuid, candidate), "cuDeviceGetUuid");
        if (std::memcmp(uuid.bytes, id.deviceUUID, VK_UUID_SIZE) == 0) return candidate;
    }
    throw std::runtime_error("Cannot match the Vulkan GPU to a CUDA device");
}

NvencCodec queryCodec(const NV_ENCODE_API_FUNCTION_LIST& api, void* encoder, EncoderConfig::Codec codec) {
    NvencCodec result{codec};
    uint32_t count = 0;
    check(api.nvEncGetEncodeGUIDCount(encoder, &count), "nvEncGetEncodeGUIDCount");
    std::vector<GUID> guids(count);
    check(api.nvEncGetEncodeGUIDs(encoder, guids.data(), count, &count), "nvEncGetEncodeGUIDs");
    const GUID wanted = codecGuid(codec);
    result.supported = std::any_of(guids.begin(), guids.begin() + count,
                                   [&](const GUID& guid) { return std::memcmp(&guid, &wanted, sizeof guid) == 0; });
    if (!result.supported) return result;
    const auto caps = [&](NV_ENC_CAPS query) {
        NV_ENC_CAPS_PARAM param{};
        param.version = NV_ENC_CAPS_PARAM_VER;
        param.capsToQuery = query;
        int value = 0;
        check(api.nvEncGetEncodeCaps(encoder, wanted, &param, &value), "nvEncGetEncodeCaps");
        return value;
    };
    result.maxWidth = caps(NV_ENC_CAPS_WIDTH_MAX);
    result.maxHeight = caps(NV_ENC_CAPS_HEIGHT_MAX);
    const int modes = caps(NV_ENC_CAPS_SUPPORTED_RATECONTROL_MODES);
    result.constQp = true;   // every NVENC codec
    result.vbr = modes & NV_ENC_PARAMS_RC_VBR;
    result.cbr = modes & NV_ENC_PARAMS_RC_CBR;
    return result;
}

} // namespace

class DirectEncoder::Impl {
public:
    Impl(VkDevice device, VkPhysicalDevice physical, uint32_t width, uint32_t height,
         uint32_t numerator, uint32_t denominator, const EncoderConfig& config)
        : device(device), physical(physical), width(width), height(height), numerator(numerator),
          denominator(denominator), pitch((width + 255) & ~255u), size(VkDeviceSize(pitch) * height * 3 / 2),
          config(config) {}
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    ~Impl() {
        stop();
        const bool current = context && cuda.push(context) == 0;
        if (current && stream) cuda.syncStream(stream);
        for (auto& slot : slots) {
            if (slot.resource) api.nvEncUnregisterResource(encoder, slot.resource);
            if (slot.bitstream) api.nvEncDestroyBitstreamBuffer(encoder, slot.bitstream);
        }
        if (encoder) api.nvEncDestroyEncoder(encoder);
        for (auto& slot : slots) {
            if (slot.ready) cuda.destroySemaphore(slot.ready);
            if (slot.released) cuda.destroySemaphore(slot.released);
            if (slot.pointer) cuda.free(slot.pointer);
            if (slot.cudaMemory) cuda.destroyMemory(slot.cudaMemory);
            vkDestroySemaphore(device, slot.surface.ready, nullptr);
            vkDestroySemaphore(device, slot.surface.released, nullptr);
            vkDestroyBuffer(device, slot.surface.buffer, nullptr);
            vkFreeMemory(device, slot.memory, nullptr);
        }
        if (stream) cuda.destroyStream(stream);
        if (current) {
            CUcontext popped{};
            cuda.pop(&popped);
        }
        if (context) cuda.release(cudaDevice);
    }

    void start() {
        writer = std::thread([this] { write(); });
        thread = std::thread([this] { consume(); });
        std::unique_lock lock(mutex);
        changed.wait(lock, [&] { return initialized || error; });
        rethrow();
    }

    void stop() {
        {
            std::lock_guard lock(mutex);
            closing = true;
            changed.notify_all();
        }
        if (thread.joinable()) thread.join();
        {
            std::lock_guard lock(packetMutex);
            writerClosing = true;
            packetChanged.notify_all();
        }
        if (writer.joinable()) writer.join();
        std::lock_guard lock(mutex);
        if (!error && writerError) error = writerError;
    }

    double reserve(std::span<EncoderSurface> requested) {
        if (requested.size() > slots.size()) throw std::runtime_error("Too many NVENC surfaces requested");
        const auto started = std::chrono::steady_clock::now();
        std::unique_lock lock(mutex);
        changed.wait(lock, [&] { return free.size() >= requested.size() || error; });
        rethrow();
        const double waited = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        reserveWaitMs += waited;
        for (auto& surface : requested) {
            auto& slot = slots[free.front()];
            free.pop_front();
            surface = slot.surface;
            slot.surface.recycled = true;
        }
        peakOccupied = std::max(peakOccupied, slots.size() - free.size());
        return waited;
    }

    void enqueue(std::span<const EncoderSurface> surfaces, int64_t anchorCopies) {
        std::lock_guard lock(mutex);
        rethrow();
        for (size_t i = 0; i < surfaces.size(); ++i) {
            queued.push_back({surfaces[i].index, i == 0 ? anchorCopies : 1});
        }
        changed.notify_one();
    }

    void finish() {
        stop();
        rethrow();
        std::fprintf(stderr, "Direct NVENC: %llu frames, %zu/%zu surfaces occupied at peak, "
                             "%.2f ms total producer wait, %.2f ms mean encode-to-bitstream time, "
                             "%.2f ms longest packet write, %.2f MiB peak queued packets\n",
                     static_cast<unsigned long long>(frameIndex), peakOccupied, slots.size(), reserveWaitMs,
                     frameIndex ? encodeMs / double(frameIndex) : 0.0, longestWriteMs,
                     double(peakQueuedBytes) / double(1 << 20));
    }

    const VkDevice device;
    const VkPhysicalDevice physical;
    const uint32_t width, height, numerator, denominator, pitch;
    const VkDeviceSize size;
    const EncoderConfig config;

private:
    void rethrow() const {
        if (error) std::rethrow_exception(error);
    }

    void consume() {
        try {
            initialize();
            {
                std::lock_guard lock(mutex);
                initialized = true;
                changed.notify_all();
            }
            for (;;) {
                Job work;
                {
                    std::unique_lock lock(mutex);
                    changed.wait(lock, [&] { return !queued.empty() || closing; });
                    if (queued.empty()) break;
                    work = queued.front();
                    queued.pop_front();
                }
                encode(slots[work.index], work.copies);
                {
                    std::lock_guard lock(mutex);
                    free.push_back(work.index);
                    changed.notify_one();
                }
            }
        } catch (...) {
            std::lock_guard lock(mutex);
            error = std::current_exception();
            changed.notify_all();
        }
        if (context) {
            CUcontext popped{};
            cuda.pop(&popped);
        }
    }

    void initialize() {
        getMemoryHandle = reinterpret_cast<GetMemoryHandle>(vkGetDeviceProcAddr(device, kGetMemoryHandle));
        getSemaphoreHandle = reinterpret_cast<GetSemaphoreHandle>(vkGetDeviceProcAddr(device, kGetSemaphoreHandle));
        if (!getMemoryHandle || !getSemaphoreHandle) throw std::runtime_error("Vulkan cannot share memory with CUDA");

        VkPhysicalDeviceExternalBufferInfo bufferInfo{};
        bufferInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO;
        bufferInfo.usage = usage;
        bufferInfo.handleType = memoryHandle;
        VkExternalBufferProperties bufferProperties{};
        bufferProperties.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES;
        vkGetPhysicalDeviceExternalBufferProperties(physical, &bufferInfo, &bufferProperties);
        if (!(bufferProperties.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT)) {
            throw std::runtime_error("Vulkan NV12 buffers cannot be shared with CUDA");
        }
        VkPhysicalDeviceExternalSemaphoreInfo semaphoreInfo{};
        semaphoreInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO;
        semaphoreInfo.handleType = semaphoreHandle;
        VkExternalSemaphoreProperties semaphoreProperties{};
        semaphoreProperties.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES;
        vkGetPhysicalDeviceExternalSemaphoreProperties(physical, &semaphoreInfo, &semaphoreProperties);
        if (!(semaphoreProperties.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT)) {
            throw std::runtime_error("Vulkan semaphores cannot be shared with CUDA");
        }

        cudaDevice = cudaDeviceFor(cuda, physical);
        check(cuda.retain(&context, cudaDevice), "cuDevicePrimaryCtxRetain");
        check(cuda.push(context), "cuCtxPushCurrent");
        check(cuda.createStream(&stream, CU_STREAM_NON_BLOCKING), "cuStreamCreate");
        initEncoder();
        for (uint32_t i = 0; i < slots.size(); ++i) {
            slots[i].surface.index = i;
            initSlot(slots[i]);
            free.push_back(i);
        }
        std::fprintf(stderr, "Direct NVENC: %s, %zu device-local %ux%u NV12 surfaces, pitch %u bytes\n",
                     config.codecName(), slots.size(), width, height, pitch);
    }

    void initEncoder() {
        api.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        check(nvenc.symbol<decltype(NvEncodeAPICreateInstance)>("NvEncodeAPICreateInstance")(&api),
              "NvEncodeAPICreateInstance");
        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open{};
        open.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
        open.apiVersion = NVENCAPI_VERSION;
        open.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
        open.device = context;
        check(api.nvEncOpenEncodeSessionEx(&open, &encoder), "nvEncOpenEncodeSessionEx");
        const GUID codec = codecGuid(config.codec);
        const NvencCodec caps = queryCodec(api, encoder, config.codec);
        if (!caps.supported) {
            throw std::runtime_error(std::string("This GPU's NVENC cannot encode ") + config.codecName() +
                                     " (framaleon.py doctor lists the codecs it can)");
        }
        if (int(width) > caps.maxWidth || int(height) > caps.maxHeight) {
            throw std::runtime_error(std::string("NVENC ") + config.codecName() + " encodes at most " +
                                     std::to_string(caps.maxWidth) + "x" + std::to_string(caps.maxHeight) + ", not " +
                                     std::to_string(width) + "x" + std::to_string(height));
        }
        if ((config.rate == EncoderConfig::Rate::Vbr && !caps.vbr) ||
            (config.rate == EncoderConfig::Rate::Cbr && !caps.cbr)) {
            throw std::runtime_error(std::string("NVENC ") + config.codecName() + " has no such rate control here");
        }
        NV_ENC_PRESET_CONFIG preset{};
        preset.version = NV_ENC_PRESET_CONFIG_VER;
        preset.presetCfg.version = NV_ENC_CONFIG_VER;
        check(api.nvEncGetEncodePresetConfigEx(encoder, codec, NV_ENC_PRESET_P4_GUID,
                                              NV_ENC_TUNING_INFO_LOW_LATENCY, &preset), "nvEncGetEncodePresetConfigEx");
        auto& encoding = preset.presetCfg;
        // Same settings as FFmpeg's p4 preset with tune ll.
        encoding.frameIntervalP = 1;
        encoding.gopLength = NVENC_INFINITE_GOPLENGTH;
        auto& rc = encoding.rcParams;
        if (config.rate == EncoderConfig::Rate::ConstQp) {
            rc.rateControlMode = NV_ENC_PARAMS_RC_CONSTQP;
            const uint32_t qp = config.codec == EncoderConfig::Codec::Av1 ? std::min(255u, config.qp * 5) : config.qp;
            rc.constQP = {qp, qp, qp};
        } else {
            // A one or two second buffer, as FFmpeg uses for recordings.
            const bool vbr = config.rate == EncoderConfig::Rate::Vbr;
            rc.rateControlMode = vbr ? NV_ENC_PARAMS_RC_VBR : NV_ENC_PARAMS_RC_CBR;
            rc.averageBitRate = config.bitrate;
            rc.maxBitRate = vbr ? 2 * config.bitrate : config.bitrate;
            rc.vbvBufferSize = rc.vbvInitialDelay = rc.maxBitRate;
        }
        rc.enableLookahead = 0;
        rc.zeroReorderDelay = 1;
        const auto describeColour = [](auto& vui) {
            vui.videoSignalTypePresentFlag = 1;
            vui.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
            vui.colourDescriptionPresentFlag = 1;
            vui.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
            vui.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
            vui.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
        };
        if (config.codec == EncoderConfig::Codec::H264) {
            encoding.profileGUID = NV_ENC_H264_PROFILE_MAIN_GUID;
            auto& h264 = encoding.encodeCodecConfig.h264Config;
            h264.idrPeriod = encoding.gopLength;
            describeColour(h264.h264VUIParameters);
        } else if (config.codec == EncoderConfig::Codec::Hevc) {
            encoding.profileGUID = NV_ENC_HEVC_PROFILE_MAIN_GUID;
            auto& hevc = encoding.encodeCodecConfig.hevcConfig;
            hevc.idrPeriod = encoding.gopLength;
            hevc.chromaFormatIDC = 1;
            describeColour(hevc.hevcVUIParameters);
        } else {
            encoding.profileGUID = NV_ENC_AV1_PROFILE_MAIN_GUID;
            auto& av1 = encoding.encodeCodecConfig.av1Config;
            av1.idrPeriod = encoding.gopLength;
            av1.chromaFormatIDC = 1;
            av1.outputAnnexBFormat = 0;   // low-overhead OBUs, for FFmpeg's obu demuxer
            av1.colorPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
            av1.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
            av1.matrixCoefficients = NV_ENC_VUI_MATRIX_COEFFS_BT709;
            av1.colorRange = 0;
        }
        NV_ENC_INITIALIZE_PARAMS initialize{};
        initialize.version = NV_ENC_INITIALIZE_PARAMS_VER;
        initialize.encodeGUID = codec;
        initialize.presetGUID = NV_ENC_PRESET_P4_GUID;
        initialize.tuningInfo = NV_ENC_TUNING_INFO_LOW_LATENCY;
        initialize.encodeWidth = initialize.darWidth = width;
        initialize.encodeHeight = initialize.darHeight = height;
        initialize.frameRateNum = numerator;
        initialize.frameRateDen = denominator;
        initialize.enablePTD = 1;
        initialize.encodeConfig = &encoding;
        check(api.nvEncInitializeEncoder(encoder, &initialize), "nvEncInitializeEncoder");
        check(api.nvEncSetIOCudaStreams(encoder, &stream, &stream), "nvEncSetIOCudaStreams");
    }

    void initSlot(Slot& slot) {
        VkExternalMemoryBufferCreateInfo externalBuffer{};
        externalBuffer.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
        externalBuffer.handleTypes = memoryHandle;
        VkBufferCreateInfo buffer{};
        buffer.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        buffer.pNext = &externalBuffer;
        buffer.size = size;
        buffer.usage = usage;
        check(vkCreateBuffer(device, &buffer, nullptr, &slot.surface.buffer), "vkCreateBuffer");
        VkMemoryRequirements requirements{};
        vkGetBufferMemoryRequirements(device, slot.surface.buffer, &requirements);
        VkPhysicalDeviceMemoryProperties memories{};
        vkGetPhysicalDeviceMemoryProperties(physical, &memories);
        uint32_t type = 0;
        for (; type < memories.memoryTypeCount; ++type) {
            if ((requirements.memoryTypeBits & (1u << type)) &&
                (memories.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) break;
        }
        if (type == memories.memoryTypeCount) throw std::runtime_error("No device-local Vulkan export memory type");
        VkMemoryDedicatedAllocateInfo dedicated{};
        dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedicated.buffer = slot.surface.buffer;
        VkExportMemoryAllocateInfo exportInfo{};
        exportInfo.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
        exportInfo.pNext = &dedicated;
        exportInfo.handleTypes = memoryHandle;
        VkMemoryAllocateInfo allocation{};
        allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocation.pNext = &exportInfo;
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = type;
        check(vkAllocateMemory(device, &allocation, nullptr, &slot.memory), "vkAllocateMemory");
        check(vkBindBufferMemory(device, slot.surface.buffer, slot.memory, 0), "vkBindBufferMemory");
        MemoryHandleInfo handleInfo{};
        handleInfo.sType = kMemoryHandleInfo;
        handleInfo.memory = slot.memory;
        handleInfo.handleType = memoryHandle;
        CUDA_EXTERNAL_MEMORY_HANDLE_DESC memory{};
        memory.type = cudaMemoryHandle;
        memory.size = requirements.size;
        memory.flags = 1; // CUDA_EXTERNAL_MEMORY_DEDICATED
        check(getMemoryHandle(device, &handleInfo, &sharedHandle(memory)), kGetMemoryHandle);
        const auto imported = cuda.importMemory(&slot.cudaMemory, &memory);
        afterImport(sharedHandle(memory), imported == 0);
        check(imported, "cuImportExternalMemory");
        CUDA_EXTERNAL_MEMORY_BUFFER_DESC mapping{};
        mapping.size = size;
        check(cuda.mapMemory(&slot.pointer, slot.cudaMemory, &mapping), "cuExternalMemoryGetMappedBuffer");
        initSemaphore(slot.surface.ready, slot.ready);
        initSemaphore(slot.surface.released, slot.released);

        NV_ENC_REGISTER_RESOURCE resource{};
        resource.version = NV_ENC_REGISTER_RESOURCE_VER;
        resource.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR;
        resource.resourceToRegister = reinterpret_cast<void*>(slot.pointer);
        resource.width = width;
        resource.height = height;
        resource.pitch = pitch;
        resource.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
        resource.bufferUsage = NV_ENC_INPUT_IMAGE;
        check(api.nvEncRegisterResource(encoder, &resource), "nvEncRegisterResource");
        slot.resource = resource.registeredResource;
        NV_ENC_CREATE_BITSTREAM_BUFFER output{};
        output.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
        check(api.nvEncCreateBitstreamBuffer(encoder, &output), "nvEncCreateBitstreamBuffer");
        slot.bitstream = output.bitstreamBuffer;
    }

    void initSemaphore(VkSemaphore& vulkan, CUexternalSemaphore& imported) {
        VkExportSemaphoreCreateInfo external{};
        external.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
        external.handleTypes = semaphoreHandle;
        VkSemaphoreCreateInfo semaphore{};
        semaphore.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        semaphore.pNext = &external;
        check(vkCreateSemaphore(device, &semaphore, nullptr, &vulkan), "vkCreateSemaphore");
        SemaphoreHandleInfo handleInfo{};
        handleInfo.sType = kSemaphoreHandleInfo;
        handleInfo.semaphore = vulkan;
        handleInfo.handleType = semaphoreHandle;
        CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC handle{};
        handle.type = cudaSemaphoreHandle;
        check(getSemaphoreHandle(device, &handleInfo, &sharedHandle(handle)), kGetSemaphoreHandle);
        const auto result = cuda.importSemaphore(&imported, &handle);
        afterImport(sharedHandle(handle), result == 0);
        check(result, "cuImportExternalSemaphore");
    }

    void encode(Slot& slot, int64_t copies) {
        const CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS wait{};
        check(cuda.wait(&slot.ready, &wait, 1, stream), "cuWaitExternalSemaphoresAsync");
        NV_ENC_MAP_INPUT_RESOURCE mapped{};
        mapped.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
        mapped.registeredResource = slot.resource;
        check(api.nvEncMapInputResource(encoder, &mapped), "nvEncMapInputResource");
        for (int64_t i = 0; i < copies; ++i) {
            const auto started = std::chrono::steady_clock::now();
            NV_ENC_PIC_PARAMS picture{};
            picture.version = NV_ENC_PIC_PARAMS_VER;
            picture.inputBuffer = mapped.mappedResource;
            picture.outputBitstream = slot.bitstream;
            picture.bufferFmt = mapped.mappedBufferFmt;
            picture.inputWidth = width;
            picture.inputHeight = height;
            picture.inputPitch = pitch;
            picture.inputTimeStamp = frameIndex;
            picture.inputDuration = 1;
            picture.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
            check(api.nvEncEncodePicture(encoder, &picture), "nvEncEncodePicture");
            NV_ENC_LOCK_BITSTREAM output{};
            output.version = NV_ENC_LOCK_BITSTREAM_VER;
            output.outputBitstream = slot.bitstream;
            check(api.nvEncLockBitstream(encoder, &output), "nvEncLockBitstream");
            encodeMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
            const auto* bytes = static_cast<const uint8_t*>(output.bitstreamBufferPtr);
            std::vector<uint8_t> packet(bytes, bytes + output.bitstreamSizeInBytes);
            check(api.nvEncUnlockBitstream(encoder, slot.bitstream), "nvEncUnlockBitstream");
            queuePacket(std::move(packet));
            ++frameIndex;
        }
        check(api.nvEncUnmapInputResource(encoder, mapped.mappedResource), "nvEncUnmapInputResource");
        const CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS signal{};
        check(cuda.signal(&slot.released, &signal, 1, stream), "cuSignalExternalSemaphoresAsync");
    }

    // Packets queue here so that a slow muxer does not hold NVENC surfaces.
    void queuePacket(std::vector<uint8_t> packet) {
        std::unique_lock lock(packetMutex);
        packetChanged.wait(lock, [&] { return queuedBytes < packetLimit || writerError; });
        if (writerError) std::rethrow_exception(writerError);
        queuedBytes += packet.size();
        peakQueuedBytes = std::max(peakQueuedBytes, queuedBytes);
        packets.push_back(std::move(packet));
        packetChanged.notify_all();
    }

    void write() {
        try {
            for (;;) {
                std::vector<uint8_t> packet;
                {
                    std::unique_lock lock(packetMutex);
                    packetChanged.wait(lock, [&] { return !packets.empty() || writerClosing; });
                    if (packets.empty()) break;
                    packet = std::move(packets.front());
                    packets.pop_front();
                }
                const auto started = std::chrono::steady_clock::now();
                const auto written = std::fwrite(packet.data(), 1, packet.size(), stdout);
                const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
                if (written != packet.size()) throw std::runtime_error("Could not write the encoded bitstream");
                std::lock_guard lock(packetMutex);
                queuedBytes -= packet.size();
                longestWriteMs = std::max(longestWriteMs, elapsed);
                packetChanged.notify_all();
            }
            if (std::fflush(stdout) != 0) throw std::runtime_error("Could not flush the encoded bitstream");
        } catch (...) {
            std::lock_guard lock(packetMutex);
            writerError = std::current_exception();
            packetChanged.notify_all();
        }
    }

    Cuda cuda;
    SharedLibrary nvenc{kNvencLibrary};
    CUdevice cudaDevice = -1;
    CUcontext context = nullptr;
    CUstream stream = nullptr;
    NV_ENCODE_API_FUNCTION_LIST api{};
    void* encoder = nullptr;
    GetMemoryHandle getMemoryHandle = nullptr;
    GetSemaphoreHandle getSemaphoreHandle = nullptr;
    std::array<Slot, bufferCount> slots{};
    struct Job { uint32_t index; int64_t copies; };
    std::deque<uint32_t> free;
    std::deque<Job> queued;
    std::thread thread;
    std::mutex mutex;
    std::condition_variable changed;
    std::exception_ptr error;
    bool initialized = false, closing = false;
    uint64_t frameIndex = 0;
    size_t peakOccupied = 0;
    double encodeMs = 0, reserveWaitMs = 0;
    static constexpr size_t packetLimit = size_t(256) << 20;
    std::deque<std::vector<uint8_t>> packets;
    std::thread writer;
    std::mutex packetMutex;
    std::condition_variable packetChanged;
    std::exception_ptr writerError;
    bool writerClosing = false;
    size_t queuedBytes = 0, peakQueuedBytes = 0;
    double longestWriteMs = 0;
};

DirectEncoder::DirectEncoder(VkDevice device, VkPhysicalDevice physical, uint32_t width, uint32_t height,
                             uint32_t numerator, uint32_t denominator, const EncoderConfig& config)
    : impl_(std::make_unique<Impl>(device, physical, width, height, numerator, denominator, config)) { impl_->start(); }

std::vector<NvencCodec> DirectEncoder::probe(VkPhysicalDevice physical) {
    Cuda cuda;
    SharedLibrary nvenc{kNvencLibrary};
    const CUdevice device = cudaDeviceFor(cuda, physical);
    CUcontext context = nullptr;
    check(cuda.retain(&context, device), "cuDevicePrimaryCtxRetain");
    std::vector<NvencCodec> codecs;
    void* encoder = nullptr;
    NV_ENCODE_API_FUNCTION_LIST api{};
    try {
        check(cuda.push(context), "cuCtxPushCurrent");
        api.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        check(nvenc.symbol<decltype(NvEncodeAPICreateInstance)>("NvEncodeAPICreateInstance")(&api),
              "NvEncodeAPICreateInstance");
        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open{};
        open.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
        open.apiVersion = NVENCAPI_VERSION;
        open.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
        open.device = context;
        check(api.nvEncOpenEncodeSessionEx(&open, &encoder), "nvEncOpenEncodeSessionEx");
        for (const auto codec : {EncoderConfig::Codec::H264, EncoderConfig::Codec::Hevc, EncoderConfig::Codec::Av1}) {
            codecs.push_back(queryCodec(api, encoder, codec));
        }
    } catch (...) {
        if (encoder) api.nvEncDestroyEncoder(encoder);
        CUcontext popped{};
        cuda.pop(&popped);
        cuda.release(device);
        throw;
    }
    api.nvEncDestroyEncoder(encoder);
    CUcontext popped{};
    cuda.pop(&popped);
    cuda.release(device);
    return codecs;
}

DirectEncoder::~DirectEncoder() = default;
uint32_t DirectEncoder::pitch() const { return impl_->pitch; }
double DirectEncoder::reserve(std::span<EncoderSurface> surfaces) { return impl_->reserve(surfaces); }
void DirectEncoder::enqueue(std::span<const EncoderSurface> surfaces, int64_t copies) { impl_->enqueue(surfaces, copies); }
void DirectEncoder::finish() { impl_->finish(); }

} // namespace framaleon

