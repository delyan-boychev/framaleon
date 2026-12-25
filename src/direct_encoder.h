#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace framaleon {

// Output format: an H.264, HEVC or AV1 elementary stream at constant QP or a VBR/CBR bitrate.
struct EncoderConfig {
    enum class Codec { H264, Hevc, Av1 };
    enum class Rate { ConstQp, Vbr, Cbr };
    Codec codec = Codec::H264;
    Rate rate = Rate::ConstQp;
    uint32_t qp = 16;        // on H.264's 0..51 scale; AV1's 0..255 quantizer index is 5x it
    uint32_t bitrate = 0;    // bits per second: VBR's average (peak 2x) or CBR's rate

    // Parses FRAMALEON_NVENC_CODEC (h264, hevc, av1) and FRAMALEON_NVENC_RATE (constqp:QP, vbr:BITS, cbr:BITS).
    // nullptr keeps the default. Throws std::runtime_error for anything else.
    static EncoderConfig parse(const char* codec, const char* rate);
    const char* codecName() const;
};

struct NvencCodec {
    EncoderConfig::Codec codec;
    bool supported = false;
    int maxWidth = 0, maxHeight = 0;
    bool vbr = false, cbr = false, constQp = false;
};

struct EncoderSurface {
    uint32_t index = 0;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkSemaphore ready = VK_NULL_HANDLE;
    VkSemaphore released = VK_NULL_HANDLE;
    bool recycled = false;
};

class DirectEncoder {
public:
    DirectEncoder(VkDevice device, VkPhysicalDevice physical, uint32_t width, uint32_t height,
                  uint32_t fpsNumerator, uint32_t fpsDenominator, const EncoderConfig& config = {});
    ~DirectEncoder();

    // The codecs NVENC offers on this device. Throws std::runtime_error when CUDA or NVENC is unavailable.
    static std::vector<NvencCodec> probe(VkPhysicalDevice physical);

    uint32_t pitch() const;
    // Returns the time spent waiting for free surfaces, in milliseconds.
    double reserve(std::span<EncoderSurface> surfaces);
    void enqueue(std::span<const EncoderSurface> surfaces, int64_t anchorCopies);
    void finish();

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace framaleon
