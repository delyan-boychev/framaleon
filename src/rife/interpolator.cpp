// SPDX-License-Identifier: GPL-3.0-or-later
#include "rife/interpolator.h"

#include "vk/shader.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <numbers>
#include <stdexcept>

namespace framaleon::rife {
namespace {

constexpr uint32_t kBufferBindings = 5, kSampled0 = 5, kSampled1 = 6, kStorageImage = 7, kOverlay = 8, kHold = 9;
constexpr uint32_t kMaxSets = 512, kPushBytes = 32;

// Kinds of layers with more than one kernel, per block.
enum Choice : uint32_t { kDown0, kDown1, kProducts, kDeconv, kChoices };

// Step labels for GPU timestamps.
constexpr const char* kInputLabels[] = {"block0 input", "block1 input", "block2 input", "block3 input"};
constexpr const char* kDownLabels[] = {"block0 down", "block1 down", "block2 down", "block3 down"};
constexpr const char* kTransformLabels[] = {"block0 res transform", "block1 res transform", "block2 res transform",
                                            "block3 res transform"};
constexpr const char* kProductLabels[] = {"block0 res products", "block1 res products", "block2 res products",
                                          "block3 res products"};
constexpr const char* kInverseLabels[] = {"block0 res inverse", "block1 res inverse", "block2 res inverse",
                                          "block3 res inverse"};
constexpr const char* kDeconvLabels[] = {"block0 deconv", "block1 deconv", "block2 deconv", "block3 deconv"};
constexpr const char* kAccumulateLabels[] = {"block0 accumulate", "block1 accumulate", "block2 accumulate",
                                             "block3 accumulate"};

uint32_t groups(uint32_t size, uint32_t local) { return (size + local - 1) / local; }
uint32_t elements4(uint32_t channels) { return (channels + 3) / 4; }

// Workgroup shape of winograd_gemm.comp: tile lanes x output lanes = 128. Picks the one that pads the fewest tiles.
// `tuned` skips shapes that are slow on some GPUs. All give the same result.
struct GemmShape {
    uint32_t tileLanes = 16, perThread = 8;
    bool operator==(const GemmShape& other) const {
        return tileLanes == other.tileLanes && perThread == other.perThread;
    }
};

GemmShape gemmShape(uint32_t tiles, uint32_t channels, bool tuned) {
    GemmShape best;
    double bestCost = 1e30;
    const uint32_t maxPerThread = tuned && tiles >= 512 ? 4 : 8;
    for (uint32_t tileLanes : {32u, 16u, 8u, 4u}) {
        if (tuned && tileLanes == 32) continue;
        if (channels % (4 * (128 / tileLanes))) continue;
        for (uint32_t perThread = 1; perThread <= maxPerThread; ++perThread) {
            const uint32_t block = tileLanes * perThread;
            const double cost = double(groups(tiles, block) * block) * (1.0 + 0.5 / perThread);
            if (cost < bestCost) {
                bestCost = cost;
                best = {tileLanes, perThread};
            }
        }
    }
    return best;
}

// Tiles per workgroup of the Winograd transforms. 16 stays within the limits every Vulkan device guarantees.
constexpr uint32_t kStageTiles = 16;

void check(VkResult result, const char* what) {
    if (result != VK_SUCCESS) throw std::runtime_error(std::string(what) + " failed: " + std::to_string(int(result)));
}

// The nearest FP16 number. Weights are far below its limit of 65504.
uint32_t toHalf(double value) {
    const uint32_t sign = std::signbit(value) ? 0x8000u : 0u;
    const double size = std::abs(value);
    if (size < 0x1p-14) return sign | uint32_t(std::nearbyint(size * 0x1p24));
    if (size >= 65520) throw std::runtime_error("A RIFE weight is too large for FP16");
    int exponent = 0;
    const double fraction = std::frexp(size, &exponent);   // 0.5..1; rounding up to 1 carries into the exponent
    return sign | (uint32_t(exponent + 13) * 1024 + uint32_t(std::nearbyint(fraction * 2048)));
}

// Packs all layers into one buffer of vec4s and records each layer's offsets.
struct Packer {
    std::vector<float> data;

    uint32_t offset() const { return uint32_t(data.size() / 4); }

