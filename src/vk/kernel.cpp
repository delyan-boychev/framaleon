// SPDX-License-Identifier: GPL-3.0-or-later
#include "vk/kernel.h"

#include "vk/resources.h"
#include "vk/shader.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace framaleon {

namespace {

// The subset of SPIR-V needed to find a shader's descriptors.
enum : uint32_t {
    kOpTypeImage = 25, kOpTypeSampler = 26, kOpTypeSampledImage = 27, kOpTypePointer = 32, kOpVariable = 59,
    kOpDecorate = 71,
    kDecorationBinding = 33, kDecorationDescriptorSet = 34,
    kStorageUniformConstant = 0, kStorageUniform = 2, kStorageStorageBuffer = 12,
    kDim3D = 2,
};

enum class SlotKind { Sampled, Storage, Sampler };
struct Slot {
    uint32_t binding;
    SlotKind kind;
    bool volume;   // a 3D image
};

// Descriptors declared in set 0, in binding order.
std::vector<Slot> reflect(const std::vector<uint32_t>& code, const std::string& path) {
    struct TypeInfo {
        uint32_t opcode = 0, dim = 0, sampled = 0, pointee = 0;
    };
    std::unordered_map<uint32_t, TypeInfo> types;
    std::unordered_map<uint32_t, uint32_t> binding, set;
    std::vector<std::pair<uint32_t, uint32_t>> variables;   // (pointer type, id) in UniformConstant / Uniform
    for (size_t at = 5; at < code.size();) {
        const uint32_t words = code[at] >> 16, opcode = code[at] & 0xffffu;
        if (words == 0 || at + words > code.size()) throw std::runtime_error("Malformed SPIR-V in " + path);
        const uint32_t* operand = &code[at + 1];
        switch (opcode) {
        case kOpDecorate:
            if (words >= 4 && operand[1] == kDecorationBinding) binding[operand[0]] = operand[2];
            if (words >= 4 && operand[1] == kDecorationDescriptorSet) set[operand[0]] = operand[2];
            break;
        case kOpTypeImage:   // result, sampled type, dim, depth, arrayed, multisampled, sampled (1 sampled, 2 storage)
            types[operand[0]] = {opcode, operand[2], operand[6], 0};
            break;
        case kOpTypeSampler:
        case kOpTypeSampledImage:
            types[operand[0]] = {opcode, 0, 0, 0};
            break;
        case kOpTypePointer:   // result, storage class, type
            types[operand[0]] = {opcode, 0, 0, operand[2]};
            break;
        case kOpVariable:   // result type, result, storage class
            if (operand[2] == kStorageUniformConstant || operand[2] == kStorageUniform ||
                operand[2] == kStorageStorageBuffer) {
                variables.emplace_back(operand[0], operand[1]);
            }
            break;
        default:
            break;
        }
        at += words;
    }
    std::vector<Slot> slots;
    for (const auto& [pointer, id] : variables) {
        if (set.count(id) && set[id] != 0) throw std::runtime_error(path + ": kernels use descriptor set 0 only");
        if (!binding.count(id)) continue;
        const TypeInfo& type = types[types[pointer].pointee];
        Slot slot{binding[id], SlotKind::Sampler, false};
        if (type.opcode == kOpTypeImage && type.sampled == 1) slot.kind = SlotKind::Sampled;
        else if (type.opcode == kOpTypeImage && type.sampled == 2) slot.kind = SlotKind::Storage;
        else if (type.opcode != kOpTypeSampler) {
            throw std::runtime_error(path + ": binding " + std::to_string(slot.binding) +
                                     " is neither an image nor a sampler (kernel parameters are push constants)");
        }
        slot.volume = type.dim == kDim3D;
        const bool placed = slot.kind == SlotKind::Sampled   ? slot.binding < Kernel::kStorageBase
                            : slot.kind == SlotKind::Storage ? slot.binding >= Kernel::kStorageBase &&
                                                                   slot.binding < Kernel::kNearestBinding
                                                             : slot.binding == Kernel::kNearestBinding ||
                                                                   slot.binding == Kernel::kLinearBinding;
        if (!placed) throw std::runtime_error(path + ": binding " + std::to_string(slot.binding) + " is out of place");
        slots.push_back(slot);
    }
    std::sort(slots.begin(), slots.end(), [](const Slot& a, const Slot& b) { return a.binding < b.binding; });
    return slots;
}

constexpr uint32_t kSetsPerPool = 16;

} // namespace

