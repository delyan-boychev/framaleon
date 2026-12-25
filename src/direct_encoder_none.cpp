// SPDX-License-Identifier: GPL-3.0-or-later
// For systems without the direct path to NVENC. framaleon.py then sends the frames to FFmpeg through a pipe.
#include "direct_encoder.h"

#include <stdexcept>

namespace framaleon {
namespace {
[[noreturn]] void unavailable() { throw std::runtime_error("The direct path to NVENC is only written for Linux"); }
} // namespace

class DirectEncoder::Impl {};

DirectEncoder::DirectEncoder(VkDevice, VkPhysicalDevice, uint32_t, uint32_t, uint32_t, uint32_t, const EncoderConfig&) {
    unavailable();
}
DirectEncoder::~DirectEncoder() = default;
std::vector<NvencCodec> DirectEncoder::probe(VkPhysicalDevice) { unavailable(); }
uint32_t DirectEncoder::pitch() const { unavailable(); }
double DirectEncoder::reserve(std::span<EncoderSurface>) { unavailable(); }
void DirectEncoder::enqueue(std::span<const EncoderSurface>, int64_t) { unavailable(); }
void DirectEncoder::finish() { unavailable(); }

} // namespace framaleon
