// SPDX-License-Identifier: GPL-3.0-or-later
// Loads the RIFE 4.6 flow network from ncnn files (flownet.param and flownet.bin).
// The network is four blocks of two strided convolutions, eight residual convolutions and a deconvolution.
#pragma once
#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace framaleon::rife {

struct Conv {
    uint32_t inputs = 0, outputs = 0, kernel = 0, stride = 0;
    std::vector<float> weights;   // [outputs][inputs][kernel][kernel], as ncnn stores them
    std::vector<float> bias;      // [outputs]
};

struct Block {
    uint32_t scale = 1;           // the block runs at 1/scale of the network input
    Conv down0, down1;            // stride-2 convolutions with LeakyReLU
    std::array<Conv, 8> residual; // conv + skip, then LeakyReLU
    Conv deconv;                  // 4x4 stride-2 transposed convolution to 24 channels (6 after the pixel shuffle)
};

struct Model {
    std::array<Block, 4> blocks;
    // First block: two RGB images and the timestep. Later blocks: two warped images, timestep, mask and flow.
    static constexpr uint32_t kFirstInputs = 7, kLaterInputs = 12;
    // Whether a block's residual layers store their Winograd values as FP16. The coarse blocks 0 and 1 cost little time
    // and an error there grows, so they are always FP32.
    bool half = false;
    bool storesHalf(size_t block) const { return half && block >= 2; }
};

// Throws std::runtime_error when the files are missing or are not RIFE 4.6.
Model loadModel(const std::filesystem::path& directory, bool half);

// Model::half for "16", "32" or "auto", which takes 16 on a card that calculates in FP16 itself (nativeHalf). With "auto",
// FRAMALEON_RIFE_BITS can say 16 or 32. Throws std::invalid_argument for anything else.
bool halfStorage(const std::string& bits, bool nativeHalf);

} // namespace framaleon::rife