struct Kernel::State {
    VkContext* context = nullptr;
    std::vector<Slot> slots;
    uint32_t sampledSlots = 0, storageSlots = 0, samplerSlots = 0;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    std::vector<VkDescriptorPool> pools;
    uint32_t setsLeft = 0;
    std::map<std::vector<uint64_t>, VkDescriptorSet> sets;
    Image placeholder2d, placeholder3d, placeholderStorage;

    State() = default;
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    ~State() {
        const VkDevice device = context->device();
        context->destroy(pipeline);
        for (VkDescriptorPool pool : pools) vkDestroyDescriptorPool(device, pool, nullptr);
        if (layout) vkDestroyPipelineLayout(device, layout, nullptr);
        if (setLayout) vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
    }

    const ImageRes& placeholder(const Slot& slot) {
        Image& image = slot.kind == SlotKind::Storage ? placeholderStorage : slot.volume ? placeholder3d : placeholder2d;
        if (!image) {
            image = slot.kind == SlotKind::Storage ? Image(*context, 1, 1, VK_FORMAT_R8G8B8A8_UNORM)
                                                   : Image(*context, 1, 1, VK_FORMAT_R16G16B16A16_SFLOAT, 1, slot.volume);
        }
        return *image;
    }
};

Kernel::Kernel(VkContext& context, const std::string& spirvPath) : state_(std::make_unique<State>()) {
    State& s = *state_;
    s.context = &context;
    const std::vector<uint32_t> code = readSpirv(spirvPath);
    s.slots = reflect(code, spirvPath);

    std::vector<VkDescriptorSetLayoutBinding> bindings;
    std::vector<VkSampler> immutable(s.slots.size());
    for (size_t i = 0; i < s.slots.size(); ++i) {
        const Slot& slot = s.slots[i];
        VkDescriptorSetLayoutBinding binding{};
        binding.binding = slot.binding;
        binding.descriptorCount = 1;
        binding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        switch (slot.kind) {
        case SlotKind::Sampled:
            binding.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            ++s.sampledSlots;
            break;
        case SlotKind::Storage:
            binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            ++s.storageSlots;
            break;
        case SlotKind::Sampler:
            binding.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            immutable[i] = context.sampler(slot.binding == kLinearBinding);
            binding.pImmutableSamplers = &immutable[i];
            ++s.samplerSlots;
            break;
        }
        bindings.push_back(binding);
    }
    VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    setInfo.bindingCount = uint32_t(bindings.size());
    setInfo.pBindings = bindings.data();
    const VkPushConstantRange params{VK_SHADER_STAGE_COMPUTE_BIT, 0, kMaxParams};
    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &s.setLayout;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &params;
    std::string error;
    if (vkCreateDescriptorSetLayout(context.device(), &setInfo, nullptr, &s.setLayout) != VK_SUCCESS ||
        vkCreatePipelineLayout(context.device(), &layoutInfo, nullptr, &s.layout) != VK_SUCCESS) {
        throw std::runtime_error("Could not create the descriptor layout for " + spirvPath);
    }
    s.pipeline = context.createComputePipeline(code, s.layout, error);
    if (!s.pipeline) throw std::runtime_error(spirvPath + ": " + error);
}

Kernel::Kernel() = default;
Kernel::~Kernel() = default;
Kernel::Kernel(Kernel&& other) noexcept = default;
Kernel& Kernel::operator=(Kernel&& other) noexcept = default;

