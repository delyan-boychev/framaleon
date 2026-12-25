// SPDX-License-Identifier: GPL-3.0-or-later
#include "enhance/hud_net.h"

#include "resources.h"
#include "vk/shader.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <stdexcept>

namespace framaleon {

namespace {
constexpr uint32_t kBuffers = 5, kFirstSampled = 5, kSampled = 6, kFirstStorage = 12, kStorage = 3;
constexpr uint32_t kMaxSets = 256, kPushBytes = 64;
constexpr uint32_t kFileVersion = 3;
// The layers in file order: outputs, inputs, kernel, stride, dilation. The last two belong to the memory.
constexpr const char* kLayerNames[] = {"c1", "c2", "c3", "h1", "h2", "gates", "candidate"};
constexpr uint32_t kPooled = 16, kWidth = 24, kHidden = 12, kCoefficients = 6, kState = 16;
constexpr uint32_t kShapes[7][5] = {{kWidth, kPooled, 3, 2, 1}, {kWidth, kWidth, 3, 1, 2}, {kWidth, kWidth, 3, 2, 1},
                                    {kHidden, 2 * kWidth + kPooled - 2, 1, 1, 1}, {kCoefficients, kHidden, 1, 1, 1},
                                    {2 * kState, 2 * kState, 3, 1, 1}, {kState, 2 * kState, 3, 1, 1}};
constexpr uint32_t kSplit = 2;   // workgroups that share a convolution's output channels
constexpr uint32_t kPool = 4;    // the features' cells, in internal pixels
// The guard's ramps and the hold rule, and the weight below which nothing is held. The network was tested with these.
constexpr float kGuard[4][2] = {{0.06f, 0.24f}, {0.10f, 0.30f}, {0.06f, 0.20f}, {0.06f, 0.24f}};
constexpr float kRule[2][2] = {{0.02f, 0.04f}, {0.2f, 0.3f}};
constexpr float kFloor = 0.05f;

void check(VkResult result, const char* what) {
    if (result != VK_SUCCESS) throw std::runtime_error(std::string(what) + " failed: " + std::to_string(int(result)));
}

uint32_t half(uint32_t size) { return (size + 1) / 2; }   // a 3x3 stride-2 convolution with padding 1

bool hasExtension(VkPhysicalDevice physical, const char* name) {
    uint32_t count = 0;
    vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> available(count);
    vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, available.data());
    return std::any_of(available.begin(), available.end(),
                       [&](const VkExtensionProperties& e) { return std::strcmp(e.extensionName, name) == 0; });
}
} // namespace

const char* hudWeightsPath() {
    if (const char* path = std::getenv("FRAMALEON_HUD_WEIGHTS"); path && *path) return path;
    static const std::string path = hudModelFile();
    return path.c_str();
}

std::pair<uint32_t, uint32_t> hudInternalSize(uint32_t width, uint32_t height, uint32_t lines) {
    if (height <= lines) return {width, height};
    return {std::max(1u, uint32_t(std::lround(double(width) * lines / height))), lines};
}

const char* hudPathName(HudPath path) {
    switch (path) {
    case HudPath::Native: return "native";
    case HudPath::Virtual: return "virtual";
    case HudPath::Shared: return "shared";
    }
    return "?";
}