    // strided_conv.comp: [32 outputs][input / 4][tap 9], then the biases.
    std::pair<uint32_t, uint32_t> strided(const Conv& conv) {
        const uint32_t base = offset();
        for (uint32_t block = 0; block < (conv.outputs + 31) / 32; ++block)
            for (uint32_t c = 0; c < elements4(conv.inputs); ++c)
                for (uint32_t tap = 0; tap < 9; ++tap)
                    for (uint32_t o = 0; o < 32; ++o)
                        for (uint32_t i = 0; i < 4; ++i) {
                            const uint32_t input = 4 * c + i, output = 32 * block + o;
                            const bool real = input < conv.inputs && output < conv.outputs;
                            data.push_back(real ? conv.weights[(output * conv.inputs + input) * 9 + tap] : 0.f);
                        }
        const uint32_t bias = offset();
        data.insert(data.end(), conv.bias.begin(), conv.bias.end());
        return {base, bias};
    }

    // winograd_gemm.comp: [position 36][input / 4][output] with U = G g G^T, then the biases. half: U as FP16, two
    // numbers per word, with its offset in uvec2.
    std::pair<uint32_t, uint32_t> winograd(const Conv& conv, bool half) {
        // The points of winograd.glsl.
        static constexpr double R = std::numbers::sqrt2;
        static constexpr double G[6][3] = {{1, 0, 0}, {1, R / 2, 0.5}, {1, -R / 2, 0.5},
                                           {1, R, 2}, {1, -R, 2},      {0, 0, 1}};
        const uint32_t base = offset() * (half ? 2 : 1);
        double left = 0;   // the first number of a word
        for (uint32_t position = 0; position < 36; ++position)
            for (uint32_t c = 0; c < elements4(conv.inputs); ++c)
                for (uint32_t output = 0; output < conv.outputs; ++output)
                    for (uint32_t i = 0; i < 4; ++i) {
                        const uint32_t input = 4 * c + i;
                        const float* g = &conv.weights[(output * conv.inputs + input) * 9];
                        double u = 0;
                        for (uint32_t ky = 0; ky < 3; ++ky)
                            for (uint32_t kx = 0; kx < 3; ++kx)
                                u += G[position / 6][ky] * g[ky * 3 + kx] * G[position % 6][kx];
                        if (!half) data.push_back(float(u));
                        else if (i % 2) data.push_back(std::bit_cast<float>(toHalf(left) | toHalf(u) << 16));
                        left = u;
                    }
        const uint32_t bias = offset();
        data.insert(data.end(), conv.bias.begin(), conv.bias.end());
        return {base, bias};
    }