VkDescriptorSet Kernel::setFor(const ImageRes* const* sampled, uint32_t sampledCount, const ImageRes* const* storage,
                               uint32_t storageCount) {
    State& s = *state_;
    std::array<const ImageRes*, kNearestBinding> bound{};
    std::vector<uint64_t> key;
    key.reserve(s.slots.size());
    for (const Slot& slot : s.slots) {
        if (slot.kind == SlotKind::Sampler) continue;
        const uint32_t index = slot.kind == SlotKind::Sampled ? slot.binding : slot.binding - kStorageBase;
        const ImageRes* given = slot.kind == SlotKind::Sampled ? (index < sampledCount ? sampled[index] : nullptr)
                                                               : (index < storageCount ? storage[index] : nullptr);
        const ImageRes* image = given && given->view ? given : &s.placeholder(slot);
        bound[slot.binding] = image;
        key.push_back(image->id);
    }
    if (const auto found = s.sets.find(key); found != s.sets.end()) return found->second;

    const VkDevice device = s.context->device();
    if (s.setsLeft == 0) {
        std::vector<VkDescriptorPoolSize> sizes;
        if (s.sampledSlots) sizes.push_back({VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, s.sampledSlots * kSetsPerPool});
        if (s.storageSlots) sizes.push_back({VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, s.storageSlots * kSetsPerPool});
        if (s.samplerSlots) sizes.push_back({VK_DESCRIPTOR_TYPE_SAMPLER, s.samplerSlots * kSetsPerPool});
        if (sizes.empty()) sizes.push_back({VK_DESCRIPTOR_TYPE_SAMPLER, 1});
        VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        info.maxSets = kSetsPerPool;
        info.poolSizeCount = uint32_t(sizes.size());
        info.pPoolSizes = sizes.data();
        VkDescriptorPool pool = VK_NULL_HANDLE;
        if (vkCreateDescriptorPool(device, &info, nullptr, &pool) != VK_SUCCESS) {
            throw std::runtime_error("Could not create a descriptor pool");
        }
        s.pools.push_back(pool);
        s.setsLeft = kSetsPerPool;
    }
    VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocation.descriptorPool = s.pools.back();
    allocation.descriptorSetCount = 1;
    allocation.pSetLayouts = &s.setLayout;
    VkDescriptorSet descriptorSet = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(device, &allocation, &descriptorSet) != VK_SUCCESS) {
        throw std::runtime_error("Could not allocate a descriptor set");
    }
    --s.setsLeft;

    std::vector<VkDescriptorImageInfo> images;
    std::vector<VkWriteDescriptorSet> writes;
    images.reserve(s.slots.size());
    for (const Slot& slot : s.slots) {
        if (slot.kind == SlotKind::Sampler) continue;
        images.push_back({VK_NULL_HANDLE, bound[slot.binding]->view, VK_IMAGE_LAYOUT_GENERAL});
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = descriptorSet;
        write.dstBinding = slot.binding;
        write.descriptorCount = 1;
        write.descriptorType = slot.kind == SlotKind::Sampled ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                                              : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        write.pImageInfo = &images.back();
        writes.push_back(write);
    }
    vkUpdateDescriptorSets(device, uint32_t(writes.size()), writes.data(), 0, nullptr);
    s.sets.emplace(std::move(key), descriptorSet);
    return descriptorSet;
}

void Kernel::run(const ImageRes* const* sampled, uint32_t sampledCount, const ImageRes* const* storage,
                 uint32_t storageCount, const void* params, uint32_t paramBytes, uint32_t groupsX, uint32_t groupsY,
                 uint32_t groupsZ) {
    if (!state_) throw std::logic_error("Kernel::run on an empty kernel");
    if (paramBytes > kMaxParams) throw std::logic_error("Kernel::run: parameters larger than the push constants");
    const VkDescriptorSet descriptorSet = setFor(sampled, sampledCount, storage, storageCount);
    const VkCommandBuffer commands = state_->context->cmd();
    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, state_->pipeline);
    vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, state_->layout, 0, 1, &descriptorSet, 0, nullptr);
    // Push the whole range so no byte of it is undefined.
    uint8_t constants[kMaxParams] = {};
    if (paramBytes) std::memcpy(constants, params, paramBytes);
    vkCmdPushConstants(commands, state_->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, kMaxParams, constants);
    vkCmdDispatch(commands, groupsX, groupsY, groupsZ);
}

} // namespace framaleon