HudPathChoice chooseHudPath(VkPhysicalDevice physical, bool sizeControl, bool fullSubgroups, const char* forced) {
    VkPhysicalDeviceSubgroupProperties subgroup{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    VkPhysicalDeviceSubgroupSizeControlPropertiesEXT control{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES_EXT};
    const bool extension = hasExtension(physical, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME);
    if (extension) subgroup.pNext = &control;
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    properties.pNext = &subgroup;
    vkGetPhysicalDeviceProperties2(physical, &properties);
    if (!extension) control.minSubgroupSize = control.maxSubgroupSize = subgroup.subgroupSize;
    const uint32_t size = subgroup.subgroupSize, low = control.minSubgroupSize, high = control.maxSubgroupSize;
    const bool shuffles = (subgroup.supportedOperations & VK_SUBGROUP_FEATURE_BASIC_BIT) &&
                          (subgroup.supportedOperations & VK_SUBGROUP_FEATURE_SHUFFLE_BIT) &&
                          (subgroup.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT);
    // Native path: ask for subgroups of exactly 32.
    const bool ask32 = extension && sizeControl && low <= 32 && high >= 32 &&
                       (control.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) &&
                       control.maxComputeWorkgroupSubgroups >= 8;
    const bool fixed32 = size == 32 && low == 32 && high == 32;
    const bool native = shuffles && (ask32 || fixed32);
    // Virtual path: full subgroups whose size is a multiple of 32.
    const bool full = fullSubgroups || low == high;
    const bool virtual32 = shuffles && low >= 32 && high <= 256 && full;
    char text[160];
    std::snprintf(text, sizeof text, "subgroups %u (%u..%u)%s%s%s", size, low, high, shuffles ? ", shuffles" : ", no shuffles",
                  ask32 ? ", size control" : "", fullSubgroups ? ", full subgroups" : "");
    HudPathChoice choice;
    const std::string want = forced && *forced ? forced : "";
    if (!want.empty() && want != "native" && want != "virtual" && want != "shared") {
        throw std::runtime_error("FRAMALEON_HUD_PATH must be native, virtual or shared, not " + want);
    }
    if (want == "native" || (want.empty() && native)) {
        if (!native) throw std::runtime_error(std::string("The HUD network's native path needs subgroups of 32: ") + text);
        choice.path = HudPath::Native;
        choice.requiredSubgroupSize = ask32 ? 32 : 0;
        choice.fullSubgroups = ask32 && fullSubgroups;
    } else if (want == "virtual" || (want.empty() && virtual32)) {
        if (!virtual32) {
            throw std::runtime_error(std::string("The HUD network's virtual path needs full subgroups of 32 to 256: ") + text);
        }
        choice.path = HudPath::Virtual;
        choice.fullSubgroups = fullSubgroups;
        choice.varyingSubgroups = sizeControl && low != high;
    } else {
        choice.path = HudPath::Shared;
    }
    choice.reason = text;
    return choice;
}

HudNet::HudNet(VkContext& context, const std::string& shaderDirectory, const std::string& weightsPath, uint32_t width,
               uint32_t height, uint32_t netWidth, uint32_t netHeight, uint32_t lines)
    : context_(context), shaderDirectory_(shaderDirectory), frameWidth_(width), frameHeight_(height),
      width_(hudInternalSize(width, height, lines).first), height_(hudInternalSize(width, height, lines).second),
      netWidth_(netWidth), netHeight_(netHeight), pooledWidth_((width_ + kPool - 1) / kPool),
      pooledHeight_((height_ + kPool - 1) / kPool), width1_(half(pooledWidth_)), height1_(half(pooledHeight_)),
      width2_(half(width1_)), height2_(half(height1_)) {
    const VkDevice device = context_.device();
    if (const char* loose = std::getenv("FRAMALEON_HUD_LOOSENESS"); loose && *loose) looseness_ = std::strtof(loose, nullptr);
    path_ = chooseHudPath(context_.physical(), context_.subgroupSizeControl(), context_.computeFullSubgroups(),
                          std::getenv("FRAMALEON_HUD_PATH"));
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    for (uint32_t i = 0; i < kBuffers; ++i) {
        bindings.push_back({i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
    }
    for (uint32_t i = 0; i < kSampled; ++i) {
        bindings.push_back({kFirstSampled + i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT,
                            nullptr});
    }
    for (uint32_t i = 0; i < kStorage; ++i) {
        bindings.push_back({kFirstStorage + i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
    }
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
    const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kBuffers * kMaxSets},
                                          {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kSampled * kMaxSets},
                                          {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kStorage * kMaxSets}};
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = kMaxSets;
    poolInfo.poolSizeCount = uint32_t(std::size(sizes));
    poolInfo.pPoolSizes = sizes;
    check(vkCreateDescriptorPool(device, &poolInfo, nullptr, &pool_), "vkCreateDescriptorPool");
    // Only the RIFE warps need filtering; everything else uses texelFetch.
    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.addressModeU = samplerInfo.addressModeV = samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    check(vkCreateSampler(device, &samplerInfo, nullptr, &sampler_), "vkCreateSampler");

    loadWeights(weightsPath);
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                     VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    const auto floats = [&](uint32_t channels, uint32_t w, uint32_t h) {
        return context_.createDeviceBuffer(VkDeviceSize(channels) * w * h * 4, usage);
    };
    pooled_ = floats(kPooled, pooledWidth_, pooledHeight_);
    first_ = floats(kWidth, width1_, height1_);
    skip_ = floats(kWidth, width1_, height1_);
    deep_ = floats(kWidth, width2_, height2_);
    memory_ = floats(kState, width2_, height2_);
    joined_ = floats(2 * kState, width2_, height2_);
    gates_ = floats(2 * kState, width2_, height2_);
    candidate_ = floats(kState, width2_, height2_);
    for (const BufferRes* buffer : {&pooled_, &first_, &skip_, &deep_, &memory_, &joined_, &gates_, &candidate_}) {
        if (!buffer->buffer) throw std::runtime_error("Could not allocate the HUD network's buffers");
    }
    // The internal frames have fractional levels, which 8 bits would round away.
    for (Image& frame : small_) frame = Image(context_, width_, height_, VK_FORMAT_R16G16B16A16_SFLOAT);
    state_ = Image(context_, width_, height_, VK_FORMAT_R16G16_SFLOAT);
    guardTerms_ = Image(context_, width_, height_, VK_FORMAT_R16G16B16A16_SFLOAT);
    evidence_ = Image(context_, width_, height_, VK_FORMAT_R16G16_SFLOAT);
    keep_ = Image(context_, width_, height_, VK_FORMAT_R16_SFLOAT);
    cells_ = Image(context_, pooledWidth_, pooledHeight_, VK_FORMAT_R16_SFLOAT);
    around_ = Image(context_, pooledWidth_, pooledHeight_, VK_FORMAT_R16_SFLOAT);
    coefficientsA_ = Image(context_, pooledWidth_, pooledHeight_, VK_FORMAT_R32G32B32A32_SFLOAT);
    coefficientsB_ = Image(context_, pooledWidth_, pooledHeight_, VK_FORMAT_R32G32B32A32_SFLOAT);
    for (Image& weight : weight_) weight = Image(context_, maskWidth(), maskHeight(), VK_FORMAT_R16_SFLOAT);
    reach_ = Image(context_, frameWidth_, frameHeight_, VK_FORMAT_R8_UNORM);
    fineState_ = Image(context_, maskWidth(), maskHeight(), VK_FORMAT_R16G16_SFLOAT);
    const VkFormat fine = sameSize() ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R16G16B16A16_SFLOAT;
    fine_[0] = Image(context_, maskWidth(), maskHeight(), fine);
    if (!sameSize()) fine_[1] = Image(context_, maskWidth(), maskHeight(), fine);
}

HudNet::~HudNet() {
    const VkDevice device = context_.device();
    vkDeviceWaitIdle(device);
    for (auto& [key, pipeline] : pipelines_) context_.destroy(pipeline);
    for (BufferRes* buffer : {&weights_, &pooled_, &first_, &skip_, &deep_, &memory_, &joined_, &gates_, &candidate_}) {
        context_.destroy(*buffer);
    }
    vkDestroySampler(device, sampler_, nullptr);
    vkDestroyDescriptorPool(device, pool_, nullptr);
    vkDestroyPipelineLayout(device, pipelineLayout_, nullptr);
    vkDestroyDescriptorSetLayout(device, setLayout_, nullptr);
}

void HudNet::loadWeights(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("Cannot open the HUD network's weights " + path);
    const auto word = [&] {
        uint32_t value = 0;
        if (!file.read(reinterpret_cast<char*>(&value), 4)) throw std::runtime_error("Truncated HUD network weights " + path);
        return value;
    };
    char magic[4];
    if (!file.read(magic, 4) || std::memcmp(magic, "FLHM", 4) != 0) throw std::runtime_error(path + " is not an FLHM file");
    if (word() != kFileVersion) throw std::runtime_error(path + ": unsupported FLHM version");
    const size_t layers = std::size(kLayerNames);
    if (word() != layers) throw std::runtime_error(path + ": expected " + std::to_string(layers) + " layers");
    std::vector<float> data;
    for (size_t i = 0; i < layers; ++i) {
        Layer layer{};
        layer.outputs = word();
        layer.inputs = word();
        layer.kernel = word();
        layer.stride = word();
        layer.dilation = word();
        const uint32_t* shape = kShapes[i];
        if (layer.outputs != shape[0] || layer.inputs != shape[1] || layer.kernel != shape[2] ||
            layer.stride != shape[3] || layer.dilation != shape[4]) {
            throw std::runtime_error(path + ": layer " + kLayerNames[i] + " has an unexpected shape");
        }
        const size_t count = size_t(layer.outputs) * layer.inputs * layer.kernel * layer.kernel + layer.outputs;
        layer.weights = uint32_t(data.size());
        layer.biases = layer.weights + uint32_t(count - layer.outputs);
        data.resize(data.size() + count);
        if (!file.read(reinterpret_cast<char*>(data.data() + layer.weights), std::streamsize(count * 4))) {
            throw std::runtime_error("Truncated HUD network weights " + path);
        }
        layers_.push_back(layer);
    }
    for (Layer& layer : layers_) {
        if (layer.kernel != 3) continue;
        const uint32_t taps = 9, outputs4 = (layer.outputs + 3) / 4;
        data.resize((data.size() + 3) / 4 * 4);
        layer.packed = uint32_t(data.size());
        data.resize(data.size() + size_t(layer.inputs) * taps * outputs4 * 4);
        for (uint32_t ci = 0; ci < layer.inputs; ++ci) {
            for (uint32_t tap = 0; tap < taps; ++tap) {
                for (uint32_t co = 0; co < layer.outputs; ++co) {
                    data[layer.packed + (size_t(ci) * taps + tap) * outputs4 * 4 + co] =
                        data[layer.weights + (size_t(co) * layer.inputs + ci) * taps + tap];
                }
            }
        }
    }
    weights_ = context_.createDeviceBuffer(data.size() * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                              VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (!weights_.buffer || !context_.uploadBuffer(weights_, data.data(), data.size() * 4)) {
        throw std::runtime_error("Could not upload the HUD network's weights");
    }
}

VkPipeline HudNet::pipeline(const std::string& shader, std::vector<uint32_t> constants, bool subgroups) {
    auto key = std::make_pair(shader, constants);
    if (const auto found = pipelines_.find(key); found != pipelines_.end()) return found->second;
    std::vector<VkSpecializationMapEntry> entries;
    for (uint32_t i = 0; i < constants.size(); ++i) entries.push_back({i, i * 4, 4});
    const VkSpecializationInfo specialization{uint32_t(entries.size()), entries.data(), constants.size() * 4,
                                              constants.data()};
    std::string error;
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT required{
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT};
    required.requiredSubgroupSize = path_.requiredSubgroupSize;
    VkPipelineShaderStageCreateFlags flags = 0;
    if (subgroups && path_.fullSubgroups) flags |= VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT_EXT;
    if (subgroups && path_.varyingSubgroups) flags |= VK_PIPELINE_SHADER_STAGE_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT_EXT;
    const void* next = subgroups && path_.requiredSubgroupSize ? &required : nullptr;
    const VkPipeline result = context_.createComputePipeline(
        readSpirv(shaderDirectory_ + "/" + shader + ".spv"), pipelineLayout_, error, &specialization, flags, next);
    if (!result) throw std::runtime_error("HUD network pipeline " + shader + ": " + error);
    pipelines_.emplace(std::move(key), result);
    return result;
}

VkDescriptorSet HudNet::set(const std::vector<Binding>& buffers, const Images& images) {
    // Frames rotate through a few images, so descriptor sets are cached by what they bind.
    std::vector<uint64_t> key;
    for (const Binding& b : buffers) key.insert(key.end(), {b.slot, uint64_t(b.buffer->buffer)});
    for (const auto* list : {&images.sampled, &images.storage}) {
        for (const auto& [slot, image] : *list) key.insert(key.end(), {slot, uint64_t(image->view)});
    }
    if (const auto found = sets_.find(key); found != sets_.end()) return found->second;

    VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocation.descriptorPool = pool_;
    allocation.descriptorSetCount = 1;
    allocation.pSetLayouts = &setLayout_;
    VkDescriptorSet result;
    check(vkAllocateDescriptorSets(context_.device(), &allocation, &result), "vkAllocateDescriptorSets");
    std::vector<VkDescriptorBufferInfo> bufferInfo;
    bufferInfo.reserve(buffers.size());
    std::vector<VkDescriptorImageInfo> imageInfo;
    imageInfo.reserve(images.sampled.size() + images.storage.size());
    std::vector<VkWriteDescriptorSet> writes;
    for (const Binding& binding : buffers) {
        bufferInfo.push_back({binding.buffer->buffer, 0, VK_WHOLE_SIZE});
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = result;
        write.dstBinding = binding.slot;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        write.pBufferInfo = &bufferInfo.back();
        writes.push_back(write);
    }
    const auto image = [&](uint32_t slot, const ImageRes* source, VkDescriptorType type) {
        imageInfo.push_back({type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ? VK_NULL_HANDLE : sampler_, source->view,
                             VK_IMAGE_LAYOUT_GENERAL});
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = result;
        write.dstBinding = slot;
        write.descriptorCount = 1;
        write.descriptorType = type;
        write.pImageInfo = &imageInfo.back();
        writes.push_back(write);
    };
    for (const auto& [slot, source] : images.sampled) image(slot, source, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
    for (const auto& [slot, source] : images.storage) image(slot, source, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
    vkUpdateDescriptorSets(context_.device(), uint32_t(writes.size()), writes.data(), 0, nullptr);
    sets_.emplace(std::move(key), result);
    return result;
}

void HudNet::run(const char* label, VkPipeline pipeline, VkDescriptorSet set, const void* push, uint32_t pushBytes,
                 uint32_t groupsX, uint32_t groupsY, uint32_t groupsZ, bool barrier) {
    const VkCommandBuffer cmd = context_.cmd();
    uint8_t constants[kPushBytes] = {};
    std::memcpy(constants, push, std::min(pushBytes, kPushBytes));
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cmd, pipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, kPushBytes, constants);
    vkCmdDispatch(cmd, groupsX, groupsY, groupsZ);
    if (barrier) context_.computeBarrier();
    if (stamp_) stamp_(label);
}

void HudNet::conv(const Layer& layer, const BufferRes& input, uint32_t inWidth, uint32_t inHeight,
                  const BufferRes& output, bool residual, bool planes4, bool relu) {
    const uint32_t outWidth = layer.stride == 2 ? half(inWidth) : inWidth;
    const uint32_t outHeight = layer.stride == 2 ? half(inHeight) : inHeight;
    const VkPipeline p = pipeline("hud_conv", {layer.inputs, layer.outputs, layer.stride, layer.dilation,
                                               residual ? 1u : 0u, relu ? 1u : 0u, planes4 ? 1u : 0u, kSplit});
    const uint32_t push[] = {inWidth, inHeight, outWidth, outHeight, layer.packed, layer.biases};
    run(kLayerNames[&layer - layers_.data()], p, set({{0, &input}, {1, &weights_}, {2, &output}}, {}), push,
        sizeof(push), groupsFor(outWidth, 16), groupsFor(outHeight, 8), kSplit);
}

void HudNet::prepare(const ImageRes& frame) {
    head_ ^= 1;
    const uint32_t prep[] = {frameWidth_, frameHeight_, width_, height_};
    run("prep", pipeline("hud_prep"), set({}, {{{5, &frame}}, {{12, small_[head_].get()}}}), prep,
        sizeof(prep), groupsFor(width_, 16), groupsFor(height_, 16), 1, sameSize());
    fineBefore_ = fineNow_;
    if (sameSize()) {
        fineNow_ = frame;
        return;
    }
    fineHead_ ^= 1;
    const uint32_t prepFine[] = {frameWidth_, frameHeight_, maskWidth(), maskHeight()};
    run("prep fine", pipeline("hud_prep"), set({}, {{{5, &frame}}, {{12, fine_[fineHead_].get()}}}), prepFine,
        sizeof(prepFine), groupsFor(maskWidth(), 16), groupsFor(maskHeight(), 16));
    fineNow_ = *fine_[fineHead_];
}

void HudNet::retain() {
    if (!sameSize() || !observed_ || fineNow_.image == fine_[0]->image) return;
    VkImageCopy region{};
    region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {frameWidth_, frameHeight_, 1};
    context_.computeBarrier();
    vkCmdCopyImage(context_.cmd(), fineNow_.image, VK_IMAGE_LAYOUT_GENERAL, fine_[0]->image, VK_IMAGE_LAYOUT_GENERAL, 1,
                   &region);
    context_.computeBarrier();
    fineNow_ = *fine_[0];
}

void HudNet::record(const ImageRes& old, const ImageRes& newest, const BufferRes& flow, const BufferRes& logits) {
    const bool same = sameSize();
    if (stamp_) stamp_("start");
    const uint32_t groupsX = groupsFor(width_, 16), groupsY = groupsFor(height_, 16);
    const ImageRes& previous = *weight_[current_];
    current_ ^= 1;
    const ImageRes& weight = *weight_[current_];
    ++observed_;

    // These passes are independent, so they share one barrier.
    const uint32_t cells[] = {width_, height_, netWidth_, netHeight_, pooledWidth_, pooledHeight_};
    run("cells", pipeline("hud_cells"), set({{0, &flow}}, {{}, {{12, cells_.get()}}}), cells, sizeof(cells),
        groupsFor(pooledWidth_, 16), groupsFor(pooledHeight_, 8), 1, false);
    prepare(newest);
    const uint32_t grid[] = {pooledWidth_, pooledHeight_};
    run("around", pipeline("hud_around"), set({}, {{{5, cells_.get()}}, {{12, around_.get()}}}), grid, sizeof(grid),
        groupsFor(pooledWidth_, 16), groupsFor(pooledHeight_, 16));

    const ImageRes &smallNew = *small_[head_], &smallOld = *small_[head_ ^ 1];
    const bool subgroups = path_.path != HudPath::Shared;
    run("features", pipeline(subgroups ? "hud_features" : "hud_features_shared", {}, subgroups),
        set({{0, &flow}, {1, &logits}, {2, &pooled_}},
            {{{6, &smallOld}, {7, &smallNew}, {8, around_.get()}, {9, &previous}},
             {{12, guardTerms_.get()}, {13, evidence_.get()}, {14, state_.get()}}}),
        cells, sizeof(cells), groupsX, groupsY);

    // Runs alongside the first convolution; neither reads the other's output.
    struct {
        uint32_t width, height;
        float guard[4][2], rule[2][2];
    } keep{width_, height_, {}, {}};
    static_assert(sizeof(keep) == 56);
    std::memcpy(keep.guard, kGuard, sizeof(kGuard));
    std::memcpy(keep.rule, kRule, sizeof(kRule));
    run("keep", pipeline("hud_keep"),
        set({}, {{{5, &smallOld}, {6, &smallNew}, {7, guardTerms_.get()}, {8, evidence_.get()}}, {{12, keep_.get()}}}),
        &keep, sizeof(keep), groupsX, groupsY, 1, false);

    conv(layers_[0], pooled_, pooledWidth_, pooledHeight_, first_, false, true);
    conv(layers_[1], first_, width1_, height1_, skip_, true, false);
    conv(layers_[2], skip_, width1_, height1_, deep_, false, false);
    const uint32_t count = width2_ * height2_;
    const auto gru = [&](uint32_t step) {
        run("memory", pipeline("hud_gru", {step}),
            set({{0, &deep_}, {1, &memory_}, {2, &joined_}, {3, &gates_}, {4, &candidate_}}, {}), &count, sizeof(count),
            groupsFor(count, 64), 1);
    };
    gru(0);
    conv(layers_[5], joined_, width2_, height2_, gates_, false, false, false);
    gru(1);
    conv(layers_[6], joined_, width2_, height2_, candidate_, false, false, false);
    gru(2);
    const uint32_t head[] = {pooledWidth_,      pooledHeight_,     width1_,           height1_,         width2_,
                             height2_,          layers_[3].weights, layers_[3].biases, layers_[4].weights,
                             layers_[4].biases};
    run("head", pipeline("hud_head"),
        set({{0, &skip_}, {1, &weights_}, {2, &pooled_}, {3, &deep_}},
            {{}, {{12, coefficientsA_.get()}, {13, coefficientsB_.get()}}}),
        head, sizeof(head), groupsFor(pooledWidth_, 16), groupsFor(pooledHeight_, 8));

    const uint32_t maskGroupsX = groupsFor(maskWidth(), 16), maskGroupsY = groupsFor(maskHeight(), 16);
    struct {
        uint32_t width, height, netWidth, netHeight, coarseWidth, coarseHeight;
        float strict, lowest;
    } mask{maskWidth(), maskHeight(), netWidth_, netHeight_, pooledWidth_, pooledHeight_, -looseness_, kFloor};
    run("mask", pipeline("hud_mask", {same ? 1u : 0u}),
        set({{0, &flow}}, {{{5, &fineBefore_}, {6, &fineNow_}, {7, &previous},
                            {8, keep_.get()}, {9, coefficientsA_.get()}, {10, coefficientsB_.get()}},
                           {{12, &weight}, {13, reach_.get()}, {14, fineState_.get()}}}),
        &mask, sizeof(mask), maskGroupsX, maskGroupsY);
    if (!same) {
        const uint32_t size[] = {frameWidth_, frameHeight_};
        run("exclude", pipeline("hud_exclude"),
            set({}, {{{5, &old}, {6, &newest}, {7, &weight}}, {{13, reach_.get()}}}), size, sizeof(size),
            groupsFor(frameWidth_, 16), groupsFor(frameHeight_, 16));
    }
}

void HudNet::observe(const ImageRes& frame) {
    prepare(frame);
    if (observed_++ == 0) return;   // reset() left the tracker at zero
    const uint32_t size[] = {width_, height_}, fineSize[] = {maskWidth(), maskHeight()};
    run("track", pipeline("hud_state"),
        set({}, {{{5, small_[head_ ^ 1].get()}, {6, small_[head_].get()}}, {{14, state_.get()}}}), size, sizeof(size),
        groupsFor(width_, 16), groupsFor(height_, 16), 1, false);
    run("track fine", pipeline("hud_state"), set({}, {{{5, &fineBefore_}, {6, &fineNow_}}, {{14, fineState_.get()}}}),
        fineSize, sizeof(fineSize), groupsFor(maskWidth(), 16), groupsFor(maskHeight(), 16));
}

void HudNet::clear(const ImageRes& image) {
    const VkClearColorValue zero{};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(context_.cmd(), image.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
}

void HudNet::reset() {
    for (const Image* image : {&weight_[0], &weight_[1], &state_, &fineState_, &evidence_}) clear(**image);
    vkCmdFillBuffer(context_.cmd(), memory_.buffer, 0, VK_WHOLE_SIZE, 0);
    context_.computeBarrier();
    observed_ = 0;
}

} // namespace framaleon