    // deconv_shuffle.comp: [input / 4][ky 4][kx 4][sub-pixel 4][channel 5], then the 20 biases.
    std::pair<uint32_t, uint32_t> deconv(const Conv& conv) {
        const uint32_t base = offset();
        for (uint32_t g = 0; g < elements4(conv.inputs); ++g)
            for (uint32_t tap = 0; tap < 16; ++tap)
                for (uint32_t s = 0; s < 4; ++s)
                    for (uint32_t c = 0; c < 5; ++c)
                        for (uint32_t i = 0; i < 4; ++i) {
                            const uint32_t input = 4 * g + i, channel = 4 * c + s;
                            data.push_back(input < conv.inputs ? conv.weights[(channel * conv.inputs + input) * 16 + tap] : 0.f);
                        }
        const uint32_t bias = offset();
        data.insert(data.end(), conv.bias.begin(), conv.bias.begin() + 20);
        return {base, bias};
    }
};

Model shapesOf(const Model& model) {
    const auto shape = [](const Conv& conv) {
        Conv result;
        result.inputs = conv.inputs;
        result.outputs = conv.outputs;
        result.kernel = conv.kernel;
        result.stride = conv.stride;
        return result;
    };
    Model result;
    result.half = model.half;
    for (size_t b = 0; b < model.blocks.size(); ++b) {
        const Block& from = model.blocks[b];
        Block& to = result.blocks[b];
        to.scale = from.scale;
        to.down0 = shape(from.down0);
        to.down1 = shape(from.down1);
        for (size_t r = 0; r < from.residual.size(); ++r) to.residual[r] = shape(from.residual[r]);
        to.deconv = shape(from.deconv);
    }
    return result;
}

uint32_t roundTo(double value, uint32_t step) { return uint32_t(std::lround(value / step)) * step; }

} // namespace

Weights::Weights(VkContext& context, const Model& model) : context_(context), shapes_(shapesOf(model)) {
    Packer packer;
    for (size_t b = 0; b < model.blocks.size(); ++b) {
        const Block& block = model.blocks[b];
        std::vector<Layer> blockLayers;
        const auto add = [&](std::pair<uint32_t, uint32_t> offsets) { blockLayers.push_back({offsets.first, offsets.second}); };
        for (const Conv* down : {&block.down0, &block.down1}) {
            if (down->stride != 2 || down->outputs % 8) {
                throw std::runtime_error("RIFE down convolutions must be stride 2 with a multiple of 8 outputs");
            }
            add(packer.strided(*down));
        }
        for (const Conv& residual : block.residual) {
            if (residual.outputs % 32 || residual.inputs != residual.outputs) {
                throw std::runtime_error("RIFE residual convolutions need a multiple of 32 channels");
            }
            add(packer.winograd(residual, model.storesHalf(b)));
        }
        add(packer.deconv(block.deconv));
        layers_.push_back(std::move(blockLayers));
    }
    buffer_ = context_.createDeviceBuffer(packer.data.size() * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                                  VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (!buffer_.buffer || !context_.uploadBuffer(buffer_, packer.data.data(), packer.data.size() * 4)) {
        context_.destroy(buffer_);
        throw std::runtime_error("Could not upload RIFE weights");
    }
}

Weights::~Weights() { context_.destroy(buffer_); }

FlowSize chooseFlowSize(const std::string& spec, uint32_t frameWidth, uint32_t frameHeight) {
    if (frameWidth == 0 || frameHeight == 0) throw std::invalid_argument("Frame size must not be zero");
    FlowSize size;
    unsigned width = 0, height = 0;
    char extra = 0;
    const auto preset = std::find_if(kFlowPresets.begin(), kFlowPresets.end(),
                                     [&](const FlowPreset& p) { return spec == p.name || spec == p.oldName; });
    if (preset != kFlowPresets.end()) {
        size.height = preset->rows;
    } else if (std::sscanf(spec.c_str(), "%ux%u%c", &width, &height, &extra) == 2) {
        size = {width, height};
    } else if (spec.find_first_not_of("0123456789") == std::string::npos && !spec.empty() && spec.size() < 6) {
        size.height = uint32_t(std::stoul(spec));
    } else {
        throw std::invalid_argument("Motion detail must be low, medium, high, max, WIDTHxHEIGHT or HEIGHT, "
                                    "not '" + spec + "'");
    }
    if (!size.width) size.width = std::max(8u, roundTo(double(size.height) * frameWidth / frameHeight, 8));
    if (size.width < 32 || size.height < 32 || size.width > 4096 || size.height > 4096) {
        throw std::invalid_argument("Flow size " + std::to_string(size.width) + "x" + std::to_string(size.height) +
                                    " is outside 32..4096");
    }
    return size;
}

uint32_t Interpolator::warpSamplerFromName(const std::string& name) {
    static const char* const names[] = {"bilinear", "catmull", "keys", "catmull-noclamp", "catmull5", "keys5",
                                        "sharp5"};
    for (uint32_t i = 0; i < std::size(names); ++i) {
        if (name == names[i]) return i;
    }
    throw std::invalid_argument("Warp sampler must be bilinear, catmull, keys, catmull-noclamp, catmull5, keys5 or "
                                "sharp5, not '" + name + "'");
}

Interpolator::Interpolator(VkContext& context, const Model& model, const std::string& shaderDirectory,
                           uint32_t frameWidth, uint32_t frameHeight, uint32_t flowWidth, uint32_t flowHeight)
    : Interpolator(context, std::make_shared<const Weights>(context, model), shaderDirectory, frameWidth, frameHeight,
                   flowWidth, flowHeight) {}

Interpolator::Interpolator(VkContext& context, std::shared_ptr<const Weights> weights,
                           const std::string& shaderDirectory, uint32_t frameWidth, uint32_t frameHeight,
                           uint32_t flowWidth, uint32_t flowHeight)
    : context_(context), shaderDirectory_(shaderDirectory), weights_(std::move(weights)), frameWidth_(frameWidth),
      frameHeight_(frameHeight), flowWidth_(flowWidth), flowHeight_(flowHeight),
      // The coarsest block runs at 1/32 of the network size.
      netWidth_((flowWidth + 31) / 32 * 32), netHeight_((flowHeight + 31) / 32 * 32) {
    if (flowWidth < 32 || flowHeight < 32) throw std::runtime_error("RIFE flow size must be at least 32x32");
    if (const char* name = std::getenv("FRAMALEON_WARP_SAMPLER")) {
        warpSampler_ = warpSamplerFromName(name);
        if (warpSampler_ != kSharp5) std::fprintf(stderr, "RIFE synthesis: warp sampler %s\n", name);
    }
    // downscale.comp holds its source region in shared memory, so larger ratios use smaller tiles.
    downscaleMaxScale_ = std::max({4u, (frameWidth + flowWidth - 1) / flowWidth, (frameHeight + flowHeight - 1) / flowHeight});
    if (downscaleMaxScale_ > 16) throw std::runtime_error("RIFE frames may be at most 16x the flow size per axis");
    const VkDevice device = context_.device();

    std::vector<VkDescriptorSetLayoutBinding> bindings;
    for (uint32_t i = 0; i < kBufferBindings; ++i) {
        bindings.push_back({i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
    }
    bindings.push_back({kSampled0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
    bindings.push_back({kSampled1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
    bindings.push_back({kStorageImage, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
    bindings.push_back({kOverlay, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
    bindings.push_back({kHold, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
    VkDescriptorSetLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.bindingCount = uint32_t(bindings.size());
    layoutInfo.pBindings = bindings.data();
    check(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &setLayout_), "vkCreateDescriptorSetLayout");
    const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, kPushBytes};
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipelineLayoutInfo.setLayoutCount = 1;
    pipelineLayoutInfo.pSetLayouts = &setLayout_;
    pipelineLayoutInfo.pushConstantRangeCount = 1;
    pipelineLayoutInfo.pPushConstantRanges = &push;
    check(vkCreatePipelineLayout(device, &pipelineLayoutInfo, nullptr, &pipelineLayout_), "vkCreatePipelineLayout");
    const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kBufferBindings * kMaxSets},
                                          {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4 * kMaxSets},
                                          {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kMaxSets}};
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = kMaxSets;
    poolInfo.poolSizeCount = uint32_t(std::size(sizes));
    poolInfo.pPoolSizes = sizes;
    check(vkCreateDescriptorPool(device, &poolInfo, nullptr, &pool_), "vkCreateDescriptorPool");
    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = samplerInfo.minFilter = VK_FILTER_LINEAR;   // synthesize.comp filters; others use texelFetch
    samplerInfo.addressModeU = samplerInfo.addressModeV = samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    check(vkCreateSampler(device, &samplerInfo, nullptr, &sampler_), "vkCreateSampler");

    const Model& model = weights_->shapes();
    const VkDeviceSize pixels = VkDeviceSize(netWidth_) * netHeight_;
    const VkBufferUsageFlags storage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                       VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    // Largest activation of any block.
    VkDeviceSize activation = 0;
    for (const Block& block : model.blocks) {
        const VkDeviceSize area = pixels / (VkDeviceSize(block.scale) * block.scale);
        activation = std::max({activation, elements4(block.down0.outputs) * area / 4,
                               elements4(block.down1.outputs) * area / 16});
    }
    for (auto& small : small_) small = context_.createDeviceBuffer(pixels * 8, storage);
    flow_ = context_.createDeviceBuffer(pixels * 16, storage);
    mask_ = context_.createDeviceBuffer(pixels * 4, storage);
    blockInput_ = context_.createDeviceBuffer(elements4(Model::kLaterInputs) * pixels * 8, storage);
    for (auto& buffer : activation_) buffer = context_.createDeviceBuffer(activation * 8, storage);
    shuffled_ = context_.createDeviceBuffer(pixels * 32, storage);
    // Winograd intermediates: 36 values per 4x4 tile and channel.
    VkDeviceSize winograd = 0;
    for (size_t b = 0; b < model.blocks.size(); ++b) {
        const Block& block = model.blocks[b];
        const uint32_t w = netWidth_ / (4 * block.scale), h = netHeight_ / (4 * block.scale);
        winograd = std::max(winograd, VkDeviceSize(model.storesHalf(b) ? 8 : 16) * 36 *
                                          elements4(block.residual[0].outputs) * groups(w, 4) * groups(h, 4));
    }
    transformed_ = context_.createDeviceBuffer(winograd, storage);
    products_ = context_.createDeviceBuffer(winograd, storage);
    if (padded()) {
        const VkDeviceSize flowPixels = VkDeviceSize(flowWidth_) * flowHeight_;
        flowCrop_ = context_.createDeviceBuffer(flowPixels * 16, storage);
        maskCrop_ = context_.createDeviceBuffer(flowPixels * 4, storage);
        if (!flowCrop_.buffer || !maskCrop_.buffer) throw std::runtime_error("Could not allocate RIFE buffers");
    }
    for (const BufferRes* buffer : {&small_[0], &small_[1], &flow_, &mask_, &blockInput_, &activation_[0],
                                    &activation_[1], &shuffled_, &transformed_, &products_}) {
        if (!buffer->buffer) throw std::runtime_error("Could not allocate RIFE buffers");
    }
    buildNetwork();
    chooseKernels();
}

Interpolator::~Interpolator() {
    const VkDevice device = context_.device();
    vkDeviceWaitIdle(device);
    for (auto& [key, pipeline] : pipelines_) context_.destroy(pipeline);
    for (BufferRes* buffer : {&small_[0], &small_[1], &flow_, &mask_, &blockInput_, &activation_[0],
                              &activation_[1], &shuffled_, &transformed_, &products_, &flowCrop_, &maskCrop_}) {
        context_.destroy(*buffer);
    }
    vkDestroySampler(device, sampler_, nullptr);
    vkDestroyDescriptorPool(device, pool_, nullptr);
    vkDestroyPipelineLayout(device, pipelineLayout_, nullptr);
    vkDestroyDescriptorSetLayout(device, setLayout_, nullptr);
}

VkPipeline Interpolator::pipeline(const std::string& shader, std::vector<uint32_t> constants) {
    auto key = std::make_pair(shader, constants);
    if (const auto found = pipelines_.find(key); found != pipelines_.end()) return found->second;
    std::vector<VkSpecializationMapEntry> entries;
    for (uint32_t i = 0; i < constants.size(); ++i) entries.push_back({i, i * 4, 4});
    const VkSpecializationInfo specialization{uint32_t(entries.size()), entries.data(), constants.size() * 4,
                                              constants.data()};
    std::string error;
    const VkPipeline result = context_.createComputePipeline(readSpirv(shaderDirectory_ + "/" + shader + ".spv"),
                                                             pipelineLayout_, error, &specialization);
    if (!result) throw std::runtime_error("RIFE pipeline " + shader + ": " + error);
    pipelines_.emplace(std::move(key), result);
    return result;
}

VkDescriptorSet Interpolator::bufferSet(std::initializer_list<Binding> bindings) {
    return imageSet(bindings, nullptr, nullptr, nullptr);
}

VkDescriptorSet Interpolator::imageSet(std::initializer_list<Binding> buffers, const ImageRes* sampled0,
                                       const ImageRes* sampled1, const ImageRes* storage, const ImageRes* overlay,
                                       const ImageRes* hold) {
    VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocation.descriptorPool = pool_;
    allocation.descriptorSetCount = 1;
    allocation.pSetLayouts = &setLayout_;
    VkDescriptorSet set;
    check(vkAllocateDescriptorSets(context_.device(), &allocation, &set), "vkAllocateDescriptorSets");
    std::vector<VkDescriptorBufferInfo> bufferInfo;
    bufferInfo.reserve(buffers.size());
    std::vector<VkDescriptorImageInfo> imageInfo;
    imageInfo.reserve(5);
    std::vector<VkWriteDescriptorSet> writes;
    for (const Binding& binding : buffers) {
        bufferInfo.push_back({binding.buffer->buffer, 0, VK_WHOLE_SIZE});
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = set;
        write.dstBinding = binding.slot;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        write.pBufferInfo = &bufferInfo.back();
        writes.push_back(write);
    }
    const auto image = [&](uint32_t slot, const ImageRes* source, VkDescriptorType type) {
        if (!source) return;
        imageInfo.push_back({type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ? VK_NULL_HANDLE : sampler_, source->view,
                             VK_IMAGE_LAYOUT_GENERAL});
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = set;
        write.dstBinding = slot;
        write.descriptorCount = 1;
        write.descriptorType = type;
        write.pImageInfo = &imageInfo.back();
        writes.push_back(write);
    };
    image(kSampled0, sampled0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
    image(kSampled1, sampled1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
    image(kStorageImage, storage, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
    image(kOverlay, overlay, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
    image(kHold, hold, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
    vkUpdateDescriptorSets(context_.device(), uint32_t(writes.size()), writes.data(), 0, nullptr);
    return set;
}

void Interpolator::buildNetwork() {
    const Model& model = weights_->shapes();
    using Layer = Weights::Layer;
    const std::vector<std::vector<Layer>>& layers = weights_->layers();
    const BufferRes& weights = weights_->buffer();

    options_.assign(kChoices * model.blocks.size(), {});
    for (int variant = 0; variant < 2; ++variant) {
        const BufferRes& image0 = small_[variant];
        const BufferRes& image1 = small_[1 - variant];
        std::vector<Step>& steps = network_[variant];
        for (size_t b = 0; b < model.blocks.size(); ++b) {
            const Block& block = model.blocks[b];
            const uint32_t s = block.scale, width = netWidth_ / s, height = netHeight_ / s;
            const uint32_t first = b == 0 ? 1u : 0u;
            Step input;
            input.pipeline = pipeline("block_input");
            input.set = bufferSet({{0, &image0}, {1, &image1}, {2, &flow_}, {3, &mask_}, {4, &blockInput_}});
            input.push = {netWidth_, netHeight_, width, height, s, first, 0};
            input.timestepWord = 6;
            input.label = kInputLabels[b];
            input.groups[0] = groups(width, 16);
            input.groups[1] = groups(height, 16);
            steps.push_back(input);

            const auto conv = [&](Choice kind, const Conv& c, const Layer& layer, const BufferRes& from,
                                  uint32_t inWidth, uint32_t inHeight, const BufferRes& to) {
                Step step;
                step.label = kDownLabels[b];
                step.set = bufferSet({{0, &from}, {1, &weights}, {4, &to}});
                const uint32_t outWidth = inWidth / c.stride, outHeight = inHeight / c.stride;
                step.push = {inWidth, inHeight, outWidth, outHeight, layer.weights, layer.bias};
                const uint32_t in4 = elements4(c.inputs), out4 = elements4(c.outputs), blocks = groups(c.outputs, 32);
                std::vector<Option> options{
                    {"strided_conv", {in4, out4}, {groups(outWidth, 16), groups(outHeight, 8), blocks}}};
                for (const auto& [tileWidth, lanes] : {std::pair{16u, 2u}, std::pair{8u, 1u}}) {
                    options.push_back({"strided_conv_direct", {in4, out4, tileWidth, lanes, 4 * tileWidth * lanes},
                                       {groups(outWidth, tileWidth), groups(outHeight, 2 * lanes), blocks}});
                }
                offer(step, kChoices * uint32_t(b) + kind, std::move(options));
                steps.push_back(step);
            };
            const std::string stored = model.storesHalf(b) ? "_half" : "";   // the Winograd shaders, compiled for it
            conv(kDown0, block.down0, layers[b][0], blockInput_, width, height, activation_[0]);
            conv(kDown1, block.down1, layers[b][1], activation_[0], width / 2, height / 2, activation_[1]);
            for (size_t r = 0; r < block.residual.size(); ++r) {
                const bool even = r % 2 == 0;
                const uint32_t channels = block.residual[r].outputs, w = width / 4, h = height / 4;
                const BufferRes &from = activation_[even ? 1 : 0], &to = activation_[even ? 0 : 1];
                const uint32_t tilesX = groups(w, 4), tilesY = groups(h, 4), tiles = tilesX * tilesY;
                const uint32_t groups4 = elements4(channels);
                const Layer& layer = layers[b][2 + r];
                Step transform;
                transform.label = kTransformLabels[b];
                transform.pipeline = pipeline("winograd_input" + stored, {6 * kStageTiles, kStageTiles});
                transform.set = bufferSet({{0, &from}, {4, &transformed_}});
                transform.push = {w, h, tilesX, tilesY, groups4};
                transform.groups[0] = groups(tiles, kStageTiles);
                transform.groups[1] = groups4;
                steps.push_back(transform);
                Step products;
                products.label = kProductLabels[b];
                products.set = bufferSet({{0, &transformed_}, {1, &weights}, {4, &products_}});
                products.push = {tiles, layer.weights};
                offer(products, kChoices * uint32_t(b) + kProducts, gemmOptions(tiles, channels, stored));
                steps.push_back(products);
                Step finish;
                finish.label = kInverseLabels[b];
                finish.pipeline = pipeline("winograd_output" + stored, {6 * kStageTiles, kStageTiles});
                finish.set = bufferSet({{0, &from}, {1, &weights}, {2, &products_}, {4, &to}});
                finish.push = {w, h, tilesX, tilesY, groups4, layer.bias};
                finish.groups[0] = groups(tiles, kStageTiles);
                finish.groups[1] = groups4;
                steps.push_back(finish);
            }
            // The last block runs at the network size, so the deconvolution adds to the estimate directly.
            const bool fold = s == 1 && b > 0 && width == netWidth_ && height == netHeight_;
            Step deconv;
            deconv.set = bufferSet({{0, &activation_[1]}, {1, &weights}, {2, &flow_}, {3, &mask_}, {4, &shuffled_}});
            deconv.push = {width / 4, height / 4, layers[b][10].weights, layers[b][10].bias};
            const uint32_t in4 = elements4(block.deconv.inputs), add = fold ? 1u : 0u;
            std::vector<Option> options{{"deconv_shuffle", {in4, add}, {groups(width / 4, 8), groups(height / 4, 8), 1}}};
            for (const uint32_t columns : {16u, 8u}) {
                options.push_back({"deconv_shuffle_direct", {in4, add, columns, 16 * columns},
                                   {groups(width / 4, columns), groups(height / 4, 2), 1}});
            }
            offer(deconv, kChoices * uint32_t(b) + kDeconv, std::move(options));
            deconv.label = kDeconvLabels[b];
            steps.push_back(deconv);
            if (fold) continue;

            Step accumulate;
            accumulate.pipeline = pipeline("accumulate");
            accumulate.set = bufferSet({{0, &shuffled_}, {2, &flow_}, {3, &mask_}});
            accumulate.push = {netWidth_, netHeight_, width, height, s, first};
            accumulate.groups[0] = groups(netWidth_, 16);
            accumulate.groups[1] = groups(netHeight_, 16);
            accumulate.label = kAccumulateLabels[b];
            steps.push_back(accumulate);
        }
        if (padded()) {
            Step crop;
            crop.pipeline = pipeline("crop");
            crop.set = bufferSet({{0, &flowCrop_}, {1, &maskCrop_}, {2, &flow_}, {3, &mask_}});
            crop.push = {netWidth_, flowWidth_, flowHeight_};
            crop.groups[0] = groups(flowWidth_, 16);
            crop.groups[1] = groups(flowHeight_, 16);
            crop.label = "crop";
            steps.push_back(crop);
        }
    }
}

// The kernels for the matrix products, the default first.
std::vector<Interpolator::Option> Interpolator::gemmOptions(uint32_t tiles, uint32_t channels,
                                                            const std::string& stored) {
    std::vector<Option> options;
    const auto shared = [&](const GemmShape& shape) {
        options.push_back({"winograd_gemm" + stored, {elements4(channels), shape.tileLanes, shape.perThread},
                           {groups(tiles, shape.tileLanes * shape.perThread), channels / (4 * (128 / shape.tileLanes)), 36}});
    };
    const GemmShape original = gemmShape(tiles, channels, false), tuned = gemmShape(tiles, channels, true);
    shared(original);
    if (!(tuned == original)) shared(tuned);
    for (const auto& [threads, lanes] : {std::pair{32u, 8u}, std::pair{32u, 4u}, std::pair{64u, 4u}}) {
        const uint32_t outputs = 4 * (threads / lanes);
        if (channels % outputs) continue;
        options.push_back({"winograd_gemm_direct" + stored, {elements4(channels), lanes, 4, threads},
                           {groups(tiles, 4 * lanes), channels / outputs, 36}});
    }
    return options;
}

void Interpolator::use(Step& step, const Option& option) {
    step.pipeline = pipeline(option.shader, option.constants);
    std::copy(option.groups.begin(), option.groups.end(), step.groups);
}

void Interpolator::offer(Step& step, uint32_t choice, std::vector<Option> options) {
    use(step, options.front());
    step.choice = int(choice);
    options_[choice] = std::move(options);
}

void Interpolator::barrier(VkCommandBuffer cmd) {
    VkMemoryBarrier memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    memory.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    memory.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &memory, 0,
                         nullptr, 0, nullptr);
}

void Interpolator::bind(VkCommandBuffer cmd, const Step& step, const float* timestep) {
    uint32_t push[kPushBytes / 4] = {};
    std::copy(step.push.begin(), step.push.end(), push);
    if (step.timestepWord >= 0 && timestep) std::memcpy(&push[step.timestepWord], timestep, 4);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, step.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0, 1, &step.set, 0, nullptr);
    vkCmdPushConstants(cmd, pipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, kPushBytes, push);
}

void Interpolator::run(const Step& step, const float* timestep) {
    bind(context_.cmd(), step, timestep);
    vkCmdDispatch(context_.cmd(), step.groups[0], step.groups[1], step.groups[2]);
    if (stamp_) stamp_(step.label);
}

void Interpolator::record(const ImageRes& first, uint64_t firstId, const ImageRes& second, uint64_t secondId,
                          float timestep, const ImageRes& output, const ImageRes* overlay, const ImageRes* hold) {
    estimate(first, firstId, second, secondId, timestep);
    synthesize(first, second, output, overlay, hold);
}

void Interpolator::estimate(const ImageRes& first, uint64_t firstId, const ImageRes& second, uint64_t secondId,
                            float timestep) {
    // The previous synthesis may still be reading the flow.
    barrier(context_.cmd());
    if (stamp_) stamp_("start");
    // Reuse the slot that already holds a frame, otherwise downscale into the other one.
    int slots[2] = {-1, -1};
    const ImageRes* frames[2] = {&first, &second};
    const uint64_t ids[2] = {firstId, secondId == firstId ? secondId ^ (1ull << 63) : secondId};
    for (int f = 0; f < 2; ++f) {
        for (int s = 0; s < 2; ++s) {
            if (smallIds_[s] == ids[f] && s != slots[0]) slots[f] = s;
        }
    }
    bool downscaled = false;
    for (int f = 0; f < 2; ++f) {
        if (slots[f] >= 0) continue;
        const int slot = f == 1 ? 1 - slots[0] : (slots[1] >= 0 ? 1 - slots[1] : 0);
        slots[f] = slot;
        smallIds_[slot] = ids[f];
        const auto key = std::make_tuple(frames[f]->view, VkImageView(VK_NULL_HANDLE), VkImageView(VK_NULL_HANDLE),
                                         VkImageView(VK_NULL_HANDLE), VkImageView(VK_NULL_HANDLE), slot);
        auto found = imageSets_.find(key);
        if (found == imageSets_.end()) {
            found = imageSets_.emplace(key, imageSet({{4, &small_[slot]}}, frames[f], nullptr, nullptr)).first;
        }
        Step downscale;
        const uint32_t tile = 64 / downscaleMaxScale_;
        downscale.pipeline = downscaleMaxScale_ == 4 ? pipeline("downscale")
                                                     : pipeline("downscale", {tile, downscaleMaxScale_});
        downscale.set = found->second;
        downscale.push = {frameWidth_, frameHeight_, netWidth_, netHeight_, flowWidth_, flowHeight_};
        downscale.groups[0] = groups(flowWidth_, tile);
        downscale.groups[1] = groups(flowHeight_, tile);
        downscale.label = "downscale";
        run(downscale);
        downscaled = true;
    }
    if (downscaled) barrier(context_.cmd());

    for (const Step& step : network_[slots[0]]) {
        run(step, &timestep);
        barrier(context_.cmd());
    }
}

const BufferRes* Interpolator::networkFrame(uint64_t id) const {
    for (int s = 0; s < 2; ++s) {
        if (smallIds_[s] == id) return &small_[s];
    }
    return nullptr;
}

void Interpolator::synthesize(const ImageRes& first, const ImageRes& second, const ImageRes& output,
                              const ImageRes* overlay, const ImageRes* hold, float estimated, float timestep) {
    // Bind the first frame as a placeholder when there is no overlay or hold weight.
    const ImageRes& overlayImage = overlay ? *overlay : first;
    const ImageRes& holdImage = hold ? *hold : first;
    const auto key = std::make_tuple(first.view, second.view, output.view, overlayImage.view, holdImage.view, -1);
    auto found = imageSets_.find(key);
    if (found == imageSets_.end()) {
        found = imageSets_.emplace(key, imageSet({{2, &flow()}, {3, &maskLogits()}}, &first, &second, &output,
                                                 &overlayImage, &holdImage)).first;
    }
    Step step;
    step.pipeline = warpSampler_ == 0 ? pipeline("synthesize") : pipeline("synthesize_options", {warpSampler_});
    step.set = found->second;
    step.push = {frameWidth_, frameHeight_, flowWidth_, flowHeight_, overlay ? 1u : 0u, hold ? 1u : 0u,
                 std::bit_cast<uint32_t>(timestep / estimated),
                 std::bit_cast<uint32_t>((1 - timestep) / (1 - estimated))};
    step.groups[0] = groups(frameWidth_, 16);
    step.groups[1] = groups(frameHeight_, 16);
    step.label = "synthesize";
    run(step);
}

bool Interpolator::loadMotion(const void* flow, const void* logits) {
    const VkDeviceSize pixels = VkDeviceSize(flowWidth_) * flowHeight_;
    return context_.uploadBuffer(this->flow(), flow, pixels * 16) && context_.uploadBuffer(maskLogits(), logits, pixels * 4);
}

} // namespace framaleon::rife
